# Architecture

Stack and library choices: [stack.md](stack.md).

## Modules

One directory and one CMake target per module. Every module starts with a small working piece and a test, so work begins on a building base.

| Directory | Target | Area | Contains today | Grows into |
|---|---|---|---|---|
| `src/core` | `sessionflow_core` | shared | Audio buffer, MIDI event, sample and tick time, SPSC queue, smoother, real-time marker, spdlog | Shared primitives only |
| `src/model` | `sessionflow_model` | Engine | Immutable `Project`, tracks with ids and mixer settings, audio and MIDI clips, notes, controller changes, automation lanes and tempo map on immer, undo `History` with gesture merging, JSON project file with nlohmann/json, autosave and crash recovery, relinking and collecting audio files | Full model, edit commands |
| `src/engine` | `sessionflow_engine` | Engine | `Processor` contract, `AudioIo` device streams and device listing with RtAudio, `TimeMap`, `Transport` with loop, `Metronome`, `SnapshotHandoff` of versions to the audio thread, `AudioGraph` with plugin delay compensation, rendered in parallel by `GraphRenderer`, `Mixer` with volume, pan, mute, solo, sends, group tracks, sidechains and main bus, `AutomationCurve` sample-accurate volume, pan and send automation, `LevelMeter` peak, RMS and clip per track and main bus | Recording, bounce, plugin parameter automation |
| `src/media` | `sessionflow_media` | Plugins | WAV, FLAC and MP3 decoding and streaming with dr_libs, resampling with r8brain, waveform peak cache | Warping |
| `src/midi` | `sessionflow_midi` | Plugins | MIDI inputs with libremidi, hot-plugging, timestamped input queues, MIDI file import and export | MIDI input to the audio thread, recording, quantize |
| `src/plugins` | `sessionflow_plugins` | Plugins | Default VST3 and CLAP folders per platform, `HostedProcessor` and the `runPluginHost()` loop over shared memory, no host executable yet | Host executable, VST3, CLAP, AU, scanner |
| `src/devices` | `sessionflow_devices` | Devices | `GainDevice`, the reference `Processor` | Built-in effects and instruments |
| `src/library` | `sessionflow_library` | App | SQLite connection and prepared statements, library index of samples, plugins and presets | Folder scanning |
| `src/app` | `sessionflow` | App | SDL3 window with Dear ImGui | All UI |

Dependencies point one way. Nothing depends on `app`, and `core` depends on nothing of ours.

```mermaid
flowchart LR
    app --> devices & plugins & media & midi & library
    devices --> engine
    plugins --> engine
    engine --> model --> core
    midi --> model
    media & midi & library --> core
```

## Contracts between areas

| Contract | Header | Implemented or used by |
|---|---|---|
| `Processor` | `engine/processor.hpp` | Plugin host nodes, built-in devices, clip players, mixer stages |
| `AudioBufferView`, `AudioBuffer` | `core/audio_buffer.hpp` | Everything that touches audio |
| `MidiEvent` | `core/midi_event.hpp` | MIDI input, MIDI clips, instruments |
| `SpscQueue` | `core/spsc_queue.hpp` | MIDI input, snapshot handoff, recording |
| `LinearSmoother` | `core/smoother.hpp` | Mixer, built-in devices |
| `AudioCallback` | `engine/audio_callback.hpp` | The engine graph root, `tools/audio_check` |
| `SampleCount` | `core/time.hpp` | Transport, processors, audio file offsets |
| `TimeMap` | `engine/time_map.hpp` | Transport, metronome, clip players, automation, UI rulers |
| `TransportSegment` | `engine/transport.hpp` | Everything that renders on the timeline |
| `AudioGraph`, `GraphNode` | `engine/audio_graph.hpp` | Everything that builds the processing graph: tracks, mixer, plugins |
| `TrackSources` | `engine/mixer.hpp` | Clip players, instruments and device chains that play on a track |
| `AutomationCurve` | `engine/automation.hpp` | Mixer strips, later plugin parameters |
| `SnapshotHandoff` | `engine/snapshot_handoff.hpp` | Project versions and compiled audio graphs on their way to the audio thread |
| `TickCount`, `ticksPerBeat` | `core/time.hpp` | Model, transport, automation |

Change a contract in its own PR and ask the areas that use it to review.

## Threads

| Thread | Does | Never |
|---|---|---|
| Audio | Reads model snapshots, runs processors, pushes to queues | Allocates, locks, does I/O, logs, throws |
| UI | Builds edit commands, reads meters and state | Waits on the audio thread |
| Graph workers | Run graph nodes in parallel with the audio thread during a block | Same as audio |
| Workers | Disk streaming, peaks, scanning, saving, freeing old snapshots | Touches UI state |

One exception: `HostedProcessor` waits for its plugin host process, bounded by half a block and by the `HostDeadline` that all of them share in one audio callback.

Mark audio-thread functions `SESSIONFLOW_NONBLOCKING` from `core/realtime.hpp`. Clang 20+ then rejects blocking calls inside them.

## Adding code

- New library: declare it in `cmake/Dependencies.cmake`, pinned to a tag or commit, and link it privately from the module that owns it.
- New module: add `src/<name>` with its own target when the first issue needs it, and add a row above.
- Tests go in `tests/`, one file per unit. DSP helpers are in `tests/support/signals.hpp`.
- CI also runs the tests under RealtimeSanitizer with Clang 20 (`cmake --preset rtsan`, then the same for `--build` and `ctest`). Allowed blocking calls go in `tools/rtsan_suppressions.txt`.
- Tests that need audio hardware carry the hidden tag `[.hardware]`, so CI skips them. Run them with `sessionflow_tests "[hardware]"`. `sessionflow_audio_check` in `tools/` plays a sine and reports late blocks, for example `--api WASAPI --buffer 64`.
- Branch per Linear issue, named `<type>/sf-<number>-<short-slug>` with the Conventional Commits type, for example `feat/sf-9-rtaudio-device-io`. The issue ID links the PR in Linear.
- PR title in Conventional Commits form, like the commits. Open it against `main` and keep CI green.
