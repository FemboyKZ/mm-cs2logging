#include "signals.h"

#ifdef __linux__
#include <dlfcn.h>
#include <initializer_list>
#include <pthread.h>
#endif

namespace signals
{
#ifdef __linux__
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

	void BlockFileSizeSignal()
	{
		sigset_t xfsz;
		sigemptyset(&xfsz);
		sigaddset(&xfsz, SIGXFSZ);
		pthread_sigmask(SIG_BLOCK, &xfsz, nullptr);
	}

	void KeepLoaded()
	{
		Dl_info info;
		if (dladdr(reinterpret_cast<void *>(&KeepLoaded), &info) && info.dli_fname)
		{
			dlopen(info.dli_fname, RTLD_NOW | RTLD_NOLOAD | RTLD_NODELETE);
		}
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
#endif
} // namespace signals
