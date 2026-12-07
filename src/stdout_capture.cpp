#include "stdout_capture.h"

#ifdef __linux__

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <pthread.h>
#include <sched.h>
#include <sys/mman.h>
#include <sys/uio.h>
#include <thread>
#include <time.h>
#include <unistd.h>

namespace
{
	using WriteFn = ssize_t (*)(int, const void *, size_t);
	using WritevFn = ssize_t (*)(int, const struct iovec *, int);

	constexpr size_t kBufferSize = 1 << 20;

	struct Buffer
	{
		char data[kBufferSize];
		size_t used = 0;
	};

	// The hooks fill the active buffer, Drain swaps and reads the other one without the lock.
	Buffer g_buffers[2];
	int g_active = 0;
	std::atomic<bool> g_lock {false};
	std::atomic<pthread_t> g_owner {0};
	std::atomic<size_t> g_dropped {0};
	std::atomic<int> g_inFlight {0};

	void *g_originals[4] = {};

	// No allocation and no unbounded wait: these run inside malloc's error reporting and in crash handlers.
	// A signal handler on the holder's own thread gives up at once, others yield to a descheduled holder up to kLockWaitNs.
	constexpr int64_t kLockWaitNs = 100'000'000;

	int64_t MonotonicNs()
	{
		timespec now;
		clock_gettime(CLOCK_MONOTONIC, &now);
		return now.tv_sec * 1'000'000'000LL + now.tv_nsec;
	}

	bool TryLock()
	{
		const pthread_t self = pthread_self();
		int64_t deadline = 0;
		for (int i = 0;; i++)
		{
			if (!g_lock.load(std::memory_order_relaxed) && !g_lock.exchange(true, std::memory_order_acquire))
			{
				g_owner.store(self, std::memory_order_relaxed);
				return true;
			}
			if (g_owner.load(std::memory_order_relaxed) == self)
			{
				return false;
			}
			if (i < 1000)
			{
				__builtin_ia32_pause();
				continue;
			}
			const int64_t now = MonotonicNs();
			if (deadline == 0)
			{
				deadline = now + kLockWaitNs;
			}
			else if (now > deadline)
			{
				return false;
			}
			sched_yield();
		}
	}

	void Unlock()
	{
		g_owner.store(0, std::memory_order_relaxed);
		g_lock.store(false, std::memory_order_release);
	}

	// Each record: the fd as one byte, the length as uint32, the bytes.
	void Capture(int fd, const void *data, size_t size)
	{
		if (size == 0)
		{
			return;
		}
		if (!TryLock())
		{
			g_dropped.fetch_add(size, std::memory_order_relaxed);
			return;
		}
		Buffer &buffer = g_buffers[g_active];
		const size_t record = 1 + sizeof(uint32_t) + size;
		if (size > UINT32_MAX || buffer.used + record > kBufferSize)
		{
			Unlock();
			g_dropped.fetch_add(size, std::memory_order_relaxed);
			return;
		}
		const uint32_t length = static_cast<uint32_t>(size);
		buffer.data[buffer.used] = static_cast<char>(fd);
		std::memcpy(buffer.data + buffer.used + 1, &length, sizeof(length));
		std::memcpy(buffer.data + buffer.used + 1 + sizeof(length), data, size);
		buffer.used += record;
		Unlock();
	}

	template<int N>
	ssize_t HookWrite(int fd, const void *buf, size_t count)
	{
		g_inFlight.fetch_add(1, std::memory_order_relaxed);
		if (fd == STDOUT_FILENO || fd == STDERR_FILENO)
		{
			Capture(fd, buf, count);
		}
		const ssize_t result = reinterpret_cast<WriteFn>(g_originals[N])(fd, buf, count);
		g_inFlight.fetch_sub(1, std::memory_order_relaxed);
		return result;
	}

	template<int N>
	ssize_t HookWritev(int fd, const struct iovec *iov, int iovcnt)
	{
		g_inFlight.fetch_add(1, std::memory_order_relaxed);
		if (fd == STDOUT_FILENO || fd == STDERR_FILENO)
		{
			for (int i = 0; i < iovcnt; i++)
			{
				Capture(fd, iov[i].iov_base, iov[i].iov_len);
			}
		}
		const ssize_t result = reinterpret_cast<WritevFn>(g_originals[N])(fd, iov, iovcnt);
		g_inFlight.fetch_sub(1, std::memory_order_relaxed);
		return result;
	}

	// Only function starts seen in glibc 2.31, 2.36 and 2.41 are patched.
	// Whole instructions are swapped with one 16-byte atomic exchange on an executable page,
	// so a thread at any instruction start runs valid code.

	struct Decoded
	{
		size_t keep;  // an endbr64 left in place
		size_t len;   // the instruction moved to the trampoline
		bool ripDisp; // its disp32 at offset 2 is RIP-relative
	};

	bool Decode(const uint8_t *p, Decoded &d)
	{
		static const uint8_t endbr64[] = {0xf3, 0x0f, 0x1e, 0xfa};
		d.keep = std::memcmp(p, endbr64, sizeof(endbr64)) == 0 ? sizeof(endbr64) : 0;
		const uint8_t *i = p + d.keep;
		d.ripDisp = false;
		if (i[0] == 0x64 && i[1] == 0x8b && i[2] == 0x04 && i[3] == 0x25)
		{
			d.len = 8; // mov eax, fs:[imm32]
			return true;
		}
		if (i[0] == 0x80 && i[1] == 0x3d)
		{
			d.len = 7; // cmp byte [rip+disp32], imm8
			d.ripDisp = true;
			return true;
		}
		if (i[0] == 0x48 && i[1] == 0x83 && i[2] == 0xec)
		{
			d.len = 4; // sub rsp, imm8
			return true;
		}
		return false;
	}

	// gcc's alignment NOPs: one of 5 bytes or more ending at a function start is dead space a short jump can use.
	bool PaddingBefore(const uint8_t *function)
	{
		static const uint8_t nop5[] = {0x0f, 0x1f, 0x44, 0x00, 0x00};
		static const uint8_t nop6[] = {0x66, 0x0f, 0x1f, 0x44, 0x00, 0x00};
		static const uint8_t nop7[] = {0x0f, 0x1f, 0x80, 0x00, 0x00, 0x00, 0x00};
		static const uint8_t nop8[] = {0x0f, 0x1f, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00};
		static const uint8_t nop9[] = {0x66, 0x0f, 0x1f, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00};
		static const uint8_t nop10[] = {0x66, 0x2e, 0x0f, 0x1f, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00};

		static const struct
		{
			const uint8_t *bytes;
			size_t size;
		} nops[] = {{nop5, 5}, {nop6, 6}, {nop7, 7}, {nop8, 8}, {nop9, 9}, {nop10, 10}};

		for (const auto &nop : nops)
		{
			if (std::memcmp(function - nop.size, nop.bytes, nop.size) == 0)
			{
				return true;
			}
		}
		return false;
	}

	void Jump14(uint8_t *at, const void *to)
	{
		at[0] = 0xff; // jmp [rip+0]
		at[1] = 0x25;
		std::memset(at + 2, 0, 4);
		std::memcpy(at + 6, &to, sizeof(to));
	}

	bool Exchange16(uint8_t *at, const uint8_t *expected, const uint8_t *desired)
	{
		uint64_t lo, hi, newLo, newHi;
		std::memcpy(&lo, expected, 8);
		std::memcpy(&hi, expected + 8, 8);
		std::memcpy(&newLo, desired, 8);
		std::memcpy(&newHi, desired + 8, 8);
		bool done;
		__asm__ __volatile__("lock cmpxchg16b %1"
							 : "=@ccz"(done), "+m"(*reinterpret_cast<volatile unsigned __int128 *>(at)), "+a"(lo), "+d"(hi)
							 : "b"(newLo), "c"(newHi)
							 : "memory");
		return done;
	}

	bool Protect(uint8_t *at, size_t size, int prot)
	{
		const uintptr_t page = static_cast<uintptr_t>(sysconf(_SC_PAGESIZE));
		const uintptr_t start = reinterpret_cast<uintptr_t>(at) & ~(page - 1);
		const uintptr_t end = (reinterpret_cast<uintptr_t>(at) + size + page - 1) & ~(page - 1);
		return mprotect(reinterpret_cast<void *>(start), end - start, prot) == 0;
	}

	bool Near(const void *a, const void *b)
	{
		const intptr_t distance = reinterpret_cast<intptr_t>(a) - reinterpret_cast<intptr_t>(b);
		return distance > -0x7ff00000LL && distance < 0x7ff00000LL;
	}

	// rel32 jumps from libc must reach the relays.
	uint8_t *AllocateNear(const void *target)
	{
		const uintptr_t base = reinterpret_cast<uintptr_t>(target) & ~uintptr_t(0xffff);
		for (uintptr_t step = 0x10000; step < 0x70000000; step += 0x10000)
		{
			for (const uintptr_t hint : {base - step, base + step})
			{
				void *page = mmap(reinterpret_cast<void *>(hint), 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
				if (page == MAP_FAILED)
				{
					continue;
				}
				if (Near(page, target))
				{
					return static_cast<uint8_t *>(page);
				}
				munmap(page, 4096);
			}
		}
		return nullptr;
	}

	struct Patch
	{
		const char *library;
		const char *name;
		void *hook;
		bool applied = false;
		uint8_t *function = nullptr;
		bool viaPadding = false;
		uint8_t original[16] = {};
		uint8_t patched[16] = {};
		uint8_t paddingOriginal[5] = {};
		uint8_t paddingPatched[5] = {};
	};

	// glibc before 2.34 has its own write in libpthread, which is what threaded programs call.
	Patch g_patches[4] = {
		{"libc.so.6", "write", reinterpret_cast<void *>(&HookWrite<0>)},
		{"libc.so.6", "writev", reinterpret_cast<void *>(&HookWritev<1>)},
		{"libpthread.so.0", "write", reinterpret_cast<void *>(&HookWrite<2>)},
		{"libpthread.so.0", "writev", reinterpret_cast<void *>(&HookWritev<3>)},
	};
	// Never unmapped: a thread may still be running through a trampoline after the hooks are removed.
	uint8_t *g_page = nullptr;

	bool Prepare(Patch &patch, uint8_t *function, uint8_t *slot, void *&original, std::string &error)
	{
		char text[160];
		Decoded d;
		const bool aligned = reinterpret_cast<uintptr_t>(function) % 16 == 0;
		if (!aligned || !Decode(function, d) || (d.len < 5 && (d.keep != 0 || !PaddingBefore(function))))
		{
			int n = std::snprintf(text, sizeof(text), "%s's %s starts with an unknown sequence:", patch.library, patch.name);
			for (int i = 0; i < 16 && n < static_cast<int>(sizeof(text)) - 4; i++)
			{
				n += std::snprintf(text + n, sizeof(text) - n, " %02x", function[i]);
			}
			error = text;
			return false;
		}

		uint8_t *relay = slot;
		uint8_t *trampoline = slot + 16;
		Jump14(relay, patch.hook);

		uint8_t *moved = function + d.keep;
		std::memcpy(trampoline, moved, d.len);
		if (d.ripDisp)
		{
			int32_t disp;
			std::memcpy(&disp, moved + 2, sizeof(disp));
			const intptr_t target = reinterpret_cast<intptr_t>(moved + d.len) + disp;
			const intptr_t fixed = target - reinterpret_cast<intptr_t>(trampoline + d.len);
			const int32_t fixed32 = static_cast<int32_t>(fixed);
			if (fixed32 != fixed)
			{
				error = std::string(patch.name) + "'s data is out of reach of the trampoline";
				return false;
			}
			std::memcpy(trampoline + 2, &fixed32, sizeof(fixed32));
		}
		Jump14(trampoline + d.len, moved + d.len);
		original = trampoline;

		patch.function = function;
		patch.viaPadding = d.len < 5;
		std::memcpy(patch.original, function, 16);
		std::memcpy(patch.patched, function, 16);
		uint8_t *jumpAt = patch.viaPadding ? function - 5 : moved;
		const int32_t rel = static_cast<int32_t>(reinterpret_cast<intptr_t>(relay) - reinterpret_cast<intptr_t>(jumpAt + 5));
		if (patch.viaPadding)
		{
			std::memcpy(patch.paddingOriginal, function - 5, 5);
			patch.paddingPatched[0] = 0xe9;
			std::memcpy(patch.paddingPatched + 1, &rel, sizeof(rel));
			patch.patched[0] = 0xeb; // jmp short to the padding
			patch.patched[1] = static_cast<uint8_t>(-7);
			std::memset(patch.patched + 2, 0x90, d.len - 2);
		}
		else
		{
			patch.patched[d.keep] = 0xe9;
			std::memcpy(patch.patched + d.keep + 1, &rel, sizeof(rel));
			std::memset(patch.patched + d.keep + 5, 0x90, d.len - 5);
		}
		return true;
	}

	bool Apply(Patch &patch, std::string &error)
	{
		uint8_t *region = patch.function - 5;
		if (!Protect(region, 21, PROT_READ | PROT_WRITE | PROT_EXEC))
		{
			error = std::string("could not make ") + patch.name + " writable";
			return false;
		}
		if (patch.viaPadding)
		{
			std::memcpy(patch.function - 5, patch.paddingPatched, 5);
		}
		const bool done = Exchange16(patch.function, patch.original, patch.patched);
		if (!done && patch.viaPadding)
		{
			std::memcpy(patch.function - 5, patch.paddingOriginal, 5);
		}
		Protect(region, 21, PROT_READ | PROT_EXEC);
		if (!done)
		{
			error = std::string(patch.name) + " changed while being hooked";
		}
		return done;
	}

	void Remove(Patch &patch)
	{
		uint8_t *region = patch.function - 5;
		if (!Protect(region, 21, PROT_READ | PROT_WRITE | PROT_EXEC))
		{
			return;
		}
		if (Exchange16(patch.function, patch.patched, patch.original) && patch.viaPadding)
		{
			std::memcpy(patch.function - 5, patch.paddingOriginal, 5);
		}
		Protect(region, 21, PROT_READ | PROT_EXEC);
	}
} // namespace

namespace stdout_capture
{
	bool Start(std::string &error)
	{
		uint8_t *targets[4] = {};
		for (int i = 0; i < 4; i++)
		{
			// The libraries' own symbols: stdio calls these bodies directly, not through anyone's PLT.
			if (void *library = dlopen(g_patches[i].library, RTLD_NOW | RTLD_NOLOAD))
			{
				targets[i] = static_cast<uint8_t *>(dlsym(library, g_patches[i].name));
				dlclose(library);
			}
		}
		if (!targets[0] || !targets[1])
		{
			error = "write or writev not found in libc";
			return false;
		}
		// From glibc 2.34 libpthread is part of libc and names the same functions.
		for (int i = 2; i < 4; i++)
		{
			if (targets[i] == targets[0] || targets[i] == targets[1])
			{
				targets[i] = nullptr;
			}
		}

		g_page = AllocateNear(targets[0]);
		for (int i = 0; i < 4; i++)
		{
			if (!g_page || (targets[i] && !Near(g_page, targets[i])))
			{
				error = "no memory within 2 GB of libc";
				return false;
			}
		}
		for (int i = 0; i < 4; i++)
		{
			if (targets[i] && !Prepare(g_patches[i], targets[i], g_page + 64 * i, g_originals[i], error))
			{
				return false;
			}
		}
		if (mprotect(g_page, 4096, PROT_READ | PROT_EXEC) != 0)
		{
			error = "could not make the trampolines executable";
			return false;
		}

		for (int i = 0; i < 4; i++)
		{
			if (!targets[i])
			{
				continue;
			}
			if (!Apply(g_patches[i], error))
			{
				Stop();
				return false;
			}
			g_patches[i].applied = true;
		}
		return true;
	}

	void Stop()
	{
		bool removed = false;
		for (int i = 3; i >= 0; i--)
		{
			if (g_patches[i].applied)
			{
				Remove(g_patches[i]);
				g_patches[i].applied = false;
				removed = true;
			}
		}
		if (!removed)
		{
			return;
		}

		// A thread still inside a hook would return into code about to be unloaded.
		for (int i = 0; i < 1000 && g_inFlight.load(std::memory_order_relaxed) != 0; i++)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
	}

	void Drain(std::string &out, std::string &err, size_t &dropped)
	{
		while (g_lock.load(std::memory_order_relaxed) || g_lock.exchange(true, std::memory_order_acquire))
		{
			sched_yield();
		}
		g_owner.store(pthread_self(), std::memory_order_relaxed);
		const int full = g_active;
		g_active ^= 1;
		Unlock();

		Buffer &buffer = g_buffers[full];
		for (size_t pos = 0; pos < buffer.used;)
		{
			const int fd = buffer.data[pos];
			uint32_t length;
			std::memcpy(&length, buffer.data + pos + 1, sizeof(length));
			const char *bytes = buffer.data + pos + 1 + sizeof(length);
			(fd == STDOUT_FILENO ? out : err).append(bytes, length);
			pos += 1 + sizeof(length) + length;
		}
		buffer.used = 0;
		dropped = g_dropped.exchange(0, std::memory_order_relaxed);
	}
} // namespace stdout_capture

#else

namespace stdout_capture
{
	bool Start(std::string &error)
	{
		error = "Linux only";
		return false;
	}

	void Stop() {}

	void Drain(std::string &, std::string &, size_t &dropped)
	{
		dropped = 0;
	}
} // namespace stdout_capture

#endif
