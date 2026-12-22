#include "model/project_file.hpp"
#include "support/temporary_directory.hpp"

#include "core/utf8_path.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <variant>

using namespace sessionflow;
using Catch::Matchers::ContainsSubstring;
using Catch::Matchers::Equals;

namespace
{

const std::filesystem::path s_projectDirectory = std::filesystem::temp_directory_path() / "Songs" / "Demo";

std::string audioPath(const std::string& relative)
{
    return toUtf8((s_projectDirectory / fromUtf8(relative)).lexically_normal());
}

// One of every model type, with values that don't survive a sloppy round trip: float gains
// that aren't short decimals, positions at the format's limit and non-ASCII names.
Project makeSong()
{
    const AudioClip drums{.position = 0,
                          .length = 16 * ticksPerBeat,
                          .filePath = audioPath("audio/Drüms 01.wav"),
                          .sourceOffset = 44100,
                          .gain = 0.8f};
    const AudioClip snare{.position = std::int64_t{1} << 40,
                          .length = 1,
                          .filePath = audioPath("../../Samples/snare.wav"),
                          .sourceOffset = 0,
                          .gain = 0.0f};
    const MidiClip chords{.position = 4 * ticksPerBeat,
                          .length = 8 * ticksPerBeat,
                          .notes = {Note{.pitch = 60, .velocity = 100, .start = 0, .length = ticksPerBeat},
                                    Note{.pitch = 64, .velocity = 1, .start = 0, .length = ticksPerBeat},
                                    Note{.pitch = 127, .velocity = 127, .start = 3, .length = 0}},
                          .controlChanges = {ControlChange{.position = 0, .controller = 101, .value = 0},
                                             ControlChange{.position = 0, .controller = 100, .value = 0},
                                             ControlChange{.position = 7, .controller = 7, .value = 127}}};
    const AutomationLane volume{.parameterId = "volume",
                                .points = {AutomationPoint{.position = 0, .value = 0.1, .curve = -0.3},
                                           AutomationPoint{.position = ticksPerBeat, .value = 1.0 / 3.0},
                                           AutomationPoint{.position = ticksPerBeat, .value = 1.0, .curve = 1.0}}};

    Project project{
        .tempoMap = {.tempos = {TempoEvent{.position = 0, .bpm = 137.3},
                                TempoEvent{.position = 32 * ticksPerBeat, .bpm = 90.0}},
                     .timeSignatures = {TimeSignatureEvent{.position = 0, .numerator = 7, .denominator = 8},
                                        TimeSignatureEvent{
                                            .position = 14 * ticksPerBeat, .numerator = 4, .denominator = 4}}},
        .mainVolume = 0.7f};
    project = addTrack(project, {.name = "Bus"});
    project = addTrack(project, {.name = "Reverb", .mixer = {.volume = 0.0f, .isMuted = true}});
    project = addTrack(project, {.name = "Drums",
                                 .clips = {drums, snare},
                                 .mixer = {.volume = 1.3f,
                                           .pan = -0.35f,
                                           .isSoloed = true,
                                           .output = 1,
                                           .sends = {Send{.target = 2, .level = 0.4f, .isPreFader = true}}}});
    project =
        addTrack(project, {.name = "Kéys ♪",
                           .clips = {chords},
                           .automation = {volume},
                           .mixer = {.pan = 1.0f, .sends = {Send{.target = 2, .level = maxVolume}}, .sidechain = 3}});
    return addTrack(project, {.name = ""});
}

// A minimal valid file with the given tracks, to test how one field is read.
std::string fileWithTrack(const std::string& tracks)
{
    return R"({"format": "sessionflow-project", "version": 1,
        "tempoMap": {"tempos": [{"position": 0, "bpm": 120}],
                     "timeSignatures": [{"position": 0, "numerator": 4, "denominator": 4}]},
        "main": {"volume": 1},
        "tracks": [)" +
           tracks + "]}";
}

std::string mixerWith(const std::string& output, const std::string& sends, const std::string& sidechain = "null")
{
    return R"("mixer": {"volume": 1, "pan": 0, "muted": false, "soloed": false, "output": )" + output +
           R"(, "sends": [)" + sends + R"(], "sidechain": )" + sidechain + "}";
}

const std::string s_mixer = mixerWith("null", "");

// A track without clips, with the given id, output, sends and sidechain.
std::string routedTrack(int id, const std::string& output, const std::string& sends = "",
                        const std::string& sidechain = "null")
{
    return R"({"id": )" + std::to_string(id) + R"(, "name": "", "clips": [], "automation": [], )" +
           mixerWith(output, sends, sidechain) + "}";
}

std::string sendTo(int target)
{
    return R"({"target": )" + std::to_string(target) + R"(, "level": 1, "preFader": false})";
}

std::string fileWithClip(const std::string& clip)
{
    return fileWithTrack(R"({"id": 1, "name": "A", )" + s_mixer + R"(, "automation": [], "clips": [)" + clip + "]}");
}

std::string fileWithTempoMap(const std::string& tempoMap)
{
    return R"({"format": "sessionflow-project", "version": 1, "tracks": [], "tempoMap": )" + tempoMap + "}";
}

std::string parseError(const std::string& json)
{
    try
    {
        parseProject(json, s_projectDirectory);
    }
    catch (const ProjectFileError& error)
    {
        return error.what();
    }
    return "no error";
}

} // namespace

TEST_CASE("every model type survives serializing and parsing")
{
    const Project song = makeSong();

    CHECK(parseProject(serializeProject(song, s_projectDirectory), s_projectDirectory) == song);
}

TEST_CASE("a new project survives serializing and parsing")
{
    CHECK(parseProject(serializeProject({}, s_projectDirectory), s_projectDirectory) == Project{});
}

TEST_CASE("audio paths are stored relative to the project with forward slashes")
{
    const std::string json = serializeProject(makeSong(), s_projectDirectory);

    CHECK_THAT(json, ContainsSubstring(R"("file": "audio/Drüms 01.wav")"));
    CHECK_THAT(json, ContainsSubstring(R"("file": "../../Samples/snare.wav")"));
    CHECK_THAT(json, !ContainsSubstring(toUtf8(s_projectDirectory)));
}

TEST_CASE("audio paths follow the project to another directory")
{
    const std::filesystem::path moved = std::filesystem::temp_directory_path() / "Backup" / "Demo";

    const Project loaded = parseProject(serializeProject(makeSong(), s_projectDirectory), moved);

    CHECK(std::get<AudioClip>(loaded.tracks[2].clips[0]).filePath ==
          toUtf8((moved / fromUtf8("audio/Drüms 01.wav")).lexically_normal()));
}

TEST_CASE("an absolute audio path in a file is kept")
{
    // Generic form, so the path needs no escaping inside the JSON string.
    const std::filesystem::path absolute = std::filesystem::temp_directory_path() / "elsewhere" / "kick.wav";
    const std::u8string generic = absolute.generic_u8string();
    const std::string json =
        fileWithClip(R"({"type": "audio", "position": 0, "length": 1, "file": ")" +
                     std::string(generic.begin(), generic.end()) + R"(", "sourceOffset": 0, "gain": 1})");

    const Project loaded = parseProject(json, s_projectDirectory);

    CHECK(fromUtf8(std::get<AudioClip>(loaded.tracks[0].clips[0]).filePath) == absolute);
}

TEST_CASE("a saved project loads back the same")
{
    const test::TemporaryDirectory directory;
    const std::filesystem::path file = directory.path() / "Demo.sessionflow";
    const Project song = makeSong();

    saveProject(file, song);

    CHECK(loadProject(file) == song);
}

TEST_CASE("saving replaces the previous file and leaves no temporary file behind")
{
    const test::TemporaryDirectory directory;
    const std::filesystem::path file = directory.path() / "Demo.sessionflow";

    saveProject(file, makeSong());
    saveProject(file, Project{});

    CHECK(loadProject(file) == Project{});
    CHECK(std::distance(std::filesystem::directory_iterator(directory.path()), {}) == 1);
}

TEST_CASE("saving into a missing directory fails and names the file")
{
    const test::TemporaryDirectory directory;
    const std::filesystem::path file = directory.path() / "missing" / "Demo.sessionflow";

    CHECK_THROWS_WITH(saveProject(file, makeSong()),
                      ContainsSubstring("cannot save") && ContainsSubstring(toUtf8(file.filename())));
    CHECK(std::filesystem::is_empty(directory.path()));
}

TEST_CASE("loading a missing file fails and names the file")
{
    const test::TemporaryDirectory directory;
    const std::filesystem::path file = directory.path() / "Gone.sessionflow";

    CHECK_THROWS_WITH(loadProject(file), ContainsSubstring("cannot open") && ContainsSubstring("Gone.sessionflow"));
}

TEST_CASE("a load error names the file and the field")
{
    const test::TemporaryDirectory directory;
    const std::filesystem::path file = directory.path() / "Broken.sessionflow";
    std::ofstream(file) << fileWithClip(
        R"({"type": "midi", "position": 0, "length": 1, "controlChanges": [],
            "notes": [{"pitch": 300, "velocity": 100, "start": 0, "length": 1}]})");

    CHECK_THROWS_WITH(loadProject(file),
                      ContainsSubstring("Broken.sessionflow: ") &&
                          ContainsSubstring("tracks[0].clips[0].notes[0].pitch must be 0 to 127, got 300"));
}

TEST_CASE("files that are not Sessionflow projects are refused")
{
    CHECK_THAT(parseError("{not json"), ContainsSubstring("not valid JSON"));
    CHECK_THAT(parseError("[]"), Equals("not a Sessionflow project"));
    CHECK_THAT(parseError(R"({"format": "other", "version": 1})"), Equals("not a Sessionflow project"));
}

TEST_CASE("files from a newer format version are refused")
{
    CHECK_THAT(parseError(R"({"format": "sessionflow-project", "version": 2})"),
               Equals("saved by a newer Sessionflow: format version 2, this build reads up to 1"));
}

TEST_CASE("values the model can't hold are refused with the field that holds them")
{
    CHECK_THAT(parseError(fileWithTrack(R"({"id": 1, "clips": [], "automation": []})")),
               Equals("tracks[0].name is missing"));
    CHECK_THAT(parseError(fileWithTrack(R"({"id": 1, "name": 5, "clips": [], "automation": []})")),
               Equals("tracks[0].name must be a string"));
    CHECK_THAT(parseError(fileWithClip(R"({"type": "video"})")),
               Equals(R"(tracks[0].clips[0].type must be "audio" or "midi", got "video")"));
    CHECK_THAT(parseError(fileWithClip(R"({"type": "midi", "position": -1, "length": 1, "notes": [],
                                          "controlChanges": []})")),
               Equals("tracks[0].clips[0].position must be 0 to 1099511627776, got -1"));
    CHECK_THAT(parseError(fileWithClip(R"({"type": "midi", "position": 1.5, "length": 1, "notes": [],
                                          "controlChanges": []})")),
               Equals("tracks[0].clips[0].position must be 0 to 1099511627776, got 1.5"));
    CHECK_THAT(parseError(fileWithClip(R"({"type": "audio", "position": 0, "length": 1, "file": "a.wav",
                                          "sourceOffset": 0, "gain": -1})")),
               ContainsSubstring("tracks[0].clips[0].gain must be 0.0 to "));
    CHECK_THAT(parseError(fileWithTrack(R"({"id": 1, "name": "A", "clips": [], )" + s_mixer + R"(,
                                           "automation": [{"parameter": "volume",
                                                           "points": [{"position": 0, "value": 2}]}]})")),
               Equals("tracks[0].automation[0].points[0].value must be 0.0 to 1.0, got 2"));
}

TEST_CASE("notes and controller changes out of order are refused")
{
    CHECK_THAT(parseError(fileWithClip(R"({"type": "midi", "position": 0, "length": 1, "controlChanges": [],
        "notes": [{"pitch": 64, "velocity": 1, "start": 0, "length": 1},
                  {"pitch": 60, "velocity": 1, "start": 0, "length": 1}]})")),
               Equals("tracks[0].clips[0].notes[1] is out of order"));
    CHECK_THAT(parseError(fileWithClip(R"({"type": "midi", "position": 0, "length": 1, "notes": [],
        "controlChanges": [{"position": 5, "controller": 1, "value": 0},
                           {"position": 4, "controller": 1, "value": 0}]})")),
               Equals("tracks[0].clips[0].controlChanges[1] is out of order"));
}

TEST_CASE("automation points out of order or with a curve past its range are refused")
{
    const auto laneError = [](const std::string& points)
    {
        return parseError(fileWithTrack(R"({"id": 1, "name": "A", "clips": [], )" + s_mixer +
                                        R"(, "automation": [{"parameter": "volume", "points": [)" + points + "]}]}"));
    };

    CHECK_THAT(laneError(R"({"position": 5, "value": 0, "curve": 0}, {"position": 4, "value": 0, "curve": 0})"),
               Equals("tracks[0].automation[0].points[1] is out of order"));
    CHECK_THAT(laneError(R"({"position": 0, "value": 0, "curve": 1.5})"),
               Equals("tracks[0].automation[0].points[0].curve must be -1.0 to 1.0, got 1.5"));
}

TEST_CASE("a tempo map the time map can't use is refused")
{
    const std::string signature = R"("timeSignatures": [{"position": 0, "numerator": 4, "denominator": 4}])";
    CHECK_THAT(parseError(fileWithTempoMap(R"({"tempos": [], )" + signature + "}")),
               Equals("tempoMap.tempos must not be empty"));
    CHECK_THAT(parseError(fileWithTempoMap(R"({"tempos": [{"position": 5, "bpm": 120}], )" + signature + "}")),
               Equals("tempoMap.tempos[0].position must be 0 for the first event"));
    CHECK_THAT(parseError(fileWithTempoMap(R"({"tempos": [{"position": 0, "bpm": 120}, {"position": 0, "bpm": 90}], )" +
                                           signature + "}")),
               Equals("tempoMap.tempos[1].position must be after the previous event's"));
    CHECK_THAT(parseError(fileWithTempoMap(R"({"tempos": [{"position": 0, "bpm": 0}], )" + signature + "}")),
               Equals("tempoMap.tempos[0].bpm must be 1.0 to 1000.0, got 0"));
    CHECK_THAT(parseError(fileWithTempoMap(R"({"tempos": [{"position": 0, "bpm": 120}],
        "timeSignatures": [{"position": 0, "numerator": 4, "denominator": 3}]})")),
               Equals("tempoMap.timeSignatures[0].denominator must be a power of two, got 3"));
}

TEST_CASE("mixer values the model can't hold are refused")
{
    const auto mixerError = [](const std::string& mixer)
    {
        return parseError(
            fileWithTrack(R"({"id": 1, "name": "A", "clips": [], "automation": [], "mixer": )" + mixer + "}"));
    };

    CHECK_THAT(mixerError(R"({"volume": 3, "pan": 0, "muted": false, "soloed": false, "output": null, "sends": []})"),
               Equals("tracks[0].mixer.volume must be 0.0 to 2.0, got 3"));
    CHECK_THAT(mixerError(R"({"volume": 1, "pan": -2, "muted": false, "soloed": false, "output": null, "sends": []})"),
               Equals("tracks[0].mixer.pan must be -1.0 to 1.0, got -2"));
    CHECK_THAT(mixerError(R"({"volume": 1, "pan": 0, "muted": 1, "soloed": false, "output": null, "sends": []})"),
               Equals("tracks[0].mixer.muted must be true or false"));
    CHECK_THAT(parseError(fileWithTrack(routedTrack(0, "null"))),
               Equals("tracks[0].id must be 1 to 9223372036854775807, got 0"));
    CHECK_THAT(parseError(R"({"format": "sessionflow-project", "version": 1, "main": {"volume": -1},
        "tempoMap": {"tempos": [{"position": 0, "bpm": 120}],
                     "timeSignatures": [{"position": 0, "numerator": 4, "denominator": 4}]}, "tracks": []})"),
               Equals("main.volume must be 0.0 to 2.0, got -1"));
}

TEST_CASE("routing to a missing track, twice to one track or in a loop is refused")
{
    CHECK_THAT(parseError(fileWithTrack(routedTrack(1, "null") + "," + routedTrack(1, "null"))),
               Equals("tracks[1].id is used by another track: 1"));
    CHECK_THAT(parseError(fileWithTrack(routedTrack(1, "7"))), Equals("tracks[0].mixer.output names no track: 7"));
    CHECK_THAT(parseError(fileWithTrack(routedTrack(1, "null", sendTo(7)))),
               Equals("tracks[0].mixer.sends[0].target names no track: 7"));
    CHECK_THAT(parseError(fileWithTrack(routedTrack(1, "1"))),
               Equals("tracks[0].mixer.output routes track 1 back into itself"));
    CHECK_THAT(parseError(fileWithTrack(routedTrack(1, "null", sendTo(2)) + "," + routedTrack(2, "3") + "," +
                                        routedTrack(3, "null", sendTo(1)))),
               Equals("tracks[0].mixer.sends[0].target routes track 1 back into itself"));
    CHECK_THAT(
        parseError(fileWithTrack(routedTrack(1, "null", sendTo(2) + "," + sendTo(2)) + "," + routedTrack(2, "null"))),
        Equals("tracks[0].mixer.sends[1].target repeats an earlier send's target: 2"));
    CHECK_THAT(parseError(fileWithTrack(routedTrack(1, "null", "", "7"))),
               Equals("tracks[0].mixer.sidechain names no track: 7"));
    CHECK_THAT(parseError(fileWithTrack(routedTrack(1, "null", "", "1"))),
               Equals("tracks[0].mixer.sidechain routes track 1 back into itself"));
    CHECK_THAT(parseError(fileWithTrack(routedTrack(1, "2", "", "2") + "," + routedTrack(2, "null"))),
               Equals("tracks[0].mixer.output routes track 1 back into itself"));
}

TEST_CASE("a group track and a return track fed by the same tracks are not a loop")
{
    const Project loaded =
        parseProject(fileWithTrack(routedTrack(1, "null") + "," + routedTrack(2, "null") + "," +
                                   routedTrack(3, "1", sendTo(2)) + "," + routedTrack(4, "1", sendTo(2))),
                     s_projectDirectory);

    REQUIRE(loaded.tracks.size() == 4);
    CHECK(loaded.tracks[2].mixer.output == TrackId{1});
    CHECK(loaded.tracks[3].mixer.sends[0].target == 2);
}
