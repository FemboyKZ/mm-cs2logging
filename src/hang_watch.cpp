#include "hang_watch.h"

#include "signals.h"
#include "stack_trace.h"
#include "utils/log.h"

#include <steam/steam_gameserver.h>

#include <chrono>
#include <utility>

namespace
{
	long long NowMs()
	{
		return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
	}

	stack_trace::Thread g_mainThread;
	char g_sample[8192];
} // namespace

void HangWatch::Start(int seconds, std::function<void(const std::string &)> report)
{
	m_seconds = seconds;
	m_report = std::move(report);
	g_mainThread = stack_trace::ThisThread();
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
	if (!stack_trace::Close(g_mainThread))
	{
		signals::KeepLoaded();
		MMU_LOG_WARN("The hang sampler's signal was taken over and may still lead here, cs2logging stays in memory.\n");
	}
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
		const long long seconds = (NowMs() - last) / 1000;
		signal_safe::Text sample {g_sample, sizeof(g_sample)};
		stack_trace::Sample(g_mainThread, sample);
		m_report("The main thread has not run a frame for " + std::to_string(seconds) + " s, it is at:\n" + g_sample);
	}
}
