#include "command_log.h"

#include "secrets.h"
#include "utils/log.h"

#include <engine2/ivengineserver2.h>

#include <chrono>
#include <mutex>
#include <unordered_map>
#include <utility>

namespace
{
	using Clock = std::chrono::steady_clock;

	constexpr int kMaxPerSecond = 10;

	struct Rate
	{
		const char *what; // "changes" or "commands"
		Clock::time_point windowStart;
		int count = 0;
		bool muted = false;
		int skipped = 0;
		std::string value; // the newest one left out
	};

	// Never destroyed: exit() without Unload leaves the callback installed.
	std::mutex &g_rateMutex = *new std::mutex;
	// By "Cvar <name>" or "Player <slot> <id>".
	auto &g_rates = *new std::unordered_map<std::string, Rate>;
	Clock::time_point g_lastSweep;

	std::string SlowedDown(const std::string &who, const Rate &rate)
	{
		return who + " slowed down" + (rate.value.empty() ? "" : " at " + rate.value) + ", " + std::to_string(rate.skipped) + " " + rate.what
			   + " were not logged.\n";
	}

	// A muted one may never come again: its line has the last value.
	std::vector<std::string> SweepRates(bool all = false)
	{
		std::vector<std::string> lines;
		const auto now = Clock::now();
		std::lock_guard<std::mutex> lock(g_rateMutex);
		if (!all && now - g_lastSweep < std::chrono::seconds(1))
		{
			return lines;
		}
		g_lastSweep = now;
		for (auto it = g_rates.begin(); it != g_rates.end();)
		{
			if (!all && now - it->second.windowStart < std::chrono::seconds(2))
			{
				++it;
				continue;
			}
			if (it->second.muted)
			{
				lines.push_back(SlowedDown(it->first, it->second));
			}
			it = g_rates.erase(it);
		}
		return lines;
	}

	bool WithinRate(const std::string &who, const char *what, const std::string &value, std::vector<std::string> &lines)
	{
		const auto now = Clock::now();
		std::lock_guard<std::mutex> lock(g_rateMutex);
		Rate &rate = g_rates.try_emplace(who, Rate {what, now}).first->second;
		if (now - rate.windowStart >= std::chrono::seconds(1))
		{
			// Or a whole second passed without one.
			if (rate.muted && (rate.count <= kMaxPerSecond || now - rate.windowStart >= std::chrono::seconds(2)))
			{
				lines.push_back(SlowedDown(who, rate));
				rate.muted = false;
				rate.skipped = 0;
			}
			rate.windowStart = now;
			rate.count = 0;
		}
		if (++rate.count > kMaxPerSecond && !rate.muted)
		{
			rate.muted = true;
			lines.push_back(who + " had more than " + std::to_string(kMaxPerSecond) + " " + what
							+ " in a second, they are not logged until it slows down.\n");
		}
		if (rate.muted)
		{
			rate.skipped++;
			rate.value = value;
		}
		return !rate.muted;
	}

	// tier0 finds commands whatever their case.
	bool IsCommand(const char *name, const char *command)
	{
		for (; *name && *command; name++, command++)
		{
			const char lower = *name >= 'A' && *name <= 'Z' ? *name - 'A' + 'a' : *name;
			if (lower != *command)
			{
				return false;
			}
		}
		return !*name && !*command;
	}
} // namespace

void CommandLog::Start(ICvar *cvar, IVEngineServer2 *engine, Commands commands, bool cvars, std::function<void(const std::string &)> toFile,
					   std::function<void(bool)> onRedirect)
{
	m_cvar = cvar;
	m_engine = engine;
	m_commands = cvar ? commands : Commands::Off;
	m_cvars = cvar && cvars;
	m_toFile = std::move(toFile);
	m_onRedirect = cvar ? std::move(onRedirect) : nullptr;
	m_redirected = false;
	s_active = this;
	if (m_cvar)
	{
		// tier0 also calls it for every cvar that exists already.
		m_cvar->RegisterCreationListeners(this);
	}
	if (m_commands != Commands::Off || m_cvars || m_onRedirect)
	{
		m_hook = new KHook::Virtual<ICvar, void, ConCommandRef, const CCommandContext &, const CCommand &>(&ICvar::DispatchConCommand, this,
																										   &CommandLog::OnDispatch, nullptr);
		m_hook->Add(m_cvar);
	}
	if (m_cvars)
	{
		m_cvar->InstallGlobalChangeCallback(&CommandLog::OnCvarChanged);
	}
}

void CommandLog::Stop()
{
	if (m_cvar)
	{
		m_cvar->RemoveCreationListeners(this);
	}
	if (m_hook)
	{
		m_hook->Remove(m_cvar);
		delete m_hook;
		m_hook = nullptr;
	}
	if (m_cvars)
	{
		m_cvar->RemoveGlobalChangeCallback(&CommandLog::OnCvarChanged);
		m_cvars = false;
	}
	Print(SweepRates(true));
	EndRedirect();
	s_active = nullptr;
	m_onRedirect = nullptr;
	m_toFile = nullptr;
	m_commands = Commands::Off;
	m_cvar = nullptr;
	m_engine = nullptr;
}

// Before the command runs, so a quit or a crash it causes comes after it in the file.
KHook::Return<void> CommandLog::OnDispatch(ICvar *, ConCommandRef, const CCommandContext &context, const CCommand &args)
{
	const char *name = args.ArgC() ? args.Arg(0) : "";
	// rcon runs its command between these two, and what the main thread logs meanwhile is its reply.
	if (IsCommand(name, "redirectend"))
	{
		EndRedirect();
		return {KHook::Action::Ignore};
	}
	if (IsCommand(name, "redirectstart"))
	{
		// The engine ignores it without its two arguments.
		if (args.ArgC() > 2 && !m_redirected.exchange(true) && m_onRedirect)
		{
			m_onRedirect(true);
		}
		return {KHook::Action::Ignore};
	}
	Print(SweepRates());
	LogCommand(context, args);
	return {KHook::Action::Ignore};
}

void CommandLog::EndRedirect()
{
	if (m_redirected.exchange(false) && m_onRedirect)
	{
		m_onRedirect(false);
	}
}

void CommandLog::Print(const std::string &line)
{
	if (m_redirected)
	{
		m_toFile(line);
		return;
	}
	MMU_LOG_INFO("%s", line.c_str());
}

void CommandLog::Print(const std::vector<std::string> &lines)
{
	for (const std::string &line : lines)
	{
		Print(line);
	}
}

void CommandLog::LogCommand(const CCommandContext &context, const CCommand &args)
{
	const int slot = context.GetPlayerSlot().Get();
	if (m_commands == Commands::Off || (slot >= 0 && m_commands != Commands::All))
	{
		return;
	}
	std::string from;
	if (slot >= 0)
	{
		const char *id = m_engine ? m_engine->GetPlayerNetworkIDString(CPlayerSlot(slot)) : nullptr;
		from = std::to_string(slot) + (id ? " " : "") + (id ? id : "");
		// Spam would push older files out past max_size_mb. Cfg files run as the server, never limited.
		std::vector<std::string> notes;
		const bool logged = WithinRate("Player " + from, "commands", "", notes);
		Print(notes);
		if (!logged)
		{
			return;
		}
	}
	// The engine prints a line for each, which is not saved if rcon's output is skipped.
	else if (!(m_redirected && m_onRedirect) && args.ArgC() && (IsCommand(args.Arg(0), "echo") || IsCommand(args.Arg(0), "exec")))
	{
		return;
	}

	std::string line = args.GetCommandString();
	secrets::RedactCommand(line);
	Print((slot < 0 ? "Command: " : "Command from player " + from + ": ") + line + "\n");
}

void CommandLog::OnConVarCreated(ConVarRefAbstract *cvar)
{
	if (cvar && cvar->IsConVarDataValid() && cvar->IsFlagSet(FCVAR_PROTECTED))
	{
		secrets::AddSecretName(cvar->GetName());
	}
}

void CommandLog::OnCvarChanged(ConVarRefAbstract *ref, CSplitScreenSlot, const char *newValue, const char *oldValue, ConVarUserInfoSet_t *userinfo)
{
	// A player's userinfo cvar, not the server's.
	if (userinfo || !ref || !newValue || !oldValue || !s_active)
	{
		return;
	}
	const std::string cvar = std::string("Cvar ") + ref->GetName();
	const bool secret = ref->IsFlagSet(FCVAR_PROTECTED) || secrets::IsSecretName(ref->GetName());
	std::vector<std::string> notes = SweepRates();
	const bool logged = WithinRate(cvar, "changes", secret ? "" : newValue, notes);
	s_active->Print(notes);
	if (logged)
	{
		s_active->Print(cvar + (secret ? " changed (value hidden)\n" : std::string(": ") + oldValue + " -> " + newValue + "\n"));
	}
}
