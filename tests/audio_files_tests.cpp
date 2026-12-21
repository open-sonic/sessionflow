#include "model/audio_files.hpp"

#include "core/utf8_path.hpp"
#include "model/project_file.hpp"
#include "support/temporary_directory.hpp"

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <variant>
#include <vector>

using namespace sessionflow;
using Paths = std::vector<std::filesystem::path>;

namespace
{

// Writes content, so a test can tell which file a copy came from.
std::filesystem::path makeFile(const std::filesystem::path& path, const std::string& content)
{
    std::filesystem::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary) << content;
    return path;
}

std::string contentOf(const std::filesystem::path& path)
{
    std::ifstream file(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

AudioClip clipOf(const std::filesystem::path& file)
{
    return {.position = 0, .length = ticksPerBeat, .filePath = toUtf8(file)};
}

std::filesystem::path fileOf(const Project& project, std::size_t track, std::size_t clip)
{
    return fromUtf8(std::get<AudioClip>(project.tracks[track].clips[clip]).filePath);
}

} // namespace

TEST_CASE("missing audio files are listed once each, in the order clips use them")
{
    const test::TemporaryDirectory directory;
    const std::filesystem::path present = makeFile(directory.path() / "present.wav", "a");
    const std::filesystem::path gone = directory.path() / "gone.wav";
    const std::filesystem::path lost = directory.path() / "lost.wav";
    Project project = addTrack({}, {.name = "A", .clips = {clipOf(lost), clipOf(present), MidiClip{}}});
    project = addTrack(project, {.name = "B", .clips = {clipOf(gone), clipOf(lost)}});

    CHECK(missingAudioFiles(project) == Paths{lost, gone});
}

TEST_CASE("replacing an audio file changes only the clips that play it")
{
    const std::filesystem::path old = std::filesystem::temp_directory_path() / "old.wav";
    const std::filesystem::path other = std::filesystem::temp_directory_path() / "other.wav";
    const std::filesystem::path replacement = std::filesystem::temp_directory_path() / "new.wav";
    Project project = addTrack({}, {.name = "A", .clips = {clipOf(old), clipOf(other), clipOf(old)}});
    project = addTrack(project, {.name = "B", .clips = {clipOf(other)}});

    const Project relinked = replaceAudioFile(project, old, replacement);

    CHECK(fileOf(relinked, 0, 0) == replacement);
    CHECK(fileOf(relinked, 0, 1) == other);
    CHECK(fileOf(relinked, 0, 2) == replacement);
    CHECK(relinked.tracks[1].clips.identity() == project.tracks[1].clips.identity());
}

TEST_CASE("relinking finds moved files by name anywhere under the search folder")
{
    const test::TemporaryDirectory directory;
    const std::filesystem::path oldDrums = directory.path() / "old" / "Drums";
    const std::filesystem::path moved = makeFile(directory.path() / "new" / "deep" / "kick.wav", "kick");
    const std::filesystem::path present = makeFile(directory.path() / "present.wav", "present");
    const Project project = addTrack(
        {}, {.name = "A", .clips = {clipOf(oldDrums / "kick.wav"), clipOf(oldDrums / "snare.wav"), clipOf(present)}});

    const RelinkResult result = relinkMissingAudio(project, directory.path() / "new");

    CHECK(fileOf(result.project, 0, 0) == moved);
    CHECK(fileOf(result.project, 0, 1) == oldDrums / "snare.wav");
    CHECK(fileOf(result.project, 0, 2) == present);
    CHECK(result.stillMissing == Paths{oldDrums / "snare.wav"});
}

TEST_CASE("of several files with the name, relinking takes the one in matching folders")
{
    const test::TemporaryDirectory directory;
    const std::filesystem::path library = directory.path() / "Library";
    makeFile(library / "Toms" / "hit.wav", "tom");
    const std::filesystem::path drums = makeFile(library / "Samples" / "Drums" / "hit.wav", "drum");
    makeFile(library / "Other" / "Drums" / "hit.wav", "other drum");
    const Project project =
        addTrack({}, {.name = "A", .clips = {clipOf(directory.path() / "gone" / "Samples" / "Drums" / "hit.wav")}});

    CHECK(fileOf(relinkMissingAudio(project, library).project, 0, 0) == drums);
}

TEST_CASE("relinking in a folder that doesn't exist fails")
{
    const test::TemporaryDirectory directory;
    const Project project = addTrack({}, {.name = "A", .clips = {clipOf(directory.path() / "gone.wav")}});

    CHECK_THROWS_AS(relinkMissingAudio(project, directory.path() / "nowhere"), std::filesystem::filesystem_error);
}

TEST_CASE("collecting copies outside audio into the project and leaves inside audio alone")
{
    const test::TemporaryDirectory directory;
    const std::filesystem::path projectDirectory = directory.path() / "Song";
    const std::filesystem::path inside = makeFile(projectDirectory / "Takes" / "vocal.wav", "vocal");
    const std::filesystem::path outside = makeFile(directory.path() / "Samples" / "kick.wav", "kick");
    const Project project = addTrack({}, {.name = "A", .clips = {clipOf(inside), clipOf(outside), clipOf(outside)}});

    const CollectResult result = collectAudioFiles(project, projectDirectory);

    const std::filesystem::path copy = projectDirectory / collectedAudioFolder / "kick.wav";
    CHECK(fileOf(result.project, 0, 0) == inside);
    CHECK(fileOf(result.project, 0, 1) == copy);
    CHECK(fileOf(result.project, 0, 2) == copy);
    CHECK(contentOf(copy) == "kick");
    CHECK(contentOf(outside) == "kick");
    CHECK(result.missing.empty());
    CHECK(missingAudioFiles(result.project).empty());
}

TEST_CASE("collecting numbers files whose name is taken")
{
    const test::TemporaryDirectory directory;
    const std::filesystem::path projectDirectory = directory.path() / "Song";
    makeFile(projectDirectory / collectedAudioFolder / "kick.wav", "already there");
    const std::filesystem::path first = makeFile(directory.path() / "A" / "kick.wav", "first");
    const std::filesystem::path second = makeFile(directory.path() / "B" / "kick.wav", "second");
    const Project project = addTrack({}, {.name = "A", .clips = {clipOf(first), clipOf(second)}});

    const CollectResult result = collectAudioFiles(project, projectDirectory);

    CHECK(fileOf(result.project, 0, 0).filename() == "kick 2.wav");
    CHECK(fileOf(result.project, 0, 1).filename() == "kick 3.wav");
    CHECK(contentOf(fileOf(result.project, 0, 0)) == "first");
    CHECK(contentOf(fileOf(result.project, 0, 1)) == "second");
    CHECK(contentOf(projectDirectory / collectedAudioFolder / "kick.wav") == "already there");
}

TEST_CASE("collecting lists missing files and keeps their clips")
{
    const test::TemporaryDirectory directory;
    const std::filesystem::path gone = directory.path() / "gone.wav";
    const Project project = addTrack({}, {.name = "A", .clips = {clipOf(gone)}});

    const CollectResult result = collectAudioFiles(project, directory.path() / "Song");

    CHECK(result.missing == Paths{gone});
    CHECK(result.project == project);
}

TEST_CASE("a collected project keeps playing its audio after the folder moves")
{
    const test::TemporaryDirectory directory;
    const std::filesystem::path song = directory.path() / "Song";
    const std::filesystem::path outside = makeFile(directory.path() / "Samples" / "kick.wav", "kick");
    const CollectResult collected = collectAudioFiles(addTrack({}, {.name = "A", .clips = {clipOf(outside)}}), song);
    saveProject(song / "Song.sessionflow", collected.project);

    std::filesystem::rename(song, directory.path() / "Moved");
    std::filesystem::remove(outside);
    const Project loaded = loadProject(directory.path() / "Moved" / "Song.sessionflow");

    CHECK(missingAudioFiles(loaded).empty());
    CHECK(contentOf(fileOf(loaded, 0, 0)) == "kick");
}
