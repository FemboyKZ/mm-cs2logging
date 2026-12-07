# CS2 Logging

![Downloads](https://img.shields.io/github/downloads/FemboyKZ/mm-cs2logging/total?style=flat-square) ![Last commit](https://img.shields.io/github/last-commit/FemboyKZ/mm-cs2logging?style=flat-square) ![Open issues](https://img.shields.io/github/issues/FemboyKZ/mm-cs2logging?style=flat-square) ![Closed issues](https://img.shields.io/github/issues-closed/FemboyKZ/mm-cs2logging?style=flat-square) ![Size](https://img.shields.io/github/repo-size/FemboyKZ/mm-cs2logging?style=flat-square) ![GitHub Workflow Status](https://img.shields.io/github/actions/workflow/status/FemboyKZ/mm-cs2logging/build.yml?style=flat-square)

Metamod: Source plugin that saves the CS2 server console to log files, for hosts whose panel keeps no console log.

Saves every logging channel with timestamps, plus the console the engine kept in memory before the plugin loaded.
On Linux it also saves what is printed straight to stdout/stderr.
It also logs Steam connection changes with the result codes the engine leaves out, and starts each file with the Steam state.
On Linux it also logs crashes with the crashing thread's stack and glibc's error message, stop signals with their sender, and main thread stalls.
Commands and cvar changes are logged too.
Passwords, tokens, API keys, `sv_setsteamaccount` and `dathost_game_server_id` are hidden, including in the startup command line.

## Usage

### Requirements

- Dedicated CS2 server.
- Metamod: Source 2.0.

### Installation

1. Download the [latest release](https://github.com/FemboyKZ/mm-cs2logging/releases/latest) and extract it in your server's root folder (`~/game/csgo/`).
2. Optionally change `cfg/cs2logging/core.cfg`.

### Log files

`addons/cs2logging/logs/console_<date>_<time>.log`, new at every server start, at midnight and at an eighth of `max_size_mb`.

```log
---- Steam: logged on, SteamID 90071992547409920, public IP 203.0.113.7, VAC secure ----
---- console before cs2logging loaded, <n> lines (the engine keeps up to <limit>) ----
...
---- live ----
[2026-12-07 04:16:32.123] [General] Connection to Steam servers lost.
[2026-12-07 04:16:32.124] [CS2Logging] (warning) [CS2Logging] [WARN] Lost the connection to Steam: NoConnection (3), Steam keeps retrying.
[2026-12-07 04:16:32.124] [CS2Logging] [CS2Logging] [INFO] Command: changelevel kz_azure
[2026-12-07 04:16:32.124] [CS2Logging] [CS2Logging] [INFO] Cvar mp_timelimit: 30 -> 60
[2026-12-07 04:16:32.125] [CS2RTV] (warning) [CS2RTV] [WARN] Workshop: Steam failed to download 3835360980, result 3.
[2026-12-07 04:16:33.480] [stderr] ...
---- SIGSEGV at address 0x0 in thread 4127 "cs2" (main thread) ----
  #0 libserver.so+0x1a2b3c
  #1 libserver.so+0x19f0e1
  ...
---- end of SIGSEGV ----
```

Frames are `module+offset` as IDA shows that build's binary; `(stack scan)` frames can be stale.

### Configuration

`cfg/cs2logging/core.cfg`:

| Key              | Default  | Meaning                                                                          |
| ---------------- | -------- | -------------------------------------------------------------------------------- |
| `retention_days` | `14`     | Log files older than this are deleted when a new file starts, `0` keeps them all |
| `max_size_mb`    | `1024`   | The oldest files are deleted past this size in all, `0` turns it off             |
| `capture_stdout` | `1`      | Also save what libraries print to stdout/stderr, Linux only                      |
| `hang_seconds`   | `30`     | Log the main thread's stack after this long without a frame, `0` turns it off    |
| `log_commands`   | `server` | `off`, `server` (console, rcon, cfg files, plugins) or `all` (players' too)      |
| `log_cvars`      | `1`      | Log each cvar change with its old and new value                                  |

### Limits

- The startup history stops at the engine's line limit, shown in the file's first line.
- `capture_stdout`:
  - Only works on glibc builds whose `write`/`writev` it recognises (2.31, 2.36, 2.41), else it warns and is off.
  - Lines arrive about 0.5 s late, the last 0.5 s before a crash can be lost.
  - Raw `syscall` output is not seen.
  - A `write` to stdout/stderr from an unreadable buffer crashes instead of returning `EFAULT`.
- Crash reports are best effort. A stack overflow off the main thread is not in the file.
  If the writer is stuck when the server crashes, the lines it still holds are saved without hiding secrets.
- While the disk is full or writing fails, lines are dropped. The console warns once, and the file notes how much was lost.
- `log_commands` can't tell the console, rcon, cfg files and plugins apart, so every map load logs its cfg files' commands.
- `hang_seconds` starts with the Steam game server, whose callbacks count the frames. On Windows it logs no stack.

## Building

See [BUILDING.md](BUILDING.md).
