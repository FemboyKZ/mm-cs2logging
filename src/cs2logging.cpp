#include "cs2logging.h"

#include "console_log.h"
#include "fatal_signals.h"
#include "hang_watch.h"
#include "steam_state.h"
#include "utils/kv_parser.h"
#include "utils/log.h"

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

	struct Config
	{
		int retentionDays = 14;
		bool captureStdout = true;
		int hangSeconds = 30;
	};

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
			if (value != "0" && value != "1")
			{
				MMU_LOG_WARN("core.cfg: capture_stdout \"%s\" is not 0 or 1, keeping %d.\n", value.c_str(), config->captureStdout ? 1 : 0);
				return;
			}
			config->captureStdout = value == "1";
			return;
		}
		if (key == "retention_days")
		{
			ParseCount(key, value, 36500, config->retentionDays);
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
	g_ConsoleLog.Start(base / "addons" / "cs2logging" / "logs", config.retentionDays, config.captureStdout);
	fatal_signals::Start(g_ConsoleLog);
	if (config.hangSeconds > 0)
	{
		g_HangWatch.Start(config.hangSeconds);
	}

	if (config.retentionDays > 0)
	{
		MMU_LOG_INFO("Saving the console to addons/cs2logging/logs, files are kept %d days (v%s).\n", config.retentionDays, PLUGIN_FULL_VERSION);
	}
	else
	{
		MMU_LOG_INFO("Saving the console to addons/cs2logging/logs, files are never deleted (v%s).\n", PLUGIN_FULL_VERSION);
	}
	return true;
}

bool CS2LoggingPlugin::Unload(char *error, size_t maxlen)
{
	MMU_LOG_INFO("Plugin unloaded.\n");
	g_HangWatch.Stop();
	fatal_signals::Stop();
	g_SteamState.Stop();
	g_ConsoleLog.Stop();
	mmu::log::Shutdown();
	return true;
}
