#ifndef _INCLUDE_CS2LOGGING_HANG_WATCH_H_
#define _INCLUDE_CS2LOGGING_HANG_WATCH_H_

#include <khook.hpp>

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>

// Logs a main thread that runs no frame for a while, with its stack on Linux.
class HangWatch
{
public:
	void Start(int seconds);
	void Stop();

	// The engine runs Steam's callbacks from its main loop, also while hibernating when GameFrame stops.
	KHook::Return<void> OnRunCallbacks();

private:
	void Loop();

	KHook::Function<void> *m_hook = nullptr;
	std::thread m_thread;
	std::mutex m_mutex;
	std::condition_variable m_wake;
	bool m_stop = false;
	int m_seconds = 0;
	std::atomic<long long> m_lastFrame {0};
	std::atomic<long long> m_lastStall {0};
};

#endif // _INCLUDE_CS2LOGGING_HANG_WATCH_H_
