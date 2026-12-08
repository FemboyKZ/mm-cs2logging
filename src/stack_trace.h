#ifndef _INCLUDE_CS2LOGGING_STACK_TRACE_H_
#define _INCLUDE_CS2LOGGING_STACK_TRACE_H_

#include "signals.h"

// Safe in a signal or exception handler: fixed buffers, no allocation, no locks. x86-64 only.
namespace stack_trace
{
	// One "  #0 libserver.so+0x1a2b3c" line per frame, from a ucontext_t, or a CONTEXT with RVAs on Windows.
	void Describe(const void *context, signals::Text &out);

#ifdef _WIN32
	// Code outside modules to unwind through (RUNTIME_FUNCTIONs relative to start). Never removed, at most 8.
	void AddCode(const void *start, size_t size, const void *functions, int count, const char *name);

	struct Thread
	{
		void *handle = nullptr;
		const void *teb = nullptr;
	};

	Thread ThisThread();
	void Close(Thread &thread);
	// Takes no lock while the thread is suspended.
	void Sample(const Thread &thread, signals::Text &out);
#endif
} // namespace stack_trace

#endif // _INCLUDE_CS2LOGGING_STACK_TRACE_H_
