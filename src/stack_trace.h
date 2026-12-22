#ifndef _INCLUDE_CS2LOGGING_STACK_TRACE_H_
#define _INCLUDE_CS2LOGGING_STACK_TRACE_H_

#include "signal_safe.h"

#ifdef __linux__
#include <pthread.h>
#endif

// Safe in a signal or exception handler: fixed buffers, no allocation, no locks. x86-64 only.
namespace stack_trace
{
	// One "  #0 libserver.so+0x1a2b3c" line per frame, from a ucontext_t, or a CONTEXT with RVAs on Windows.
	void Describe(const void *context, signal_safe::Text &out);

#ifdef _WIN32
	// Code outside modules to unwind through (RUNTIME_FUNCTIONs relative to start). Never removed, at most 8.
	void AddCode(const void *start, size_t size, const void *functions, int count, const char *name);
#endif

	struct Thread
	{
#ifdef _WIN32
		void *handle = nullptr;
		const void *teb = nullptr;
#else
		pthread_t id {};
		int signal = 0; // makes the thread trace itself
#endif
	};

	// For Sample. One thread at a time.
	Thread ThisThread();
	// False if the sample signal's handler was replaced, and may still be called.
	bool Close(Thread &thread);
	// Not for a signal handler. Takes no lock while the thread is suspended.
	void Sample(const Thread &thread, signal_safe::Text &out);
} // namespace stack_trace

#endif // _INCLUDE_CS2LOGGING_STACK_TRACE_H_
