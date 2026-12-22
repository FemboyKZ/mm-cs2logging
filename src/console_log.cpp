#include "console_log.h"

#include "local_time.h"
#include "secrets.h"
#include "signals.h"
#include "stdout_capture.h"
#include "utils/log.h"

#include <tier0/utlstring.h>
#include <tier0/utlvector.h>

#include <cstring>
#include <ctime>

namespace fs = std::filesystem;

namespace
{
	constexpr auto kDrainInterval = std::chrono::milliseconds(100);
	// The engine's stdout echo of a tier0 line lags, a lot when stdout is buffered.
	constexpr auto kHold = std::chrono::milliseconds(500);
	constexpr auto kSeen = std::chrono::seconds(60);
	constexpr size_t kSeenMax = 50000;
	constexpr auto kPartial = std::chrono::seconds(2);
	constexpr size_t kMaxPending = 32 << 20;
	// Held lines searched for a twin: all of them would take minutes in a flood.
	constexpr size_t kTwinReach = 256;
	// An rcon reply that never ends must not silence the main thread.
	constexpr auto kMaxSkip = std::chrono::seconds(10);
	// tier0 cuts longer messages here, newline included.
	constexpr size_t kTier0Cut = 2047;

	std::string HeaderLine(const std::string &header)
	{
		return header.empty() ? std::string() : "---- " + header + " ----\n";
	}

	std::string Timestamp(std::chrono::system_clock::time_point time)
	{
		using namespace std::chrono;
		const std::tm tm = LocalTime(system_clock::to_time_t(time));
		char date[32];
		std::strftime(date, sizeof(date), "%Y-%m-%d %H:%M:%S", &tm);
		char out[48];
		std::snprintf(out, sizeof(out), "[%s.%03d] ", date, static_cast<int>(duration_cast<milliseconds>(time.time_since_epoch()).count() % 1000));
		return out;
	}

	std::string OwnLine(const char *severity, const std::string &text)
	{
		return std::string("[") + mmu::log::Tag() + "] [" + severity + "] " + text;
	}

	// File only: on the console it would repeat every batch while saving lags.
	void AddNote(std::string &batch, std::chrono::system_clock::time_point time, const std::string &text)
	{
		batch += Timestamp(time) + OwnLine("WARN", text);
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

ConsoleLog::Locked::Locked(ConsoleLog &log) : log(log), lock(log.m_mutex)
{
	log.m_owner.store(std::this_thread::get_id());
}

ConsoleLog::Locked::~Locked()
{
	log.m_owner.store(std::thread::id());
}

void ConsoleLog::Start(const fs::path &dir, int retentionDays, uint64_t maxBytes, bool captureStdout)
{
	m_file.Configure(dir, retentionDays, maxBytes);
	m_capturing = captureStdout;
	m_collectTier0Lines = captureStdout;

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
		Locked locked(*this);
		m_pending.insert(0, head);
	}

	// After the listener, so every tier0 line the engine also prints to stdout has its match.
	std::string error;
	if (m_capturing && !stdout_capture::Start(error))
	{
		m_capturing = false;
		{
			Locked locked(*this);
			m_collectTier0Lines = false;
			m_tier0Line.clear();
			m_tier0Lines.clear();
		}
		MMU_LOG_WARN("Not capturing stdout/stderr, only the engine's console is saved: %s.\n", error.c_str());
	}
	signals::StopSignalsBlocked blocked;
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
		Locked locked(*this);
		m_stop = true;
	}
	m_wake.notify_one();
	m_writer.join();
	m_file.Close();
}

// No allocation and no blocking lock: the crashed thread may hold any of them.
signal_safe::RawFile ConsoleLog::FlushForSignal()
{
	// Interrupted inside Log: the writer can't take the queue, and this thread must not touch it.
	if (m_owner.load() == std::this_thread::get_id())
	{
		return m_file.Dup();
	}
	if (std::this_thread::get_id() != m_writer.get_id())
	{
		const unsigned wanted = m_flushWanted.fetch_add(1) + 1;
		// At the process exit the writer may die during the wait.
		for (int i = 0; i < 200 && static_cast<int>(m_flushDone.load() - wanted) < 0 && !signal_safe::ThreadFinished(m_writer); i++)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		}
		if (static_cast<int>(m_flushDone.load() - wanted) >= 0)
		{
			return m_file.Dup();
		}
	}

	// The writer is this thread, stuck or gone.
	const signal_safe::RawFile file = m_file.Dup();
	if (file == signal_safe::kNoFile)
	{
		return file;
	}
	// A writer killed holding the lock keeps it: once it is gone, the queue is read without it.
	const bool gone = signal_safe::ThreadFinished(m_writer);
	bool locked = m_mutex.try_lock();
	for (int i = 0; !locked && gone && i < 10; i++)
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
		locked = m_mutex.try_lock();
	}
	if (locked || gone)
	{
		signal_safe::RawFile target = file;
		secrets::Redact(
			m_pending.data(), m_pending.size(), [](void *context, const char *data, size_t size)
			{ signal_safe::WriteRaw(*static_cast<signal_safe::RawFile *>(context), data, size); }, &target);
		m_pending.clear();
		if (!m_atLineStart)
		{
			signal_safe::WriteRaw(file, "\n", 1);
			m_atLineStart = true;
		}
		if (locked)
		{
			m_mutex.unlock();
		}
	}
	return file;
}

// Never logs: anything logged from here comes straight back.
void ConsoleLog::Log(const LoggingContext_t *pContext, const tchar *pMessage)
{
	const bool validChannel = pContext->m_ChannelID >= 0 && pContext->m_ChannelID < LoggingSystem_GetChannelCount();
	const char *channel = validChannel ? LoggingSystem_GetChannel(pContext->m_ChannelID)->m_Name : "";
	// mm-utils' lines carry their own "[Channel] [WARN] ".
	const size_t channelLength = std::strlen(channel);
	const bool tagged = channelLength && pMessage[0] == '[' && std::strncmp(pMessage + 1, channel, channelLength) == 0
						&& std::strncmp(pMessage + 1 + channelLength, "] ", 2) == 0;
	// Outside the lock: localtime locks too.
	const std::string stamp = Timestamp(std::chrono::system_clock::now());
	const size_t length = std::strlen(pMessage);
	const bool skipped =
		m_skippedThread.load() == std::this_thread::get_id() && std::strcmp(channel, mmu::log::Tag()) != 0 && Clock::now() < m_skipUntil.load();

	Locked locked(*this);
	if (!skipped && m_pending.size() >= kMaxPending)
	{
		// The next message starts a new line.
		if (!m_atLineStart)
		{
			m_pending += '\n';
			m_atLineStart = true;
			m_tier0Line.clear();
		}
		m_droppedBytes += length;
		return;
	}
	// status_json's last line has no newline.
	if (!skipped && !m_atLineStart && pContext->m_ChannelID != m_lineChannel)
	{
		m_pending += '\n';
		m_atLineStart = true;
	}
	for (const char *p = pMessage; *p;)
	{
		const char *newline = std::strchr(p, '\n');
		const char *end = newline ? newline + 1 : p + std::strlen(p);
		if (!skipped)
		{
			if (m_atLineStart)
			{
				m_pending += stamp;
				m_lineChannel = pContext->m_ChannelID;
				if (*channel && !tagged)
				{
					m_pending += '[';
					m_pending += channel;
					m_pending += "] ";
					m_pending += SeverityTag(pContext->m_Severity);
				}
			}
			m_pending.append(p, end);
			m_atLineStart = newline != nullptr;
		}

		// Skipped lines still cancel their stdout copies.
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
	// Cut by tier0: the next message would run on in this line.
	if (length == kTier0Cut && pMessage[length - 1] != '\n')
	{
		if (!skipped)
		{
			m_pending += '\n';
			m_atLineStart = true;
		}
		if (m_collectTier0Lines)
		{
			m_tier0Lines.push_back(std::move(m_tier0Line));
			m_tier0Line.clear();
		}
	}
}

void ConsoleLog::Report(const std::string &text)
{
	std::string note;
	AddNote(note, std::chrono::system_clock::now(), text);
	{
		Locked locked(*this);
		m_reports += note;
	}
	const std::string line = OwnLine("WARN", text);
	const signal_safe::RawFile err = signal_safe::StdErr();
	if (err != signal_safe::kNoFile)
	{
		signal_safe::WriteRaw(err, line.data(), line.size());
	}
}

void ConsoleLog::LogToFile(const std::string &text)
{
	const std::string line = Timestamp(std::chrono::system_clock::now()) + OwnLine("INFO", text);
	Locked locked(*this);
	if (m_pending.size() >= kMaxPending)
	{
		m_droppedBytes += line.size();
		return;
	}
	if (!m_atLineStart)
	{
		m_pending += '\n';
		m_atLineStart = true;
	}
	m_pending += line;
}

void ConsoleLog::SetFileHeader(const std::string &line)
{
	std::string header = HeaderLine(line);
	Locked locked(*this);
	m_fileHeader.swap(header);
}

bool ConsoleLog::FlushAsked() const
{
	return m_flushWanted.load() != m_flushDone.load();
}

void ConsoleLog::WriterLoop()
{
	signals::BlockFileSizeSignal();
	std::string batch;
	std::string header;
	std::string reports;
	std::vector<std::string> tier0Lines;
	for (;;)
	{
		bool stop;
		bool flush;
		unsigned flushWanted;
		size_t dropped;
		bool cut;
		{
			Locked locked(*this);
			// Neither the hooks nor a signal handler can wake this thread, so it polls.
			m_wake.wait_for(locked.lock, kDrainInterval, [this] { return m_stop || FlushAsked(); });
			m_owner.store(std::this_thread::get_id());
			batch.swap(m_pending);
			// Stdout lines, notes and crash reports may come before the rest of an unfinished line.
			cut = !m_atLineStart;
			m_atLineStart = true;
			dropped = m_droppedBytes;
			m_droppedBytes = 0;
			tier0Lines.swap(m_tier0Lines);
			// Swapped, not copied: nothing is allocated under the lock.
			if (!m_fileHeader.empty())
			{
				header.swap(m_fileHeader);
				m_fileHeader.clear();
			}
			reports.swap(m_reports);
			stop = m_stop;
			flush = FlushAsked();
			flushWanted = m_flushWanted.load();
		}

		if (cut)
		{
			batch += '\n';
		}
		if (m_capturing)
		{
			CollectStdout(tier0Lines, stop || flush, batch);
		}
		tier0Lines.clear();
		if (dropped)
		{
			AddNote(batch, std::chrono::system_clock::now(),
					std::to_string(dropped) + " bytes of console output could not be saved, saving fell behind.\n");
		}
		batch += reports;
		reports.clear();

		if (!batch.empty())
		{
			// One tier0 message is never split across batches, so the startup command line is redacted whole.
			secrets::Redact(batch);
			m_file.Write(batch, header);
			batch.clear();
		}
		if (flush)
		{
			m_flushDone.store(flushWanted);
		}

		if (stop)
		{
			return;
		}
	}
}

void ConsoleLog::SkipThisThread(bool on)
{
	m_skipUntil = Clock::now() + kMaxSkip;
	m_skippedThread = on ? std::this_thread::get_id() : std::thread::id();
}

// Stdout lines matching a recent tier0 line are the engine's echo and are dropped.
void ConsoleLog::CollectStdout(std::vector<std::string> &tier0Lines, bool final, std::string &batch)
{
	const Clock::time_point now = Clock::now();
	for (const std::string &line : tier0Lines)
	{
		const size_t hash = std::hash<std::string>()(line);
		m_seen[hash].unmatched++;
		m_seenOrder.emplace_back(now, hash);
	}

	std::string out, err;
	size_t dropped = 0;
	stdout_capture::Drain(out, err, dropped);
	const auto stamp = std::chrono::system_clock::now();
	SplitLines(m_streams[0], out, now, stamp);
	SplitLines(m_streams[1], err, now, stamp);
	for (Stream &stream : m_streams)
	{
		if (!stream.partial.empty() && (final || now - stream.partialSince >= kPartial))
		{
			m_held.push_back({now, stamp, stream.tag, std::move(stream.partial)});
			stream.partial.clear();
		}
	}

	while (!m_held.empty() && (final || now - m_held.front().time >= kHold))
	{
		Held &held = m_held.front();
		if (!held.tag)
		{
			m_held.pop_front();
			continue;
		}
		auto seen = m_seen.find(std::hash<std::string>()(held.text));
		if (seen != m_seen.end() && seen->second.unmatched)
		{
			seen->second.unmatched--;
			seen->second.matched++;
		}
		else
		{
			// Asserts go to both.
			const char *tag = held.tag;
			for (size_t i = 1; i < m_held.size() && i <= kTwinReach && m_held[i].time - held.time <= kHold; i++)
			{
				Held &twin = m_held[i];
				if (twin.tag && twin.tag != held.tag && twin.text == held.text)
				{
					tag = "stdout+stderr";
					twin.tag = nullptr;
					break;
				}
			}
			batch += Timestamp(held.stamp);
			batch += '[';
			batch += tag;
			batch += "] ";
			batch += held.text;
			batch += '\n';
		}
		m_held.pop_front();
	}

	if (dropped)
	{
		AddNote(batch, stamp, std::to_string(dropped) + " bytes written to stdout/stderr could not be saved.\n");
	}

	// A match takes the oldest copy, so an expiring time is a matched copy's while there is one.
	while (!m_seenOrder.empty() && (now - m_seenOrder.front().first > kSeen || m_seenOrder.size() > kSeenMax))
	{
		const auto seen = m_seen.find(m_seenOrder.front().second);
		Seen &copies = seen->second;
		(copies.matched ? copies.matched : copies.unmatched)--;
		if (!copies.matched && !copies.unmatched)
		{
			m_seen.erase(seen);
		}
		m_seenOrder.pop_front();
	}
}

void ConsoleLog::SplitLines(Stream &stream, const std::string &data, Clock::time_point now, std::chrono::system_clock::time_point stamp)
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
