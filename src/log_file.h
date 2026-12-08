#ifndef _INCLUDE_CS2LOGGING_LOG_FILE_H_
#define _INCLUDE_CS2LOGGING_LOG_FILE_H_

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
#ifdef __linux__
	// Signal-safe. The caller closes it.
	int Dup() const;
#endif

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
#ifdef __linux__
	std::atomic<int> m_fd {-1};
#endif
};

#endif // _INCLUDE_CS2LOGGING_LOG_FILE_H_
