#include "signals.h"

#ifdef __linux__

#include <cstring>
#include <fcntl.h>
#include <initializer_list>
#include <pthread.h>
#include <unistd.h>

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
} // namespace signals

#endif // __linux__
