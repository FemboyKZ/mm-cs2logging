#ifndef _INCLUDE_CS2LOGGING_SIGNAL_SAFE_H_
#define _INCLUDE_CS2LOGGING_SIGNAL_SAFE_H_

#include <cstddef>
#include <thread>

// Safe in a signal or exception handler: fixed buffers, no allocation, no locks.
namespace signal_safe
{
	struct Text
	{
		char *data;
		size_t size;
		size_t length = 0;

		void Add(const char *s);
		void Dec(long long value);
		void Hex(unsigned long long value);
#ifdef _WIN32
		void AddWide(const wchar_t *s, size_t count);
#endif
	};

	// A HANDLE on Windows.
#ifdef _WIN32
	using RawFile = void *;
	inline constexpr RawFile kNoFile = nullptr;
#else
	using RawFile = int;
	inline constexpr RawFile kNoFile = -1;
#endif
	RawFile DupRaw(RawFile file);
	// Past the stdout capture.
	void WriteRaw(RawFile file, const char *data, size_t size);
	void CloseRaw(RawFile file);
	RawFile StdErr();

	// Never started, or joined; on Windows also ended unjoined, as ExitProcess ends threads.
	bool ThreadFinished(std::thread &thread);

	// The kernel's id of the calling thread.
	unsigned long CurrentThread();

#ifdef __linux__
	// /proc/<pid>/comm; a thread id works too.
	void ProcessName(int pid, Text &out);
#else
	// Its SetThreadDescription name, without allocating.
	void ThreadName(unsigned long threadId, Text &out);
#endif
} // namespace signal_safe

#endif // _INCLUDE_CS2LOGGING_SIGNAL_SAFE_H_
