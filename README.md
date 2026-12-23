# obs-audio-multichannel (experimental)

An OBS Studio plugin that plays a file or a network stream (SRT, UDP, RTMP, HLS... anything FFmpeg opens)
and gives **each audio stream of the input its own mixer fader**, so streams can be mixed, filtered,
monitored and routed to distinct tracks independently.

Built against OBS **33.0.1** and the matching obs-deps (FFmpeg 8, the same DLLs OBS ships).

## Sources

### Multichannel Media Source

Video, plus **one** audio stream of your choice (or none).

**One fader per audio stream, automatically:** as soon as the input opens, a *Multichannel Audio Track* source
is created for every other audio stream, named for example `Media - Audio 2 [deu]`. The media source owns these
track sources and reports them as active children, so they appear in the audio mixer whenever the media source
is shown, without being added to any scene. They're saved with the scene collection, so volume, filters, monitoring
and track routing persist. Renaming the media source renames them, and deleting it deletes them.

**Media controls (local files):** play / pause, stop, restart and the seek bar work from the OBS media controls,
the source's context menu and hotkeys. Pausing freezes the clock of every stream, so all faders stay in sync. For
network inputs, stop / restart reconnects.

| Setting | |
|---|---|
| Local file / File / Input (URL) | e.g. `srt://192.168.1.10:9000?mode=caller&latency=200000`, `srt://0.0.0.0:9000?mode=listener`, `udp://@239.0.0.1:1234` |
| Input format | Force the demuxer (`mpegts`...). Empty = autodetect |
| FFmpeg options | `key=value` separated by spaces, passed to `avformat_open_input` |
| Loop | Local files only. Loops without a gap |
| Restart playback when source becomes active | Local files only |
| Buffer | Decoding look-ahead (default 300 ms). Live inputs add latency automatically if frames arrive late |
| Reconnect delay | Network inputs reconnect after an error or end of stream |
| Audio stream of this source / Channels | Which stream this source's own fader outputs |
| Create a mixer fader for every audio stream | On by default. Turn it off to create *Multichannel Audio Track* sources by hand |

The properties also show the detected streams (codec, channels, language, title) and the status.

### Multichannel Audio Track

Audio-only source outputting one audio stream of a *Multichannel Media Source*:

- **Media source**: linked by UUID, so renaming the media source doesn't break the link.
- **Audio stream**: which stream of that source to output.
- **Channels**: the whole stream (up to 8 channels), a stereo pair (`3 + 4`), or a single channel as mono.
  This lets you split discrete multichannel feeds (e.g. 8 mono channels in one stream) into separate faders.

Each track is a regular OBS audio source: it has its own fader, filters, monitoring, sync offset and
*Advanced Audio Properties* track routing.

## How it works

The media source runs two threads per input:

- **Read thread**: demuxes the input and decodes the best video stream and **every** audio stream. It maps each
  frame's timestamp onto the system clock and inserts it into a queue sorted by due time. Reading stays
  `buffer` ahead of real time, measured on the stream that is furthest behind. This matters because containers
  interleave streams with an offset (MPEG-TS often puts audio about 1 s ahead of the matching video).
- **Output thread**: when a frame is due, outputs it with `obs_source_output_video`, and outputs audio blocks
  on the media source and on every linked track with `obs_source_output_audio`, all with the same timestamps.

Timestamp jumps (wraps, splices) and clock drift resync the clock automatically.

## Download

Get the [latest release](https://github.com/thelan/obs-audio-multichannel/releases/latest):

| System | File |
|---|---|
| Windows x64 | `obs-audio-multichannel-<version>-windows-x64.zip` |
| Ubuntu 24.04 x86_64, per user | `obs-audio-multichannel-<version>-ubuntu-24.04-x86_64-user.tar.gz` |
| Ubuntu 24.04 x86_64, system wide | `obs-audio-multichannel-<version>-ubuntu-24.04-x86_64-system.tar.gz` |

## Build (Windows)

Requirements: Visual Studio 2022 (C++ workload), Windows SDK 10.0.26100, CMake 3.28+.

```powershell
cmake --preset windows-x64          # first run downloads OBS sources + obs-deps into .deps (~1 GB)
cmake --build --preset windows-x64
cmake --install build_x64 --prefix release --config RelWithDebInfo
```

## Install

### Windows

Close OBS. Extract the release zip, then copy the `obs-audio-multichannel` folder (from the zip, or from
`release\` if you built it yourself) to `C:\ProgramData\obs-studio\plugins\`.
To uninstall, delete that folder.

The OBS log (`%APPDATA%\obs-studio\logs`) has `[obs-audio-multichannel]` lines: the detected streams, and
every 10 s at debug level the output rate, the number of late frames and the queue depth.

### Linux (Ubuntu 24.04 x86_64)

The Linux builds are made for OBS from the official PPA (`ppa:obsproject/obs-studio`).
Close OBS, download one of the two archives, then run the matching command.

Per user (recommended):

```sh
mkdir -p ~/.config/obs-studio/plugins
tar -xzf obs-audio-multichannel-*-ubuntu-24.04-x86_64-user.tar.gz -C ~/.config/obs-studio/plugins
```

System wide:

```sh
sudo tar -xzf obs-audio-multichannel-*-ubuntu-24.04-x86_64-system.tar.gz -C /
```

To uninstall a per-user install, delete `~/.config/obs-studio/plugins/obs-audio-multichannel`.

## Limitations (experimental)

- Software video decoding only (no hardware decoding yet).
- "All channels" mode outputs at most 8 channels, mapped onto the OBS speaker layouts. Use stereo pairs or mono
  channels for discrete feeds.
- Audio streams are identified by their position among the input's audio streams. If a live feed changes its
  stream layout, the tracks follow the new positions.
