#include "engine/snapshot_handoff.hpp"

#include "core/realtime.hpp"
#include "model/project.hpp"

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <atomic>
#include <cstddef>
#include <memory>
#include <string>
#include <thread>

using namespace sessionflow;
using ProjectSnapshots = SnapshotHandoff<const Project>;

namespace
{

Project withTrackCount(int count)
{
    Project project;
    for (int track = 0; track < count; ++track)
    {
        project = addTrack(project, {.name = "Track " + std::to_string(track)});
    }
    return project;
}

} // namespace

TEST_CASE("the audio thread reads the initial project until something is published")
{
    ProjectSnapshots snapshots(withTrackCount(2));

    CHECK(snapshots.acquire() == withTrackCount(2));
    CHECK(snapshots.acquire() == withTrackCount(2));
}

TEST_CASE("the audio thread switches to the newest published version")
{
    ProjectSnapshots snapshots;

    snapshots.publish(withTrackCount(1));
    snapshots.publish(withTrackCount(2));
    snapshots.publish(withTrackCount(3));

    CHECK(snapshots.acquire() == withTrackCount(3));
}

TEST_CASE("a version stays readable until the next acquire, even after it is replaced")
{
    ProjectSnapshots snapshots(withTrackCount(1));
    const Project& first = snapshots.acquire();

    snapshots.publish(withTrackCount(2));
    snapshots.collect();

    CHECK(first == withTrackCount(1));
    CHECK(snapshots.acquire() == withTrackCount(2));
}

TEST_CASE("versions published while the audio thread is stalled end on the last one")
{
    ProjectSnapshots snapshots;

    // More versions than the audio thread may hold, so the newest ones are held back.
    for (int count = 1; count <= 100; ++count)
    {
        snapshots.publish(withTrackCount(count));
    }
    CHECK(snapshots.acquire().tracks.size() < 100);

    snapshots.collect();
    CHECK(snapshots.acquire() == withTrackCount(100));
}

TEST_CASE("snapshots can go away with versions still queued and retired")
{
    // The destructor frees them. ASan or a leak checker reports it if one leaks.
    ProjectSnapshots snapshots;
    for (int count = 1; count <= 10; ++count)
    {
        snapshots.publish(withTrackCount(count));
        snapshots.acquire();
    }
    snapshots.publish(withTrackCount(11));
    CHECK(snapshots.acquire() == withTrackCount(11));
}

namespace
{

constexpr int s_trackCount = 16;
constexpr int s_editCount = 2000;
constexpr std::size_t s_maxBlocks = 1 << 20;

struct AudioThreadLog
{
    std::array<int, s_maxBlocks> lastEdit{};
    std::size_t blockCount = 0;
};

// Reads a whole version the way a render pass would. Marked nonblocking so RealtimeSanitizer
// fails the test if acquiring or reading a version allocates, frees or locks.
int renderBlock(ProjectSnapshots& snapshots) noexcept SESSIONFLOW_NONBLOCKING
{
    const Project& project = snapshots.acquire();
    int lastEdit = -1;
    for (const Track& track : project.tracks)
    {
        for (const AutomationLane& lane : track.automation)
        {
            for (const AutomationPoint& point : lane.points)
            {
                lastEdit = point.position > lastEdit ? static_cast<int>(point.position) : lastEdit;
            }
        }
    }
    return lastEdit;
}

} // namespace

TEST_CASE("the audio thread follows edits made during playback")
{
    Project project = withTrackCount(s_trackCount);
    ProjectSnapshots snapshots(project);
    auto log = std::make_unique<AudioThreadLog>();
    std::atomic<bool> isEditing{true};

    std::thread audio(
        [&]
        {
            while (isEditing.load(std::memory_order_acquire) && log->blockCount < s_maxBlocks)
            {
                log->lastEdit[log->blockCount++] = renderBlock(snapshots);
            }
        });

    // Each edit appends an automation point whose position is the edit number, so the
    // audio thread can tell which edit it sees.
    for (int edit = 0; edit < s_editCount; ++edit)
    {
        const auto trackIndex = static_cast<std::size_t>(edit % s_trackCount);
        Track track = project.tracks[trackIndex];
        AutomationLane lane = track.automation.empty() ? AutomationLane{.parameterId = "volume"} : track.automation[0];
        lane.points = lane.points.push_back({.position = edit, .value = 0.5});
        track.automation = track.automation.empty() ? track.automation.push_back(lane) : track.automation.set(0, lane);
        project.tracks = project.tracks.set(trackIndex, track);
        snapshots.publish(project);
    }
    isEditing.store(false, std::memory_order_release);
    audio.join();

    snapshots.collect();
    REQUIRE(renderBlock(snapshots) == s_editCount - 1);

    // Versions arrive in order: the audio thread never sees an older edit after a newer one.
    for (std::size_t block = 1; block < log->blockCount; ++block)
    {
        REQUIRE(log->lastEdit[block] >= log->lastEdit[block - 1]);
    }
}
