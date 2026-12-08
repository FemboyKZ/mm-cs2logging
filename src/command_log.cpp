#include "command_log.h"

#include "secrets.h"
#include "utils/log.h"

#include <engine2/ivengineserver2.h>

#include <chrono>
#include <cstring>
#include <iterator>
#include <mutex>
#include <string>
#include <unordered_map>

namespace
{
	constexpr int kMaxPerSecond = 10;

	struct Rate
	{
		std::chrono::steady_clock::time_point windowStart;
		int count = 0;
		bool muted = false;
		int skipped = 0;
	};

	// Never destroyed: exit() without Unload leaves the callback installed.
	std::mutex &g_rateMutex = *new std::mutex;
	auto &g_rates = *new std::unordered_map<std::string, Rate>;
	Rate g_playerRates[64];

	struct Verdict
	{
		bool muted;
		bool muting;      // this one starts the mute
		int unmutedAfter; // a mute ended, with this many left out; else -1
	};

	// Under g_rateMutex.
	Verdict Count(Rate &rate, std::chrono::steady_clock::time_point now)
	{
		Verdict verdict {false, false, -1};
		if (now - rate.windowStart >= std::chrono::seconds(1))
		{
			// Or a whole second passed without one.
			if (rate.muted && (rate.count <= kMaxPerSecond || now - rate.windowStart >= std::chrono::seconds(2)))
			{
				rate.muted = false;
				verdict.unmutedAfter = rate.skipped;
				rate.skipped = 0;
			}
			rate.windowStart = now;
			rate.count = 0;
		}
		verdict.muting = ++rate.count > kMaxPerSecond && !rate.muted;
		rate.muted |= verdict.muting;
		rate.skipped += rate.muted;
		verdict.muted = rate.muted;
		return verdict;
	}

	bool ChangeWithinRate(const char *name)
	{
		const auto now = std::chrono::steady_clock::now();
		Verdict verdict;
		{
			std::lock_guard<std::mutex> lock(g_rateMutex);
			verdict = Count(g_rates[name], now);
		}
		if (verdict.unmutedAfter >= 0)
		{
			MMU_LOG_INFO("Cvar %s slowed down, %d changes were not logged.\n", name, verdict.unmutedAfter);
		}
		if (verdict.muting)
		{
			MMU_LOG_INFO("Cvar %s changes more than %d times a second, its changes are not logged until it slows down.\n", name, kMaxPerSecond);
		}
		return !verdict.muted;
	}

	// Spam would push older files out past max_size_mb. Cfg files run as the server, never limited.
	bool CommandWithinRate(int slot)
	{
		if (slot >= static_cast<int>(std::size(g_playerRates)))
		{
			return true;
		}
		const auto now = std::chrono::steady_clock::now();
		Verdict verdict;
		{
			std::lock_guard<std::mutex> lock(g_rateMutex);
			verdict = Count(g_playerRates[slot], now);
		}
		if (verdict.unmutedAfter >= 0)
		{
			MMU_LOG_INFO("Player %d slowed down, %d commands were not logged.\n", slot, verdict.unmutedAfter);
		}
		if (verdict.muting)
		{
			MMU_LOG_INFO("Player %d sends more than %d commands a second, they are not logged until it slows down.\n", slot, kMaxPerSecond);
		}
		return !verdict.muted;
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

void CommandLog::Start(ICvar *cvar, IVEngineServer2 *engine, Commands commands, bool cvars, std::function<void(bool)> onRedirect)
{
	m_cvar = cvar;
	m_engine = engine;
	m_commands = cvar ? commands : Commands::Off;
	m_cvars = cvar && cvars;
	m_onRedirect = cvar ? std::move(onRedirect) : nullptr;
	m_redirected = false;
	if (m_cvar)
	{
		// tier0 also calls it for every cvar that exists already.
		m_cvar->RegisterCreationListeners(this);
	}
	if (m_commands != Commands::Off || m_onRedirect)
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
	if (m_redirected)
	{
		m_onRedirect(false);
		m_redirected = false;
	}
	m_onRedirect = nullptr;
	m_commands = Commands::Off;
	m_cvar = nullptr;
	m_engine = nullptr;
}

// Before the command runs, so a quit or a crash it causes comes after it in the file.
KHook::Return<void> CommandLog::OnDispatch(ICvar *, ConCommandRef command, const CCommandContext &context, const CCommand &args)
{
	// rcon prints its command's output between these two.
	const char *name = args.ArgC() ? args.Arg(0) : "";
	if (m_redirected && IsCommand(name, "redirectend"))
	{
		m_redirected = false;
		m_onRedirect(false);
	}
	LogCommand(context, args);
	if (m_onRedirect && !m_redirected && IsCommand(name, "redirectstart"))
	{
		m_redirected = true;
		m_onRedirect(true);
	}
	return {KHook::Action::Ignore};
}

void CommandLog::LogCommand(const CCommandContext &context, const CCommand &args)
{
	const int slot = context.GetPlayerSlot().Get();
	if (m_commands == Commands::Off || (slot >= 0 && (m_commands != Commands::All || !CommandWithinRate(slot))))
	{
		return;
	}
	// The engine prints a line for each.
	if (slot < 0 && !m_redirected && args.ArgC() && (IsCommand(args.Arg(0), "echo") || IsCommand(args.Arg(0), "exec")))
	{
		return;
	}

	// Whatever follows a secret name, the command's own or an argument's (sm_cvar sv_password x), is left out.
	std::string line = args.GetCommandString();
	for (int i = 0; i < args.ArgC(); i++)
	{
		if (secrets::IsSecretName(args.Arg(i)))
		{
			// A quoted argument may hold the value too: alias x "sv_password y".
			const int kept = std::strpbrk(args.Arg(i), " \t") ? i : i + 1;
			line.clear();
			for (int j = 0; j < kept; j++)
			{
				line += j ? " " : "";
				line += args.Arg(j);
			}
			if (kept < args.ArgC())
			{
				line += line.empty() ? "(arguments hidden)" : " (arguments hidden)";
			}
			break;
		}
	}
	if (slot < 0)
	{
		MMU_LOG_INFO("Command: %s\n", line.c_str());
	}
	else
	{
		const char *id = m_engine ? m_engine->GetPlayerNetworkIDString(CPlayerSlot(slot)) : nullptr;
		MMU_LOG_INFO("Command from player %d%s%s: %s\n", slot, id ? " " : "", id ? id : "", line.c_str());
	}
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
	if (userinfo || !ref || !newValue || !oldValue)
	{
		return;
	}
	const char *name = ref->GetName();
	if (!ChangeWithinRate(name))
	{
		return;
	}
	if (ref->IsFlagSet(FCVAR_PROTECTED) || secrets::IsSecretName(name))
	{
		MMU_LOG_INFO("Cvar %s changed (value hidden)\n", name);
		return;
	}
	MMU_LOG_INFO("Cvar %s: %s -> %s\n", name, oldValue, newValue);
}
