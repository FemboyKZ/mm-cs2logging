# CS2 Logging

![Downloads](https://img.shields.io/github/downloads/FemboyKZ/mm-cs2logging/total?style=flat-square) ![Last commit](https://img.shields.io/github/last-commit/FemboyKZ/mm-cs2logging?style=flat-square) ![Open issues](https://img.shields.io/github/issues/FemboyKZ/mm-cs2logging?style=flat-square) ![Closed issues](https://img.shields.io/github/issues-closed/FemboyKZ/mm-cs2logging?style=flat-square) ![Size](https://img.shields.io/github/repo-size/FemboyKZ/mm-cs2logging?style=flat-square) ![GitHub Workflow Status](https://img.shields.io/github/actions/workflow/status/FemboyKZ/mm-cs2logging/build.yml?style=flat-square)

Metamod: Source plugin that saves the CS2 server console to log files, for hosts whose panel keeps no console log.

Every line from every logging channel (engine, game, Metamod and its plugins) is written with a timestamp and its channel, warnings and errors marked.
At load the plugin also writes the console the engine kept in memory since it started, so most of the startup is in the file too.

## Usage

### Requirements

- Dedicated CS2 server.
- Metamod: Source 2.0.

### Installation

1. Download the [latest release](https://github.com/FemboyKZ/mm-cs2logging/releases/latest) and extract it in your server's root folder (`~/game/csgo/`).
2. Optionally change `cfg/cs2logging/core.cfg`.

### Log files

`addons/cs2logging/logs/console_<date>_<time>.log`, a new file at every server start and at midnight.

```log
---- console before cs2logging loaded, <n> lines (the engine keeps up to <limit>) ----
...
---- live ----
[2026-12-07 04:16:32.123] [General] Connection to Steam servers lost.
[2026-12-07 04:16:32.125] [CS2RTV] (warning) [CS2RTV] [WARN] Workshop: Steam failed to download 3835360980, result 3.
```

### Configuration

`cfg/cs2logging/core.cfg`:

| Key              | Default | Meaning                                                                            |
| ---------------- | ------- | ---------------------------------------------------------------------------------- |
| `retention_days` | `14`    | Log files older than this are deleted at start and at midnight, `0` keeps them all |

### Limits

- The startup part only goes back as far as the engine's in-memory history, its line limit is in the file's first line.
- Text a library prints straight to the process output, without the engine's logging, is not seen.

## Building

See [BUILDING.md](BUILDING.md).
