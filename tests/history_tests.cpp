#include "model/history.hpp"

#include <catch2/catch_test_macros.hpp>

#include <string>
#include <vector>

using namespace sessionflow;

namespace
{

constexpr GestureId s_volumeFader = 1;
constexpr GestureId s_panKnob = 2;

Project renamed(const Project& project, std::string name)
{
    Project result = project;
    Track track = result.tracks[0];
    track.name = std::move(name);
    result.tracks = result.tracks.set(0, track);
    return result;
}

std::string firstTrackName(const History& history)
{
    return history.current().tracks[0].name;
}

} // namespace

TEST_CASE("a new history has nothing to undo or redo")
{
    History history(addTrack({}, {.name = "Drums"}));

    CHECK_FALSE(history.canUndo());
    CHECK_FALSE(history.canRedo());
    CHECK(history.undoLabel().empty());
    CHECK(history.redoLabel().empty());
    CHECK_FALSE(history.undo());
    CHECK_FALSE(history.redo());
    CHECK(firstTrackName(history) == "Drums");
}

TEST_CASE("undo and redo move between committed versions")
{
    History history;

    history.commit(addTrack(history.current(), {.name = "Drums"}), "Add Track");
    history.commit(renamed(history.current(), "Beat"), "Rename Track");

    CHECK(history.undoLabel() == "Rename Track");
    REQUIRE(history.undo());
    CHECK(firstTrackName(history) == "Drums");
    CHECK(history.redoLabel() == "Rename Track");
    CHECK(history.undoLabel() == "Add Track");

    REQUIRE(history.undo());
    CHECK(history.current().tracks.empty());
    CHECK_FALSE(history.canUndo());

    REQUIRE(history.redo());
    REQUIRE(history.redo());
    CHECK(firstTrackName(history) == "Beat");
    CHECK_FALSE(history.canRedo());
}

TEST_CASE("a commit after undo drops the steps that could be redone")
{
    History history(addTrack({}, {.name = "Drums"}));
    history.commit(renamed(history.current(), "Beat"), "Rename Track");
    history.commit(renamed(history.current(), "Groove"), "Rename Track");
    history.undo();
    history.undo();

    history.commit(renamed(history.current(), "Kit"), "Rename Track");

    CHECK_FALSE(history.canRedo());
    REQUIRE(history.undo());
    CHECK(firstTrackName(history) == "Drums");
    CHECK_FALSE(history.canUndo());
}

TEST_CASE("commits of one gesture undo in one step back to where the gesture started")
{
    History history(addTrack({}, {.name = "Drums"}));

    for (const char* name : {"D", "Dr", "Dru", "Drum", "Drums 2"})
    {
        history.commit(renamed(history.current(), name), "Rename Track", s_volumeFader);
    }

    CHECK(firstTrackName(history) == "Drums 2");
    REQUIRE(history.undo());
    CHECK(firstTrackName(history) == "Drums");
    CHECK_FALSE(history.canUndo());
    REQUIRE(history.redo());
    CHECK(firstTrackName(history) == "Drums 2");
}

TEST_CASE("ending a gesture makes the next drag of the same control its own step")
{
    History history(addTrack({}, {.name = "A"}));
    history.commit(renamed(history.current(), "B"), "Volume", s_volumeFader);
    history.endGesture();

    history.commit(renamed(history.current(), "C"), "Volume", s_volumeFader);

    REQUIRE(history.undo());
    CHECK(firstTrackName(history) == "B");
}

TEST_CASE("another gesture or a plain commit starts a new step")
{
    History history(addTrack({}, {.name = "A"}));
    history.commit(renamed(history.current(), "B"), "Volume", s_volumeFader);
    history.commit(renamed(history.current(), "C"), "Pan", s_panKnob);
    history.commit(renamed(history.current(), "D"), "Rename Track");
    history.commit(renamed(history.current(), "E"), "Pan", s_panKnob);

    std::vector<std::string> undone;
    while (history.canUndo())
    {
        undone.push_back(history.undoLabel());
        history.undo();
    }

    CHECK(undone == std::vector<std::string>{"Pan", "Rename Track", "Pan", "Volume"});
}

TEST_CASE("undo ends the open gesture")
{
    History history(addTrack({}, {.name = "A"}));
    history.commit(renamed(history.current(), "B"), "Volume", s_volumeFader);
    history.undo();
    history.redo();

    history.commit(renamed(history.current(), "C"), "Volume", s_volumeFader);

    REQUIRE(history.undo());
    CHECK(firstTrackName(history) == "B");
}

TEST_CASE("a thousand edits undo and redo to the stored versions without copying them")
{
    // 64 tracks with 32 clips each. Every edit renames one track, so a version differs from
    // the previous one in one track and shares the rest.
    Project project;
    for (int trackIndex = 0; trackIndex < 64; ++trackIndex)
    {
        Track track{.name = "Track " + std::to_string(trackIndex)};
        for (TickCount clip = 0; clip < 32; ++clip)
        {
            track.clips = track.clips.push_back(MidiClip{.position = clip * ticksPerBeat, .length = ticksPerBeat});
        }
        project = addTrack(project, track);
    }
    History history(project);
    std::vector<Project> versions{project};

    for (int edit = 0; edit < 1000; ++edit)
    {
        Project next = history.current();
        const auto trackIndex = static_cast<std::size_t>(edit % 64);
        Track track = next.tracks[trackIndex];
        track.name = "Edit " + std::to_string(edit);
        next.tracks = next.tracks.set(trackIndex, track);
        versions.push_back(next);
        history.commit(std::move(next), "Rename Track");
    }

    for (std::size_t step = versions.size() - 1; step > 0; --step)
    {
        REQUIRE(history.current().tracks.identity() == versions[step].tracks.identity());
        REQUIRE(history.undo());
    }
    CHECK(history.current().tracks.identity() == versions[0].tracks.identity());
    CHECK_FALSE(history.canUndo());

    for (std::size_t step = 1; step < versions.size(); ++step)
    {
        REQUIRE(history.redo());
        REQUIRE(history.current().tracks.identity() == versions[step].tracks.identity());
    }
    CHECK(history.current() == versions.back());
}
