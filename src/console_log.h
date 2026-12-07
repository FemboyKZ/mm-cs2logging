#ifndef _INCLUDE_CS2LOGGING_CONSOLE_LOG_H_
#define _INCLUDE_CS2LOGGING_CONSOLE_LOG_H_

#include <tier0/logging.h>

#include <condition_variable>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>

// Every console line, from all channels, written to dated files from a thread of its own.
class ConsoleLog final : public ILoggingListener
{
public:
	// retentionDays 0 keeps every file.
	void Start(const std::filesystem::path &dir, int retentionDays);
	void Stop();

	void Log(const LoggingContext_t *pContext, const tchar *pMessage) override;

private:
	void WriterLoop();
	void OpenFile();
	void PurgeOldFiles();

	std::filesystem::path m_dir;
	int m_retentionDays = 0;

	// Called inside tier0's logging lock from any thread, so Log() only appends here.
	std::mutex m_mutex;
	std::condition_variable m_wake;
	std::string m_pending;
	bool m_atLineStart = true;
	bool m_stop = false;

	std::thread m_writer;
	FILE *m_file = nullptr;
	int m_fileDay = -1;
};

#endif // _INCLUDE_CS2LOGGING_CONSOLE_LOG_H_
