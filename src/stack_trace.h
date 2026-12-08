#ifndef _INCLUDE_CS2LOGGING_STACK_TRACE_H_
#define _INCLUDE_CS2LOGGING_STACK_TRACE_H_

#include "signals.h"

#ifdef __linux__
// Safe in a signal handler: fixed buffers, no allocation, no locks. x86-64 only.
namespace stack_trace
{
	// One "  #0 libserver.so+0x1a2b3c" line per frame of the interrupted thread.
	void Describe(const void *ucontext, signals::Text &out);
} // namespace stack_trace
#endif

#endif // _INCLUDE_CS2LOGGING_STACK_TRACE_H_
