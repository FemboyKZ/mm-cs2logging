#include "stdout_capture.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <iterator>
#include <new>
#include <thread>

#ifdef __linux__
#include <cerrno>
#include <cstdio>
#include <dlfcn.h>
#include <pthread.h>
#include <sched.h>
#include <sys/mman.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>
#else
#include "stack_trace.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <intrin.h>
#include <psapi.h>
#include <mutex>
#endif

namespace
{
#ifdef __linux__
	using ThreadId = pthread_t;

	ThreadId Self()
	{
		return pthread_self();
	}

	void Pause()
	{
		__builtin_ia32_pause();
	}

	void YieldCpu()
	{
		sched_yield();
	}

	int64_t MonotonicNs()
	{
		timespec now;
		clock_gettime(CLOCK_MONOTONIC, &now);
		return now.tv_sec * 1'000'000'000LL + now.tv_nsec;
	}
#else
	using ThreadId = DWORD;

	ThreadId Self()
	{
		return GetCurrentThreadId();
	}

	void Pause()
	{
		_mm_pause();
	}

	void YieldCpu()
	{
		SwitchToThread();
	}

	int64_t MonotonicNs()
	{
		return static_cast<int64_t>(GetTickCount64()) * 1'000'000;
	}
#endif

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
	std::atomic<ThreadId> g_owner {0};
	std::atomic<size_t> g_dropped {0};

	// No allocation and no unbounded wait: these run inside malloc's error reporting and in crash handlers.
	// A signal handler on the holder's own thread gives up at once, others yield to a descheduled holder up to kLockWaitNs.
	constexpr int64_t kLockWaitNs = 100'000'000;

	bool TryLock()
	{
		const ThreadId self = Self();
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
				Pause();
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
			YieldCpu();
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

	// A write already inside a relay still returns to it, and then skips the capture.
	template<size_t N>
	void StopCaptures(std::atomic<int32_t> &inside, std::atomic<void *> (&captures)[N])
	{
		for (std::atomic<void *> &capture : captures)
		{
			capture.store(nullptr);
		}
		for (int i = 0; i < 1000 && inside.load() != 0; i++)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
	}
} // namespace

#ifdef __linux__

namespace
{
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

	// From this code offset on, the caller's frame starts at rsp + cfa.
	struct CfaStep
	{
		size_t offset;
		size_t cfa;
	};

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
		size_t trampolineSize = 0;
		CfaStep trampolineStep = {};
		int trampolineSteps = 0;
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
		alignas(8) uint8_t ehFrame[1024];
	};

	// Never unmapped: a write can block with a relay's return address on its stack long after Stop. Plugin code is only there while copying.
	uint8_t *g_page = nullptr;
	Shared *g_shared = nullptr;
	constexpr size_t kSlot = 128; // relay, then the trampoline
	constexpr size_t kTrampoline = 64;

	// Entered by a jump from the start of write or writev, with its arguments in rdi, rsi, rdx and rsp % 16 == 8.
	// Returns its size; steps gets where its pushes and pops move the caller's frame.
	size_t EmitRelay(uint8_t *start, const uint8_t *trampoline, std::atomic<int32_t> *inside, std::atomic<void *> *capture, CfaStep (&steps)[8])
	{
		uint8_t *at = start;
		int step = 0;
		auto moved = [&](size_t cfa) { steps[step++] = {static_cast<size_t>(at - start), cfa}; };
		Put(at, {0x83, 0xff, 0x02}); // cmp edi, 2
		Put(at, {0x0f, 0x87});       // ja trampoline: other fds, negative ones too
		PutRel(at, trampoline);
		Put(at, {0x57}); // push rdi
		moved(16);
		Put(at, {0x56}); // push rsi
		moved(24);
		Put(at, {0x52}); // push rdx
		moved(32);
		Put(at, {0xe8}); // call trampoline: the real write
		PutRel(at, trampoline);
		Put(at, {0x5a}); // pop rdx
		moved(24);
		Put(at, {0x5e}); // pop rsi
		moved(16);
		Put(at, {0x5f}); // pop rdi
		moved(8);
		Put(at, {0x50}); // push rax
		moved(16);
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
		moved(8);
		Put(at, {0xc3}); // ret
		return static_cast<size_t>(at - start);
	}

	// .eh_frame records: a CIE, an FDE per piece of code (absolute addresses), a zero terminator.
	struct EhFrame
	{
		uint8_t *start;
		uint8_t *at;

		void Byte(uint8_t b)
		{
			*at++ = b;
		}

		void Word(uint32_t value)
		{
			std::memcpy(at, &value, sizeof(value));
			at += sizeof(value);
		}

		void Address(uint64_t value)
		{
			std::memcpy(at, &value, sizeof(value));
			at += sizeof(value);
		}

		// Pads the record with DW_CFA_nop and fills in its length.
		void End(uint8_t *record)
		{
			while ((at - record) % 8)
			{
				Byte(0);
			}
			const uint32_t length = static_cast<uint32_t>(at - record - 4);
			std::memcpy(record, &length, sizeof(length));
		}

		void Cie()
		{
			uint8_t *record = at;
			Word(0);
			Word(0); // a CIE
			Byte(1);
			Byte('z');
			Byte('R');
			Byte(0);
			Byte(1);    // code alignment
			Byte(0x78); // data alignment -8
			Byte(16);   // return address: rip
			Byte(1);
			Byte(0x00); // DW_EH_PE_absptr
			Byte(0x0c); // DW_CFA_def_cfa rsp, 8
			Byte(7);
			Byte(8);
			Byte(0x90); // DW_CFA_offset rip, cfa - 8
			Byte(1);
			End(record);
		}

		void Fde(const uint8_t *code, size_t size, const CfaStep *steps, int count)
		{
			uint8_t *record = at;
			Word(0);
			Word(static_cast<uint32_t>(at - start)); // back to the CIE
			Address(reinterpret_cast<uint64_t>(code));
			Address(size);
			Byte(0);
			size_t offset = 0;
			for (int i = 0; i < count; i++)
			{
				Byte(static_cast<uint8_t>(0x40 | (steps[i].offset - offset))); // DW_CFA_advance_loc, under 64 bytes
				Byte(0x0e);                                                    // DW_CFA_def_cfa_offset, ULEB128
				for (size_t cfa = steps[i].cfa;; cfa >>= 7)
				{
					if (cfa < 0x80)
					{
						Byte(static_cast<uint8_t>(cfa));
						break;
					}
					Byte(static_cast<uint8_t>(0x80 | (cfa & 0x7f)));
				}
				offset = steps[i].offset;
			}
			End(record);
		}
	};

	// Without it a thread cancelled in a captured write unwinds no further than the relay and skips its cleanups.
	// glibc unwinds a cancellation with libgcc_s, which it loads itself: the frames go there, whatever this module links.
	void RegisterUnwind(const uint8_t *relays[], const size_t relaySizes[], const CfaStep (&relaySteps)[8])
	{
		EhFrame eh {g_shared->ehFrame, g_shared->ehFrame};
		eh.Cie();
		for (int i = 0; i < 4; i++)
		{
			if (relays[i])
			{
				eh.Fde(relays[i], relaySizes[i], relaySteps, 8);
				eh.Fde(relays[i] + kTrampoline, g_patches[i].trampolineSize, &g_patches[i].trampolineStep, g_patches[i].trampolineSteps);
			}
		}
		eh.Word(0);
		void *gcc = dlopen("libgcc_s.so.1", RTLD_NOW);
		auto registerFrame = gcc ? reinterpret_cast<void (*)(void *)>(dlsym(gcc, "__register_frame")) : nullptr;
		if (registerFrame)
		{
			registerFrame(g_shared->ehFrame);
		}
	}

	bool Prepare(Patch &patch, int index, uint8_t *function, size_t &relaySize, CfaStep (&relaySteps)[8], std::string &error)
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
		relaySize = EmitRelay(relay, trampoline, &g_shared->inside, &g_shared->capture[index], relaySteps);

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
		patch.trampolineSize = d.len + 14;
		// Entered by a call or a jump with the return address on top; sub rsp moves the frame.
		patch.trampolineSteps = 0;
		if (moved[0] == 0x48 && moved[1] == 0x83 && moved[2] == 0xec)
		{
			patch.trampolineStep = {d.len, 8 + static_cast<size_t>(moved[3])};
			patch.trampolineSteps = 1;
		}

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
		const uint8_t *relays[4] = {};
		size_t relaySizes[4] = {};
		CfaStep relaySteps[8];
		for (int i = 0; ready && i < 4; i++)
		{
			ready = !targets[i] || Prepare(g_patches[i], i, targets[i], relaySizes[i], relaySteps, error);
			relays[i] = targets[i] ? g_page + kSlot * i : nullptr;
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

		RegisterUnwind(relays, relaySizes, relaySteps);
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

		StopCaptures(g_shared->inside, g_shared->capture);
	}
} // namespace stdout_capture

#else

namespace
{
	// Stream byte flag: WriteConsoleW's UTF-16.
	constexpr int kWide = 0x10;

	// One pipe for both (2>&1) is stdout.
	int Stream(HANDLE file)
	{
		return file == GetStdHandle(STD_OUTPUT_HANDLE) ? 1 : 2;
	}

	// Failures keep the output, except an unreadable buffer.
	size_t Written(BOOL result, const DWORD *written, DWORD asked, DWORD error)
	{
		if (result)
		{
			return written ? *written : asked;
		}
		return error == ERROR_NOACCESS || error == ERROR_INVALID_USER_BUFFER ? 0 : asked;
	}

	// After the real call, with its arguments and result. The caller may still read GetLastError.
	template<int flag, DWORD unit>
	void CaptureWrite(HANDLE file, const void *data, DWORD count, DWORD *written, BOOL result)
	{
		const DWORD error = GetLastError();
		Capture(Stream(file) | flag, data, Written(result, written, count, error) * unit);
		SetLastError(error);
	}

	struct Patch
	{
		const char *name;
		void *capture;
	};

	const Patch kPatches[3] = {
		{"WriteFile", reinterpret_cast<void *>(&CaptureWrite<0, 1>)},
		{"WriteConsoleA", reinterpret_cast<void *>(&CaptureWrite<0, 1>)},
		{"WriteConsoleW", reinterpret_cast<void *>(&CaptureWrite<kWide, sizeof(wchar_t)>)},
	};

	struct Shared
	{
		std::atomic<int32_t> inside;    // threads in a capture
		std::atomic<void *> capture[3]; // null once stopped
		void *real[3];                  // kernelbase's
		RUNTIME_FUNCTION functions[3];
		alignas(4) uint8_t unwind[8];
	};

	// Never freed: a blocked write or a copied import slot may use a relay after Stop. Code page, then Shared.
	uint8_t *g_page = nullptr;
	Shared *g_shared = nullptr;
	constexpr size_t kSlot = 256;

	// Import slots holding kernelbase's functions; kernel32's exports jump through its own.
	struct Slot
	{
		void **at;
		int patch;
	};

	std::mutex g_slotMutex;
	bool g_running = false;
	Slot g_slots[2048];
	size_t g_slotCount = 0;

	void Branch8(uint8_t *at, const uint8_t *target)
	{
		at[-1] = static_cast<uint8_t>(target - at);
	}

	// Returns where the frame is set up, for the unwind data.
	size_t EmitRelay(uint8_t *start, void **real, std::atomic<int32_t> *inside, std::atomic<void *> *capture)
	{
		uint8_t *at = start;
		Put(at, {0x65, 0x48, 0x8b, 0x04, 0x25, 0x60, 0, 0, 0}); // mov rax, gs:[60h]: the PEB
		Put(at, {0x48, 0x8b, 0x40, 0x20});                      // mov rax, [rax+20h]: process parameters
		Put(at, {0x48, 0x3b, 0x48, 0x28});                      // cmp rcx, [rax+28h]: StandardOutput
		Put(at, {0x74, 0x00});                                  // je hooked
		uint8_t *toHooked1 = at;
		Put(at, {0x48, 0x3b, 0x48, 0x30}); // cmp rcx, [rax+30h]: StandardError
		Put(at, {0x74, 0x00});             // je hooked
		uint8_t *toHooked2 = at;
		Put(at, {0xff, 0x25}); // jmp [real]: other handles
		PutRel(at, real);

		Branch8(toHooked1, at);
		Branch8(toHooked2, at);
		Put(at, {0x48, 0x89, 0x4c, 0x24, 0x08}); // mov [rsp+8], rcx
		Put(at, {0x48, 0x89, 0x54, 0x24, 0x10}); // mov [rsp+10h], rdx
		Put(at, {0x4c, 0x89, 0x44, 0x24, 0x18}); // mov [rsp+18h], r8
		Put(at, {0x4c, 0x89, 0x4c, 0x24, 0x20}); // mov [rsp+20h], r9
		Put(at, {0x48, 0x83, 0xec, 0x38});       // sub rsp, 38h
		const size_t frame = static_cast<size_t>(at - start);
		Put(at, {0x48, 0x8b, 0x44, 0x24, 0x60}); // mov rax, [rsp+60h]: the fifth argument
		Put(at, {0x48, 0x89, 0x44, 0x24, 0x20}); // mov [rsp+20h], rax
		Put(at, {0xff, 0x15});                   // call [real]: rcx to r9 are untouched
		PutRel(at, real);
		Put(at, {0x48, 0x89, 0x44, 0x24, 0x28}); // mov [rsp+28h], rax
		Put(at, {0xf0, 0xff, 0x05});             // lock inc dword [inside]: before reading capture, which Stop clears before waiting
		PutRel(at, inside);
		Put(at, {0x48, 0x8b, 0x05}); // mov rax, [capture]
		PutRel(at, capture);
		Put(at, {0x48, 0x85, 0xc0}); // test rax, rax
		Put(at, {0x74, 0x00});       // jz skip
		uint8_t *toSkip = at;
		Put(at, {0x48, 0x8b, 0x4c, 0x24, 0x40}); // mov rcx, [rsp+40h]
		Put(at, {0x48, 0x8b, 0x54, 0x24, 0x48}); // mov rdx, [rsp+48h]
		Put(at, {0x4c, 0x8b, 0x44, 0x24, 0x50}); // mov r8, [rsp+50h]
		Put(at, {0x4c, 0x8b, 0x4c, 0x24, 0x58}); // mov r9, [rsp+58h]
		Put(at, {0x4c, 0x8b, 0x54, 0x24, 0x28}); // mov r10, [rsp+28h]
		Put(at, {0x4c, 0x89, 0x54, 0x24, 0x20}); // mov [rsp+20h], r10: the result, fifth
		Put(at, {0xff, 0xd0});                   // call rax
		Branch8(toSkip, at);
		Put(at, {0xf0, 0xff, 0x0d}); // lock dec dword [inside]
		PutRel(at, inside);
		Put(at, {0x48, 0x8b, 0x44, 0x24, 0x28}); // mov rax, [rsp+28h]
		Put(at, {0x48, 0x83, 0xc4, 0x38});       // add rsp, 38h
		Put(at, {0xc3});                         // ret
		return frame;
	}

	// Else a stack walk or exception dispatch through a relay fails.
	void SetUnwind(uint8_t *unwind, size_t frame)
	{
		unwind[0] = 1; // version 1, no handler
		unwind[1] = static_cast<uint8_t>(frame);
		unwind[2] = 1; // one code
		unwind[3] = 0; // no frame register
		unwind[4] = static_cast<uint8_t>(frame);
		unwind[5] = 0x62; // UWOP_ALLOC_SMALL of 6 * 8 + 8 = 38h
		unwind[6] = 0;
		unwind[7] = 0;
	}

	void SetSlot(void **at, void *expected, void *desired)
	{
		MEMORY_BASIC_INFORMATION info;
		if (!VirtualQuery(at, &info, sizeof(info)) || info.State != MEM_COMMIT)
		{
			return;
		}
		// Another thread may be running code on that page.
		const bool exec = info.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY);
		DWORD old;
		if (!VirtualProtect(at, sizeof(void *), exec ? PAGE_EXECUTE_READWRITE : PAGE_READWRITE, &old))
		{
			return;
		}
		InterlockedCompareExchangePointer(at, desired, expected);
		VirtualProtect(at, sizeof(void *), old, &old);
	}

	// f runs only if the module is loaded, and it stays loaded meanwhile.
	template<typename F>
	void WithModuleAt(const void *address, F f)
	{
		HMODULE held;
		if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, static_cast<LPCWSTR>(address), &held))
		{
			f(held);
			FreeLibrary(held);
		}
	}

	void *Relay(int patch)
	{
		return g_page + kSlot * patch;
	}

	void PatchSlots(void **slot)
	{
		for (; *slot; slot++)
		{
			for (int i = 0; i < 3; i++)
			{
				if (*slot == g_shared->real[i] && g_slotCount < std::size(g_slots))
				{
					SetSlot(slot, g_shared->real[i], Relay(i));
					if (*slot == Relay(i))
					{
						g_slots[g_slotCount++] = {slot, i};
					}
				}
			}
		}
	}

	void PatchModule(uint8_t *base)
	{
		const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(base);
		const auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS64 *>(base + dos->e_lfanew);
		const IMAGE_DATA_DIRECTORY &imports = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
		for (auto *import = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR *>(base + imports.VirtualAddress); imports.VirtualAddress && import->Name;
			 import++)
		{
			PatchSlots(reinterpret_cast<void **>(base + import->FirstThunk));
		}
		// Filled on first call: a later rescan finds them.
		const IMAGE_DATA_DIRECTORY &delayed = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT];
		for (auto *import = reinterpret_cast<const IMAGE_DELAYLOAD_DESCRIPTOR *>(base + delayed.VirtualAddress);
			 delayed.VirtualAddress && import->DllNameRVA; import++)
		{
			PatchSlots(reinterpret_cast<void **>(base + import->ImportAddressTableRVA));
		}
	}

	void PruneSlots()
	{
		size_t kept = 0;
		for (size_t i = 0; i < g_slotCount; i++)
		{
			WithModuleAt(g_slots[i].at,
						 [&](HMODULE)
						 {
							 if (*g_slots[i].at == Relay(g_slots[i].patch))
							 {
								 g_slots[kept++] = g_slots[i];
							 }
						 });
		}
		g_slotCount = kept;
	}

	// Held while scanned, so none unloads under it.
	void Scan()
	{
		std::lock_guard<std::mutex> lock(g_slotMutex);
		if (!g_running)
		{
			return;
		}
		if (g_slotCount == std::size(g_slots))
		{
			PruneSlots();
		}
		HMODULE modules[1024];
		DWORD needed = 0;
		if (!K32EnumProcessModules(GetCurrentProcess(), modules, sizeof(modules), &needed))
		{
			return;
		}
		const size_t count = needed / sizeof(HMODULE) < 1024 ? needed / sizeof(HMODULE) : 1024;
		for (size_t i = 0; i < count; i++)
		{
			WithModuleAt(modules[i], [](HMODULE held) { PatchModule(reinterpret_cast<uint8_t *>(held)); });
		}
	}

	int64_t g_lastScan = 0;

	void ScanNow(int64_t now)
	{
		if (now - g_lastScan >= 1'000'000'000)
		{
			g_lastScan = now;
			Scan();
		}
	}
} // namespace

namespace stdout_capture
{
	bool Start(std::string &error)
	{
		const HMODULE kernelbase = GetModuleHandleW(L"kernelbase.dll");
		void *real[3] = {};
		for (int i = 0; i < 3; i++)
		{
			real[i] = kernelbase ? reinterpret_cast<void *>(GetProcAddress(kernelbase, kPatches[i].name)) : nullptr;
			if (!real[i])
			{
				error = std::string(kPatches[i].name) + " not found in kernelbase.dll";
				return false;
			}
		}

		SYSTEM_INFO system;
		GetSystemInfo(&system);
		const size_t page = system.dwPageSize;
		g_page = static_cast<uint8_t *>(VirtualAlloc(nullptr, 2 * page, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
		if (!g_page)
		{
			error = "could not allocate the relays";
			return false;
		}
		g_shared = new (g_page + page) Shared {};
		size_t frame = 0;
		for (int i = 0; i < 3; i++)
		{
			g_shared->real[i] = real[i];
			g_shared->capture[i].store(kPatches[i].capture);
			frame = EmitRelay(g_page + kSlot * i, &g_shared->real[i], &g_shared->inside, &g_shared->capture[i]);
			g_shared->functions[i].BeginAddress = static_cast<DWORD>(kSlot * i);
			g_shared->functions[i].EndAddress = static_cast<DWORD>(kSlot * (i + 1));
			g_shared->functions[i].UnwindData = static_cast<DWORD>(g_shared->unwind - g_page);
		}
		SetUnwind(g_shared->unwind, frame);
		DWORD old;
		if (!VirtualProtect(g_page, page, PAGE_EXECUTE_READ, &old) || !RtlAddFunctionTable(g_shared->functions, 3, reinterpret_cast<DWORD64>(g_page)))
		{
			VirtualFree(g_page, 0, MEM_RELEASE);
			g_page = nullptr;
			g_shared = nullptr;
			error = "could not make the relays executable";
			return false;
		}
		FlushInstructionCache(GetCurrentProcess(), g_page, page);
		stack_trace::AddCode(g_page, page, g_shared->functions, 3, "cs2logging stdout relay");

		g_running = true;
		g_slotCount = 0;
		Scan();
		g_lastScan = MonotonicNs();
		return true;
	}

	void Stop()
	{
		{
			std::lock_guard<std::mutex> lock(g_slotMutex);
			if (!g_running)
			{
				return;
			}
			g_running = false;
			for (size_t i = 0; i < g_slotCount; i++)
			{
				const Slot &slot = g_slots[i];
				WithModuleAt(slot.at, [&](HMODULE) { SetSlot(slot.at, Relay(slot.patch), g_shared->real[slot.patch]); });
			}
			g_slotCount = 0;
		}

		StopCaptures(g_shared->inside, g_shared->capture);
	}
} // namespace stdout_capture

#endif

namespace stdout_capture
{
	void Drain(std::string &out, std::string &err, size_t &dropped)
	{
#ifdef _WIN32
		// Drain runs every 100 ms on the writer thread.
		ScanNow(MonotonicNs());
#endif
		// The holder may be a signal handler waiting for this thread.
		if (!TryLock())
		{
			dropped = 0;
			return;
		}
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
			std::string &stream = (fd & 3) == 1 ? out : err;
#ifdef _WIN32
			if (fd & kWide)
			{
				const auto *wide = reinterpret_cast<const wchar_t *>(bytes);
				const int chars = static_cast<int>(length / sizeof(wchar_t));
				const int size = WideCharToMultiByte(CP_UTF8, 0, wide, chars, nullptr, 0, nullptr, nullptr);
				const size_t at = stream.size();
				stream.resize(at + size);
				WideCharToMultiByte(CP_UTF8, 0, wide, chars, stream.data() + at, size, nullptr, nullptr);
			}
			else
#endif
			{
				stream.append(bytes, length);
			}
			pos += 1 + sizeof(length) + length;
		}
		buffer.used = 0;
		dropped = g_dropped.exchange(0, std::memory_order_relaxed);
	}
} // namespace stdout_capture
