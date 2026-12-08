#include "signals.h"

#include <cstring>

#ifdef __linux__
#include <fcntl.h>
#include <initializer_list>
#include <pthread.h>
#include <unistd.h>
#else
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winternl.h>
#endif

namespace signals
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
		(void)!write(file, data, size);
	}

	void CloseRaw(RawFile file)
	{
		close(file);
	}

	bool ThreadFinished(std::thread &thread)
	{
		return !thread.joinable();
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

	bool Install(int sig, Handler handler, struct sigaction *previous)
	{
		struct sigaction action {};
		action.sa_sigaction = handler;
		action.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESTART;
		sigemptyset(&action.sa_mask);
		return sigaction(sig, &action, previous) == 0;
	}

	bool Restore(int sig, Handler handler, const struct sigaction &previous)
	{
		struct sigaction current;
		if (sigaction(sig, nullptr, &current) != 0 || !(current.sa_flags & SA_SIGINFO) || current.sa_sigaction != handler)
		{
			return false;
		}
		sigaction(sig, &previous, nullptr);
		return true;
	}

	StopSignalsBlocked::StopSignalsBlocked()
	{
		sigset_t stop;
		sigemptyset(&stop);
		for (int sig : {SIGTERM, SIGINT, SIGHUP, SIGQUIT})
		{
			sigaddset(&stop, sig);
		}
		pthread_sigmask(SIG_BLOCK, &stop, &m_previous);
	}

	StopSignalsBlocked::~StopSignalsBlocked()
	{
		pthread_sigmask(SIG_SETMASK, &m_previous, nullptr);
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
		DWORD written;
		(g_writeFile ? g_writeFile : &WriteFile)(file, data, static_cast<DWORD>(size), &written, nullptr);
	}

	void CloseRaw(RawFile file)
	{
		CloseHandle(file);
	}

	bool ThreadFinished(std::thread &thread)
	{
		return !thread.joinable() || WaitForSingleObject(thread.native_handle(), 0) == WAIT_OBJECT_0;
	}

	void ThreadName(unsigned long threadId, Text &out)
	{
		HANDLE thread = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, threadId);
		if (!thread || !g_queryThread)
		{
			return;
		}
		alignas(8) char buffer[sizeof(UNICODE_STRING) + 128];
		ULONG size = 0;
		const NTSTATUS status = g_queryThread(thread, kThreadNameInformation, buffer, sizeof(buffer), &size);
		CloseHandle(thread);
		if (status < 0)
		{
			return;
		}
		const auto *name = reinterpret_cast<const UNICODE_STRING *>(buffer);
		char ascii[64];
		size_t n = 0;
		for (size_t i = 0; i < name->Length / sizeof(wchar_t) && n + 1 < sizeof(ascii); i++)
		{
			const wchar_t c = name->Buffer[i];
			ascii[n++] = c >= 0x20 && c < 0x7f ? static_cast<char>(c) : '?';
		}
		ascii[n] = '\0';
		out.Add(ascii);
	}
#endif
} // namespace signals
