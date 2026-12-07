# Discord Music Bot

A high-performance Discord music bot written in modern C++. It finds YouTube audio with a pinned,
checksum-verified yt-dlp, decodes it in-process with FFmpeg and streams it to Discord voice channels.

## Features

- **YouTube playback** - Play individual videos or entire playlists
- **Search support** - Search YouTube directly with queries
- **Queue management** - Add, remove, move, and shuffle tracks
- **Playback controls** - Play, pause, resume, skip, stop
- **Repeat and volume** - Repeat one track or the whole queue, change the volume
- **Retries** - Retries tracks that fail because of network errors or rate limits
- **Large playlists** - Load in the background, so other commands keep working
- **Now playing** - See what's currently playing with elapsed time
- **Auto-disconnect** - Leaves voice channel after inactivity
- **One server at a time** - While the bot is in one server's voice channel, commands from other servers get a "busy" reply
- **Low latency** - Joins the voice channel while the track loads and prepares the next track in advance

## Commands

| Command | Aliases | Description |
|---------|---------|-------------|
| `!play <query>` | `!p` | Play a YouTube URL or search query |
| `!playtop <query>` | `!ptop` | Add track to front of queue |
| `!skip` | | Skip current track |
| `!pause` | | Pause playback |
| `!resume` | `!unpause` | Resume playback |
| `!volume [0-200]` | `!vol` | Show or set the current session volume |
| `!repeat [off\|one\|all]` | `!loop` | Show or set repeat mode |
| `!stop` | | Stop playback and clear queue |
| `!queue` | `!q` | Show current queue |
| `!shuffle` | | Shuffle the queue |
| `!remove <pos>` | `!rm` | Remove track at position |
| `!move <from> <to>` | `!mv` | Move track in queue |
| `!clear` | | Clear the queue |
| `!nowplaying` | `!np` | Show current track |
| `!uptime` | | Show bot uptime |

## Requirements

### Build-time

- C++23 compatible compiler
- CMake 3.28+
- Conan 2.x

### Runtime

- x86_64 Linux (glibc) with Python 3.10+ in `/usr/bin` or `/bin`
- yt-dlp and Deno, installed by `scripts/manage-resolver-runtime.sh` (versions are pinned in
  `resolver-runtime.lock`)
- No external ffmpeg process

On Ubuntu, install the tools the script needs, then install and check the pinned runtimes:

```bash
sudo apt-get install --no-install-recommends ca-certificates python3 curl unzip coreutils util-linux
./scripts/manage-resolver-runtime.sh install
./scripts/manage-resolver-runtime.sh verify
```

`install` downloads yt-dlp and Deno from the URLs in [resolver-runtime.lock](resolver-runtime.lock),
checks their SHA-256 sums and puts them under `.runtime/`. `verify` works offline and only checks
what is installed. The bot never installs or updates runtimes on its own. Run both commands as the
user that runs the bot.

`install` also unpacks yt-dlp and precompiles it, which saves about a second on every lookup.
Point `youtube_resolver.yt_dlp_path` at `.runtime/current/yt-dlp-fast`. yt-dlp runs with a minimal
environment and ignores any user yt-dlp config or plugins.

## Configuration

```bash
cp config.example.json config.json
chmod 600 config.json
```

| Field | Description |
|-------|-------------|
| `token` | Discord bot token |
| `startup_message` | Message logged on startup |
| `status_playing_game` | Discord "Playing" status |
| `command_prefix` | Command prefix (default: `!`) |
| `command_channel_ids` | Channel IDs where commands are accepted, as an array or a labeled object of numbers (old `channel_id` still works) |
| `response_channel_id` | Optional channel ID (or one-entry labeled object) for bot replies; defaults to the command channel |
| `reaction_image` | Emoji for "Now playing" messages |
| `idle_timeout_minutes` | Disconnect after inactivity (1-1440; default 5) |
| `gateway_reconnect_timeout_seconds` | How long to wait for Discord to connect or reconnect before the bot exits (30-3600; default 180) |
| `playback_retry_attempts` | Extra attempts for network or rate-limit failures (0-5; default 2) |
| `playback_retry_initial_delay_ms` | Delay before the first retry; each next retry waits longer (100-10000; default 1000) |
| `default_volume_percent` | Volume when the bot joins a voice channel (0-200; default 100) |
| `opus_bitrate` | Opus bitrate in bits per second (6000-512000; default 96000) |
| `opus_complexity` | Opus encoder complexity (0-10; default 5) |
| `log_level` | Logging verbosity (`debug`, `info`, `warn`, `error`; default: `info`) |
| `youtube_resolver.yt_dlp_path` | Absolute path to the installed yt-dlp |
| `youtube_resolver.deno_path` | Absolute path to the installed Deno |
| `youtube_resolver.cache_path` | Absolute path to a writable cache directory for yt-dlp and Deno |
| `youtube_resolver.resolve_timeout_seconds` | Timeout for a video or search lookup (default 60) |
| `youtube_resolver.playlist_timeout_seconds` | Timeout for loading a playlist (default 60) |
| `youtube_resolver.prefetch_enabled` | Prepare the next track in advance (default `true`) |
| `youtube_resolver.force_ipv4` | Pass `-4` to yt-dlp to use IPv4 only (default `true`) |
| `youtube_resolver.player_clients` | Optional comma-separated YouTube player clients for yt-dlp; empty uses yt-dlp's default |

The bot refuses to start if a number, channel ID or `log_level` has the wrong type or is out of
range, and names the field.
The three resolver paths are required and must be absolute. In the example config, replace
`/absolute/path/to/discord-music-bot-cpp` with the place you cloned the repository to.

With prefetch on, the bot starts looking up a track as soon as it is queued, at the same time as it
joins the voice channel, and prepares the next track while the current one plays. With prefetch off,
each track is looked up when it starts.

Prepared links are reused only while they are fresh: if a link has an expiry time, at least five
minutes must be left; otherwise it is reused for at most 15 minutes. Live streams are always looked
up again. If a prepared track fails to play, the bot looks it up again instead of skipping it.

`!stop` and `!clear` cancel playlist loading. Playlists have size and time limits; when one is
reached, the bot queues what it has and says "(partial playlist)".

## Running

```bash
./build/music_bot [config.json]
```

## Process Supervision

The bot exits with a non-zero code if it cannot connect or reconnect to Discord within
`gateway_reconnect_timeout_seconds`. This covers reconnect stalls that DPP cannot recover from on
its own, so run the bot under a supervisor that restarts it.

A systemd unit is in [deploy/music-bot.service](deploy/music-bot.service). Set the user and paths,
then copy it to `/etc/systemd/system/`. The important part is:

```ini
[Service]
WorkingDirectory=/path/to/discord-music-bot-cpp
# If verify fails, the service stays stopped until the runtime is fixed.
ExecCondition=/path/to/discord-music-bot-cpp/scripts/manage-resolver-runtime.sh verify
ExecStart=/path/to/discord-music-bot-cpp/build/music_bot /path/to/discord-music-bot-cpp/config.json
Restart=always
RestartSec=5
```

## Architecture

- **Resolver** - Runs yt-dlp directly (no shell) with fixed arguments, timeouts, output limits and cancellation
- **Deno** - Given to yt-dlp to solve YouTube's JavaScript challenges
- **HTTP headers** - FFmpeg opens the stream with the same headers yt-dlp chose for it
- **Resolution coordinator** - Looks up the current track first and the next one in advance; cancels lookups that queue changes made useless
- **In-process decoder** - Uses libavformat/libavcodec/libswresample without subprocesses
- **Lock-free ring buffer** - Playback starts once 10 frames (200 ms) are decoded
- **Consumer thread** - Encodes to Opus and sends a frame every 20 ms on a fixed schedule, so a late wakeup does not add drift
- **Play request worker** - Expands playlists and adds tracks to the queue

Latency logs show how long each step takes, from the command to the first audio packet. Signed media
URLs and request headers are never logged.

## Testing

```bash
cmake --build build --parallel 2
ctest --test-dir build --output-on-failure
```

The tests use fake executables and local HTTP servers, so they need no Discord connection and no
internet. To test real YouTube playback by hand:

```bash
cmake --build build --target resolver_ffmpeg_smoke
./build/resolver_ffmpeg_smoke config.json "<YouTube URL or search query>"
```

## Updating Resolver Runtimes

Runtimes never update themselves. To upgrade, change the versions, URLs and SHA-256 sums in
`resolver-runtime.lock` (check them against the upstream release page), then run `install` and
`verify`. To roll back, restore the old lock file and run `install` again.

Old versions stay under `.runtime/releases/` for rollback and are never deleted automatically. If
you clean up by hand, do not delete anything `.runtime/active-generation` points to.

After pulling a new version of this repository, run `install` once before `verify`.

## License

MIT

---

## Author's Setup (Optional Reference)

This project was developed with:

- Clang 21 on WSL2 (Ubuntu)
- Conan 2.x with custom profile for clang
- CMake with Unix Makefiles generator

Example Conan profile (`~/.conan2/profiles/clang`):

```ini
[settings]
arch=x86_64
build_type=Release
compiler=clang
compiler.cppstd=23
compiler.version=20
os=Linux

[buildenv]
CC=clang-21
CXX=clang++-21
```

Build with profile:

```bash
conan install . --output-folder=build --build=missing --profile=clang
cmake --preset conan-release -DMUSIC_BOT_NATIVE_ARCH=ON
cmake --build build --parallel 2
```

`-DMUSIC_BOT_NATIVE_ARCH=ON` adds `-march=native`. It is off by default so the binary runs on any
x86_64 machine.
