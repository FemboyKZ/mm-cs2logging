#ifndef _INCLUDE_CS2LOGGING_STDOUT_CAPTURE_H_
#define _INCLUDE_CS2LOGGING_STDOUT_CAPTURE_H_

#include <cstddef>
#include <string>

// Copies what the process writes to fds 1 and 2 by hooking libc's write and writev. Linux only.
namespace stdout_capture
{
	bool Start(std::string &error);
	void Stop();

	void Drain(std::string &out, std::string &err, size_t &dropped);
} // namespace stdout_capture

#endif // _INCLUDE_CS2LOGGING_STDOUT_CAPTURE_H_
