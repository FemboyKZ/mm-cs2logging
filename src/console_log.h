#ifndef _INCLUDE_CS2LOGGING_CONSOLE_LOG_H_
#define _INCLUDE_CS2LOGGING_CONSOLE_LOG_H_

#include "log_file.h"

#include <tier0/logging.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

class ConsoleLog final : public ILoggingListener
{
public:
	void Start(const std::filesystem::path &dir, int retentionDays, uint64_t maxBytes, bool captureStdout);
	void Stop();
	void SetFileHeader(const std::string &line);
	// For a signal handler or the exit: saves what is queued, up to 1 s. Returns a dup to close, or kNoFile.
	signal_safe::RawFile FlushForSignal();
	// Bypasses tier0, whose logging lock a stuck thread may hold.
	void Report(const std::string &text);
	// Never on the console.
	void LogToFile(const std::string &text);
	// Except this plugin's own lines.
	void SkipThisThread(bool on);

	void Log(const LoggingContext_t *pContext, const tchar *pMessage) override;

private:
	using Clock = std::chrono::steady_clock;

	struct Stream
	{
		const char *tag;
		std::string partial;
		Clock::time_point partialSince;
	};

	struct Held
	{
		Clock::time_point time;
		std::chrono::system_clock::time_point stamp;
		const char *tag; // null: written with its twin
		std::string text;
	};

	// A flush on the thread holding m_mutex must not touch the queue.
	struct Locked
	{
		explicit Locked(ConsoleLog &log);
		~Locked();

		ConsoleLog &log;
		std::unique_lock<std::mutex> lock;
	};

	void WriterLoop();
	bool FlushAsked() const;
	void CollectStdout(std::vector<std::string> &tier0Lines, bool final, std::string &batch);
	void SplitLines(Stream &stream, const std::string &data, Clock::time_point now, std::chrono::system_clock::time_point stamp);

	bool m_capturing = false;

	// Log() runs inside tier0's logging lock on any thread, so it only appends.
	std::mutex m_mutex;
	std::atomic<std::thread::id> m_owner {};
	bool m_collectTier0Lines = false;
	std::condition_variable m_wake;
	std::string m_pending;
	size_t m_droppedBytes = 0;
	bool m_atLineStart = true;
	LoggingChannelID_t m_lineChannel = 0;
	std::atomic<std::thread::id> m_skippedThread {};
	std::atomic<Clock::time_point> m_skipUntil {};
	bool m_stop = false;
	// A changed header line, until the writer takes it.
	std::string m_fileHeader;
	std::string m_reports;
	std::string m_tier0Line;
	std::vector<std::string> m_tier0Lines;
	std::atomic<unsigned> m_flushWanted {0};
	std::atomic<unsigned> m_flushDone {0};

	// Writer thread only.
	std::thread m_writer;
	LogFile m_file;
	Stream m_streams[2] = {{"stdout", {}, {}}, {"stderr", {}, {}}};
	std::deque<Held> m_held;

	// Copies by line hash, timed in m_seenOrder. A collision drops one stdout line.
	struct Seen
	{
		uint32_t unmatched = 0;
		uint32_t matched = 0;
	};

	std::unordered_map<size_t, Seen> m_seen;
	std::deque<std::pair<Clock::time_point, size_t>> m_seenOrder;
};

#endif // _INCLUDE_CS2LOGGING_CONSOLE_LOG_H_
