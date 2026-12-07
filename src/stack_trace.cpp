#include "stack_trace.h"

#ifdef __linux__

#include <atomic>
#include <cstring>
#include <fcntl.h>
#include <initializer_list>
#include <ucontext.h>
#include <unistd.h>

namespace stack_trace
{
	namespace
	{
		constexpr int kMaxFrames = 48;
		constexpr uintptr_t kMaxScan = 4096;

		struct Module
		{
			uintptr_t start;
			uintptr_t end;
			uintptr_t base;
			size_t name;
		};

		// One trace at a time: a crash and a hang sample share these.
		std::atomic_flag g_busy = ATOMIC_FLAG_INIT;
		char g_read[4096];
		char g_line[512];
		char g_basePath[384];
		Module g_modules[2048];
		int g_moduleCount;
		char g_names[65536];
		size_t g_namesUsed;
		Module g_spMapping;
		Module g_fpMapping;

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
				g_spMapping = {start, end, 0, 0};
			}
			if (fp >= start && fp < end)
			{
				g_fpMapping = {start, end, 0, 0};
			}
			if (exec && g_moduleCount < static_cast<int>(sizeof(g_modules) / sizeof(g_modules[0])))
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
			if (room >= 5 && p[-5] == 0xE8)
			{
				return true;
			}
			for (int length : {2, 3, 6, 7})
			{
				if (room >= static_cast<uintptr_t>(length) && p[-length] == 0xFF && (p[-length + 1] & 0x38) == 0x10)
				{
					return true;
				}
			}
			return false;
		}

		void Frame(int index, uintptr_t address, bool scanned, Text &out)
		{
			out.Add("  #");
			out.Dec(index);
			out.Add(" ");
			if (const Module *m = FindModule(address))
			{
				out.Add(g_names + m->name);
				out.Add("+0x");
				out.Hex(address - m->base);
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

	void Text::Add(const char *s)
	{
		while (*s && length + 1 < size)
		{
			data[length++] = *s++;
		}
		data[length] = '\0';
	}

	void Text::Dec(long long value)
	{
		char text[24];
		int n = sizeof(text) - 1;
		text[n] = '\0';
		unsigned long long v = value < 0 ? 0ull - static_cast<unsigned long long>(value) : static_cast<unsigned long long>(value);
		do
		{
			text[--n] = static_cast<char>('0' + v % 10);
			v /= 10;
		} while (v);
		if (value < 0)
		{
			text[--n] = '-';
		}
		Add(text + n);
	}

	void Text::Hex(unsigned long long value)
	{
		char text[17];
		int n = sizeof(text) - 1;
		text[n] = '\0';
		do
		{
			text[--n] = "0123456789abcdef"[value & 15];
			value >>= 4;
		} while (value);
		Add(text + n);
	}

	void Describe(const void *ucontext, Text &out)
	{
		if (g_busy.test_and_set(std::memory_order_acquire))
		{
			out.Add("  (no stack trace, another one is being taken)\n");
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

		g_busy.clear(std::memory_order_release);
	}

	void ProcessName(int pid, Text &out)
	{
		char pathData[40];
		Text path {pathData, sizeof(pathData)};
		path.Add("/proc/");
		path.Dec(pid);
		path.Add("/comm");
		const int fd = open(pathData, O_RDONLY | O_CLOEXEC);
		if (fd < 0)
		{
			out.Add("?");
			return;
		}
		char name[64];
		const ssize_t n = read(fd, name, sizeof(name) - 1);
		close(fd);
		name[n > 0 ? n : 0] = '\0';
		if (char *newline = std::strchr(name, '\n'))
		{
			*newline = '\0';
		}
		out.Add(name);
	}
} // namespace stack_trace

#endif // __linux__
