#ifndef _INCLUDE_CS2LOGGING_SIGNALS_H_
#define _INCLUDE_CS2LOGGING_SIGNALS_H_

#include <cstddef>
#include <thread>

#ifdef __linux__
#include <csignal>
#endif

namespace signals
{
	// Safe in a signal handler: a fixed buffer, no allocation, no locks.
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

	// A HANDLE on Windows. Signal-safe.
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

	// The kernel's id of the calling thread. Signal-safe.
	unsigned long CurrentThread();

#ifdef __linux__
	// /proc/<pid>/comm; a thread id works too.
	void ProcessName(int pid, Text &out);

	using Handler = void (*)(int sig, siginfo_t *info, void *ucontext);

	bool Install(int sig, Handler handler, struct sigaction *previous);
	// Only while the handler is still ours: a replacement may chain to it.
	bool Restore(int sig, Handler handler, const struct sigaction &previous);

	// This thread's writes past RLIMIT_FSIZE fail with EFBIG instead of a fatal SIGXFSZ.
	void BlockFileSizeSignal();

	// Past dlclose: a handler that replaced ours may still chain to it.
	void KeepLoaded();

	// Threads started in its scope never take a stop signal: its report would flush the log from them.
	class StopSignalsBlocked
	{
	public:
		StopSignalsBlocked();
		~StopSignalsBlocked();

	private:
		sigset_t m_previous;
	};
#else
	// Its SetThreadDescription name, without allocating.
	void ThreadName(unsigned long threadId, Text &out);

	inline void BlockFileSizeSignal() {}

	class StopSignalsBlocked
	{
	public:
		StopSignalsBlocked() {}
	};
#endif
} // namespace signals

#endif // _INCLUDE_CS2LOGGING_SIGNALS_H_
