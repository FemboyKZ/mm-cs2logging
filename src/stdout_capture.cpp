#include "stdout_capture.h"

#ifdef __linux__

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <initializer_list>
#include <new>
#include <pthread.h>
#include <sched.h>
#include <sys/mman.h>
#include <sys/uio.h>
#include <thread>
#include <time.h>
#include <unistd.h>

namespace
{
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

	// Failures keep the output, except EFAULT (nothing readable) and EAGAIN/EINTR (the caller retries).
	size_t Written(ssize_t result, int error, size_t asked)
	{
		if (result > 0)
		{
			return static_cast<size_t>(result);
		}
		return result < 0 && error != EFAULT && error != EAGAIN && error != EINTR ? asked : 0;
	}

	// Called by the relay after the real write, for fd 0 to 2.
	void CaptureWrite(int fd, const void *buf, size_t count, ssize_t result)
	{
		if (fd == STDOUT_FILENO || fd == STDERR_FILENO)
		{
			Capture(fd, buf, Written(result, errno, count));
		}
	}

	void CaptureWritev(int fd, const struct iovec *iov, int iovcnt, ssize_t result)
	{
		if (fd == STDOUT_FILENO || fd == STDERR_FILENO)
		{
			size_t asked = 0;
			for (int i = 0; i < iovcnt; i++)
			{
				asked += iov[i].iov_len;
			}
			size_t left = Written(result, errno, asked);
			for (int i = 0; i < iovcnt && left; i++)
			{
				const size_t part = iov[i].iov_len < left ? iov[i].iov_len : left;
				Capture(fd, iov[i].iov_base, part);
				left -= part;
			}
		}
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

	size_t PageSize()
	{
		return static_cast<size_t>(sysconf(_SC_PAGESIZE));
	}

	bool Protect(uint8_t *at, size_t size, int prot)
	{
		const uintptr_t page = PageSize();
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
	uint8_t *AllocateNear(const void *target, size_t size)
	{
		const uintptr_t base = reinterpret_cast<uintptr_t>(target) & ~uintptr_t(0xffff);
		for (uintptr_t step = 0x10000; step < 0x70000000; step += 0x10000)
		{
			for (const uintptr_t hint : {base - step, base + step})
			{
				void *page = mmap(reinterpret_cast<void *>(hint), size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
				if (page == MAP_FAILED)
				{
					continue;
				}
				if (Near(page, target))
				{
					return static_cast<uint8_t *>(page);
				}
				munmap(page, size);
			}
		}
		return nullptr;
	}

	struct Patch
	{
		const char *library;
		const char *name;
		void *capture;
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
		{"libc.so.6", "write", reinterpret_cast<void *>(&CaptureWrite)},
		{"libc.so.6", "writev", reinterpret_cast<void *>(&CaptureWritev)},
		{"libpthread.so.0", "write", reinterpret_cast<void *>(&CaptureWrite)},
		{"libpthread.so.0", "writev", reinterpret_cast<void *>(&CaptureWritev)},
	};

	struct Shared
	{
		std::atomic<int32_t> inside;    // threads in a capture
		std::atomic<void *> capture[4]; // null once stopped
	};

	// Never unmapped: a write can block with a relay's return address on its stack long after Stop. Plugin code is only there while copying.
	uint8_t *g_page = nullptr;
	Shared *g_shared = nullptr;
	constexpr size_t kSlot = 128; // relay, then the trampoline
	constexpr size_t kTrampoline = 64;

	void Put(uint8_t *&at, std::initializer_list<uint8_t> bytes)
	{
		for (uint8_t b : bytes)
		{
			*at++ = b;
		}
	}

	void PutRel(uint8_t *&at, const void *target)
	{
		const int32_t rel = static_cast<int32_t>(reinterpret_cast<intptr_t>(target) - reinterpret_cast<intptr_t>(at + 4));
		std::memcpy(at, &rel, sizeof(rel));
		at += sizeof(rel);
	}

	// Entered by a jump from the start of write or writev, with its arguments in rdi, rsi, rdx and rsp % 16 == 8.
	void EmitRelay(uint8_t *at, const uint8_t *trampoline, std::atomic<int32_t> *inside, std::atomic<void *> *capture)
	{
		Put(at, {0x83, 0xff, 0x02}); // cmp edi, 2
		Put(at, {0x0f, 0x87});       // ja trampoline: other fds, negative ones too
		PutRel(at, trampoline);
		Put(at, {0x57, 0x56, 0x52}); // push rdi; push rsi; push rdx
		Put(at, {0xe8});             // call trampoline: the real write
		PutRel(at, trampoline);
		Put(at, {0x5a, 0x5e, 0x5f}); // pop rdx; pop rsi; pop rdi
		Put(at, {0x50});             // push rax
		Put(at, {0x48, 0x89, 0xc1}); // mov rcx, rax
		Put(at, {0xf0, 0xff, 0x05}); // lock inc dword [inside]: before reading capture, which Stop clears before waiting
		PutRel(at, inside);
		Put(at, {0x48, 0x8b, 0x05}); // mov rax, [capture]
		PutRel(at, capture);
		Put(at, {0x48, 0x85, 0xc0}); // test rax, rax
		Put(at, {0x74, 0x02});       // jz +2
		Put(at, {0xff, 0xd0});       // call rax
		Put(at, {0xf0, 0xff, 0x0d}); // lock dec dword [inside]
		PutRel(at, inside);
		Put(at, {0x58}); // pop rax
		Put(at, {0xc3}); // ret
	}

	bool Prepare(Patch &patch, int index, uint8_t *function, std::string &error)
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

		uint8_t *relay = g_page + kSlot * index;
		uint8_t *trampoline = relay + kTrampoline;
		g_shared->capture[index].store(patch.capture);
		EmitRelay(relay, trampoline, &g_shared->inside, &g_shared->capture[index]);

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

	// One aligned 8-byte store, for a thread that has just taken the short jump: the padding ends a 16-byte block.
	void SetPadding(uint8_t *function, const uint8_t *bytes)
	{
		auto *word = reinterpret_cast<uint64_t *>(function - 8);
		uint64_t value = __atomic_load_n(word, __ATOMIC_RELAXED);
		std::memcpy(reinterpret_cast<uint8_t *>(&value) + 3, bytes, 5);
		__atomic_store_n(word, value, __ATOMIC_RELAXED);
	}

	bool Apply(Patch &patch, std::string &error)
	{
		uint8_t *region = patch.function - 8;
		if (!Protect(region, 24, PROT_READ | PROT_WRITE | PROT_EXEC))
		{
			error = std::string("could not make ") + patch.name + " writable";
			return false;
		}
		if (patch.viaPadding)
		{
			SetPadding(patch.function, patch.paddingPatched);
		}
		const bool done = Exchange16(patch.function, patch.original, patch.patched);
		if (!done && patch.viaPadding)
		{
			SetPadding(patch.function, patch.paddingOriginal);
		}
		Protect(region, 24, PROT_READ | PROT_EXEC);
		if (!done)
		{
			error = std::string(patch.name) + " changed while being hooked";
		}
		return done;
	}

	void Remove(Patch &patch)
	{
		uint8_t *region = patch.function - 8;
		if (!Protect(region, 24, PROT_READ | PROT_WRITE | PROT_EXEC))
		{
			return;
		}
		if (Exchange16(patch.function, patch.patched, patch.original) && patch.viaPadding)
		{
			SetPadding(patch.function, patch.paddingOriginal);
		}
		Protect(region, 24, PROT_READ | PROT_EXEC);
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

		const size_t page = PageSize();
		g_page = AllocateNear(targets[0], 2 * page);
		bool ready = g_page != nullptr;
		for (int i = 0; ready && i < 4; i++)
		{
			ready = !targets[i] || Near(g_page, targets[i]);
		}
		if (!ready)
		{
			error = "no memory within 2 GB of libc";
		}
		else
		{
			g_shared = new (g_page + page) Shared {};
		}
		for (int i = 0; ready && i < 4; i++)
		{
			ready = !targets[i] || Prepare(g_patches[i], i, targets[i], error);
		}
		if (ready && mprotect(g_page, page, PROT_READ | PROT_EXEC) != 0)
		{
			error = "could not make the trampolines executable";
			ready = false;
		}
		// Nothing jumps to the page yet.
		if (!ready)
		{
			if (g_page)
			{
				munmap(g_page, 2 * page);
			}
			g_page = nullptr;
			g_shared = nullptr;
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

		// A write already inside a relay still returns to it, and then skips the capture.
		for (std::atomic<void *> &capture : g_shared->capture)
		{
			capture.store(nullptr);
		}
		for (int i = 0; i < 1000 && g_shared->inside.load() != 0; i++)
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
	// Load turns capture_stdout off on Windows.
	bool Start(std::string &)
	{
		return false;
	}

	void Stop() {}

	void Drain(std::string &, std::string &, size_t &dropped)
	{
		dropped = 0;
	}
} // namespace stdout_capture

#endif
