#include "fatal_signals.h"

#ifdef __linux__

#include "console_log.h"
#include "signals.h"
#include "stack_trace.h"
#include "utils/log.h"

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstring>
#include <dlfcn.h>
#include <pthread.h>
#include <sys/syscall.h>
#include <thread>
#include <unistd.h>

namespace
{
	struct Watched
	{
		int sig;
		const char *name;
		bool crash;
	};

	constexpr Watched kSignals[] = {
		{SIGSEGV, "SIGSEGV", true}, {SIGBUS, "SIGBUS", true},  {SIGILL, "SIGILL", true},    {SIGFPE, "SIGFPE", true},
		{SIGABRT, "SIGABRT", true}, {SIGSYS, "SIGSYS", true},  {SIGTRAP, "SIGTRAP", true},  {SIGTERM, "SIGTERM", false},
		{SIGINT, "SIGINT", false},  {SIGHUP, "SIGHUP", false}, {SIGQUIT, "SIGQUIT", false},
	};

	// tier0 runs every callback registered for a signal, then its own action.
	using Tier0Callback = bool (*)(int sig, siginfo_t *info, void *ucontext, void *entry);
	using RegisterFn = void (*)(int sig, Tier0Callback callback, bool remove);

	// glibc's, GLIBC_PRIVATE: the message of its last fatal error (double free, failed assert, stack smashing).
	struct AbortMsg
	{
		unsigned int size;
		char msg[1];
	};

	std::atomic<ConsoleLog *> g_log {nullptr};
	AbortMsg **g_abortMsg = nullptr;
	RegisterFn g_register = nullptr;
	bool g_viaTier0[NSIG];
	bool g_own[NSIG];
	struct sigaction g_previous[NSIG];
	std::atomic<long> g_reporting {0};
	char g_report[16384];
	char g_altStack[65536];
	bool g_altStackOurs = false;

	const Watched *Find(int sig)
	{
		for (const Watched &w : kSignals)
		{
			if (w.sig == sig)
			{
				return &w;
			}
		}
		return nullptr;
	}

	void Report(int sig, siginfo_t *info, void *ucontext)
	{
		const Watched *w = Find(sig);
		const long tid = syscall(SYS_gettid);
		long idle = 0;
		// One report at a time; a second crash, or one inside this report, goes on to the engine's handling.
		if (!w || !g_reporting.compare_exchange_strong(idle, tid))
		{
			return;
		}
		// After g_reporting: Stop clears g_log, then waits for it.
		ConsoleLog *log = g_log.load();
		if (!log)
		{
			g_reporting.store(0);
			return;
		}

		// Before Describe: a fault there would end the process unflushed.
		const int fd = log->FlushForSignal();

		signals::Text text {g_report, sizeof(g_report)};
		text.Add("---- ");
		text.Add(w->name);
		if (w->crash)
		{
			if (sig == SIGSEGV || sig == SIGBUS || sig == SIGILL || sig == SIGFPE)
			{
				text.Add(" at address 0x");
				text.Hex(reinterpret_cast<uintptr_t>(info->si_addr));
			}
			text.Add(" in thread ");
			text.Dec(tid);
			text.Add(" \"");
			signals::ProcessName(static_cast<int>(tid), text);
			text.Add(tid == getpid() ? "\" (main thread) ----\n" : "\" ----\n");
			// From another process, a message here is left from an earlier, caught abort.
			const AbortMsg *abortMsg = g_abortMsg ? *g_abortMsg : nullptr;
			if (sig == SIGABRT && info->si_pid == getpid() && abortMsg && abortMsg->size > sizeof(AbortMsg)
				&& std::memchr(abortMsg->msg, 0, abortMsg->size - offsetof(AbortMsg, msg)))
			{
				text.Add("  glibc: ");
				text.Add(abortMsg->msg);
			}
			stack_trace::Describe(ucontext, text);
			text.Add("---- end of ");
			text.Add(w->name);
			text.Add(" ----\n");
		}
		else
		{
			// si_code <= 0: sent by a process (kill, sigqueue, tgkill).
			if (info->si_code <= 0 && info->si_pid > 0)
			{
				text.Add(" from pid ");
				text.Dec(info->si_pid);
				text.Add(" \"");
				signals::ProcessName(info->si_pid, text);
				text.Add("\"");
			}
			text.Add(", the server is being stopped ----\n");
		}

		if (fd >= 0)
		{
			(void)!write(fd, g_report, text.length);
			close(fd);
		}
		// Past the stdout capture: the panel's console gets it too.
		(void)!syscall(SYS_write, STDERR_FILENO, g_report, text.length);
		g_reporting.store(0);
	}

	bool OnTier0Signal(int sig, siginfo_t *info, void *ucontext, void *)
	{
		Report(sig, info, ucontext);
		return false;
	}

	void OnSignal(int sig, siginfo_t *info, void *ucontext)
	{
		const struct sigaction &previous = g_previous[sig];
		if (!(previous.sa_flags & SA_SIGINFO) && previous.sa_handler == SIG_IGN)
		{
			return;
		}
		Report(sig, info, ucontext);

		if (!(previous.sa_flags & SA_SIGINFO) && previous.sa_handler == SIG_DFL)
		{
			// Blocked until this handler returns, then the default action ends the process.
			sigaction(sig, &previous, nullptr);
			raise(sig);
			return;
		}
		// As the kernel would run it: sa_mask, SA_NODEFER, SA_RESETHAND.
		sigset_t mask = previous.sa_mask;
		sigset_t old;
		pthread_sigmask(SIG_BLOCK, &mask, &old);
		sigemptyset(&mask);
		sigaddset(&mask, sig);
		pthread_sigmask((previous.sa_flags & SA_NODEFER) ? SIG_UNBLOCK : SIG_BLOCK, &mask, nullptr);
		if (previous.sa_flags & SA_RESETHAND)
		{
			struct sigaction reset {};
			reset.sa_handler = SIG_DFL;
			sigaction(sig, &reset, nullptr);
		}
		if (previous.sa_flags & SA_SIGINFO)
		{
			previous.sa_sigaction(sig, info, ucontext);
		}
		else
		{
			previous.sa_handler(sig);
		}
		pthread_sigmask(SIG_SETMASK, &old, nullptr);
	}

	bool InTier0(const struct sigaction &action)
	{
		void *handler = (action.sa_flags & SA_SIGINFO) ? reinterpret_cast<void *>(action.sa_sigaction) : reinterpret_cast<void *>(action.sa_handler);
		Dl_info info;
		if (handler == reinterpret_cast<void *>(SIG_DFL) || handler == reinterpret_cast<void *>(SIG_IGN) || !dladdr(handler, &info)
			|| !info.dli_fname)
		{
			return false;
		}
		const char *slash = std::strrchr(info.dli_fname, '/');
		return std::strcmp(slash ? slash + 1 : info.dli_fname, "libtier0.so") == 0;
	}
} // namespace

namespace fatal_signals
{
	void Start(ConsoleLog &log)
	{
		g_log.store(&log);
		g_register = reinterpret_cast<RegisterFn>(dlsym(RTLD_DEFAULT, "Plat_RegisterSignalHandler"));
		g_abortMsg = reinterpret_cast<AbortMsg **>(dlsym(RTLD_DEFAULT, "__abort_msg"));

		// A stack overflow on the main thread needs another stack for any handler to run.
		stack_t current;
		if (sigaltstack(nullptr, &current) == 0 && (current.ss_flags & SS_DISABLE))
		{
			stack_t ours {};
			ours.ss_sp = g_altStack;
			ours.ss_size = sizeof(g_altStack);
			g_altStackOurs = sigaltstack(&ours, nullptr) == 0;
		}

		int viaTier0 = 0;
		for (const Watched &w : kSignals)
		{
			// tier0 hands registered callbacks only the signals its dispatcher is installed for.
			if (g_register)
			{
				g_register(w.sig, &OnTier0Signal, false);
				struct sigaction current;
				if (sigaction(w.sig, nullptr, &current) == 0 && InTier0(current))
				{
					g_viaTier0[w.sig] = true;
					viaTier0++;
					continue;
				}
				g_register(w.sig, &OnTier0Signal, true);
			}

			g_own[w.sig] = signals::Install(w.sig, &OnSignal, &g_previous[w.sig]);
		}
		MMU_LOG_INFO("Crashes and stop signals are logged, %d of %d signals through tier0's handlers.\n", viaTier0,
					 static_cast<int>(sizeof(kSignals) / sizeof(kSignals[0])));
	}

	void Stop()
	{
		for (const Watched &w : kSignals)
		{
			if (g_viaTier0[w.sig])
			{
				g_register(w.sig, &OnTier0Signal, true);
				g_viaTier0[w.sig] = false;
			}
			if (g_own[w.sig])
			{
				if (!signals::Restore(w.sig, &OnSignal, g_previous[w.sig]))
				{
					// Someone chained onto this handler: it stays, and would run unloaded code.
					MMU_LOG_WARN("The %s handler was replaced and can't be removed, the server may crash on %s.\n", w.name, w.name);
				}
				g_own[w.sig] = false;
			}
		}
		if (g_altStackOurs)
		{
			stack_t off {};
			off.ss_flags = SS_DISABLE;
			sigaltstack(&off, nullptr);
			g_altStackOurs = false;
		}
		g_log.store(nullptr);
		for (int i = 0; i < 200 && g_reporting.load() != 0; i++)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
	}
} // namespace fatal_signals

#else

namespace fatal_signals
{
	void Start(ConsoleLog &) {}

	void Stop() {}
} // namespace fatal_signals

#endif // __linux__
