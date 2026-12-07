#ifndef _INCLUDE_CS2LOGGING_STACK_TRACE_H_
#define _INCLUDE_CS2LOGGING_STACK_TRACE_H_

#include <cstddef>
#include <cstdint>

// Safe in a signal handler: fixed buffers, no allocation, no locks. Linux x86-64 only.
namespace stack_trace
{
	struct Text
	{
		char *data;
		size_t size;
		size_t length = 0;

		void Add(const char *s);
		void Dec(long long value);
		void Hex(unsigned long long value);
	};

	// One "  #0 libserver.so+0x1a2b3c" line per frame of the interrupted thread.
	void Describe(const void *ucontext, Text &out);
	// /proc/<pid>/comm; a thread id works too.
	void ProcessName(int pid, Text &out);
} // namespace stack_trace

#endif // _INCLUDE_CS2LOGGING_STACK_TRACE_H_
