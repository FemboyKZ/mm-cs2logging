#ifndef _INCLUDE_CS2LOGGING_SIGNALS_H_
#define _INCLUDE_CS2LOGGING_SIGNALS_H_

#ifdef __linux__
#include <csignal>
#endif

namespace signals
{
#ifdef __linux__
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
	inline void BlockFileSizeSignal() {}

	inline void KeepLoaded() {}

	class StopSignalsBlocked
	{
	public:
		StopSignalsBlocked() {}
	};
#endif
} // namespace signals

#endif // _INCLUDE_CS2LOGGING_SIGNALS_H_
