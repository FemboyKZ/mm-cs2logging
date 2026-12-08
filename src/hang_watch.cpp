#include "hang_watch.h"

#include "signals.h"
#include "stack_trace.h"
#include "utils/log.h"

#include <steam/steam_gameserver.h>

#include <chrono>
#include <string>

#ifdef __linux__
#include <cerrno>
#include <csignal>
#include <pthread.h>
#endif

namespace
{
	long long NowMs()
	{
		return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
	}

#ifdef __linux__
	pthread_t g_mainThread;
	int g_sampleSignal = 0;
	struct sigaction g_previousSample;
	std::atomic<int> g_sampleState {0}; // 1 asked, 2 written
	bool g_unanswered = false;
	char g_sample[8192];
	size_t g_sampleLength = 0;

	void OnSample(int, siginfo_t *, void *ucontext)
	{
		if (g_sampleState.load() != 1)
		{
			return;
		}
		// The main thread may be between a failed call and reading errno.
		const int savedErrno = errno;
		signals::Text text {g_sample, sizeof(g_sample)};
		stack_trace::Describe(ucontext, text);
		g_sampleLength = text.length;
		g_sampleState.store(2);
		errno = savedErrno;
	}

	// A real-time signal nobody handles: tier0 and the engine use the classic ones.
	void InstallSampler()
	{
		for (int sig = SIGRTMAX - 1; sig > SIGRTMIN + 2; sig--)
		{
			struct sigaction current;
			if (sigaction(sig, nullptr, &current) != 0 || (current.sa_flags & SA_SIGINFO) || current.sa_handler != SIG_DFL)
			{
				continue;
			}
			if (signals::Install(sig, &OnSample, &g_previousSample))
			{
				g_sampleSignal = sig;
				return;
			}
		}
	}

	void RemoveSampler()
	{
		if (!g_sampleSignal)
		{
			return;
		}
		// An unanswered sample may still be pending: its default action would end the process once delivered.
		struct sigaction ignore {};
		ignore.sa_handler = SIG_IGN;
		signals::Restore(g_sampleSignal, &OnSample, g_unanswered ? ignore : g_previousSample);
		g_sampleSignal = 0;
		g_unanswered = false;
	}

	std::string SampleMainThread()
	{
		if (!g_sampleSignal)
		{
			return "  (no free signal to ask the main thread with)\n";
		}
		g_sampleState.store(1);
		if (pthread_kill(g_mainThread, g_sampleSignal) != 0)
		{
			g_sampleState.store(0);
			return "  (could not signal the main thread)\n";
		}
		for (int i = 0; i < 100 && g_sampleState.load() != 2; i++)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
		const bool answered = g_sampleState.load() == 2;
		g_sampleState.store(0);
		g_unanswered |= !answered;
		return answered ? std::string(g_sample, g_sampleLength) : "  (the main thread did not answer, it may block signals)\n";
	}
#else
	stack_trace::Thread g_mainThread;
	char g_sample[8192];

	std::string SampleMainThread()
	{
		signals::Text text {g_sample, sizeof(g_sample)};
		stack_trace::Sample(g_mainThread, text);
		return std::string(g_sample, text.length);
	}
#endif
} // namespace

void HangWatch::Start(int seconds)
{
	m_seconds = seconds;
#ifdef __linux__
	g_mainThread = pthread_self();
	InstallSampler();
#else
	g_mainThread = stack_trace::ThisThread();
#endif
	m_hook = new KHook::Function<void>(&SteamGameServer_RunCallbacks, this, nullptr, &HangWatch::OnRunCallbacks);
	signals::StopSignalsBlocked blocked;
	m_thread = std::thread(&HangWatch::Loop, this);
}

void HangWatch::Stop()
{
	if (!m_thread.joinable())
	{
		return;
	}
	delete m_hook;
	m_hook = nullptr;
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		m_stop = true;
	}
	m_wake.notify_one();
	m_thread.join();
#ifdef __linux__
	RemoveSampler();
#else
	stack_trace::Close(g_mainThread);
#endif
}

KHook::Return<void> HangWatch::OnRunCallbacks()
{
	const long long now = NowMs();
	const long long previous = m_lastFrame.exchange(now, std::memory_order_relaxed);
	if (previous != 0 && now - previous >= m_seconds * 1000LL)
	{
		m_lastStall.store(now - previous, std::memory_order_relaxed);
	}
	return {KHook::Action::Ignore};
}

void HangWatch::Loop()
{
	std::unique_lock<std::mutex> lock(m_mutex);
	bool stuck = false;
	while (!m_wake.wait_for(lock, std::chrono::seconds(1), [this] { return m_stop; }))
	{
		const long long stall = m_lastStall.exchange(0, std::memory_order_relaxed);
		if (stall)
		{
			// A stall that ended before this thread saw it was never warned about.
			if (stuck)
			{
				MMU_LOG_INFO("The main thread runs again after %.1f s without a frame.\n", stall / 1000.0);
			}
			else
			{
				MMU_LOG_WARN("The main thread ran no frame for %.1f s.\n", stall / 1000.0);
			}
			stuck = false;
		}

		// Nothing to compare with before the engine's first Steam frame.
		const long long last = m_lastFrame.load(std::memory_order_relaxed);
		if (stuck || last == 0 || NowMs() - last < m_seconds * 1000LL)
		{
			continue;
		}
		stuck = true;
		const std::string text =
			"The main thread has not run a frame for " + std::to_string((NowMs() - last) / 1000) + " s, it is at:\n" + SampleMainThread();
		// tier0 cuts a message at 2047 bytes, newline included.
		constexpr size_t kPart = 1900;
		for (size_t from = 0; from < text.size();)
		{
			size_t to = text.size();
			if (to - from > kPart)
			{
				const size_t newline = text.rfind('\n', from + kPart - 1);
				to = newline != std::string::npos && newline >= from ? newline + 1 : from + kPart;
			}
			MMU_LOG_WARN("%.*s", static_cast<int>(to - from), text.data() + from);
			from = to;
		}
	}
}
