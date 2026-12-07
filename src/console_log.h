#ifndef _INCLUDE_CS2LOGGING_CONSOLE_LOG_H_
#define _INCLUDE_CS2LOGGING_CONSOLE_LOG_H_

#include <tier0/logging.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

class ConsoleLog final : public ILoggingListener
{
public:
	void Start(const std::filesystem::path &dir, int retentionDays, uint64_t maxBytes, bool captureStdout);
	void Stop();
	void SetFileHeader(const std::string &line);
#ifdef __linux__
	// For a signal handler: has the writer save what is queued, for up to 1 s. Returns the file's descriptor or -1.
	int FlushForSignal();
#endif

	void Log(const LoggingContext_t *pContext, const tchar *pMessage) override;

private:
	struct Stream
	{
		const char *tag;
		std::string partial;
		double partialSince = 0.0;
	};

	struct Held
	{
		double time;
		std::string stamp;
		const char *tag;
		std::string text;
	};

	void WriterLoop();
	void CollectStdout(std::vector<std::string> &tier0Lines, bool final, std::string &batch);
	void SplitLines(Stream &stream, const std::string &data, double now, const std::string &stamp);
	void OpenFile();
	void NoteWrite(bool written, size_t bytes, int error);
	void PurgeOldFiles();

	std::filesystem::path m_dir;
	int m_retentionDays = 0;
	uint64_t m_maxBytes = 0;
	bool m_capturing = false;

	// Log() runs inside tier0's logging lock on any thread, so it only appends.
	std::mutex m_mutex;
	bool m_collectTier0Lines = false;
	std::condition_variable m_wake;
	std::string m_pending;
	bool m_atLineStart = true;
	bool m_stop = false;
	std::string m_fileHeader;
	std::string m_tier0Line;
	std::vector<std::string> m_tier0Lines;
	std::atomic<unsigned> m_flushWanted {0};
	std::atomic<unsigned> m_flushDone {0};
	std::atomic<int> m_fd {-1};

	// Writer thread only.
	std::thread m_writer;
	FILE *m_file = nullptr;
	std::filesystem::path m_filePath;
	uint64_t m_fileBytes = 0;
	int m_fileDay = -1;
	bool m_writeFailing = false;
	size_t m_lostBytes = 0;
	Stream m_streams[2] = {{"stdout", {}, 0.0}, {"stderr", {}, 0.0}};
	std::deque<Held> m_held;
	std::unordered_map<std::string, std::deque<double>> m_seen;
	std::deque<std::pair<double, std::string>> m_seenOrder;
};

#endif // _INCLUDE_CS2LOGGING_CONSOLE_LOG_H_
