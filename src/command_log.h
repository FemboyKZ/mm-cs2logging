#ifndef _INCLUDE_CS2LOGGING_COMMAND_LOG_H_
#define _INCLUDE_CS2LOGGING_COMMAND_LOG_H_

#include <khook.hpp>
#include <tier0/icvar.h>

#include <functional>

class IVEngineServer2;

// Logs console commands and cvar changes. Server console, rcon, cfg files and plugins all look the same here.
// Also tells secrets which cvars are protected, since tier0 prints their values.
class CommandLog : public IConVarListener
{
public:
	enum class Commands
	{
		Off,
		Server,
		All,
	};

	// onRedirect runs on the thread that prints rcon's output.
	void Start(ICvar *cvar, IVEngineServer2 *engine, Commands commands, bool cvars, std::function<void(bool)> onRedirect = nullptr);
	void Stop();

	KHook::Return<void> OnDispatch(ICvar *cvar, ConCommandRef command, const CCommandContext &context, const CCommand &args);
	void OnConVarCreated(ConVarRefAbstract *cvar) override;

private:
	void LogCommand(const CCommandContext &context, const CCommand &args);
	static void OnCvarChanged(ConVarRefAbstract *ref, CSplitScreenSlot slot, const char *newValue, const char *oldValue,
							  ConVarUserInfoSet_t *userinfo);

	KHook::Virtual<ICvar, void, ConCommandRef, const CCommandContext &, const CCommand &> *m_hook = nullptr;
	ICvar *m_cvar = nullptr;
	IVEngineServer2 *m_engine = nullptr;
	Commands m_commands = Commands::Off;
	bool m_cvars = false;
	std::function<void(bool)> m_onRedirect;
	bool m_redirected = false;
};

#endif // _INCLUDE_CS2LOGGING_COMMAND_LOG_H_
