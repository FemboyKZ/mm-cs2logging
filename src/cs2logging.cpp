#include "cs2logging.h"

#include "command_log.h"
#include "console_log.h"
#include "fatal_signals.h"
#include "hang_watch.h"
#include "steam_state.h"
#include "utils/kv_parser.h"
#include "utils/log.h"
#include "utils/str.h"

#include <engine2/ivengineserver2.h>

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <iterator>
#include <string>
#include <system_error>
#include <utility>

CS2LoggingPlugin g_ThisPlugin;
PLUGIN_EXPOSE(CS2LoggingPlugin, g_ThisPlugin);

PLUGIN_GLOBALVARS();

namespace
{
	// Not statics: the engine also exit()s without Unload, and a joinable std::thread would abort.
	ConsoleLog *g_consoleLog = nullptr;
	HangWatch *g_hangWatch = nullptr;
	SteamState g_steamState;
	CommandLog g_commandLog;

	struct FlushAtExit
	{
		~FlushAtExit()
		{
			if (g_consoleLog)
			{
				const signal_safe::RawFile file = g_consoleLog->FlushForSignal();
				if (file != signal_safe::kNoFile)
				{
					signal_safe::CloseRaw(file);
				}
			}
		}
	} g_flushAtExit;

	struct Config
	{
		int retentionDays = 14;
		int maxSizeMb = 1024;
		bool captureStdout = true;
		int hangSeconds = 30;
		CommandLog::Commands logCommands = CommandLog::Commands::Server;
		bool logCvars = true;
		bool logRconOutput = true;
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
		// strtol also takes spaces and a sign.
		const long number = std::strtol(value.c_str(), nullptr, 10);
		if (value.empty() || value.find_first_not_of("0123456789") != std::string::npos || number > max)
		{
			MMU_LOG_WARN("core.cfg: %s \"%s\" is not a number from 0 to %ld, keeping %d.\n", key.c_str(), value.c_str(), max, out);
			return;
		}
		out = static_cast<int>(number);
	}

	void OnConfigKey(const std::string &section, const std::string &writtenKey, const std::string &value, void *userdata)
	{
		// Valve's KeyValues ignores case.
		const std::string key = str::ToLower(writtenKey);
		auto *config = static_cast<Config *>(userdata);
		if (str::ToLower(section) != "cs2logging")
		{
			MMU_LOG_WARN("core.cfg: \"%s\" is inside \"%s\", only keys directly in \"cs2logging\" are read.\n", key.c_str(), section.c_str());
			return;
		}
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
		if (key == "log_rcon_output")
		{
			ParseSwitch(key, value, config->logRconOutput);
			return;
		}
		if (key == "log_commands")
		{
			// In CommandLog::Commands' order.
			constexpr const char *kNames[] = {"off", "server", "all"};
			for (size_t i = 0; i < std::size(kNames); i++)
			{
				if (value == kNames[i])
				{
					config->logCommands = static_cast<CommandLog::Commands>(i);
					return;
				}
			}
			MMU_LOG_WARN("core.cfg: log_commands \"%s\" is not off, server or all, keeping %s.\n", value.c_str(),
						 kNames[static_cast<int>(config->logCommands)]);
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

	mmu::log::Init(PLUGIN_LOGTAG, "", false);

	const std::filesystem::path base = g_SMAPI->GetBaseDir();
	Config config;
	const std::filesystem::path configPath = base / "cfg" / "cs2logging" / "core.cfg";
	std::error_code ec;
	if (!std::filesystem::exists(configPath, ec))
	{
		MMU_LOG_WARN("cfg/cs2logging/core.cfg not found, using the defaults.\n");
	}
	else if (!kv::LoadFile(configPath.string(), OnConfigKey, &config))
	{
		MMU_LOG_WARN("cfg/cs2logging/core.cfg could not be read, using the defaults.\n");
	}

	g_consoleLog = new ConsoleLog;
	// First, so the first file starts with the Steam state.
	g_steamState.Start([](const std::string &summary) { g_consoleLog->SetFileHeader(summary); });
	g_consoleLog->Start(base / "addons" / "cs2logging" / "logs", config.retentionDays, static_cast<uint64_t>(config.maxSizeMb) << 20,
						config.captureStdout);
	fatal_signals::Start(*g_consoleLog);
	if (config.hangSeconds > 0)
	{
		g_hangWatch = new HangWatch;
		g_hangWatch->Start(config.hangSeconds, [](const std::string &text) { g_consoleLog->Report(text); });
	}
	auto *cvar = static_cast<ICvar *>(ismm->VInterfaceMatch(ismm->GetEngineFactory(), CVAR_INTERFACE_VERSION, 0));
	auto *engine = static_cast<IVEngineServer2 *>(ismm->VInterfaceMatch(ismm->GetEngineFactory(), INTERFACEVERSION_VENGINESERVER, 0));
	if (!cvar)
	{
		MMU_LOG_WARN(
			"%s not found: commands and cvar changes are not logged, and a protected cvar's value is hidden only if its name looks secret.\n",
			CVAR_INTERFACE_VERSION);
	}
	if (cvar && !engine && config.logCommands == CommandLog::Commands::All)
	{
		MMU_LOG_WARN("%s not found, players' commands are logged without their SteamID.\n", INTERFACEVERSION_VENGINESERVER);
	}
	std::function<void(bool)> onRedirect;
	if (!config.logRconOutput)
	{
		onRedirect = [](bool on) { g_consoleLog->SkipThisThread(on); };
	}
	g_commandLog.Start(
		cvar, engine, config.logCommands, config.logCvars, [](const std::string &line) { g_consoleLog->LogToFile(line); }, std::move(onRedirect));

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
	g_commandLog.Stop();
	if (g_hangWatch)
	{
		g_hangWatch->Stop();
		delete g_hangWatch;
		g_hangWatch = nullptr;
	}
	fatal_signals::Stop();
	g_steamState.Stop();
	g_consoleLog->Stop();
	delete g_consoleLog;
	g_consoleLog = nullptr;
	mmu::log::Shutdown();
	return true;
}
