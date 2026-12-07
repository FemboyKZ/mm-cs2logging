#include "console_log.h"

#include "utils/log.h"

#include <tier0/utlstring.h>
#include <tier0/utlvector.h>

#include <chrono>
#include <cstring>
#include <ctime>
#include <system_error>

namespace fs = std::filesystem;

namespace
{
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

void ConsoleLog::Start(const fs::path &dir, int retentionDays)
{
	m_dir = dir;
	m_retentionDays = retentionDays;

	std::error_code ec;
	fs::create_directories(m_dir, ec);
	PurgeOldFiles();
	OpenFile();
	if (!m_file)
	{
		MMU_LOG_WARN("Could not create a log file in %s, the console is not saved.\n", m_dir.string().c_str());
	}

	// Before reading the history, so a line logged in between shows twice rather than never.
	LoggingSystem_RegisterLoggingListener(this);

	// The engine keeps the console since its own start, up to a line limit.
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
		m_pending.insert(0, head);
		m_stop = false;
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
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		m_stop = true;
	}
	m_wake.notify_one();
	m_writer.join();

	if (m_file)
	{
		std::fclose(m_file);
		m_file = nullptr;
	}
}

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
		p = end;
	}
	m_wake.notify_one();
}

void ConsoleLog::WriterLoop()
{
	std::string batch;
	for (;;)
	{
		bool stop;
		{
			std::unique_lock<std::mutex> lock(m_mutex);
			m_wake.wait(lock, [this] { return m_stop || !m_pending.empty(); });
			batch.swap(m_pending);
			stop = m_stop;
		}

		if (!batch.empty())
		{
			if (DayKey(LocalTime(std::time(nullptr))) != m_fileDay)
			{
				if (m_file)
				{
					std::fclose(m_file);
				}
				OpenFile();
				PurgeOldFiles();
				if (!m_file)
				{
					MMU_LOG_WARN("Could not create a new log file in %s, the console is not saved until tomorrow.\n", m_dir.string().c_str());
				}
			}
			if (m_file)
			{
				std::fwrite(batch.data(), 1, batch.size(), m_file);
				std::fflush(m_file);
			}
			batch.clear();
		}

		if (stop)
		{
			return;
		}
	}
}

void ConsoleLog::OpenFile()
{
	const std::tm tm = LocalTime(std::time(nullptr));
	char name[64];
	std::strftime(name, sizeof(name), "console_%Y-%m-%d_%H-%M-%S.log", &tm);
	m_file = std::fopen((m_dir / name).string().c_str(), "ab");
	m_fileDay = DayKey(tm);
}

void ConsoleLog::PurgeOldFiles()
{
	if (m_retentionDays <= 0)
	{
		return;
	}

	const auto cutoff = fs::file_time_type::clock::now() - std::chrono::hours(24 * m_retentionDays);
	std::error_code ec;
	for (const auto &entry : fs::directory_iterator(m_dir, ec))
	{
		const std::string name = entry.path().filename().string();
		if (name.rfind("console_", 0) != 0 || entry.path().extension() != ".log")
		{
			continue;
		}
		std::error_code ec2;
		if (entry.is_regular_file(ec2) && entry.last_write_time(ec2) < cutoff && !ec2)
		{
			fs::remove(entry.path(), ec2);
		}
	}
}
