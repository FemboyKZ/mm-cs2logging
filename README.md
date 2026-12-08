# CS2 Logging

![Downloads](https://img.shields.io/github/downloads/FemboyKZ/mm-cs2logging/total?style=flat-square) ![Last commit](https://img.shields.io/github/last-commit/FemboyKZ/mm-cs2logging?style=flat-square) ![Open issues](https://img.shields.io/github/issues/FemboyKZ/mm-cs2logging?style=flat-square) ![Closed issues](https://img.shields.io/github/issues-closed/FemboyKZ/mm-cs2logging?style=flat-square) ![Size](https://img.shields.io/github/repo-size/FemboyKZ/mm-cs2logging?style=flat-square) ![GitHub Workflow Status](https://img.shields.io/github/actions/workflow/status/FemboyKZ/mm-cs2logging/build.yml?style=flat-square)

Metamod:Source plugin that saves the CS2 server console to log files, for hosts whose panel keeps no console log.

- **Console**: every logging channel with timestamps, plus what the engine kept in memory before the plugin loaded.
- **stdout/stderr**: what libraries print outside the engine's logging.
- **Steam**: connection changes with the result codes the engine leaves out; each file starts with the Steam state.
- **Crashes**: the crashing thread's stack, and glibc's error message on Linux; also file size and CPU time limit kills (`SIGXFSZ`, `SIGXCPU`).
- **Stops and stalls**: stop signals with their sender (console events on Windows), main thread stalls with its stack.
- **Commands and cvars**: commands, with the player's SteamID for players' commands; cvar changes with old and new values.
- **Secrets hidden**: the values of launch parameters, cvars and command arguments named like a password (or with a `pass`, `passwd` or `pwd` part), token, API or auth key, secret or webhook, of protected cvars, of `sv_setsteamaccount` and of DatHost's `dathost_game_server_id`, including in the startup command line, the engine's rcon lines and `cvarlist`/`find` output.

## Usage

### Requirements

- Dedicated CS2 server.
- Metamod:Source 2.0.

### Installation

1. Download the [latest release](https://github.com/FemboyKZ/mm-cs2logging/releases/latest) and extract it in your server's `game/csgo/` folder.
2. Optionally change `cfg/cs2logging/core.cfg`.

### Log files

`addons/cs2logging/logs/console_<date>_<time>.log`, new at every server start, at midnight, at an eighth of `max_size_mb` and, on Linux, when the open file is deleted (`_1`, `_2`, ... when two start in the same second).

```log
---- Steam: logged on, SteamID 90071992547409920, public IP 203.0.113.7, VAC secure ----
---- console before cs2logging loaded, <n> lines (the engine keeps up to <limit>) ----
...
---- live ----
[2026-12-07 04:16:32.123] [General] Connection to Steam servers lost.
[2026-12-07 04:16:32.124] [CS2Logging] [WARN] Lost the connection to Steam: NoConnection (3), Steam keeps retrying.
[2026-12-07 04:16:32.124] [CS2Logging] [INFO] Command: changelevel kz_azure
[2026-12-07 04:16:32.124] [CS2Logging] [INFO] Cvar mp_timelimit: 30 -> 60
[2026-12-07 04:16:32.125] [CS2RTV] [WARN] Workshop: Steam failed to download 3835360980, result 3.
[2026-12-07 04:16:33.480] [stderr] ...
---- SIGSEGV at address 0x0 in thread 4127 "cs2" (main thread) ----
  #0 libserver.so+0x1a2b3c
  #1 libserver.so+0x19f0e1
  ...
---- end of SIGSEGV ----
```

Frames are `module+offset` as IDA shows that build's binary; `(stack scan)` frames can be stale.
On Windows a report starts with the exception, as in `---- EXCEPTION_ACCESS_VIOLATION writing address 0x0 in thread 4127 (main thread) ----`, and offsets are from the image base: IDA shows a DLL at 0x180000000 plus the offset.

### Configuration

`cfg/cs2logging/core.cfg`:

| Key              | Default  | Meaning                                                                                           |
| ---------------- | -------- | ------------------------------------------------------------------------------------------------- |
| `retention_days` | `14`     | Log files older than this are deleted when a new file starts, `0` keeps them all, at most `36500` |
| `max_size_mb`    | `1024`   | The oldest files are deleted past this size in all, `0` turns it off, at most `1048576`           |
| `capture_stdout` | `1`      | Also save what libraries print to stdout/stderr                                                   |
| `hang_seconds`   | `30`     | Log the main thread's stack after this long without a frame, `0` turns it off, at most `3600`     |
| `log_commands`   | `server` | `off`, `server` (console, rcon, cfg files, plugins) or `all` (players' too)                       |
| `log_cvars`      | `1`      | Log each cvar change with its old and new value                                                   |

### Limits

- **History**: only the lines the engine kept before the plugin loaded, up to the limit shown in the file's first line.
- **stdout/stderr**: lines arrive about 0.5 s late; a crash or stop still saves them, `SIGKILL`, `taskkill /F`, the OOM killer and a Windows server's own exit don't.
  Linux: glibc 2.31, 2.36 and 2.41 only, and raw `syscall` output is missed. Windows: writes that skip a module's imports (`NtWriteFile`, kernelbase's own `WriteFile`) are missed.
- **Crashes**: best effort.
  Linux: a stack overflow off the main thread is missed, and a crash handler that keeps reinstalling itself (AcceleratorCS2) takes crashes over; the console warns once.
  Windows: fast fails (`abort()`, `std::terminate`, stack buffer overruns) skip every handler, and frames past hooks or .NET come from a stack scan.
- **Stops**: on Windows, Ctrl+C and Ctrl+Break are logged but the server ignores them; closing the console window stops it.
- **Stalls**: counted from when the Steam game server starts; a server without one is not watched. On Linux the stack is read with a signal, which a call the stuck thread waits in may see as `EINTR`.
- **Commands**: the console, rcon, cfg files and plugins look the same, so every map load logs its cfg files' commands. A player's commands past 10 a second are left out until they slow down.
- **Cvars**: a cvar that changes more than 10 times a second is left out until it slows down; its next change after that says how many were skipped.
- **Secrets**: a secret in any other form, such as a URL or `password: x` in a plugin's own message, is saved as printed.
  A line that starts with a secret's name with a `_` in it, as `cvarlist` and `find` rows do, is saved without the rest.
- **Filtered lines**: what a console filter such as CleanerCS2 hides is not in the file either.
- **Write errors**: lines are dropped while writing fails; the console warns once, then says how much was lost.
  Past 32 MB queued while a write hangs, and past 1 MB of stdout/stderr between saves, lines are dropped too; the file notes how much.

## Building

See [BUILDING.md](BUILDING.md).
