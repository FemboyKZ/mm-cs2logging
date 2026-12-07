#include "command_log.h"

#include "secrets.h"
#include "utils/log.h"

#include <engine2/ivengineserver2.h>

#include <string>

using secrets::IsSecretName;

void CommandLog::Start(ICvar *cvar, IVEngineServer2 *engine, Commands commands, bool cvars)
{
	m_cvar = cvar;
	m_engine = engine;
	m_commands = cvar ? commands : Commands::Off;
	m_cvars = cvar && cvars;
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
		if (IsSecretName(args.Arg(i)))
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

void CommandLog::OnCvarChanged(ConVarRefAbstract *ref, CSplitScreenSlot, const char *newValue, const char *oldValue, ConVarUserInfoSet_t *userinfo)
{
	// A player's userinfo cvar, not the server's.
	if (userinfo || !ref || !newValue || !oldValue)
	{
		return;
	}
	const char *name = ref->GetName();
	if (ref->IsFlagSet(FCVAR_PROTECTED) || IsSecretName(name))
	{
		MMU_LOG_INFO("Cvar %s changed (value hidden)\n", name);
		return;
	}
	MMU_LOG_INFO("Cvar %s: %s -> %s\n", name, oldValue, newValue);
}
