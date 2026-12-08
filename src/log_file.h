#ifndef _INCLUDE_CS2LOGGING_LOG_FILE_H_
#define _INCLUDE_CS2LOGGING_LOG_FILE_H_

#include "signals.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <string>

std::tm LocalTime(std::time_t t);

// One thread writes; Dup() may be called from any thread.
class LogFile
{
public:
	void Configure(const std::filesystem::path &dir, int retentionDays, uint64_t maxBytes);
	void Write(const std::string &text, const std::string &header);
	void Close();
	// Signal-safe. The caller closes it.
	signals::RawFile Dup() const;

private:
	bool DueToEnd() const;
	void Open();
	void Purge();
	void NoteWrite(size_t lost, int error);

	std::filesystem::path m_dir;
	int m_retentionDays = 0;
	uint64_t m_maxBytes = 0;
	FILE *m_file = nullptr;
	std::filesystem::path m_path;
	uint64_t m_bytes = 0;
	int m_day = -1;
	bool m_failing = false;
	size_t m_lostBytes = 0;
	std::atomic<signals::RawFile> m_raw {signals::kNoFile};
	// Close waits for these, or a dup could hit a reused descriptor.
	mutable std::atomic<int> m_dupping {0};
};

#endif // _INCLUDE_CS2LOGGING_LOG_FILE_H_
