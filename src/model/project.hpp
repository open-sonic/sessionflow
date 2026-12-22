#pragma once

#include "core/time.hpp"

#include <immer/flex_vector.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <variant>

namespace sessionflow
{

// Immutable project state. Every edit returns a new Project that shares unchanged parts
// with the old one, so undo keeps old versions and the audio thread reads them lock-free.

struct Note
{
    std::uint8_t pitch = 60;
    std::uint8_t velocity = 100;
    TickCount start = 0; // relative to the clip start
    TickCount length = ticksPerBeat;

    bool operator==(const Note&) const = default;
};

// A MIDI controller value inside a clip, for the track's instrument. Kept as MIDI, because
// automation lanes hold normalized parameters. Mixer automation is separate, so CC 7 and
// track volume both apply. Control changes only for now: no channel, pitch bend, aftertouch
// or program change.
struct ControlChange
{
    TickCount position = 0;      // relative to the clip start
    std::uint8_t controller = 0; // 0 to 127
    std::uint8_t value = 0;      // 0 to 127

    bool operator==(const ControlChange&) const = default;
};

struct MidiClip
{
    TickCount position = 0;
    TickCount length = 0;
    immer::flex_vector<Note> notes{}; // sorted by start, then pitch
    // Sorted by position. Events at the same position keep their order, which RPN, NRPN and
    // 14-bit controller pairs depend on.
    immer::flex_vector<ControlChange> controlChanges{};

    bool operator==(const MidiClip&) const = default;
};

struct AudioClip
{
    TickCount position = 0;
    TickCount length = 0;
    std::string filePath{};
    SampleCount sourceOffset = 0; // first sample of the file that plays at position
    float gain = 1.0f;            // linear

    bool operator==(const AudioClip&) const = default;
};

using Clip = std::variant<AudioClip, MidiClip>;

using TrackId = std::uint64_t;

struct AutomationPoint
{
    TickCount position = 0;
    double value = 0.0; // normalized 0 to 1, the parameter maps it to its own range
    // Bends the way to the next point, -1 to 1. 0 is a straight line, above 0 the value
    // changes slowly first and fast at the end, below 0 the other way round.
    double curve = 0.0;

    bool operator==(const AutomationPoint&) const = default;
};

// Values of a track's mixer parameters are normalized: volume and send levels run 0 to
// maxVolume, pan -1 to 1.
inline constexpr std::string_view volumeParameter = "volume";
inline constexpr std::string_view panParameter = "pan";
// The lane of the track's send to target.
std::string sendParameter(TrackId target);

struct AutomationLane
{
    std::string parameterId{};
    immer::flex_vector<AutomationPoint> points{}; // sorted by position

    bool operator==(const AutomationLane&) const = default;
};

struct TempoEvent
{
    TickCount position = 0;
    double bpm = 120.0;

    bool operator==(const TempoEvent&) const = default;
};

struct TimeSignatureEvent
{
    TickCount position = 0;
    int numerator = 4;
    int denominator = 4;

    bool operator==(const TimeSignatureEvent&) const = default;
};

// Events sorted by position. The first event of each list sits at tick 0.
struct TempoMap
{
    immer::flex_vector<TempoEvent> tempos{TempoEvent{}};
    immer::flex_vector<TimeSignatureEvent> timeSignatures{TimeSignatureEvent{}};

    bool operator==(const TempoMap&) const = default;
};

// Linear gain of about +6 dB, the highest volume and send level.
constexpr float maxVolume = 2.0f;

// Feeds a track's signal into another track, usually a return track with shared effects.
struct Send
{
    TrackId target = 0;
    float level = 1.0f; // linear, 0 to maxVolume
    // Taps the signal before the track's volume and pan, so only the send level decides how
    // much reaches the target.
    bool isPreFader = false;

    bool operator==(const Send&) const = default;
};

struct TrackMixer
{
    float volume = 1.0f; // linear, 0 to maxVolume
    float pan = 0.0f;    // -1 left to 1 right
    bool isMuted = false;
    bool isSoloed = false;
    // The group track this track plays into. Empty for the main bus.
    std::optional<TrackId> output{};
    immer::flex_vector<Send> sends{}; // at most one per target
    // The track whose signal, after its devices and before its volume, reaches the sidechain
    // input of this track's devices. Keeps working while that track is muted or turned down.
    std::optional<TrackId> sidechain{};

    bool operator==(const TrackMixer&) const = default;
};

// Audio, MIDI, group and return tracks are all this one type. A group track is one other
// tracks play into, a return track one that sends feed.
struct Track
{
    TrackId id = 0; // unique in the project, set by addTrack()
    std::string name{};
    immer::flex_vector<Clip> clips{};
    immer::flex_vector<AutomationLane> automation{};
    TrackMixer mixer{};

    bool operator==(const Track&) const = default;
};

struct Project
{
    immer::flex_vector<Track> tracks{};
    TempoMap tempoMap{};
    float mainVolume = 1.0f; // linear, 0 to maxVolume

    bool operator==(const Project&) const = default;
};

// Appends track with a new id, one above the highest in use.
Project addTrack(const Project& project, Track track);

// Null when no track has id.
const Track* findTrack(const Project& project, TrackId id);

// Whether the audio of track from reaches track to through outputs, sends and sidechains, or
// from is to. Routing to into from would then make a loop.
bool feeds(const Project& project, TrackId from, TrackId to);

} // namespace sessionflow
