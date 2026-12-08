#include "console_log.h"

#include "secrets.h"
#include "stdout_capture.h"
#include "utils/log.h"

#include <tier0/utlstring.h>
#include <tier0/utlvector.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <ctime>
#include <system_error>

#ifdef __linux__
#include <pthread.h>
#include <time.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace
{
	constexpr auto kDrainInterval = std::chrono::milliseconds(100);
	// The engine's stdout echo of a tier0 line lags, a lot when stdout is buffered.
	constexpr double kHoldSeconds = 0.5;
	constexpr double kSeenSeconds = 60.0;
	constexpr size_t kSeenMax = 50000;
	constexpr double kPartialSeconds = 2.0;
	// A file ends at this share of the size cap, so a day of spam is in parts the cap can delete.
	constexpr uint64_t kFileParts = 8;

	double Now()
	{
		return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
	}

	std::tm LocalTime(std::time_t t)
	{
		std::tm tm {};
#ifdef _WIN32
		localtime_s(&tm, &t);
#else
		localtime_r(&t, &tm);
#endif
		return tm;
	}

	int DayKey(const std::tm &tm)
	{
		return tm.tm_year * 400 + tm.tm_yday;
	}

	std::string HeaderLine(const std::string &header)
	{
		return header.empty() ? std::string() : "---- " + header + " ----\n";
	}

	std::string Timestamp()
	{
		using namespace std::chrono;
		const auto now = system_clock::now();
		const std::tm tm = LocalTime(system_clock::to_time_t(now));
		char date[32];
		std::strftime(date, sizeof(date), "%Y-%m-%d %H:%M:%S", &tm);
		char out[48];
		std::snprintf(out, sizeof(out), "[%s.%03d] ", date, static_cast<int>(duration_cast<milliseconds>(now.time_since_epoch()).count() % 1000));
		return out;
	}

	const char *SeverityTag(LoggingSeverity_t severity)
	{
		switch (severity)
		{
			case LS_WARNING:
				return "(warning) ";
			case LS_ASSERT:
				return "(assert) ";
			case LS_ERROR:
				return "(error) ";
			default:
				return "";
		}
	}
} // namespace

void ConsoleLog::Start(const fs::path &dir, int retentionDays, uint64_t maxBytes, bool captureStdout)
{
	m_dir = dir;
	m_retentionDays = retentionDays;
	m_maxBytes = maxBytes;
	m_capturing = captureStdout;
	m_collectTier0Lines = captureStdout;

	// A failure is reported, and the file retried, by the writer's first batch.
	OpenFile();
	PurgeOldFiles();

	// Before reading the history, so a line logged in between shows twice rather than never.
	LoggingSystem_RegisterLoggingListener(this);

	CUtlVector<CUtlString, int, CUtlVectorMemory_Growable<CUtlString, int, 0>> history;
	LoggingSystem_GetLogCapture(&history, false);

	std::string head = "---- console before cs2logging loaded, " + std::to_string(history.Count()) + " lines (the engine keeps up to "
					   + std::to_string(LoggingSystem_GetMaxLogCaptureLines()) + ") ----\n";
	for (int i = 0; i < history.Count(); i++)
	{
		const char *line = history[i].Get();
		head += line;
		if (!*line || line[std::strlen(line) - 1] != '\n')
		{
			head += '\n';
		}
	}
	head += "---- live ----\n";

	{
		std::lock_guard<std::mutex> lock(m_mutex);
		m_pending.insert(0, HeaderLine(m_fileHeader) + head);
		m_stop = false;
	}

	// After the listener, so every tier0 line the engine also prints to stdout has its match.
	std::string error;
	if (m_capturing && !stdout_capture::Start(error))
	{
		m_capturing = false;
		{
			std::lock_guard<std::mutex> lock(m_mutex);
			m_collectTier0Lines = false;
			m_tier0Line.clear();
			m_tier0Lines.clear();
		}
		MMU_LOG_WARN("Not capturing stdout/stderr, only the engine's console is saved: %s.\n", error.c_str());
	}
	m_writer = std::thread(&ConsoleLog::WriterLoop, this);
}

void ConsoleLog::Stop()
{
	if (!m_writer.joinable())
	{
		return;
	}

	LoggingSystem_UnregisterLoggingListener(this);
	if (m_capturing)
	{
		stdout_capture::Stop();
	}
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		m_stop = true;
	}
	m_wake.notify_one();
	m_writer.join();

	if (m_file)
	{
		m_fd.store(-1);
		std::fclose(m_file);
		m_file = nullptr;
	}
}

#ifdef __linux__
// No allocation and no blocking lock: the crashed thread may hold any of them.
int ConsoleLog::FlushForSignal()
{
	if (!pthread_equal(pthread_self(), m_writer.native_handle()))
	{
		const unsigned wanted = m_flushWanted.fetch_add(1) + 1;
		for (int i = 0; i < 200 && static_cast<int>(m_flushDone.load() - wanted) < 0; i++)
		{
			const timespec delay {0, 5'000'000};
			nanosleep(&delay, nullptr);
		}
		if (static_cast<int>(m_flushDone.load() - wanted) >= 0)
		{
			return m_fd.load();
		}
	}

	// The writer is this thread, or stuck.
	const int fd = m_fd.load();
	if (fd >= 0 && m_mutex.try_lock())
	{
		int target = fd;
		secrets::Redact(
			m_pending.data(), m_pending.size(),
			[](void *context, const char *data, size_t size) { (void)!write(*static_cast<int *>(context), data, size); }, &target);
		m_pending.clear();
		m_mutex.unlock();
	}
	return fd;
}
#endif

// Never logs: anything logged from here comes straight back.
void ConsoleLog::Log(const LoggingContext_t *pContext, const tchar *pMessage)
{
	const bool validChannel = pContext->m_ChannelID >= 0 && pContext->m_ChannelID < LoggingSystem_GetChannelCount();
	const char *channel = validChannel ? LoggingSystem_GetChannel(pContext->m_ChannelID)->m_Name : "";
	std::string stamp;

	std::lock_guard<std::mutex> lock(m_mutex);
	for (const char *p = pMessage; *p;)
	{
		if (m_atLineStart)
		{
			if (stamp.empty())
			{
				stamp = Timestamp();
			}
			m_pending += stamp;
			if (*channel)
			{
				m_pending += '[';
				m_pending += channel;
				m_pending += "] ";
			}
			m_pending += SeverityTag(pContext->m_Severity);
		}

		const char *newline = std::strchr(p, '\n');
		const char *end = newline ? newline + 1 : p + std::strlen(p);
		m_pending.append(p, end);
		m_atLineStart = newline != nullptr;

		if (m_collectTier0Lines)
		{
			m_tier0Line.append(p, newline ? newline : end);
			if (newline)
			{
				if (!m_tier0Line.empty() && m_tier0Line.back() == '\r')
				{
					m_tier0Line.pop_back();
				}
				m_tier0Lines.push_back(std::move(m_tier0Line));
				m_tier0Line.clear();
			}
		}
		p = end;
	}
	m_wake.notify_one();
}

void ConsoleLog::SetFileHeader(const std::string &line)
{
	std::lock_guard<std::mutex> lock(m_mutex);
	m_fileHeader = line;
}

void ConsoleLog::WriterLoop()
{
	std::string batch;
	std::vector<std::string> tier0Lines;
	for (;;)
	{
		bool stop;
		unsigned flushWanted;
		{
			std::unique_lock<std::mutex> lock(m_mutex);
			// Neither the hooks nor a signal handler can wake this thread, so it polls.
			m_wake.wait_for(lock, kDrainInterval,
							[this] { return m_stop || (!m_capturing && !m_pending.empty()) || m_flushWanted.load() != m_flushDone.load(); });
			batch.swap(m_pending);
			tier0Lines.swap(m_tier0Lines);
			stop = m_stop;
			flushWanted = m_flushWanted.load();
		}

		if (m_capturing)
		{
			CollectStdout(tier0Lines, stop || flushWanted != m_flushDone.load(), batch);
		}
		tier0Lines.clear();

		if (!batch.empty())
		{
			if (m_file && (DayKey(LocalTime(std::time(nullptr))) != m_fileDay || (m_maxBytes && m_fileBytes >= m_maxBytes / kFileParts)))
			{
				m_fd.store(-1);
				std::fclose(m_file);
				m_file = nullptr;
			}
			// Also the retry after a file that could not be created.
			int error = 0;
			if (!m_file)
			{
				OpenFile();
				error = errno;
				if (m_file)
				{
					std::string header;
					{
						std::lock_guard<std::mutex> lock(m_mutex);
						header = HeaderLine(m_fileHeader);
					}
					m_fileBytes += std::fwrite(header.data(), 1, header.size(), m_file);
					PurgeOldFiles();
				}
			}
			// One tier0 message is never split across batches, so the startup command line is redacted whole.
			secrets::Redact(batch);
			bool written = false;
			if (m_file)
			{
				const size_t count = std::fwrite(batch.data(), 1, batch.size(), m_file);
				error = errno;
				m_fileBytes += count;
				written = count == batch.size();
			}
			NoteWrite(written, batch.size(), error);
			batch.clear();
		}
		m_flushDone.store(flushWanted);

		if (stop)
		{
			return;
		}
	}
}

// Stdout lines matching a recent tier0 line are the engine's echo and are dropped.
void ConsoleLog::CollectStdout(std::vector<std::string> &tier0Lines, bool final, std::string &batch)
{
	const double now = Now();
	for (std::string &line : tier0Lines)
	{
		m_seen[line].push_back(now);
		m_seenOrder.emplace_back(now, std::move(line));
	}

	std::string out, err;
	size_t dropped = 0;
	stdout_capture::Drain(out, err, dropped);
	const std::string stamp = Timestamp();
	SplitLines(m_streams[0], out, now, stamp);
	SplitLines(m_streams[1], err, now, stamp);
	for (Stream &stream : m_streams)
	{
		if (!stream.partial.empty() && (final || now - stream.partialSince >= kPartialSeconds))
		{
			m_held.push_back({now, stamp, stream.tag, std::move(stream.partial)});
			stream.partial.clear();
		}
	}

	while (!m_held.empty() && (final || now - m_held.front().time >= kHoldSeconds))
	{
		Held &held = m_held.front();
		auto seen = m_seen.find(held.text);
		if (seen != m_seen.end())
		{
			seen->second.pop_front();
			if (seen->second.empty())
			{
				m_seen.erase(seen);
			}
		}
		else
		{
			batch += held.stamp;
			batch += '[';
			batch += held.tag;
			batch += "] ";
			batch += held.text;
			batch += '\n';
		}
		m_held.pop_front();
	}

	if (dropped)
	{
		batch += stamp + "[cs2logging] " + std::to_string(dropped) + " bytes written to stdout/stderr could not be saved\n";
	}

	// A copy already matched leaves its time behind in m_seenOrder, so only the front time of its line is removed.
	while (!m_seenOrder.empty() && (now - m_seenOrder.front().first > kSeenSeconds || m_seenOrder.size() > kSeenMax))
	{
		auto seen = m_seen.find(m_seenOrder.front().second);
		if (seen != m_seen.end() && seen->second.front() == m_seenOrder.front().first)
		{
			seen->second.pop_front();
			if (seen->second.empty())
			{
				m_seen.erase(seen);
			}
		}
		m_seenOrder.pop_front();
	}
}

void ConsoleLog::SplitLines(Stream &stream, const std::string &data, double now, const std::string &stamp)
{
	for (size_t pos = 0; pos < data.size();)
	{
		const size_t newline = data.find('\n', pos);
		const size_t end = newline == std::string::npos ? data.size() : newline;
		if (stream.partial.empty())
		{
			stream.partialSince = now;
		}
		stream.partial.append(data, pos, end - pos);
		if (newline == std::string::npos)
		{
			break;
		}
		if (!stream.partial.empty() && stream.partial.back() == '\r')
		{
			stream.partial.pop_back();
		}
		m_held.push_back({now, stamp, stream.tag, std::move(stream.partial)});
		stream.partial.clear();
		pos = newline + 1;
	}
}

void ConsoleLog::OpenFile()
{
	const std::tm tm = LocalTime(std::time(nullptr));
	char name[64];
	std::strftime(name, sizeof(name), "console_%Y-%m-%d_%H-%M-%S.log", &tm);
	std::error_code ec;
	fs::create_directories(m_dir, ec);
	m_filePath = m_dir / name;
	m_file = std::fopen(m_filePath.string().c_str(), "ab");
	m_fileDay = DayKey(tm);
	// A restart in the same second appends.
	const uintmax_t size = m_file ? fs::file_size(m_filePath, ec) : 0;
	m_fileBytes = m_file && !ec ? size : 0;
	m_fd.store(m_file ? fileno(m_file) : -1);
	// Each batch is one write; a buffer would keep a failed write's data and save it once writing works again.
	if (m_file)
	{
		std::setvbuf(m_file, nullptr, _IONBF, 0);
	}
}

void ConsoleLog::NoteWrite(bool written, size_t bytes, int error)
{
	if (!written)
	{
		m_lostBytes += bytes;
		if (!m_writeFailing)
		{
			m_writeFailing = true;
			MMU_LOG_WARN("Could not save the console to %s: %s. Lines are dropped until it works again.\n", m_dir.string().c_str(),
						 std::strerror(error));
		}
		return;
	}
	if (m_writeFailing)
	{
		m_writeFailing = false;
		MMU_LOG_WARN("Saving the console again, %zu bytes were dropped.\n", m_lostBytes);
		m_lostBytes = 0;
	}
}

void ConsoleLog::PurgeOldFiles()
{
	const auto cutoff = fs::file_time_type::clock::now() - std::chrono::hours(24 * m_retentionDays);
	std::vector<std::pair<fs::path, uintmax_t>> kept;
	std::error_code ec;
	for (const auto &entry : fs::directory_iterator(m_dir, ec))
	{
		const std::string name = entry.path().filename().string();
		if (name.rfind("console_", 0) != 0 || entry.path().extension() != ".log" || entry.path() == m_filePath)
		{
			continue;
		}
		std::error_code ec2;
		if (!entry.is_regular_file(ec2))
		{
			continue;
		}
		if (m_retentionDays > 0 && entry.last_write_time(ec2) < cutoff && !ec2)
		{
			fs::remove(entry.path(), ec2);
			continue;
		}
		const uintmax_t size = entry.file_size(ec2);
		kept.emplace_back(entry.path(), ec2 ? 0 : size);
	}
	if (!m_maxBytes)
	{
		return;
	}

	// The names hold the date and time, so name order is age order.
	std::sort(kept.begin(), kept.end());
	uintmax_t total = 0;
	for (const auto &file : kept)
	{
		total += file.second;
	}
	// The open file may still grow to its share of the cap.
	for (const auto &file : kept)
	{
		if (total <= m_maxBytes - m_maxBytes / kFileParts)
		{
			break;
		}
		std::error_code ec2;
		if (fs::remove(file.first, ec2))
		{
			total -= file.second;
		}
	}
}
