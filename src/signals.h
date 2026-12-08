#ifndef _INCLUDE_CS2LOGGING_SIGNALS_H_
#define _INCLUDE_CS2LOGGING_SIGNALS_H_

#include <cstddef>

#ifdef __linux__
#include <csignal>
#endif

namespace signals
{
#ifdef __linux__
	// Safe in a signal handler: a fixed buffer, no allocation, no locks.
	struct Text
	{
		char *data;
		size_t size;
		size_t length = 0;

		void Add(const char *s);
		void Dec(long long value);
		void Hex(unsigned long long value);
	};

	// /proc/<pid>/comm; a thread id works too.
	void ProcessName(int pid, Text &out);

	using Handler = void (*)(int sig, siginfo_t *info, void *ucontext);

	bool Install(int sig, Handler handler, struct sigaction *previous);
	// Only while the handler is still ours: a replacement may chain to it.
	bool Restore(int sig, Handler handler, const struct sigaction &previous);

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
	class StopSignalsBlocked
	{
	public:
		StopSignalsBlocked() {}
	};
#endif
} // namespace signals

#endif // _INCLUDE_CS2LOGGING_SIGNALS_H_
