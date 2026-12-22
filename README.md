# CS2 Logging

![Downloads](https://img.shields.io/github/downloads/FemboyKZ/mm-cs2logging/total?style=flat-square) ![Last commit](https://img.shields.io/github/last-commit/FemboyKZ/mm-cs2logging?style=flat-square) ![Open issues](https://img.shields.io/github/issues/FemboyKZ/mm-cs2logging?style=flat-square) ![Closed issues](https://img.shields.io/github/issues-closed/FemboyKZ/mm-cs2logging?style=flat-square) ![Size](https://img.shields.io/github/repo-size/FemboyKZ/mm-cs2logging?style=flat-square) ![GitHub Workflow Status](https://img.shields.io/github/actions/workflow/status/FemboyKZ/mm-cs2logging/build.yml?style=flat-square)

Metamod:Source plugin that saves the CS2 server console to log files, for hosts whose panel keeps no console log.

- **Console**: every logging channel with timestamps, plus what the engine kept in memory before the plugin loaded.
- **stdout/stderr**: what libraries print outside the engine's logging.
- **Steam**: connection changes with the result codes the engine leaves out.
- **Crashes**: the crashing thread's stack, and glibc's error message on Linux.
- **Stops and stalls**: stop signals with their sender, main thread stalls with its stack.
- **Commands and cvars**: commands, with the player's SteamID for players' commands; cvar changes with old and new values.
- **Secrets hidden**: values of passwords, tokens, keys and secrets in launch parameters, cvars, commands and rcon lines.

## Usage

### Requirements

- Dedicated CS2 server.
- Metamod:Source 2.0.

### Installation

1. Download the [latest release](https://github.com/FemboyKZ/mm-cs2logging/releases/latest) and extract it in your server's `game/csgo/` folder:
   `-windows`, or on Linux the Steam Runtime the server runs in, `-steamrt3` or `-steamrt4`.
2. Optionally change `cfg/cs2logging/core.cfg`.

### Log files

`addons/cs2logging/logs/console_<date>_<time>.log`, new at every server start, at midnight and at an eighth of `max_size_mb`.

```log
---- Steam: logged on, SteamID 90071992547409920, public IP 203.0.113.7, VAC secure ----
---- console before cs2logging loaded, <n> lines (the engine keeps up to <limit>) ----
...
---- live ----
[2026-12-07 04:16:32.123] [General] Connection to Steam servers lost.
[2026-12-07 04:16:32.124] [CS2Logging] [WARN] Lost the connection to Steam: NoConnection (3), Steam keeps retrying.
[2026-12-07 04:16:32.124] [CS2Logging] [INFO] Command: changelevel kz_azure
[2026-12-07 04:16:32.124] [CS2Logging] [INFO] Cvar mp_timelimit: 30 -> 60
---- SIGSEGV at address 0x0 in thread 4127 "cs2" (main thread) ----
  #0 libserver.so+0x1a2b3c
  #1 libserver.so+0x19f0e1
  ...
---- end of SIGSEGV ----
```

Frames are `module+offset` (on Windows, from the image base); `(stack scan)` frames can be stale.

### Configuration

`cfg/cs2logging/core.cfg`:

| Key               | Default  | Meaning                                                                       |
| ----------------- | -------- | ----------------------------------------------------------------------------- |
| `retention_days`  | `14`     | Log files older than this are deleted, `0` keeps them all                     |
| `max_size_mb`     | `1024`   | The oldest files are deleted past this size in all, `0` turns it off          |
| `capture_stdout`  | `1`      | Also save what libraries print to stdout/stderr                               |
| `hang_seconds`    | `30`     | Log the main thread's stack after this long without a frame, `0` turns it off |
| `log_commands`    | `server` | `off`, `server` (console, rcon, cfg files, plugins) or `all` (players' too)   |
| `log_cvars`       | `1`      | Log each cvar change with its old and new value                               |
| `log_rcon_output` | `1`      | Log what rcon commands print, `0` leaves it out (hosts poll `status_json`)    |

### Limits

- **stdout/stderr**: a hard kill (`SIGKILL`, the OOM killer, `taskkill /F`) loses the last half second.
- **Crashes**: best effort. AcceleratorCS2 takes Linux crashes over (the console warns once);
  on Windows, `abort()`, `std::terminate` and stack buffer overruns skip every handler.
  A C# exception nobody catches ends the server without a report.
- **Commands**: the console, rcon, cfg files and plugins look the same, so every map load logs its cfg files' commands.
  `echo` and `exec` are left out, as the engine prints a line for each.
- **Secrets**: a secret in any other form, such as a URL or a plugin's own message, is saved as printed.
- **Filtered lines**: what a console filter such as CleanerCS2 hides is not in the file either.

## Building

See [BUILDING.md](BUILDING.md).
