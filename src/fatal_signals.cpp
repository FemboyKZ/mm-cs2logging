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

	const char *HandlerModule(const struct sigaction &action)
	{
		void *handler = (action.sa_flags & SA_SIGINFO) ? reinterpret_cast<void *>(action.sa_sigaction) : reinterpret_cast<void *>(action.sa_handler);
		Dl_info info;
		if (handler == reinterpret_cast<void *>(SIG_DFL) || handler == reinterpret_cast<void *>(SIG_IGN) || !dladdr(handler, &info)
			|| !info.dli_fname)
		{
			return nullptr;
		}
		const char *slash = std::strrchr(info.dli_fname, '/');
		return slash ? slash + 1 : info.dli_fname;
	}

	bool InTier0(const struct sigaction &action)
	{
		const char *module = HandlerModule(action);
		return module && std::strcmp(module, "libtier0.so") == 0;
	}

	// AcceleratorCS2's Breakpad installs itself again every frame, and never calls the handler it replaced after a dump.
	std::thread g_watch;
	std::atomic<bool> g_watchStop {false};

	const Watched *TakenOver(const char *&module)
	{
		for (const Watched &w : kSignals)
		{
			struct sigaction current;
			if (!w.crash || !(g_viaTier0[w.sig] || g_own[w.sig]) || sigaction(w.sig, nullptr, &current) != 0)
			{
				continue;
			}
			const bool ours = g_viaTier0[w.sig] ? InTier0(current) : (current.sa_flags & SA_SIGINFO) && current.sa_sigaction == &OnSignal;
			if (!ours)
			{
				module = HandlerModule(current);
				return &w;
			}
		}
		return nullptr;
	}

	void Watch()
	{
		bool warned = false;
		for (int tick = 1; !g_watchStop.load(); tick++)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(100));
			if (tick % 10)
			{
				continue;
			}
			const char *module = nullptr;
			const Watched *taken = TakenOver(module);
			if (taken && !warned)
			{
				MMU_LOG_WARN("Another crash handler (%s) took %s over, the crashes it handles are not in this log.\n", module ? module : "unknown",
							 taken->name);
			}
			warned = taken != nullptr;
		}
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
		g_watchStop.store(false);
		signals::StopSignalsBlocked blocked;
		g_watch = std::thread(&Watch);
	}

	void Stop()
	{
		if (g_watch.joinable())
		{
			g_watchStop.store(true);
			g_watch.join();
		}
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

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "console_log.h"
#include "signals.h"
#include "stack_trace.h"
#include "utils/log.h"

#include <khook.hpp>

#include <atomic>
#include <chrono>
#include <thread>

namespace
{
	// tier0's export, which all its crash paths call.
	using MiniDumpHandler = long long (*)(unsigned int code, EXCEPTION_POINTERS *pointers, int, long long, int requested, long long *);
	using MiniDumpHook = KHook::Function<long long, unsigned int, EXCEPTION_POINTERS *, int, long long, int, long long *>;

	struct Code
	{
		DWORD code;
		const char *name;
	};

	constexpr Code kCodes[] = {
		{EXCEPTION_ACCESS_VIOLATION, "EXCEPTION_ACCESS_VIOLATION"},
		{EXCEPTION_IN_PAGE_ERROR, "EXCEPTION_IN_PAGE_ERROR"},
		{EXCEPTION_STACK_OVERFLOW, "EXCEPTION_STACK_OVERFLOW"},
		{EXCEPTION_ILLEGAL_INSTRUCTION, "EXCEPTION_ILLEGAL_INSTRUCTION"},
		{EXCEPTION_PRIV_INSTRUCTION, "EXCEPTION_PRIV_INSTRUCTION"},
		{EXCEPTION_INT_DIVIDE_BY_ZERO, "EXCEPTION_INT_DIVIDE_BY_ZERO"},
		{EXCEPTION_INT_OVERFLOW, "EXCEPTION_INT_OVERFLOW"},
		{EXCEPTION_BREAKPOINT, "EXCEPTION_BREAKPOINT"},
		{0xC0000374, "STATUS_HEAP_CORRUPTION"},
		{0xE06D7363, "C++ exception"},
	};

	std::atomic<ConsoleLog *> g_log {nullptr};
	MiniDumpHook *g_hook = nullptr;
	bool g_consoleHandler = false;
	DWORD g_mainThread = 0;
	std::atomic<DWORD> g_reporting {0};
	char g_report[16384];
	// tier0 may pass one exception twice.
	const void *g_lastAddress = nullptr;
	DWORD g_lastCode = 0;
	DWORD g_lastThread = 0;
	// AcceleratorCS2's vectored handler rewrites crash codes to EXCEPTION_BREAKPOINT: kept by one that runs first.
	void *g_firstSeen = nullptr;
	thread_local const EXCEPTION_RECORD *t_record = nullptr;
	thread_local DWORD t_code = 0;

	LONG CALLBACK OnFirstChance(EXCEPTION_POINTERS *pointers)
	{
		t_record = pointers->ExceptionRecord;
		t_code = pointers->ExceptionRecord->ExceptionCode;
		return EXCEPTION_CONTINUE_SEARCH;
	}

	const char *Name(DWORD code)
	{
		for (const Code &c : kCodes)
		{
			if (c.code == code)
			{
				return c.name;
			}
		}
		return nullptr;
	}

	void AddCode(DWORD code, signals::Text &text)
	{
		if (const char *name = Name(code))
		{
			text.Add(name);
			return;
		}
		text.Add("exception 0x");
		text.Hex(code);
	}

	// One report at a time; a second crash, or one inside this report, goes on to the engine's handling.
	ConsoleLog *Begin()
	{
		DWORD idle = 0;
		if (!g_reporting.compare_exchange_strong(idle, GetCurrentThreadId()))
		{
			return nullptr;
		}
		// After g_reporting: Stop clears g_log, then waits for it.
		ConsoleLog *log = g_log.load();
		if (!log)
		{
			g_reporting.store(0);
		}
		return log;
	}

	void Finish(signals::RawFile file, const signals::Text &text)
	{
		if (file != signals::kNoFile)
		{
			signals::WriteRaw(file, text.data, text.length);
			signals::CloseRaw(file);
		}
		// Past the stdout capture: the panel's console gets it too.
		const HANDLE error = GetStdHandle(STD_ERROR_HANDLE);
		if (error && error != INVALID_HANDLE_VALUE)
		{
			signals::WriteRaw(error, text.data, text.length);
		}
		g_reporting.store(0);
	}

	void Report(const EXCEPTION_POINTERS &pointers)
	{
		const EXCEPTION_RECORD &record = *pointers.ExceptionRecord;
		const DWORD code = t_record == &record ? t_code : record.ExceptionCode;
		const DWORD self = GetCurrentThreadId();
		ConsoleLog *log = Begin();
		if (!log)
		{
			return;
		}
		if (record.ExceptionAddress == g_lastAddress && code == g_lastCode && self == g_lastThread)
		{
			g_reporting.store(0);
			return;
		}
		g_lastAddress = record.ExceptionAddress;
		g_lastCode = code;
		g_lastThread = self;

		// Before Describe: a fault there would end the process unflushed.
		const signals::RawFile file = log->FlushForSignal();

		signals::Text text {g_report, sizeof(g_report)};
		text.Add("---- ");
		AddCode(code, text);
		if ((code == EXCEPTION_ACCESS_VIOLATION || code == EXCEPTION_IN_PAGE_ERROR) && record.NumberParameters >= 2)
		{
			const ULONG_PTR kind = record.ExceptionInformation[0];
			text.Add(kind == 1 ? " writing" : kind == 8 ? " executing" : " reading");
			text.Add(" address 0x");
			text.Hex(record.ExceptionInformation[1]);
		}
		text.Add(" in thread ");
		text.Dec(self);
		char nameData[64];
		signals::Text name {nameData, sizeof(nameData)};
		nameData[0] = '\0';
		signals::ThreadName(self, name);
		if (name.length)
		{
			text.Add(" \"");
			text.Add(nameData);
			text.Add("\"");
		}
		text.Add(self == g_mainThread ? " (main thread) ----\n" : " ----\n");
		stack_trace::Describe(pointers.ContextRecord, text);
		text.Add("---- end of ");
		AddCode(code, text);
		text.Add(" ----\n");
		Finish(file, text);
	}

	KHook::Return<long long> OnMiniDump(unsigned int, EXCEPTION_POINTERS *pointers, int, long long, int requested, long long *)
	{
		// 1 from InvokeMiniDumpHandler: asserts and fatal errors, which the engine logs itself.
		if (!requested && pointers && pointers->ExceptionRecord && pointers->ContextRecord)
		{
			Report(*pointers);
		}
		return {KHook::Action::Ignore, 0};
	}

	// Runs before tier0's and engine2's handlers.
	BOOL WINAPI OnConsoleEvent(DWORD type)
	{
		ConsoleLog *log = Begin();
		if (!log)
		{
			return FALSE;
		}
		const signals::RawFile file = log->FlushForSignal();
		signals::Text text {g_report, sizeof(g_report)};
		switch (type)
		{
			case CTRL_C_EVENT:
				text.Add("---- Ctrl+C in the console ----\n");
				break;
			case CTRL_BREAK_EVENT:
				text.Add("---- Ctrl+Break in the console ----\n");
				break;
			case CTRL_CLOSE_EVENT:
				text.Add("---- The console window was closed, the server is being stopped ----\n");
				break;
			case CTRL_LOGOFF_EVENT:
				text.Add("---- A user is logging off ----\n");
				break;
			case CTRL_SHUTDOWN_EVENT:
				text.Add("---- Windows is shutting down, the server is being stopped ----\n");
				break;
			default:
				text.Add("---- Console event ");
				text.Dec(type);
				text.Add(" ----\n");
				break;
		}
		Finish(file, text);
		return FALSE;
	}
} // namespace

namespace fatal_signals
{
	void Start(ConsoleLog &log)
	{
		g_log.store(&log);
		g_mainThread = GetCurrentThreadId();
		const HMODULE tier0 = GetModuleHandleW(L"tier0.dll");
		const auto handler = tier0 ? reinterpret_cast<MiniDumpHandler>(GetProcAddress(tier0, "MiniDumpExceptionHandler")) : nullptr;
		if (handler)
		{
			g_hook = new MiniDumpHook(handler, &OnMiniDump, nullptr);
		}
		g_firstSeen = AddVectoredExceptionHandler(1, &OnFirstChance);
		g_consoleHandler = SetConsoleCtrlHandler(&OnConsoleEvent, TRUE) != 0;
		if (handler)
		{
			MMU_LOG_INFO("Crashes and console stop events are logged.\n");
		}
		else
		{
			MMU_LOG_WARN("tier0's MiniDumpExceptionHandler not found, crashes are not logged.\n");
		}
	}

	void Stop()
	{
		if (g_consoleHandler)
		{
			SetConsoleCtrlHandler(&OnConsoleEvent, FALSE);
			g_consoleHandler = false;
		}
		delete g_hook;
		if (g_firstSeen)
		{
			RemoveVectoredExceptionHandler(g_firstSeen);
			g_firstSeen = nullptr;
		}
		g_hook = nullptr;
		g_log.store(nullptr);
		for (int i = 0; i < 200 && g_reporting.load() != 0; i++)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
	}
} // namespace fatal_signals

#endif
