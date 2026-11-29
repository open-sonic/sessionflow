#pragma once

#include "model/project.hpp"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace sessionflow
{

struct MidiFileTrack
{
    std::string name{};
    std::uint8_t channel = 0; // 0 to 15
    MidiClip clip{};

    bool operator==(const MidiFileTrack&) const = default;
};

struct MidiFile
{
    std::vector<MidiFileTrack> tracks{};
    TempoMap tempoMap{};

    bool operator==(const MidiFile&) const = default;
};

// Parses a Standard MIDI File of format 0 or 1 with a ticks-per-quarter division. Every channel
// with notes or controllers in a track becomes one clip at position 0 that lasts until the
// track's end, with notes sorted by start and pitch. Positions are rescaled to ticksPerBeat.
// Messages the model has no place for, such as pitch bend and sysex, are dropped. Returns
// nothing for malformed data, format 2, SMPTE timing and lengths over 2^40 ticks.
std::optional<MidiFile> parseMidiFile(std::span<const std::uint8_t> bytes);

// Writes format 1 at ticksPerBeat: a tempo track, then one track per entry on its channel.
// Events go at the clip's position plus their offset. Velocities of 0 are written as 1, since
// a note-on with velocity 0 means note-off. A note ends where the next one of its pitch
// starts, since a file can't tell overlapping notes of one pitch apart. Returns nothing if a
// position, tempo, time signature or channel doesn't fit the format.
std::optional<std::vector<std::uint8_t>> serializeMidiFile(const MidiFile& file);

// Blocking file I/O, never on the audio thread. A failed write leaves an existing file as it was.
std::optional<MidiFile> readMidiFile(const std::filesystem::path& path);
bool writeMidiFile(const std::filesystem::path& path, const MidiFile& file);

} // namespace sessionflow
