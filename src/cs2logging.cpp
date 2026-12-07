#include "cs2logging.h"

#include "console_log.h"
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

	struct Config
	{
		int retentionDays = 14;
		bool captureStdout = true;
	};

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
		if (key != "retention_days")
		{
			MMU_LOG_WARN("core.cfg: unknown key \"%s\".\n", key.c_str());
			return;
		}

		char *end = nullptr;
		const long days = std::strtol(value.c_str(), &end, 10);
		if (value.empty() || *end || days < 0 || days > 36500)
		{
			MMU_LOG_WARN("core.cfg: retention_days \"%s\" is not a number of days, keeping %d.\n", value.c_str(), config->retentionDays);
			return;
		}
		config->retentionDays = static_cast<int>(days);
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
	g_SteamState.Stop();
	g_ConsoleLog.Stop();
	mmu::log::Shutdown();
	return true;
}
