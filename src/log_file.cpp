#include "log_file.h"

#include "local_time.h"
#include "utils/log.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <ctime>
#include <system_error>
#include <thread>
#include <tuple>
#include <vector>

#ifdef __linux__
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#else
#include <io.h>
#endif

namespace fs = std::filesystem;

namespace
{
	// A file ends at this share of the size cap, so a day of spam is in parts the cap can delete.
	constexpr uint64_t kFileParts = 8;

	// Fails if the file exists, and child processes don't inherit it.
#ifdef _WIN32
	constexpr const char *kCreate = "wbxN";
#else
	constexpr const char *kCreate = "wbxe";
#endif

	int DayKey(const std::tm &tm)
	{
		return tm.tm_year * 400 + tm.tm_yday;
	}
} // namespace

void LogFile::Configure(const fs::path &dir, int retentionDays, uint64_t maxBytes)
{
	m_dir = dir;
	m_retentionDays = retentionDays;
	m_maxBytes = maxBytes;
}

void LogFile::Write(const std::string &text, const std::string &header)
{
	if (m_file && DueToEnd())
	{
		Close();
	}
	// Also the retry after a file that could not be created.
	const bool opened = !m_file;
	int error = 0;
	if (opened)
	{
		Open();
		error = errno;
		if (!m_file)
		{
			NoteWrite(text.size(), error);
			return;
		}
		Purge();
	}
	std::string withHeader;
	if (opened)
	{
		withHeader = header + text;
	}
	const std::string &out = opened ? withHeader : text;
	const size_t count = std::fwrite(out.data(), 1, out.size(), m_file);
	error = errno;
	m_bytes += count;
	NoteWrite(out.size() - count, error);
	// Past RLIMIT_FSIZE: the next batch starts a new file.
	if (count < out.size() && error == EFBIG)
	{
		Close();
	}
}

void LogFile::Close()
{
	if (m_file)
	{
		m_raw.store(signal_safe::kNoFile);
		while (m_dupping.load() != 0)
		{
			std::this_thread::yield();
		}
		std::fclose(m_file);
		m_file = nullptr;
	}
}

signal_safe::RawFile LogFile::Dup() const
{
	m_dupping.fetch_add(1);
	const signal_safe::RawFile file = signal_safe::DupRaw(m_raw.load());
	m_dupping.fetch_sub(1);
	return file;
}

bool LogFile::DueToEnd() const
{
	if (DayKey(LocalTime(std::time(nullptr))) != m_day || (m_maxBytes && m_bytes >= m_maxBytes / kFileParts))
	{
		return true;
	}
#ifdef __linux__
	// Deleted from outside.
	struct stat st;
	if (fstat(fileno(m_file), &st) == 0 && st.st_nlink == 0)
	{
		return true;
	}
#endif
	return false;
}

void LogFile::Open()
{
	const std::tm tm = LocalTime(std::time(nullptr));
	char stem[64];
	std::strftime(stem, sizeof(stem), "console_%Y-%m-%d_%H-%M-%S", &tm);
	std::error_code ec;
	fs::create_directories(m_dir, ec);
	// A restart in the same second gets _1, _2, ...
	for (int n = 0; n < 1000; n++)
	{
		m_path = m_dir / (stem + (n ? "_" + std::to_string(n) : std::string()) + ".log");
		m_file = std::fopen(m_path.string().c_str(), kCreate);
		if (m_file || errno != EEXIST)
		{
			break;
		}
	}
#ifdef __linux__
	// On fd 1 or 2 (stdout/stderr closed) the stdout capture would copy every write back in.
	if (m_file && fileno(m_file) <= STDERR_FILENO)
	{
		const int moved = fcntl(fileno(m_file), F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
		std::fclose(m_file);
		m_file = moved >= 0 ? fdopen(moved, "wb") : nullptr;
		if (!m_file && moved >= 0)
		{
			close(moved);
		}
	}
#endif
	if (!m_file)
	{
		return;
	}
	m_day = DayKey(tm);
	m_bytes = 0;
	// Each batch is one write; a buffer would keep a failed write's data and save it once writing works again.
	std::setvbuf(m_file, nullptr, _IONBF, 0);
#ifdef __linux__
	m_raw.store(fileno(m_file));
#else
	m_raw.store(reinterpret_cast<signal_safe::RawFile>(_get_osfhandle(_fileno(m_file))));
#endif
}

void LogFile::NoteWrite(size_t lost, int error)
{
	if (lost)
	{
		m_lostBytes += lost;
		if (!m_failing)
		{
			m_failing = true;
			MMU_LOG_WARN("Could not save the console to %s: %s. Lines are dropped until it works again.\n", m_dir.string().c_str(),
						 std::strerror(error));
		}
		return;
	}
	if (m_failing)
	{
		m_failing = false;
		MMU_LOG_WARN("Saving the console again, %zu bytes were dropped.\n", m_lostBytes);
		m_lostBytes = 0;
	}
}

void LogFile::Purge()
{
	const auto cutoff = fs::file_time_type::clock::now() - std::chrono::hours(24 * m_retentionDays);
	std::vector<std::tuple<fs::file_time_type, fs::path, uintmax_t>> kept;
	// Not string(): on Windows it throws for a name outside the code page.
	const fs::path prefix = "console_";
	std::error_code ec;
	// increment(ec): operator++ throws.
	for (fs::directory_iterator it(m_dir, ec), end; !ec && it != end; it.increment(ec))
	{
		const fs::directory_entry &entry = *it;
		const fs::path name = entry.path().filename();
		if (name.native().rfind(prefix.native(), 0) != 0 || entry.path().extension() != ".log" || entry.path() == m_path)
		{
			continue;
		}
		std::error_code ec2;
		if (!entry.is_regular_file(ec2))
		{
			continue;
		}
		const auto written = entry.last_write_time(ec2);
		if (ec2)
		{
			continue;
		}
		if (m_retentionDays > 0 && written < cutoff)
		{
			fs::remove(entry.path(), ec2);
			continue;
		}
		const uintmax_t size = entry.file_size(ec2);
		kept.emplace_back(written, entry.path(), ec2 ? 0 : size);
	}
	if (!m_maxBytes)
	{
		return;
	}

	// By last write: names repeat out of order in a DST hour.
	std::sort(kept.begin(), kept.end());
	uintmax_t total = 0;
	for (const auto &file : kept)
	{
		total += std::get<2>(file);
	}
	// The open file may still grow to its share of the cap.
	for (const auto &file : kept)
	{
		if (total <= m_maxBytes - m_maxBytes / kFileParts)
		{
			break;
		}
		std::error_code ec2;
		if (fs::remove(std::get<1>(file), ec2))
		{
			total -= std::get<2>(file);
		}
	}
}
