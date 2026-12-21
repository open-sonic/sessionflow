#include "model/autosave.hpp"

#include "core/utf8_path.hpp"
#include "model/project_file.hpp"
#include "plugins/child_process.hpp"
#include "support/autosave_writer.hpp"
#include "support/temporary_directory.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <optional>
#include <string>
#include <thread>

using namespace sessionflow;

namespace
{

using Clock = std::chrono::steady_clock;

constexpr std::chrono::milliseconds s_interval{20};
// Generous, so a slow CI machine doesn't fail the test. A pass usually takes one interval.
constexpr std::chrono::seconds s_timeout{10};

bool waitUntil(const std::function<bool()>& condition)
{
    const Clock::time_point deadline = Clock::now() + s_timeout;
    while (!condition())
    {
        if (Clock::now() >= deadline)
        {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

Project withTracks(int count)
{
    Project project;
    for (int track = 0; track < count; ++track)
    {
        project = addTrack(project, {.name = "Track " + std::to_string(track)});
    }
    return project;
}

bool recovers(const std::filesystem::path& projectFile, const Project& expected)
{
    try
    {
        return findRecovery(projectFile) == expected;
    }
    catch (const ProjectFileError&)
    {
        return false; // read between the worker's rename and a later one, try again
    }
}

} // namespace

TEST_CASE("a project without an autosave has nothing to recover")
{
    const test::TemporaryDirectory directory;

    CHECK_FALSE(findRecovery(directory.path() / "Demo.sessionflow").has_value());
}

TEST_CASE("the autosave sits next to the project file")
{
    const std::filesystem::path file = std::filesystem::temp_directory_path() / "Demo.sessionflow";

    CHECK(autosavePath(file) == std::filesystem::temp_directory_path() / "Demo.sessionflow.autosave");
}

TEST_CASE("the latest version is autosaved within an interval")
{
    const test::TemporaryDirectory directory;
    const std::filesystem::path file = directory.path() / "Demo.sessionflow";
    Autosave autosave(file, s_interval);

    autosave.update(withTracks(1));
    autosave.update(withTracks(2));

    CHECK(waitUntil([&] { return recovers(file, withTracks(2)); }));
}

TEST_CASE("an autosave left behind is recovered, as after a crash")
{
    const test::TemporaryDirectory directory;
    const std::filesystem::path file = directory.path() / "Demo.sessionflow";
    saveProject(autosavePath(file), withTracks(3));

    CHECK(findRecovery(file) == withTracks(3));
    discardRecovery(file);
    CHECK_FALSE(findRecovery(file).has_value());
}

TEST_CASE("a clean close deletes the autosave")
{
    const test::TemporaryDirectory directory;
    const std::filesystem::path file = directory.path() / "Demo.sessionflow";
    {
        Autosave autosave(file, s_interval);
        autosave.update(withTracks(1));
        REQUIRE(waitUntil([&] { return std::filesystem::exists(autosavePath(file)); }));
    }

    CHECK_FALSE(findRecovery(file).has_value());
}

TEST_CASE("saving deletes the autosave until the next edit")
{
    const test::TemporaryDirectory directory;
    const std::filesystem::path file = directory.path() / "Demo.sessionflow";
    Autosave autosave(file, s_interval);
    autosave.update(withTracks(1));
    REQUIRE(waitUntil([&] { return std::filesystem::exists(autosavePath(file)); }));

    autosave.saved();

    CHECK_FALSE(std::filesystem::exists(autosavePath(file)));
    // Several intervals with nothing new to save.
    std::this_thread::sleep_for(5 * s_interval);
    CHECK_FALSE(std::filesystem::exists(autosavePath(file)));

    autosave.update(withTracks(2));
    CHECK(waitUntil([&] { return recovers(file, withTracks(2)); }));
}

TEST_CASE("a new session keeps an existing autosave and removes temporary files of a crash")
{
    const test::TemporaryDirectory directory;
    const std::filesystem::path file = directory.path() / "Demo.sessionflow";
    saveProject(autosavePath(file), withTracks(1));
    const std::filesystem::path leftover = directory.path() / "Demo.sessionflow.autosave.1234.tmp";
    const std::filesystem::path unrelated = directory.path() / "Other.sessionflow.autosave.1234.tmp";
    std::ofstream(leftover) << "half written";
    std::ofstream(unrelated) << "another project's";

    const Autosave autosave(file, s_interval);

    CHECK_FALSE(std::filesystem::exists(leftover));
    CHECK(std::filesystem::exists(unrelated));
    CHECK(findRecovery(file) == withTracks(1));
}

TEST_CASE("killing the process mid-session leaves a recoverable autosave")
{
    const test::TemporaryDirectory directory;
    const std::filesystem::path file = directory.path() / "Demo.sessionflow";
    // The writer adds a track every 2 ms and autosaves every 50 ms. Waiting for 20 tracks
    // makes sure it has autosaved several times before it dies.
    constexpr std::size_t s_minimumTracks = 20;

    std::optional<Project> before;
    {
        ChildProcess writer(SESSIONFLOW_TEST_AUTOSAVE_WRITER, {toUtf8(file)});
        const bool hasAutosaved = waitUntil(
            [&]
            {
                try
                {
                    before = findRecovery(file);
                }
                catch (const ProjectFileError&)
                {
                    before.reset();
                }
                return before && before->tracks.size() >= s_minimumTracks;
            });
        writer.kill();
        writer.waitForExit();
        REQUIRE(hasAutosaved);
    }

    const std::optional<Project> recovered = findRecovery(file);
    REQUIRE(recovered);
    // A whole version the writer made, at least as new as the one seen before the kill.
    const int edits = static_cast<int>(recovered->tracks.size());
    CHECK(*recovered == test::autosaveWriterVersion(edits));
    CHECK(recovered->tracks.size() >= before->tracks.size());
}
