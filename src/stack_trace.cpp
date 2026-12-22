#include "stack_trace.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <iterator>
#include <thread>

#ifdef __linux__
#include "signals.h"

#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <ucontext.h>
#include <unistd.h>
#else
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winternl.h>
#endif

namespace stack_trace
{
	namespace
	{
		constexpr int kMaxFrames = 48;
		constexpr uintptr_t kMaxScan = 4096;

		// One trace at a time: a crash and a hang sample share the buffers. The thread taking one, or 0.
		std::atomic<unsigned long> g_holder {0};

		// Another thread's trace ends soon; one this thread left behind (a fault inside it) never does.
		bool Lock(signal_safe::Text &out)
		{
			const unsigned long self = signal_safe::CurrentThread();
			for (int waited = 0;; waited++)
			{
				unsigned long holder = 0;
				if (g_holder.compare_exchange_strong(holder, self, std::memory_order_acquire))
				{
					return true;
				}
				if (holder == self || waited == 500)
				{
					out.Add("  (no stack trace, another one is being taken)\n");
					return false;
				}
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}
		}

		void Unlock()
		{
			g_holder.store(0, std::memory_order_release);
		}

		bool IndirectCallBefore(const unsigned char *p, uintptr_t room)
		{
			for (int length : {2, 3, 6, 7})
			{
				if (room >= static_cast<uintptr_t>(length) && p[-length] == 0xFF && (p[-length + 1] & 0x38) == 0x10)
				{
					return true;
				}
			}
			return false;
		}

		void AddFrame(int index, const char *module, uintptr_t offset, uintptr_t address, bool scanned, signal_safe::Text &out)
		{
			out.Add("  #");
			out.Dec(index);
			out.Add(" ");
			if (module)
			{
				out.Add(module);
				out.Add("+0x");
				out.Hex(offset);
			}
			else
			{
				out.Add("0x");
				out.Hex(address);
				out.Add(" (not in a module)");
			}
			out.Add(scanned ? " (stack scan)\n" : "\n");
		}
	} // namespace
} // namespace stack_trace

#ifdef __linux__

namespace stack_trace
{
	namespace
	{
		struct Module
		{
			uintptr_t start;
			uintptr_t end;
			uintptr_t base;
			size_t name;
		};

		struct Range
		{
			uintptr_t start;
			uintptr_t end;
		};

		char g_read[4096];
		char g_line[512];
		char g_basePath[384];
		Module g_modules[2048];
		int g_moduleCount;
		char g_names[65536];
		size_t g_namesUsed;
		Range g_spMapping;
		Range g_fpMapping;

		uintptr_t ParseHex(const char *&p)
		{
			uintptr_t value = 0;
			for (;; p++)
			{
				const char c = *p;
				if (c >= '0' && c <= '9')
				{
					value = value * 16 + (c - '0');
				}
				else if (c >= 'a' && c <= 'f')
				{
					value = value * 16 + (c - 'a' + 10);
				}
				else
				{
					return value;
				}
			}
		}

		void SkipField(const char *&p)
		{
			while (*p && *p != ' ')
			{
				p++;
			}
			while (*p == ' ')
			{
				p++;
			}
		}

		size_t AddName(const char *path)
		{
			const char *slash = std::strrchr(path, '/');
			const char *name = slash ? slash + 1 : (*path ? path : "anonymous");
			if (g_moduleCount > 0 && std::strcmp(g_names + g_modules[g_moduleCount - 1].name, name) == 0)
			{
				return g_modules[g_moduleCount - 1].name;
			}
			const size_t length = std::strlen(name);
			if (g_namesUsed + length + 1 > sizeof(g_names))
			{
				return 0;
			}
			std::memcpy(g_names + g_namesUsed, name, length + 1);
			g_namesUsed += length + 1;
			return g_namesUsed - length - 1;
		}

		// "start-end perms offset dev inode path". A module's base is the start of its mapping at file offset 0, listed first.
		void ParseLine(const char *line, uintptr_t sp, uintptr_t fp, uintptr_t &base)
		{
			const char *p = line;
			const uintptr_t start = ParseHex(p);
			if (*p++ != '-')
			{
				return;
			}
			const uintptr_t end = ParseHex(p);
			while (*p == ' ')
			{
				p++;
			}
			const bool exec = p[0] == 'r' && p[1] && p[2] == 'x';
			SkipField(p);
			const uintptr_t offset = ParseHex(p);
			while (*p == ' ')
			{
				p++;
			}
			SkipField(p);
			SkipField(p);
			const char *path = p;

			if (offset == 0 && *path)
			{
				std::strncpy(g_basePath, path, sizeof(g_basePath) - 1);
				base = start;
			}
			if (sp >= start && sp < end)
			{
				g_spMapping = {start, end};
			}
			if (fp >= start && fp < end)
			{
				g_fpMapping = {start, end};
			}
			if (exec && g_moduleCount < static_cast<int>(std::size(g_modules)))
			{
				const uintptr_t moduleBase = *path && std::strcmp(path, g_basePath) == 0 ? base : start - offset;
				const size_t name = AddName(path);
				g_modules[g_moduleCount++] = {start, end, moduleBase, name};
			}
		}

		void LoadMaps(uintptr_t sp, uintptr_t fp)
		{
			g_moduleCount = 0;
			g_names[0] = '\0';
			g_namesUsed = 1;
			g_basePath[0] = '\0';
			g_spMapping = {};
			g_fpMapping = {};
			const int fd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
			if (fd < 0)
			{
				return;
			}
			uintptr_t base = 0;
			size_t lineLength = 0;
			ssize_t n;
			while ((n = read(fd, g_read, sizeof(g_read))) > 0)
			{
				for (ssize_t i = 0; i < n; i++)
				{
					if (g_read[i] != '\n')
					{
						if (lineLength < sizeof(g_line) - 1)
						{
							g_line[lineLength++] = g_read[i];
						}
						continue;
					}
					g_line[lineLength] = '\0';
					lineLength = 0;
					ParseLine(g_line, sp, fp, base);
				}
			}
			close(fd);
		}

		// /proc/self/maps is in address order.
		const Module *FindModule(uintptr_t address)
		{
			int low = 0;
			int high = g_moduleCount - 1;
			while (low <= high)
			{
				const int mid = (low + high) / 2;
				if (address < g_modules[mid].start)
				{
					high = mid - 1;
				}
				else if (address >= g_modules[mid].end)
				{
					low = mid + 1;
				}
				else
				{
					return &g_modules[mid];
				}
			}
			return nullptr;
		}

		// A return address follows a call: E8 rel32, or FF /2 with a 1, 2, 5 or 6 byte operand.
		bool AfterCall(uintptr_t address, const Module &m)
		{
			const auto *p = reinterpret_cast<const unsigned char *>(address);
			const uintptr_t room = address - m.start;
			return (room >= 5 && p[-5] == 0xE8) || IndirectCallBefore(p, room);
		}

		void Frame(int index, uintptr_t address, bool scanned, signal_safe::Text &out)
		{
			const Module *m = FindModule(address);
			AddFrame(index, m ? g_names + m->name : nullptr, m ? address - m->base : 0, address, scanned, out);
		}
	} // namespace

	void Describe(const void *ucontext, signal_safe::Text &out)
	{
		if (!Lock(out))
		{
			return;
		}

		const auto *uc = static_cast<const ucontext_t *>(ucontext);
		const uintptr_t pc = uc->uc_mcontext.gregs[REG_RIP];
		const uintptr_t sp = uc->uc_mcontext.gregs[REG_RSP];
		uintptr_t fp = uc->uc_mcontext.gregs[REG_RBP];
		LoadMaps(sp, fp);
		// Reads stay inside the stack's mapping. After an overflow the stack pointer is below it, so the frame pointer finds it.
		const bool spMapped = g_spMapping.end != 0;
		const uintptr_t low = spMapped ? sp : g_fpMapping.start;
		const uintptr_t end = spMapped ? g_spMapping.end : g_fpMapping.end;
		auto readable = [&](uintptr_t a) { return a >= low && a + 16 <= end && (a & 7) == 0; };

		// A saved frame pointer (0 ends the chain) and a return address.
		auto looksLikeRecord = [&](uintptr_t a)
		{
			if (!readable(a))
			{
				return false;
			}
			const auto *record = reinterpret_cast<const uintptr_t *>(a);
			const Module *m = FindModule(record[1]);
			return m && AfterCall(record[1], *m) && (record[0] == 0 || record[0] > a);
		};
		// On the stack, a zeroed register saved next to a return address would pass as a chain's end.
		auto isRecord = [&](uintptr_t a, bool mayEnd)
		{
			if (!looksLikeRecord(a))
			{
				return false;
			}
			const uintptr_t next = *reinterpret_cast<const uintptr_t *>(a);
			return next == 0 ? mayEnd : looksLikeRecord(next);
		};

		int n = 0;
		Frame(n++, pc, false, out);

		// Code without frame pointers (libc) leaves its callers' return addresses below the first frame record.
		uintptr_t scanEnd = sp;
		if (spMapped)
		{
			const uintptr_t limit = end - sp > kMaxScan ? sp + kMaxScan : end;
			// libc uses the frame pointer register as a scratch register.
			if (!isRecord(fp, true))
			{
				fp = 0;
				for (uintptr_t a = sp; a + 16 <= limit; a += 8)
				{
					if (isRecord(a, false))
					{
						fp = a;
						break;
					}
				}
			}
			scanEnd = fp ? fp : limit;
		}
		for (uintptr_t a = sp; (a & 7) == 0 && a + 8 <= scanEnd && n < kMaxFrames; a += 8)
		{
			const uintptr_t value = *reinterpret_cast<const uintptr_t *>(a);
			const Module *m = FindModule(value);
			if (m && AfterCall(value, *m))
			{
				Frame(n++, value, true, out);
			}
		}

		while (n < kMaxFrames && readable(fp))
		{
			const auto *frame = reinterpret_cast<const uintptr_t *>(fp);
			const Module *m = FindModule(frame[1]);
			if (!m)
			{
				break;
			}
			Frame(n++, frame[1], false, out);
			if (frame[0] <= fp)
			{
				break;
			}
			fp = frame[0];
		}

		Unlock();
	}

	namespace
	{
		struct sigaction g_previousSample;
		std::atomic<int> g_sampleState {0}; // 1 asked, 2 written
		bool g_unanswered = false;
		char g_sample[8192];

		void OnSample(int, siginfo_t *, void *ucontext)
		{
			if (g_sampleState.load() != 1)
			{
				return;
			}
			// The thread may be between a failed call and reading errno.
			const int savedErrno = errno;
			signal_safe::Text text {g_sample, sizeof(g_sample)};
			Describe(ucontext, text);
			g_sampleState.store(2);
			errno = savedErrno;
		}
	} // namespace

	Thread ThisThread()
	{
		Thread thread;
		thread.id = pthread_self();
		// A real-time signal nobody handles: tier0 and the engine use the classic ones.
		for (int sig = SIGRTMAX - 1; sig > SIGRTMIN + 2; sig--)
		{
			struct sigaction current;
			if (sigaction(sig, nullptr, &current) != 0 || (current.sa_flags & SA_SIGINFO) || current.sa_handler != SIG_DFL)
			{
				continue;
			}
			if (signals::Install(sig, &OnSample, &g_previousSample))
			{
				thread.signal = sig;
				break;
			}
		}
		return thread;
	}

	bool Close(Thread &thread)
	{
		// An unanswered sample may still be pending: its default action would end the process once delivered.
		struct sigaction ignore {};
		ignore.sa_handler = SIG_IGN;
		const bool restored = !thread.signal || signals::Restore(thread.signal, &OnSample, g_unanswered ? ignore : g_previousSample);
		g_unanswered = false;
		thread = {};
		return restored;
	}

	void Sample(const Thread &thread, signal_safe::Text &out)
	{
		if (!thread.signal)
		{
			out.Add("  (no free signal to ask the thread with)\n");
			return;
		}
		g_sampleState.store(1);
		if (pthread_kill(thread.id, thread.signal) != 0)
		{
			g_sampleState.store(0);
			out.Add("  (could not signal the thread)\n");
			return;
		}
		for (int i = 0; i < 100 && g_sampleState.load() != 2; i++)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
		const bool answered = g_sampleState.load() == 2;
		g_sampleState.store(0);
		g_unanswered |= !answered;
		out.Add(answered ? g_sample : "  (the thread did not answer, it may block signals)\n");
	}
} // namespace stack_trace

#else

namespace stack_trace
{
	namespace
	{
		constexpr int kMaxModules = 4096;

		struct Stack
		{
			uintptr_t low;
			uintptr_t high;
		};

		CONTEXT g_context;
		char g_name[128];

		struct Code
		{
			uintptr_t start;
			size_t size;
			const RUNTIME_FUNCTION *functions;
			int count;
			const char *name;
		};

		Code g_code[8];
		std::atomic<int> g_codeCount {0};

		// The loader's list without its lock: guarded reads, a bounded walk.
		bool FindModule(uintptr_t address, uintptr_t &base)
		{
			__try
			{
				const LIST_ENTRY *head = &NtCurrentTeb()->ProcessEnvironmentBlock->Ldr->InMemoryOrderModuleList;
				const LIST_ENTRY *link = head->Flink;
				for (int n = 0; link != head && n < kMaxModules; link = link->Flink, n++)
				{
					const auto *entry = CONTAINING_RECORD(link, LDR_DATA_TABLE_ENTRY, InMemoryOrderLinks);
					const auto start = reinterpret_cast<uintptr_t>(entry->DllBase);
					if (!start || address < start)
					{
						continue;
					}
					const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(start);
					const auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS64 *>(start + dos->e_lfanew);
					if (address >= start + nt->OptionalHeader.SizeOfImage)
					{
						continue;
					}
					const UNICODE_STRING &path = entry->FullDllName;
					const size_t count = path.Length / sizeof(wchar_t);
					size_t first = 0;
					for (size_t i = 0; i < count; i++)
					{
						if (path.Buffer[i] == L'\\' || path.Buffer[i] == L'/')
						{
							first = i + 1;
						}
					}
					signal_safe::Text name {g_name, sizeof(g_name)};
					name.AddWide(path.Buffer + first, count - first);
					base = start;
					return true;
				}
			}
			__except (EXCEPTION_EXECUTE_HANDLER)
			{
			}
			return false;
		}

		const RUNTIME_FUNCTION *Search(uintptr_t base, const RUNTIME_FUNCTION *table, size_t count, uintptr_t address)
		{
			__try
			{
				const auto rva = static_cast<DWORD>(address - base);
				size_t low = 0;
				size_t high = count;
				while (low < high)
				{
					const size_t mid = (low + high) / 2;
					if (rva < table[mid].BeginAddress)
					{
						high = mid;
					}
					else if (rva >= table[mid].EndAddress)
					{
						low = mid + 1;
					}
					else
					{
						// Bit 0: the entry points at the one holding its unwind data.
						const RUNTIME_FUNCTION *entry = &table[mid];
						return entry->UnwindData & 1 ? reinterpret_cast<const RUNTIME_FUNCTION *>(base + (entry->UnwindData & ~1u)) : entry;
					}
				}
			}
			__except (EXCEPTION_EXECUTE_HANDLER)
			{
			}
			return nullptr;
		}

		// RtlLookupFunctionEntry without its locks.
		const RUNTIME_FUNCTION *FindEntry(uintptr_t base, uintptr_t address)
		{
			__try
			{
				const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(base);
				const auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS64 *>(base + dos->e_lfanew);
				const IMAGE_DATA_DIRECTORY &dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
				if (!dir.VirtualAddress)
				{
					return nullptr;
				}
				return Search(base, reinterpret_cast<const RUNTIME_FUNCTION *>(base + dir.VirtualAddress), dir.Size / sizeof(RUNTIME_FUNCTION),
							  address);
			}
			__except (EXCEPTION_EXECUTE_HANDLER)
			{
				return nullptr;
			}
		}

		// Sets g_name.
		bool FindCode(uintptr_t address, uintptr_t &base, const RUNTIME_FUNCTION *&entry)
		{
			if (FindModule(address, base))
			{
				entry = FindEntry(base, address);
				return true;
			}
			const int count = g_codeCount.load(std::memory_order_acquire);
			for (int i = 0; i < count; i++)
			{
				const Code &code = g_code[i];
				if (address >= code.start && address < code.start + code.size)
				{
					base = code.start;
					signal_safe::Text name {g_name, sizeof(g_name)};
					name.Add(code.name);
					entry = Search(base, code.functions, code.count, address);
					return true;
				}
			}
			return false;
		}

		bool Unwind(uintptr_t base, uintptr_t pc, const RUNTIME_FUNCTION *entry, CONTEXT &context)
		{
			__try
			{
				void *handlerData;
				DWORD64 establisher;
				RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, pc, const_cast<RUNTIME_FUNCTION *>(entry), &context, &handlerData, &establisher, nullptr);
				return true;
			}
			__except (EXCEPTION_EXECUTE_HANDLER)
			{
				return false;
			}
		}

		// Could have entered generated code: an indirect call, or an E8 to a function starting with a jump (an inline hook).
		bool CallsOut(uintptr_t address)
		{
			__try
			{
				const auto *p = reinterpret_cast<const unsigned char *>(address);
				if (p[-5] == 0xE8)
				{
					int32_t rel;
					std::memcpy(&rel, p - 4, sizeof(rel));
					const auto *target = p + rel;
					if (target[0] == 0xE9 || (target[0] == 0xFF && target[1] == 0x25))
					{
						return true;
					}
				}
				return IndirectCallBefore(p, 7);
			}
			__except (EXCEPTION_EXECUTE_HANDLER)
			{
			}
			return false;
		}

		bool Read(uintptr_t address, DWORD64 &value)
		{
			__try
			{
				value = *reinterpret_cast<const DWORD64 *>(address);
				return true;
			}
			__except (EXCEPTION_EXECUTE_HANDLER)
			{
				return false;
			}
		}

		// Generated code (KHook's trampolines) has no unwind data: go on from the next return address into a module that fits.
		bool Resync(CONTEXT &context, const Stack &stack)
		{
			const uintptr_t from = context.Rsp & ~uintptr_t(7);
			for (uintptr_t a = from; a + 8 <= stack.high && a < from + kMaxScan; a += 8)
			{
				DWORD64 value;
				if (!Read(a, value))
				{
					return false;
				}
				uintptr_t base;
				const RUNTIME_FUNCTION *entry;
				if (value && FindCode(value - 1, base, entry) && CallsOut(value))
				{
					context.Rip = value;
					context.Rsp = a + 8;
					return true;
				}
			}
			return false;
		}

		Stack Bounds(const void *teb, uintptr_t sp)
		{
			Stack stack {};
			MEMORY_BASIC_INFORMATION info;
			if (VirtualQuery(reinterpret_cast<void *>(sp), &info, sizeof(info)))
			{
				stack.low = reinterpret_cast<uintptr_t>(info.AllocationBase);
			}
			__try
			{
				stack.high = reinterpret_cast<uintptr_t>(static_cast<const NT_TIB *>(teb)->StackBase);
			}
			__except (EXCEPTION_EXECUTE_HANDLER)
			{
			}
			return stack;
		}

		void Walk(CONTEXT &context, const Stack &stack, signal_safe::Text &out)
		{
			bool scanned = false;
			for (int n = 0; n < kMaxFrames; n++)
			{
				const uintptr_t pc = context.Rip;
				const uintptr_t sp = context.Rsp;
				// A noreturn call's return address may be past its function.
				const uintptr_t inside = n ? pc - 1 : pc;
				uintptr_t base = 0;
				const RUNTIME_FUNCTION *entry = nullptr;
				const bool inModule = FindCode(inside, base, entry);
				AddFrame(n, inModule ? g_name : nullptr, pc - base, pc, scanned, out);
				scanned = false;

				if (entry)
				{
					// pc, as the OS does: the epilog check decodes there, and pc - 1 may read as a ret.
					if (!Unwind(base, pc, entry, context))
					{
						break;
					}
				}
				else if (inModule || n == 0)
				{
					// Leaf function or bad call target: the return address is on top.
					if (sp < stack.low || sp + 8 > stack.high || (sp & 7) != 0 || !Read(sp, context.Rip))
					{
						break;
					}
					context.Rsp = sp + 8;
				}
				else if (!(scanned = Resync(context, stack)))
				{
					break;
				}
				if (!context.Rip || context.Rsp <= sp || context.Rsp >= stack.high)
				{
					break;
				}
			}
		}
	} // namespace

	void AddCode(const void *start, size_t size, const void *functions, int count, const char *name)
	{
		const int i = g_codeCount.load();
		if (i < 8)
		{
			g_code[i] = {reinterpret_cast<uintptr_t>(start), size, static_cast<const RUNTIME_FUNCTION *>(functions), count, name};
			g_codeCount.store(i + 1, std::memory_order_release);
		}
	}

	void Describe(const void *context, signal_safe::Text &out)
	{
		if (!Lock(out))
		{
			return;
		}
		g_context = *static_cast<const CONTEXT *>(context);
		Walk(g_context, Bounds(NtCurrentTeb(), g_context.Rsp), out);
		Unlock();
	}

	Thread ThisThread()
	{
		Thread thread;
		thread.handle = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, GetCurrentThreadId());
		thread.teb = NtCurrentTeb();
		return thread;
	}

	bool Close(Thread &thread)
	{
		if (thread.handle)
		{
			CloseHandle(thread.handle);
		}
		thread = {};
		return true;
	}

	void Sample(const Thread &thread, signal_safe::Text &out)
	{
		if (!Lock(out))
		{
			return;
		}
		if (!thread.handle || SuspendThread(thread.handle) == static_cast<DWORD>(-1))
		{
			out.Add("  (could not suspend the thread)\n");
		}
		else
		{
			g_context.ContextFlags = CONTEXT_FULL;
			if (GetThreadContext(thread.handle, &g_context))
			{
				Walk(g_context, Bounds(thread.teb, g_context.Rsp), out);
			}
			else
			{
				out.Add("  (could not read the thread's registers)\n");
			}
			ResumeThread(thread.handle);
		}
		Unlock();
	}
} // namespace stack_trace

#endif
