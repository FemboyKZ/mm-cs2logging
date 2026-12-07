#include "cs2logging.h"

#include "command_log.h"
#include "console_log.h"
#include "fatal_signals.h"
#include "hang_watch.h"
#include "steam_state.h"
#include "utils/kv_parser.h"
#include "utils/log.h"

#include <engine2/ivengineserver2.h>
#include <interfaces/interfaces.h>

#include <cstdlib>
#include <filesystem>
#include <string>

CS2LoggingPlugin g_ThisPlugin;
PLUGIN_EXPOSE(CS2LoggingPlugin, g_ThisPlugin);

PLUGIN_GLOBALVARS();

namespace
{
	ConsoleLog g_ConsoleLog;
	SteamState g_SteamState;
	HangWatch g_HangWatch;
	CommandLog g_CommandLog;

	struct Config
	{
		int retentionDays = 14;
		int maxSizeMb = 1024;
		bool captureStdout = true;
		int hangSeconds = 30;
		CommandLog::Commands logCommands = CommandLog::Commands::Server;
		bool logCvars = true;
	};

	void ParseSwitch(const std::string &key, const std::string &value, bool &out)
	{
		if (value != "0" && value != "1")
		{
			MMU_LOG_WARN("core.cfg: %s \"%s\" is not 0 or 1, keeping %d.\n", key.c_str(), value.c_str(), out ? 1 : 0);
			return;
		}
		out = value == "1";
	}

	void ParseCount(const std::string &key, const std::string &value, long max, int &out)
	{
		char *end = nullptr;
		const long number = std::strtol(value.c_str(), &end, 10);
		if (value.empty() || *end || number < 0 || number > max)
		{
			MMU_LOG_WARN("core.cfg: %s \"%s\" is not a number from 0 to %ld, keeping %d.\n", key.c_str(), value.c_str(), max, out);
			return;
		}
		out = static_cast<int>(number);
	}

	void OnConfigKey(const std::string &section, const std::string &key, const std::string &value, void *userdata)
	{
		auto *config = static_cast<Config *>(userdata);
		if (key == "capture_stdout")
		{
			ParseSwitch(key, value, config->captureStdout);
			return;
		}
		if (key == "log_cvars")
		{
			ParseSwitch(key, value, config->logCvars);
			return;
		}
		if (key == "log_commands")
		{
			if (value == "off")
			{
				config->logCommands = CommandLog::Commands::Off;
			}
			else if (value == "server")
			{
				config->logCommands = CommandLog::Commands::Server;
			}
			else if (value == "all")
			{
				config->logCommands = CommandLog::Commands::All;
			}
			else
			{
				MMU_LOG_WARN("core.cfg: log_commands \"%s\" is not off, server or all, keeping the previous value.\n", value.c_str());
			}
			return;
		}
		if (key == "retention_days")
		{
			ParseCount(key, value, 36500, config->retentionDays);
			return;
		}
		if (key == "max_size_mb")
		{
			ParseCount(key, value, 1048576, config->maxSizeMb);
			return;
		}
		if (key == "hang_seconds")
		{
			ParseCount(key, value, 3600, config->hangSeconds);
			return;
		}
		MMU_LOG_WARN("core.cfg: unknown key \"%s\".\n", key.c_str());
	}
} // namespace

bool CS2LoggingPlugin::Load(PluginId id, ISmmAPI *ismm, char *error, size_t maxlen, bool late)
{
	PLUGIN_SAVEVARS();

	mmu::log::Init("CS2Logging", "", false);

	const std::filesystem::path base = g_SMAPI->GetBaseDir();
	Config config;
	if (!kv::LoadFile((base / "cfg" / "cs2logging" / "core.cfg").string(), OnConfigKey, &config))
	{
		MMU_LOG_WARN("cfg/cs2logging/core.cfg not found, using the defaults.\n");
	}

#ifndef __linux__
	if (config.captureStdout)
	{
		MMU_LOG_INFO("capture_stdout is Linux only, only the engine's console is saved.\n");
		config.captureStdout = false;
	}
#endif
	// First, so the first file starts with the Steam state.
	g_SteamState.Start([](const std::string &summary) { g_ConsoleLog.SetFileHeader(summary); });
	g_ConsoleLog.Start(base / "addons" / "cs2logging" / "logs", config.retentionDays, static_cast<uint64_t>(config.maxSizeMb) << 20,
					   config.captureStdout);
	fatal_signals::Start(g_ConsoleLog);
	if (config.hangSeconds > 0)
	{
		g_HangWatch.Start(config.hangSeconds);
	}
	auto *cvar = static_cast<ICvar *>(ismm->VInterfaceMatch(ismm->GetEngineFactory(), CVAR_INTERFACE_VERSION, 0));
	auto *engine = static_cast<IVEngineServer2 *>(ismm->VInterfaceMatch(ismm->GetEngineFactory(), INTERFACEVERSION_VENGINESERVER, 0));
	if (!cvar && (config.logCommands != CommandLog::Commands::Off || config.logCvars))
	{
		MMU_LOG_WARN("%s not found, commands and cvar changes are not logged.\n", CVAR_INTERFACE_VERSION);
	}
	g_CommandLog.Start(cvar, engine, config.logCommands, config.logCvars);

	std::string kept = config.retentionDays > 0 ? "files are kept " + std::to_string(config.retentionDays) + " days" : "";
	if (config.maxSizeMb > 0)
	{
		kept += (kept.empty() ? "files are kept" : ",") + std::string(" up to ") + std::to_string(config.maxSizeMb) + " MB in all";
	}
	MMU_LOG_INFO("Saving the console to addons/cs2logging/logs, %s (v%s).\n", kept.empty() ? "files are never deleted" : kept.c_str(),
				 PLUGIN_FULL_VERSION);
	return true;
}

bool CS2LoggingPlugin::Unload(char *error, size_t maxlen)
{
	MMU_LOG_INFO("Plugin unloaded.\n");
	g_CommandLog.Stop();
	g_HangWatch.Stop();
	fatal_signals::Stop();
	g_SteamState.Stop();
	g_ConsoleLog.Stop();
	mmu::log::Shutdown();
	return true;
}
