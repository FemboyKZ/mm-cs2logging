#include "signal_safe.h"

#include <cstring>

#ifdef __linux__
#include <cerrno>
#include <fcntl.h>
#include <sys/syscall.h>
#include <unistd.h>
#else
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winternl.h>
#endif

namespace signal_safe
{
	void Text::Add(const char *s)
	{
		while (*s && length + 1 < size)
		{
			data[length++] = *s++;
		}
		data[length] = '\0';
	}

	void Text::Dec(long long value)
	{
		char text[24];
		int n = sizeof(text) - 1;
		text[n] = '\0';
		unsigned long long v = value < 0 ? 0ull - static_cast<unsigned long long>(value) : static_cast<unsigned long long>(value);
		do
		{
			text[--n] = static_cast<char>('0' + v % 10);
			v /= 10;
		} while (v);
		if (value < 0)
		{
			text[--n] = '-';
		}
		Add(text + n);
	}

	void Text::Hex(unsigned long long value)
	{
		char text[17];
		int n = sizeof(text) - 1;
		text[n] = '\0';
		do
		{
			text[--n] = "0123456789abcdef"[value & 15];
			value >>= 4;
		} while (value);
		Add(text + n);
	}

#ifdef __linux__
	RawFile DupRaw(RawFile file)
	{
		return file >= 0 ? dup(file) : -1;
	}

	void WriteRaw(RawFile file, const char *data, size_t size)
	{
		while (size)
		{
			const long n = syscall(SYS_write, file, data, size);
			if (n < 0 && errno == EINTR)
			{
				continue;
			}
			if (n <= 0)
			{
				return;
			}
			data += n;
			size -= static_cast<size_t>(n);
		}
	}

	void CloseRaw(RawFile file)
	{
		close(file);
	}

	RawFile StdErr()
	{
		return STDERR_FILENO;
	}

	bool ThreadFinished(std::thread &thread)
	{
		return !thread.joinable();
	}

	unsigned long CurrentThread()
	{
		return static_cast<unsigned long>(syscall(SYS_gettid));
	}

	void ProcessName(int pid, Text &out)
	{
		char pathData[40];
		Text path {pathData, sizeof(pathData)};
		path.Add("/proc/");
		path.Dec(pid);
		path.Add("/comm");
		const int fd = open(pathData, O_RDONLY | O_CLOEXEC);
		if (fd < 0)
		{
			out.Add("?");
			return;
		}
		char name[64];
		const ssize_t n = read(fd, name, sizeof(name) - 1);
		close(fd);
		name[n > 0 ? n : 0] = '\0';
		if (char *newline = std::strchr(name, '\n'))
		{
			*newline = '\0';
		}
		out.Add(name);
	}
#else
	namespace
	{
		using QueryThread = NTSTATUS(NTAPI *)(HANDLE, ULONG, PVOID, ULONG, PULONG);
		// At load: a crash handler may run under the loader lock.
		const auto g_queryThread = reinterpret_cast<QueryThread>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationThread"));
		// kernel32's WriteFile goes through a slot the stdout capture patches.
		const auto g_writeFile = reinterpret_cast<decltype(&WriteFile)>(GetProcAddress(GetModuleHandleW(L"kernelbase.dll"), "WriteFile"));
		constexpr ULONG kThreadNameInformation = 38;
	} // namespace

	RawFile DupRaw(RawFile file)
	{
		HANDLE copy = nullptr;
		if (!file || !DuplicateHandle(GetCurrentProcess(), file, GetCurrentProcess(), &copy, 0, FALSE, DUPLICATE_SAME_ACCESS))
		{
			return nullptr;
		}
		return copy;
	}

	void WriteRaw(RawFile file, const char *data, size_t size)
	{
		const auto write = g_writeFile ? g_writeFile : &WriteFile;
		while (size)
		{
			DWORD written = 0;
			if (!write(file, data, static_cast<DWORD>(size), &written, nullptr) || written == 0)
			{
				return;
			}
			data += written;
			size -= written;
		}
	}

	void CloseRaw(RawFile file)
	{
		CloseHandle(file);
	}

	RawFile StdErr()
	{
		const HANDLE err = GetStdHandle(STD_ERROR_HANDLE);
		return err == INVALID_HANDLE_VALUE ? kNoFile : err;
	}

	void Text::AddWide(const wchar_t *s, size_t count)
	{
		for (size_t i = 0; i < count && length + 1 < size; i++)
		{
			data[length++] = s[i] >= 0x20 && s[i] < 0x7f ? static_cast<char>(s[i]) : '?';
		}
		data[length] = '\0';
	}

	bool ThreadFinished(std::thread &thread)
	{
		return !thread.joinable() || WaitForSingleObject(thread.native_handle(), 0) == WAIT_OBJECT_0;
	}

	unsigned long CurrentThread()
	{
		return GetCurrentThreadId();
	}

	void ThreadName(unsigned long threadId, Text &out)
	{
		if (!g_queryThread)
		{
			return;
		}
		HANDLE thread = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, threadId);
		if (!thread)
		{
			return;
		}
		// A longer name fails the query whole.
		alignas(8) char buffer[sizeof(UNICODE_STRING) + 1024];
		ULONG size = 0;
		const NTSTATUS status = g_queryThread(thread, kThreadNameInformation, buffer, sizeof(buffer), &size);
		CloseHandle(thread);
		if (status < 0)
		{
			return;
		}
		const auto *name = reinterpret_cast<const UNICODE_STRING *>(buffer);
		out.AddWide(name->Buffer, name->Length / sizeof(wchar_t));
	}
#endif
} // namespace signal_safe
