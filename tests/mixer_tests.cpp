#include "engine/graph_renderer.hpp"
#include "engine/mixer.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <cstddef>
#include <memory>
#include <numbers>
#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>

using namespace sessionflow;
using Catch::Approx;

namespace
{

constexpr std::size_t s_channels = 2;
constexpr std::size_t s_blockSize = 64;
// 1 kHz makes the 20 ms ramp exactly 20 samples long.
constexpr ProcessSetup s_setup{.sampleRate = 1000.0, .maxBlockSize = s_blockSize};
constexpr std::size_t s_rampFrames = 20;

// Adds a constant level, so every track's share of the mix is known.
class Level final : public Processor
{
  public:
    explicit Level(float level) : m_level(level)
    {
    }

    void prepare(const ProcessSetup&) override
    {
    }

    void process(const ProcessBlock& block) noexcept SESSIONFLOW_NONBLOCKING override
    {
        for (std::size_t channel = 0; channel < block.audio.channelCount(); ++channel)
        {
            for (float& sample : block.audio.channel(channel))
            {
                sample += m_level;
            }
        }
    }

  private:
    float m_level;
};

// Stands in for an effect on a return or group track.
class Doubler final : public Processor
{
  public:
    void prepare(const ProcessSetup&) override
    {
    }

    void process(const ProcessBlock& block) noexcept SESSIONFLOW_NONBLOCKING override
    {
        for (std::size_t channel = 0; channel < block.audio.channelCount(); ++channel)
        {
            for (float& sample : block.audio.channel(channel))
            {
                sample *= 2.0f;
            }
        }
    }
};

struct Frame
{
    float left = 0.0f;
    float right = 0.0f;
};

// Renders the project through a mixer and keeps the mixer and renderer for further blocks.
class Session
{
  public:
    Session(const Project& project, TrackSources sources) : m_sources(std::move(sources))
    {
        update(project);
    }

    // Returns whether the mixer needed a new graph.
    bool update(const Project& project)
    {
        std::optional<AudioGraph> graph = m_mixer.update(project, m_sources);
        if (graph)
        {
            m_renderer.publish(std::move(*graph));
        }
        return graph.has_value();
    }

    std::vector<Frame> render(std::size_t frameCount = s_blockSize)
    {
        AudioBuffer output(s_channels, frameCount);
        m_renderer.render(output.view(), {});
        m_renderer.collect();
        std::vector<Frame> frames(frameCount);
        for (std::size_t frame = 0; frame < frameCount; ++frame)
        {
            frames[frame] = {output.view().channel(0)[frame], output.view().channel(1)[frame]};
        }
        return frames;
    }

    // After any ramp has finished.
    Frame settled()
    {
        render();
        return render().back();
    }

  private:
    TrackSources m_sources;
    Mixer m_mixer{s_channels, s_setup};
    GraphRenderer m_renderer{0, 256};
};

std::shared_ptr<Processor> level(float value)
{
    return std::make_shared<Level>(value);
}

Frame settledMix(const Project& project, const TrackSources& sources)
{
    Session session(project, sources);
    return session.settled();
}

Project withMixer(Project project, std::size_t index, TrackMixer mixer)
{
    Track track = project.tracks[index];
    track.mixer = std::move(mixer);
    project.tracks = project.tracks.set(index, std::move(track));
    return project;
}

} // namespace

TEST_CASE("an empty project renders silence")
{
    const Frame frame = settledMix({}, {});

    CHECK(frame.left == 0.0f);
    CHECK(frame.right == 0.0f);
}

TEST_CASE("a track plays into the main bus at its volume and pan")
{
    const Project project = addTrack({}, {.name = "A"});
    const TrackSources sources{{1, level(1.0f)}};

    const Frame centered = settledMix(withMixer(project, 0, {.volume = 0.5f}), sources);
    const Frame left = settledMix(withMixer(project, 0, {.volume = 0.5f, .pan = -1.0f}), sources);
    const Frame halfRight = settledMix(withMixer(project, 0, {.volume = 0.5f, .pan = 0.5f}), sources);

    CHECK(centered.left == 0.5f);
    CHECK(centered.right == 0.5f);
    CHECK(left.left == 0.5f);
    CHECK(left.right == Approx(0.0f).margin(1e-6));
    // A quarter cosine, so half way the far side is down 3 dB.
    CHECK(halfRight.left == Approx(0.5 * std::cos(std::numbers::pi / 4.0)));
    CHECK(halfRight.right == 0.5f);
}

TEST_CASE("tracks sum on the main bus and the main volume scales the sum")
{
    Project project = addTrack({}, {.name = "A"});
    project = addTrack(project, {.name = "B"});
    project.mainVolume = 0.5f;

    const Frame frame = settledMix(project, {{1, level(0.25f)}, {2, level(0.5f)}});

    CHECK(frame.left == 0.375f);
    CHECK(frame.right == 0.375f);
}

TEST_CASE("a group track's volume and effect apply to its members only")
{
    Project project = addTrack({}, {.name = "Group", .mixer = {.volume = 0.5f}});
    project = addTrack(project, {.name = "Member A", .mixer = {.output = 1}});
    project = addTrack(project, {.name = "Member B", .mixer = {.output = 1}});
    project = addTrack(project, {.name = "Outside"});

    const Frame frame =
        settledMix(project, {{1, std::make_shared<Doubler>()}, {2, level(1.0f)}, {3, level(2.0f)}, {4, level(4.0f)}});

    // (1 + 2) doubled, at half volume, plus 4.
    CHECK(frame.left == 7.0f);
}

TEST_CASE("a post-fader send follows the track's volume, a pre-fader send doesn't")
{
    Project project = addTrack({}, {.name = "Return", .mixer = {.volume = 0.5f}});
    project = addTrack(project, {.name = "Vocal"});
    const TrackSources sources{{1, std::make_shared<Doubler>()}, {2, level(1.0f)}};

    const Frame post =
        settledMix(withMixer(project, 1, {.volume = 0.25f, .sends = {Send{.target = 1, .level = 0.5f}}}), sources);
    const Frame pre = settledMix(
        withMixer(project, 1, {.volume = 0.25f, .sends = {Send{.target = 1, .level = 0.5f, .isPreFader = true}}}),
        sources);

    // Vocal 0.25, plus its send doubled on the return at half volume.
    CHECK(post.left == 0.25f + 0.25f * 0.5f * 2.0f * 0.5f);
    CHECK(pre.left == 0.25f + 1.0f * 0.5f * 2.0f * 0.5f);
}

TEST_CASE("sends from several tracks sum on the return track")
{
    Project project = addTrack({}, {.name = "Return"});
    project = addTrack(project, {.name = "A", .mixer = {.volume = 0.0f, .sends = {Send{.target = 1, .level = 0.5f}}}});
    project =
        addTrack(project, {.name = "B", .mixer = {.volume = 0.0f, .sends = {Send{.target = 1, .isPreFader = true}}}});

    const Frame frame = settledMix(project, {{2, level(1.0f)}, {3, level(2.0f)}});

    // A's post-fader send gets nothing at volume 0; B's pre-fader send passes 2.
    CHECK(frame.left == 2.0f);
}

TEST_CASE("muting silences a track and its sends")
{
    Project project = addTrack({}, {.name = "Return"});
    project = addTrack(project,
                       {.name = "Muted", .mixer = {.isMuted = true, .sends = {Send{.target = 1, .isPreFader = true}}}});
    project = addTrack(project, {.name = "Playing"});

    const Frame frame = settledMix(project, {{2, level(1.0f)}, {3, level(0.5f)}});

    CHECK(frame.left == 0.5f);
}

TEST_CASE("soloing a track keeps its groups and return tracks and silences the rest")
{
    Project project = addTrack({}, {.name = "Group"});
    project = addTrack(project, {.name = "Return", .mixer = {.output = 1}});
    project =
        addTrack(project, {.name = "Soloed", .mixer = {.isSoloed = true, .output = 1, .sends = {Send{.target = 2}}}});
    project = addTrack(project, {.name = "Same group", .mixer = {.output = 1, .sends = {Send{.target = 2}}}});
    project = addTrack(project, {.name = "Outside"});

    const Frame frame = settledMix(project, {{3, level(1.0f)}, {4, level(2.0f)}, {5, level(4.0f)}});

    // The soloed track directly and through its send to the return, inside the group.
    CHECK(frame.left == 2.0f);
}

TEST_CASE("soloing a group track keeps its members")
{
    Project project = addTrack({}, {.name = "Group", .mixer = {.isSoloed = true}});
    project = addTrack(project, {.name = "Member", .mixer = {.output = 1}});
    project = addTrack(project, {.name = "Outside"});

    const Frame frame = settledMix(project, {{2, level(1.0f)}, {3, level(4.0f)}});

    CHECK(frame.left == 1.0f);
}

TEST_CASE("a muted track stays silent while soloed")
{
    Project project = addTrack({}, {.name = "A", .mixer = {.isMuted = true, .isSoloed = true}});
    project = addTrack(project, {.name = "B"});

    const Frame frame = settledMix(project, {{1, level(1.0f)}, {2, level(2.0f)}});

    CHECK(frame.left == 0.0f);
}

TEST_CASE("volume changes ramp over 20 ms without a new graph")
{
    const Project loud = addTrack({}, {.name = "A"});
    Session session(loud, {{1, level(1.0f)}});
    session.settled();

    const bool isRebuilt = session.update(withMixer(loud, 0, {.volume = 0.0f}));
    const std::vector<Frame> frames = session.render();

    CHECK_FALSE(isRebuilt);
    CHECK(frames[0].left == Approx(0.95f));
    CHECK(frames[s_rampFrames / 2 - 1].left == Approx(0.5f));
    CHECK(frames[s_rampFrames - 1].left == 0.0f);
    CHECK(frames.back().left == 0.0f);
}

TEST_CASE("a routing change during a ramp continues the ramp")
{
    Project project = addTrack({}, {.name = "A"});
    project = addTrack(project, {.name = "Group"});
    Session session(project, {{1, level(1.0f)}});
    session.settled();

    session.update(withMixer(project, 0, {.volume = 0.0f}));
    const std::vector<Frame> before = session.render(5);
    const bool isRebuilt = session.update(withMixer(project, 0, {.volume = 0.0f, .output = 2}));
    const std::vector<Frame> after = session.render(5);

    CHECK(isRebuilt);
    CHECK(before.back().left == Approx(0.75f));
    CHECK(after.front().left == Approx(0.70f));
    CHECK(after.back().left == Approx(0.50f));
}

TEST_CASE("a new track starts at its volume instead of ramping up")
{
    const Project empty;
    Session session(empty, {{1, level(1.0f)}});
    session.render();

    session.update(addTrack(empty, {.name = "A", .mixer = {.volume = 0.5f}}));
    const std::vector<Frame> frames = session.render();

    CHECK(frames.front().left == 0.5f);
}

TEST_CASE("routing in a loop is refused")
{
    Project project = addTrack({}, {.name = "A", .mixer = {.output = 2}});
    project = addTrack(project, {.name = "B", .mixer = {.sends = {Send{.target = 1}}}});
    Mixer mixer(s_channels, s_setup);

    CHECK_THROWS_AS(mixer.update(project, {}), std::invalid_argument);
}
