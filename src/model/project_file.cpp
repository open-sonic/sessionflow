#include "model/project_file.hpp"

#include "core/utf8_path.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <limits>
#include <random>
#include <system_error>
#include <tuple>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>
#endif

namespace sessionflow
{

namespace
{

// Keeps keys in the order written, so files read well and diff cleanly.
using Json = nlohmann::ordered_json;

constexpr std::string_view s_formatName = "sessionflow-project";

// Same limit as MIDI import: over 30 000 hours at any tempo, and far from int64 overflow
// when converted to samples.
constexpr std::int64_t s_maxPosition = std::int64_t{1} << 40;
constexpr double s_minBpm = 1.0;
constexpr double s_maxBpm = 1000.0;
constexpr std::int64_t s_maxMidiValue = 127;
constexpr std::int64_t s_maxNumerator = 255; // what a MIDI file can hold
constexpr std::int64_t s_maxDenominator = 64;
// Ids are written as JSON integers, which this library reads up to int64.
constexpr std::int64_t s_maxTrackId = std::numeric_limits<std::int64_t>::max();

// Writing.

std::string relativeAudioPath(const std::string& filePath, const std::filesystem::path& projectDirectory)
{
    const std::filesystem::path path = fromUtf8(filePath);
    if (path.is_absolute() && path.root_name() == projectDirectory.root_name())
    {
        const std::filesystem::path relative = path.lexically_relative(projectDirectory);
        if (!relative.empty())
        {
            const std::u8string generic = relative.generic_u8string();
            return {reinterpret_cast<const char*>(generic.data()), generic.size()};
        }
    }
    const std::u8string generic = path.generic_u8string();
    return {reinterpret_cast<const char*>(generic.data()), generic.size()};
}

Json clipToJson(const Clip& clip, const std::filesystem::path& projectDirectory)
{
    if (const auto* audio = std::get_if<AudioClip>(&clip))
    {
        return {
            {"type", "audio"},
            {"position", audio->position},
            {"length", audio->length},
            {"file", relativeAudioPath(audio->filePath, projectDirectory)},
            {"sourceOffset", audio->sourceOffset},
            {"gain", audio->gain},
        };
    }

    const MidiClip& midi = std::get<MidiClip>(clip);
    Json notes = Json::array();
    for (const Note& note : midi.notes)
    {
        notes.push_back({
            {"start", note.start},
            {"length", note.length},
            {"pitch", note.pitch},
            {"velocity", note.velocity},
        });
    }
    Json controlChanges = Json::array();
    for (const ControlChange& change : midi.controlChanges)
    {
        controlChanges.push_back({
            {"position", change.position},
            {"controller", change.controller},
            {"value", change.value},
        });
    }
    return {
        {"type", "midi"},
        {"position", midi.position},
        {"length", midi.length},
        {"notes", std::move(notes)},
        {"controlChanges", std::move(controlChanges)},
    };
}

Json trackToJson(const Track& track, const std::filesystem::path& projectDirectory)
{
    Json clips = Json::array();
    for (const Clip& clip : track.clips)
    {
        clips.push_back(clipToJson(clip, projectDirectory));
    }
    Json automation = Json::array();
    for (const AutomationLane& lane : track.automation)
    {
        Json points = Json::array();
        for (const AutomationPoint& point : lane.points)
        {
            points.push_back({{"position", point.position}, {"value", point.value}, {"curve", point.curve}});
        }
        automation.push_back({{"parameter", lane.parameterId}, {"points", std::move(points)}});
    }
    Json sends = Json::array();
    for (const Send& send : track.mixer.sends)
    {
        sends.push_back({{"target", send.target}, {"level", send.level}, {"preFader", send.isPreFader}});
    }
    const Json mixer = {
        {"volume", track.mixer.volume},
        {"pan", track.mixer.pan},
        {"muted", track.mixer.isMuted},
        {"soloed", track.mixer.isSoloed},
        {"output", track.mixer.output ? Json(*track.mixer.output) : Json(nullptr)},
        {"sends", std::move(sends)},
        {"sidechain", track.mixer.sidechain ? Json(*track.mixer.sidechain) : Json(nullptr)},
    };
    return {
        {"id", track.id},
        {"name", track.name},
        {"mixer", mixer},
        {"clips", std::move(clips)},
        {"automation", std::move(automation)},
    };
}

Json tempoMapToJson(const TempoMap& tempoMap)
{
    Json tempos = Json::array();
    for (const TempoEvent& tempo : tempoMap.tempos)
    {
        tempos.push_back({{"position", tempo.position}, {"bpm", tempo.bpm}});
    }
    Json timeSignatures = Json::array();
    for (const TimeSignatureEvent& signature : tempoMap.timeSignatures)
    {
        timeSignatures.push_back({
            {"position", signature.position},
            {"numerator", signature.numerator},
            {"denominator", signature.denominator},
        });
    }
    return {{"tempos", std::move(tempos)}, {"timeSignatures", std::move(timeSignatures)}};
}

// Reading.

// A JSON value and where it sits in the file, so every error names the field.
class Field
{
  public:
    Field(const Json& value, std::string where) : m_value(value), m_where(std::move(where))
    {
    }

    Field operator[](std::string_view key) const
    {
        if (!m_value.is_object())
        {
            fail("must be an object");
        }
        const std::string path = m_where.empty() ? std::string(key) : m_where + "." + std::string(key);
        const auto member = m_value.find(std::string(key));
        if (member == m_value.end())
        {
            throw ProjectFileError(path + " is missing");
        }
        return {*member, path};
    }

    std::vector<Field> elements() const
    {
        if (!m_value.is_array())
        {
            fail("must be an array");
        }
        std::vector<Field> result;
        result.reserve(m_value.size());
        for (std::size_t index = 0; index < m_value.size(); ++index)
        {
            result.emplace_back(m_value[index], m_where + "[" + std::to_string(index) + "]");
        }
        return result;
    }

    std::int64_t integer(std::int64_t min, std::int64_t max) const
    {
        const bool fitsInt64 =
            m_value.is_number_integer() &&
            (!m_value.is_number_unsigned() ||
             m_value.get<std::uint64_t>() <= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()));
        if (!fitsInt64 || m_value.get<std::int64_t>() < min || m_value.get<std::int64_t>() > max)
        {
            failRange(std::to_string(min), std::to_string(max));
        }
        return m_value.get<std::int64_t>();
    }

    double number(double min, double max) const
    {
        if (!m_value.is_number() || !(m_value.get<double>() >= min && m_value.get<double>() <= max))
        {
            failRange(Json(min).dump(), Json(max).dump());
        }
        return m_value.get<double>();
    }

    bool boolean() const
    {
        if (!m_value.is_boolean())
        {
            fail("must be true or false");
        }
        return m_value.get<bool>();
    }

    bool isNull() const noexcept
    {
        return m_value.is_null();
    }

    std::string text() const
    {
        if (!m_value.is_string())
        {
            fail("must be a string");
        }
        return m_value.get<std::string>();
    }

    [[noreturn]] void fail(std::string_view problem) const
    {
        throw ProjectFileError(m_where + " " + std::string(problem));
    }

  private:
    [[noreturn]] void failRange(const std::string& min, const std::string& max) const
    {
        fail("must be " + min + " to " + max + ", got " + m_value.dump());
    }

    const Json& m_value;
    std::string m_where;
};

TickCount position(const Field& field)
{
    return field.integer(0, s_maxPosition);
}

std::uint8_t midiValue(const Field& field)
{
    return static_cast<std::uint8_t>(field.integer(0, s_maxMidiValue));
}

// Model lists are sorted. A file that breaks that would mislead every reader of the model.
template <typename T, typename Key>
void requireSorted(const std::vector<Field>& fields, const std::vector<T>& values, Key key)
{
    for (std::size_t index = 1; index < values.size(); ++index)
    {
        if (key(values[index]) < key(values[index - 1]))
        {
            fields[index].fail("is out of order");
        }
    }
}

MidiClip midiClipFromJson(const Field& clip)
{
    MidiClip result{.position = position(clip["position"]), .length = position(clip["length"])};

    const std::vector<Field> noteFields = clip["notes"].elements();
    std::vector<Note> notes;
    notes.reserve(noteFields.size());
    for (const Field& note : noteFields)
    {
        notes.push_back({
            .pitch = midiValue(note["pitch"]),
            .velocity = midiValue(note["velocity"]),
            .start = position(note["start"]),
            .length = position(note["length"]),
        });
    }
    requireSorted(noteFields, notes, [](const Note& note) { return std::tuple(note.start, note.pitch); });
    result.notes = immer::flex_vector<Note>(notes.begin(), notes.end());

    const std::vector<Field> changeFields = clip["controlChanges"].elements();
    std::vector<ControlChange> changes;
    changes.reserve(changeFields.size());
    for (const Field& change : changeFields)
    {
        changes.push_back({
            .position = position(change["position"]),
            .controller = midiValue(change["controller"]),
            .value = midiValue(change["value"]),
        });
    }
    requireSorted(changeFields, changes, [](const ControlChange& change) { return change.position; });
    result.controlChanges = immer::flex_vector<ControlChange>(changes.begin(), changes.end());
    return result;
}

AudioClip audioClipFromJson(const Field& clip, const std::filesystem::path& projectDirectory)
{
    std::filesystem::path file = fromUtf8(clip["file"].text());
    if (file.is_relative())
    {
        file = (projectDirectory / file).lexically_normal();
    }
    return {
        .position = position(clip["position"]),
        .length = position(clip["length"]),
        .filePath = toUtf8(file),
        .sourceOffset = position(clip["sourceOffset"]),
        .gain = static_cast<float>(clip["gain"].number(0.0, std::numeric_limits<float>::max())),
    };
}

Clip clipFromJson(const Field& clip, const std::filesystem::path& projectDirectory)
{
    const Field type = clip["type"];
    const std::string name = type.text();
    if (name == "audio")
    {
        return audioClipFromJson(clip, projectDirectory);
    }
    if (name == "midi")
    {
        return midiClipFromJson(clip);
    }
    type.fail("must be \"audio\" or \"midi\", got \"" + name + "\"");
}

AutomationLane automationLaneFromJson(const Field& lane)
{
    const std::vector<Field> pointFields = lane["points"].elements();
    std::vector<AutomationPoint> points;
    points.reserve(pointFields.size());
    for (const Field& point : pointFields)
    {
        points.push_back({
            .position = position(point["position"]),
            .value = point["value"].number(0.0, 1.0),
            .curve = point["curve"].number(-1.0, 1.0),
        });
    }
    requireSorted(pointFields, points, [](const AutomationPoint& point) { return point.position; });
    return {.parameterId = lane["parameter"].text(),
            .points = immer::flex_vector<AutomationPoint>(points.begin(), points.end())};
}

TrackId trackId(const Field& field)
{
    return static_cast<TrackId>(field.integer(1, s_maxTrackId));
}

float volume(const Field& field)
{
    return static_cast<float>(field.number(0.0, maxVolume));
}

TrackMixer trackMixerFromJson(const Field& mixer)
{
    TrackMixer result{
        .volume = volume(mixer["volume"]),
        .pan = static_cast<float>(mixer["pan"].number(-1.0, 1.0)),
        .isMuted = mixer["muted"].boolean(),
        .isSoloed = mixer["soloed"].boolean(),
    };
    const Field output = mixer["output"];
    if (!output.isNull())
    {
        result.output = trackId(output);
    }
    const Field sidechain = mixer["sidechain"];
    if (!sidechain.isNull())
    {
        result.sidechain = trackId(sidechain);
    }
    for (const Field& send : mixer["sends"].elements())
    {
        result.sends = std::move(result.sends)
                           .push_back({
                               .target = trackId(send["target"]),
                               .level = volume(send["level"]),
                               .isPreFader = send["preFader"].boolean(),
                           });
    }
    return result;
}

Track trackFromJson(const Field& track, const std::filesystem::path& projectDirectory)
{
    Track result{
        .id = trackId(track["id"]),
        .name = track["name"].text(),
        .mixer = trackMixerFromJson(track["mixer"]),
    };
    for (const Field& clip : track["clips"].elements())
    {
        result.clips = std::move(result.clips).push_back(clipFromJson(clip, projectDirectory));
    }
    for (const Field& lane : track["automation"].elements())
    {
        result.automation = std::move(result.automation).push_back(automationLaneFromJson(lane));
    }
    return result;
}

// Every output, send and sidechain must connect to another track of the project, without a
// loop back.
void requireRouting(const Project& project, const std::vector<Field>& trackFields)
{
    std::unordered_set<TrackId> ids;
    for (std::size_t index = 0; index < project.tracks.size(); ++index)
    {
        const TrackId id = project.tracks[index].id;
        if (!ids.insert(id).second)
        {
            trackFields[index]["id"].fail("is used by another track: " + std::to_string(id));
        }
    }

    auto requireTarget = [&](const Field& field, TrackId from, TrackId target)
    {
        if (!ids.contains(target))
        {
            field.fail("names no track: " + std::to_string(target));
        }
        if (feeds(project, target, from))
        {
            field.fail("routes track " + std::to_string(from) + " back into itself");
        }
    };
    for (std::size_t index = 0; index < project.tracks.size(); ++index)
    {
        const Track& track = project.tracks[index];
        const Field mixer = trackFields[index]["mixer"];
        if (track.mixer.output)
        {
            requireTarget(mixer["output"], track.id, *track.mixer.output);
        }
        const std::vector<Field> sendFields = mixer["sends"].elements();
        std::unordered_set<TrackId> targets;
        for (std::size_t send = 0; send < sendFields.size(); ++send)
        {
            const TrackId target = track.mixer.sends[send].target;
            requireTarget(sendFields[send]["target"], track.id, target);
            if (!targets.insert(target).second)
            {
                sendFields[send]["target"].fail("repeats an earlier send's target: " + std::to_string(target));
            }
        }
        if (track.mixer.sidechain)
        {
            const Field field = mixer["sidechain"];
            const TrackId source = *track.mixer.sidechain;
            if (!ids.contains(source))
            {
                field.fail("names no track: " + std::to_string(source));
            }
            if (feeds(project, track.id, source))
            {
                field.fail("routes track " + std::to_string(track.id) + " back into itself");
            }
        }
    }
}

// TimeMap needs a first event at tick 0 and strictly rising positions after it.
template <typename T>
void requireTimeline(const Field& list, const std::vector<Field>& fields, const std::vector<T>& events)
{
    if (events.empty())
    {
        list.fail("must not be empty");
    }
    if (events.front().position != 0)
    {
        fields.front()["position"].fail("must be 0 for the first event");
    }
    for (std::size_t index = 1; index < events.size(); ++index)
    {
        if (events[index].position <= events[index - 1].position)
        {
            fields[index]["position"].fail("must be after the previous event's");
        }
    }
}

TempoMap tempoMapFromJson(const Field& tempoMap)
{
    const Field tempoList = tempoMap["tempos"];
    const std::vector<Field> tempoFields = tempoList.elements();
    std::vector<TempoEvent> tempos;
    tempos.reserve(tempoFields.size());
    for (const Field& tempo : tempoFields)
    {
        tempos.push_back({.position = position(tempo["position"]), .bpm = tempo["bpm"].number(s_minBpm, s_maxBpm)});
    }
    requireTimeline(tempoList, tempoFields, tempos);

    const Field signatureList = tempoMap["timeSignatures"];
    const std::vector<Field> signatureFields = signatureList.elements();
    std::vector<TimeSignatureEvent> signatures;
    signatures.reserve(signatureFields.size());
    for (const Field& signature : signatureFields)
    {
        const Field denominator = signature["denominator"];
        const std::int64_t value = denominator.integer(1, s_maxDenominator);
        if ((value & (value - 1)) != 0)
        {
            denominator.fail("must be a power of two, got " + std::to_string(value));
        }
        signatures.push_back({
            .position = position(signature["position"]),
            .numerator = static_cast<int>(signature["numerator"].integer(1, s_maxNumerator)),
            .denominator = static_cast<int>(value),
        });
    }
    requireTimeline(signatureList, signatureFields, signatures);

    return {
        .tempos = immer::flex_vector<TempoEvent>(tempos.begin(), tempos.end()),
        .timeSignatures = immer::flex_vector<TimeSignatureEvent>(signatures.begin(), signatures.end()),
    };
}

// Saving.

std::filesystem::path temporaryPathFor(const std::filesystem::path& file)
{
    std::random_device random;
    const std::uint64_t suffix = (std::uint64_t{random()} << 32) | random();
    std::filesystem::path name = file.filename();
    name += "." + std::to_string(suffix) + ".tmp";
    return file.parent_path() / name;
}

#if defined(_WIN32)

[[noreturn]] void throwSaveError(const std::filesystem::path& file, std::string_view step)
{
    const std::string reason = std::system_category().message(static_cast<int>(GetLastError()));
    throw ProjectFileError("cannot save " + toUtf8(file) + ": " + std::string(step) + ": " + reason);
}

void writeDurably(const std::filesystem::path& file, const std::filesystem::path& temporary, std::string_view bytes)
{
    const HANDLE handle =
        CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
    {
        throwSaveError(file, "create temporary file");
    }
    bool isWritten = true;
    while (isWritten && !bytes.empty())
    {
        const auto chunk = static_cast<DWORD>(std::min<std::size_t>(bytes.size(), 1U << 30));
        DWORD written = 0;
        isWritten = WriteFile(handle, bytes.data(), chunk, &written, nullptr) != 0;
        bytes.remove_prefix(written);
    }
    const bool isFlushed = isWritten && FlushFileBuffers(handle) != 0;
    const DWORD writeError = GetLastError();
    CloseHandle(handle);
    if (!isFlushed)
    {
        SetLastError(writeError);
        throwSaveError(file, "write temporary file");
    }
    if (MoveFileExW(temporary.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) == 0)
    {
        throwSaveError(file, "replace project file");
    }
}

#else

[[noreturn]] void throwSaveError(const std::filesystem::path& file, std::string_view step)
{
    const std::string reason = std::generic_category().message(errno);
    throw ProjectFileError("cannot save " + toUtf8(file) + ": " + std::string(step) + ": " + reason);
}

// fsync() leaves the data in the drive's cache on macOS. F_FULLFSYNC flushes that too.
bool flushToDisk(int descriptor)
{
#if defined(__APPLE__)
    if (fcntl(descriptor, F_FULLFSYNC) == 0)
    {
        return true;
    }
#endif
    return fsync(descriptor) == 0;
}

void writeDurably(const std::filesystem::path& file, const std::filesystem::path& temporary, std::string_view bytes)
{
    const int descriptor = open(temporary.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
    if (descriptor < 0)
    {
        throwSaveError(file, "create temporary file");
    }
    bool isWritten = true;
    while (isWritten && !bytes.empty())
    {
        const ssize_t written = write(descriptor, bytes.data(), bytes.size());
        if (written < 0)
        {
            isWritten = errno == EINTR;
            continue;
        }
        bytes.remove_prefix(static_cast<std::size_t>(written));
    }
    const bool isFlushed = isWritten && flushToDisk(descriptor);
    const int writeError = errno;
    close(descriptor);
    if (!isFlushed)
    {
        errno = writeError;
        throwSaveError(file, "write temporary file");
    }
    if (rename(temporary.c_str(), file.c_str()) != 0)
    {
        throwSaveError(file, "replace project file");
    }
    // Makes the rename itself durable. Some file systems refuse fsync on a directory; the
    // project file is already complete under its name then, so that is not an error.
    const int directory = open(file.parent_path().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (directory >= 0)
    {
        flushToDisk(directory);
        close(directory);
    }
}

#endif

} // namespace

std::string serializeProject(const Project& project, const std::filesystem::path& projectDirectory)
{
    Json tracks = Json::array();
    for (const Track& track : project.tracks)
    {
        tracks.push_back(trackToJson(track, projectDirectory));
    }
    const Json file = {
        {"format", s_formatName},
        {"version", projectFileVersion},
        {"tempoMap", tempoMapToJson(project.tempoMap)},
        {"main", {{"volume", project.mainVolume}}},
        {"tracks", std::move(tracks)},
    };
    return file.dump(2) + "\n";
}

Project parseProject(std::string_view json, const std::filesystem::path& projectDirectory)
{
    Json document;
    try
    {
        document = Json::parse(json);
    }
    catch (const Json::parse_error& error)
    {
        throw ProjectFileError(std::string("not valid JSON: ") + error.what());
    }

    const Field root(document, "");
    const auto format = document.is_object() ? document.find("format") : document.end();
    if (format == document.end() || !format->is_string() || format->get<std::string>() != s_formatName)
    {
        throw ProjectFileError("not a Sessionflow project");
    }
    const std::int64_t version = root["version"].integer(1, std::numeric_limits<std::int64_t>::max());
    if (version > projectFileVersion)
    {
        throw ProjectFileError("saved by a newer Sessionflow: format version " + std::to_string(version) +
                               ", this build reads up to " + std::to_string(projectFileVersion));
    }

    Project project{
        .tempoMap = tempoMapFromJson(root["tempoMap"]),
        .mainVolume = volume(root["main"]["volume"]),
    };
    const std::vector<Field> trackFields = root["tracks"].elements();
    for (const Field& track : trackFields)
    {
        project.tracks = std::move(project.tracks).push_back(trackFromJson(track, projectDirectory));
    }
    requireRouting(project, trackFields);
    return project;
}

void saveProject(const std::filesystem::path& file, const Project& project)
{
    const std::filesystem::path absolute = std::filesystem::absolute(file);
    const std::string json = serializeProject(project, absolute.parent_path());
    const std::filesystem::path temporary = temporaryPathFor(absolute);
    try
    {
        writeDurably(absolute, temporary, json);
    }
    catch (const ProjectFileError&)
    {
        std::error_code ignored;
        std::filesystem::remove(temporary, ignored);
        throw;
    }
}

Project loadProject(const std::filesystem::path& file)
{
    const std::filesystem::path absolute = std::filesystem::absolute(file);
    std::ifstream stream(absolute, std::ios::binary);
    if (!stream)
    {
        throw ProjectFileError("cannot open " + toUtf8(absolute));
    }
    const std::string json{std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
    if (stream.bad())
    {
        throw ProjectFileError("cannot read " + toUtf8(absolute));
    }
    try
    {
        return parseProject(json, absolute.parent_path());
    }
    catch (const ProjectFileError& error)
    {
        throw ProjectFileError(toUtf8(absolute) + ": " + error.what());
    }
}

} // namespace sessionflow
