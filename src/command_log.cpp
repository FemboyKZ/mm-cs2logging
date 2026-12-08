#include "command_log.h"

#include "secrets.h"
#include "utils/log.h"

#include <engine2/ivengineserver2.h>

#include <chrono>
#include <mutex>
#include <string>
#include <unordered_map>

namespace
{
	constexpr int kMaxChangesPerSecond = 10;

	struct Rate
	{
		std::chrono::steady_clock::time_point windowStart;
		int count = 0;
		bool muted = false;
		int skipped = 0;
	};

	std::mutex g_rateMutex;
	// By name address. Never destroyed: exit() without Unload leaves the callback installed.
	auto &g_rates = *new std::unordered_map<const char *, Rate>;

	bool WithinRate(const char *name)
	{
		const auto now = std::chrono::steady_clock::now();
		int unmutedAfter = -1;
		bool muting = false;
		bool muted;
		{
			std::lock_guard<std::mutex> lock(g_rateMutex);
			Rate &rate = g_rates[name];
			if (now - rate.windowStart >= std::chrono::seconds(1))
			{
				// Or a whole second passed without a change.
				if (rate.muted && (rate.count <= kMaxChangesPerSecond || now - rate.windowStart >= std::chrono::seconds(2)))
				{
					rate.muted = false;
					unmutedAfter = rate.skipped;
					rate.skipped = 0;
				}
				rate.windowStart = now;
				rate.count = 0;
			}
			muting = ++rate.count > kMaxChangesPerSecond && !rate.muted;
			rate.muted |= muting;
			rate.skipped += rate.muted;
			muted = rate.muted;
		}
		if (unmutedAfter >= 0)
		{
			MMU_LOG_INFO("Cvar %s slowed down, %d changes were not logged.\n", name, unmutedAfter);
		}
		if (muting)
		{
			MMU_LOG_INFO("Cvar %s changes more than %d times a second, its changes are not logged until it slows down.\n", name,
						 kMaxChangesPerSecond);
		}
		return !muted;
	}
} // namespace

void CommandLog::Start(ICvar *cvar, IVEngineServer2 *engine, Commands commands, bool cvars)
{
	m_cvar = cvar;
	m_engine = engine;
	m_commands = cvar ? commands : Commands::Off;
	m_cvars = cvar && cvars;
	if (m_cvar)
	{
		// tier0 also calls it for every cvar that exists already.
		m_cvar->RegisterCreationListeners(this);
	}
	if (m_commands != Commands::Off)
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
	m_commands = Commands::Off;
	m_cvar = nullptr;
	m_engine = nullptr;
}

// Before the command runs, so a quit or a crash it causes comes after it in the file.
KHook::Return<void> CommandLog::OnDispatch(ICvar *, ConCommandRef command, const CCommandContext &context, const CCommand &args)
{
	const int slot = context.GetPlayerSlot().Get();
	if (slot >= 0 && m_commands != Commands::All)
	{
		return {KHook::Action::Ignore};
	}

	// Whatever follows a secret name, the command's own or an argument's (sm_cvar sv_password x), is left out.
	std::string line = args.GetCommandString();
	for (int i = 0; i < args.ArgC(); i++)
	{
		if (secrets::IsSecretName(args.Arg(i)))
		{
			line.clear();
			for (int j = 0; j <= i; j++)
			{
				line += j ? " " : "";
				line += args.Arg(j);
			}
			line += i + 1 < args.ArgC() ? " (arguments hidden)" : "";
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
	return {KHook::Action::Ignore};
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
	if (!WithinRate(name))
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
