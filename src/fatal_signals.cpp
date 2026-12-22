#include "fatal_signals.h"

#include "console_log.h"
#include "signals.h"
#include "stack_trace.h"
#include "utils/log.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <iterator>
#include <thread>

#ifdef __linux__
#include <cerrno>
#include <csignal>
#include <cstddef>
#include <cstring>
#include <dlfcn.h>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>
#else
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <khook.hpp>
#endif

namespace
{
	std::atomic<ConsoleLog *> g_log {nullptr};
	std::atomic<unsigned long> g_reporting {0};
	char g_report[16384];

	// One report at a time; a second crash, or one inside this report, goes on to the engine's handling.
	ConsoleLog *Begin(unsigned long thread)
	{
		unsigned long idle = 0;
		if (!g_reporting.compare_exchange_strong(idle, thread))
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

	void Finish(signal_safe::RawFile file, const signal_safe::Text &text)
	{
		if (file != signal_safe::kNoFile)
		{
			signal_safe::WriteRaw(file, text.data, text.length);
			signal_safe::CloseRaw(file);
		}
		// Past the stdout capture: the panel's console gets it too.
		const signal_safe::RawFile err = signal_safe::StdErr();
		if (err != signal_safe::kNoFile)
		{
			signal_safe::WriteRaw(err, text.data, text.length);
		}
		g_reporting.store(0);
	}

	void EndReports()
	{
		g_log.store(nullptr);
		for (int i = 0; i < 200 && g_reporting.load() != 0; i++)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
	}
} // namespace

#ifdef __linux__

namespace
{
	struct Watched
	{
		int sig;
		const char *name;
		bool crash;
		// tier0 has an entry for it: for any other its dispatcher calls the callbacks forever.
		bool tier0;
	};

	constexpr Watched kSignals[] = {
		{SIGSEGV, "SIGSEGV", true, true},  {SIGBUS, "SIGBUS", true, true},    {SIGILL, "SIGILL", true, true},   {SIGFPE, "SIGFPE", true, true},
		{SIGABRT, "SIGABRT", true, true},  {SIGSYS, "SIGSYS", true, true},    {SIGTRAP, "SIGTRAP", true, true}, {SIGXFSZ, "SIGXFSZ", true, false},
		{SIGXCPU, "SIGXCPU", true, false}, {SIGTERM, "SIGTERM", false, true}, {SIGINT, "SIGINT", false, true},  {SIGHUP, "SIGHUP", false, true},
		{SIGQUIT, "SIGQUIT", false, true},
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

	AbortMsg **g_abortMsg = nullptr;
	RegisterFn g_register = nullptr;
	bool g_viaTier0[NSIG];
	bool g_own[NSIG];
	// Replaced at a Stop by a handler that may chain to ours, which stays as it is for a later Start.
	bool g_pinned[NSIG];
	struct sigaction g_previous[NSIG];
	// libcoreclr's base if its handler is the previous one, as with CounterStrikeSharp loaded first.
	const void *g_dotnet[NSIG];
	constexpr size_t kAltStack = 65536;
	// A guard page, then the stack.
	void *g_altStack = nullptr;
	size_t g_altStackMapped = 0;
	// tier0 installs its dispatcher without SA_ONSTACK, so a stack overflow ends the process before any callback.
	bool g_tier0OnStack = false;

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

	void AddSender(const siginfo_t *info, signal_safe::Text &text)
	{
		text.Add(" from pid ");
		text.Dec(info->si_pid);
		text.Add(" \"");
		signal_safe::ProcessName(info->si_pid, text);
		text.Add("\"");
	}

	void Report(int sig, siginfo_t *info, void *ucontext)
	{
		const Watched *w = Find(sig);
		const unsigned long tid = signal_safe::CurrentThread();
		ConsoleLog *log = w ? Begin(tid) : nullptr;
		if (!log)
		{
			return;
		}

		// Before Describe: a fault there would end the process unflushed.
		const signal_safe::RawFile file = log->FlushForSignal();

		signal_safe::Text text {g_report, sizeof(g_report)};
		text.Add("---- ");
		text.Add(w->name);
		// si_code <= 0: sent by a process (kill, sigqueue, tgkill), with its pid where a fault has the address.
		const bool sent = info->si_code <= 0;
		if (w->crash)
		{
			if (sent && info->si_pid > 0 && info->si_pid != getpid())
			{
				AddSender(info, text);
			}
			else if (!sent && (sig == SIGSEGV || sig == SIGBUS || sig == SIGILL || sig == SIGFPE))
			{
				text.Add(" at address 0x");
				text.Hex(reinterpret_cast<uintptr_t>(info->si_addr));
			}
			text.Add(" in thread ");
			text.Dec(tid);
			text.Add(" \"");
			signal_safe::ProcessName(static_cast<int>(tid), text);
			text.Add(tid == static_cast<unsigned long>(getpid()) ? "\" (main thread) ----\n" : "\" ----\n");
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
			if (sent && info->si_pid > 0)
			{
				AddSender(info, text);
			}
			text.Add(", the server is being stopped ----\n");
		}
		Finish(file, text);
	}

	// The interrupted code may be between a failed call and reading errno.
	void ReportKeepingErrno(int sig, siginfo_t *info, void *ucontext)
	{
		const int savedErrno = errno;
		Report(sig, info, ucontext);
		errno = savedErrno;
	}

	bool OnTier0Signal(int sig, siginfo_t *info, void *ucontext, void *)
	{
		ReportKeepingErrno(sig, info, ucontext);
		return false;
	}

	void RunPrevious(int sig, siginfo_t *info, void *ucontext)
	{
		const struct sigaction &previous = g_previous[sig];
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

	// .NET turns faults in its code, which is in no module, and in its own helpers into exceptions a plugin may catch.
	bool MayBeDotnet(int sig, const siginfo_t *info, const greg_t *registers)
	{
		void *pc = reinterpret_cast<void *>(registers[REG_RIP]);
		if (!g_dotnet[sig] || info->si_code <= 0 || (sig == SIGSEGV && pc == info->si_addr))
		{
			return false;
		}
		Dl_info module;
		return !dladdr(pc, &module) || module.dli_fbase == g_dotnet[sig];
	}

	void OnSignal(int sig, siginfo_t *info, void *ucontext)
	{
		const struct sigaction &previous = g_previous[sig];
		const bool plain = !(previous.sa_flags & SA_SIGINFO);
		const greg_t *registers = static_cast<const ucontext_t *>(ucontext)->uc_mcontext.gregs;
		if (MayBeDotnet(sig, info, registers))
		{
			const greg_t pc = registers[REG_RIP];
			const greg_t sp = registers[REG_RSP];
			RunPrevious(sig, info, ucontext);
			// Handled if the thread goes on elsewhere, or never came back here.
			if (registers[REG_RIP] == pc && registers[REG_RSP] == sp)
			{
				ReportKeepingErrno(sig, info, ucontext);
			}
			return;
		}
		// The kernel ignores a sent signal, but ends the process on a fault even when ignored.
		const bool fault = info->si_code > 0 && Find(sig)->crash;
		if (plain && previous.sa_handler == SIG_IGN && !fault)
		{
			return;
		}
		ReportKeepingErrno(sig, info, ucontext);

		if (plain && (previous.sa_handler == SIG_DFL || previous.sa_handler == SIG_IGN))
		{
			// Blocked until this handler returns, then the default action ends the process.
			struct sigaction defaultAction {};
			defaultAction.sa_handler = SIG_DFL;
			sigaction(sig, &defaultAction, nullptr);
			raise(sig);
			return;
		}
		RunPrevious(sig, info, ucontext);
	}

	bool IsDefault(const struct sigaction &action)
	{
		return !(action.sa_flags & SA_SIGINFO) && (action.sa_handler == SIG_DFL || action.sa_handler == SIG_IGN);
	}

	const char *HandlerModule(const struct sigaction &action, const void **base = nullptr)
	{
		void *handler = (action.sa_flags & SA_SIGINFO) ? reinterpret_cast<void *>(action.sa_sigaction) : reinterpret_cast<void *>(action.sa_handler);
		Dl_info info;
		if (IsDefault(action) || !dladdr(handler, &info) || !info.dli_fname)
		{
			return nullptr;
		}
		if (base)
		{
			*base = info.dli_fbase;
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
	// Not static: exit() without Unload would destroy it joinable.
	std::thread *g_watch = nullptr;
	std::atomic<bool> g_watchStop {false};

	const Watched *TakenOver(const char *&module)
	{
		for (const Watched &w : kSignals)
		{
			struct sigaction current;
			if (!w.crash || !(g_viaTier0[w.sig] || g_own[w.sig] || g_pinned[w.sig]) || sigaction(w.sig, nullptr, &current) != 0)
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
		for (int tick = 1; !g_watchStop.load(); tick++)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(100));
			const char *module = nullptr;
			if (const Watched *taken = tick % 10 ? nullptr : TakenOver(module))
			{
				MMU_LOG_WARN("Another crash handler (%s) took %s over, the crashes it handles are not in this log.\n", module ? module : "unknown",
							 taken->name);
				return;
			}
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
			// A handler that overruns the stack faults on the guard instead of writing over what lies below.
			const size_t page = static_cast<size_t>(sysconf(_SC_PAGESIZE));
			void *map = mmap(nullptr, page + kAltStack, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
			if (map != MAP_FAILED)
			{
				mprotect(map, page, PROT_NONE);
				stack_t ours {};
				ours.ss_sp = static_cast<char *>(map) + page;
				ours.ss_size = kAltStack;
				if (sigaltstack(&ours, nullptr) == 0)
				{
					g_altStack = map;
					g_altStackMapped = page + kAltStack;
				}
				else
				{
					munmap(map, page + kAltStack);
				}
			}
		}

		int viaTier0 = 0;
		for (const Watched &w : kSignals)
		{
			if (g_pinned[w.sig])
			{
				// Another of ours under a replacement that chains to the first would loop.
				struct sigaction current;
				if (sigaction(w.sig, nullptr, &current) == 0 && (current.sa_flags & SA_SIGINFO) && current.sa_sigaction == &OnSignal)
				{
					g_own[w.sig] = true;
					g_pinned[w.sig] = false;
				}
				continue;
			}
			// Registering puts tier0's dispatcher over any other handler and calls that with a lock held.
			// .NET's never returns from a fault it handled, and the next fault would wait for the lock forever.
			struct sigaction current;
			if (g_register && w.tier0 && sigaction(w.sig, nullptr, &current) == 0 && (IsDefault(current) || InTier0(current)))
			{
				g_register(w.sig, &OnTier0Signal, false);
				// tier0 hands registered callbacks only the signals its dispatcher is installed for.
				if (sigaction(w.sig, nullptr, &current) == 0 && InTier0(current))
				{
					g_viaTier0[w.sig] = true;
					viaTier0++;
					continue;
				}
				g_register(w.sig, &OnTier0Signal, true);
			}

			g_own[w.sig] = signals::Install(w.sig, &OnSignal, &g_previous[w.sig]);
			const void *base = nullptr;
			const char *module = HandlerModule(g_previous[w.sig], &base);
			g_dotnet[w.sig] = module && std::strcmp(module, "libcoreclr.so") == 0 ? base : nullptr;
		}
		struct sigaction segv;
		if (g_viaTier0[SIGSEGV] && sigaction(SIGSEGV, nullptr, &segv) == 0 && !(segv.sa_flags & SA_ONSTACK))
		{
			segv.sa_flags |= SA_ONSTACK;
			g_tier0OnStack = sigaction(SIGSEGV, &segv, nullptr) == 0;
		}
		MMU_LOG_INFO("Crashes and stop signals are logged, %d of %d signals through tier0's handlers.\n", viaTier0,
					 static_cast<int>(std::size(kSignals)));
		g_watchStop.store(false);
		signals::StopSignalsBlocked blocked;
		g_watch = new std::thread(&Watch);
	}

	void Stop()
	{
		if (g_watch)
		{
			g_watchStop.store(true);
			g_watch->join();
			delete g_watch;
			g_watch = nullptr;
		}
		struct sigaction segv;
		if (g_tier0OnStack && sigaction(SIGSEGV, nullptr, &segv) == 0 && InTier0(segv))
		{
			segv.sa_flags &= ~SA_ONSTACK;
			sigaction(SIGSEGV, &segv, nullptr);
		}
		g_tier0OnStack = false;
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
					signals::KeepLoaded();
					MMU_LOG_WARN("The %s handler was replaced and can't be removed, cs2logging stays in memory.\n", w.name);
					g_pinned[w.sig] = true;
				}
				g_own[w.sig] = false;
			}
		}
		if (g_altStack)
		{
			// Only if still ours.
			stack_t current;
			if (sigaltstack(nullptr, &current) == 0 && !(current.ss_flags & SS_DISABLE)
				&& current.ss_sp == static_cast<char *>(g_altStack) + (g_altStackMapped - kAltStack))
			{
				stack_t off {};
				off.ss_flags = SS_DISABLE;
				sigaltstack(&off, nullptr);
			}
			munmap(g_altStack, g_altStackMapped);
			g_altStack = nullptr;
		}
		EndReports();
	}
} // namespace fatal_signals

#else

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

	MiniDumpHook *g_hook = nullptr;
	bool g_consoleHandler = false;
	DWORD g_mainThread = 0;
	// tier0 may pass one exception twice.
	const void *g_lastAddress = nullptr;
	DWORD g_lastCode = 0;
	DWORD g_lastThread = 0;
	// AcceleratorCS2's vectored handler rewrites crash codes to EXCEPTION_BREAKPOINT: kept by one that runs first.
	void *g_firstSeen = nullptr;
	thread_local const EXCEPTION_RECORD *t_record = nullptr;
	thread_local DWORD t_code = 0;
	// Exceptions raised on this thread: one passed twice has none raised in between.
	thread_local unsigned t_raised = 0;
	unsigned g_lastRaised = 0;

	LONG CALLBACK OnFirstChance(EXCEPTION_POINTERS *pointers)
	{
		t_record = pointers->ExceptionRecord;
		t_code = pointers->ExceptionRecord->ExceptionCode;
		t_raised++;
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

	void AddCode(DWORD code, signal_safe::Text &text)
	{
		if (const char *name = Name(code))
		{
			text.Add(name);
			return;
		}
		text.Add("exception 0x");
		text.Hex(code);
	}

	void Report(const EXCEPTION_POINTERS &pointers)
	{
		const EXCEPTION_RECORD &record = *pointers.ExceptionRecord;
		const DWORD code = t_record == &record ? t_code : record.ExceptionCode;
		const DWORD self = GetCurrentThreadId();
		ConsoleLog *log = Begin(self);
		if (!log)
		{
			return;
		}
		if (record.ExceptionAddress == g_lastAddress && code == g_lastCode && self == g_lastThread && t_raised == g_lastRaised)
		{
			g_reporting.store(0);
			return;
		}
		g_lastAddress = record.ExceptionAddress;
		g_lastCode = code;
		g_lastThread = self;
		g_lastRaised = t_raised;

		// Before Describe: a fault there would end the process unflushed.
		const signal_safe::RawFile file = log->FlushForSignal();

		signal_safe::Text text {g_report, sizeof(g_report)};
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
		signal_safe::Text name {nameData, sizeof(nameData)};
		nameData[0] = '\0';
		signal_safe::ThreadName(self, name);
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
		ConsoleLog *log = Begin(GetCurrentThreadId());
		if (!log)
		{
			return FALSE;
		}
		const signal_safe::RawFile file = log->FlushForSignal();
		signal_safe::Text text {g_report, sizeof(g_report)};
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
		// Before the hook goes: a report under way finishes in it.
		EndReports();
		delete g_hook;
		g_hook = nullptr;
		if (g_firstSeen)
		{
			RemoveVectoredExceptionHandler(g_firstSeen);
			g_firstSeen = nullptr;
		}
	}
} // namespace fatal_signals

#endif
