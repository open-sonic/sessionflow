#include "engine/automation.hpp"
#include "engine/graph_renderer.hpp"
#include "engine/mixer.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <cmath>
#include <cstddef>
#include <memory>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

using namespace sessionflow;
using Catch::Approx;

namespace
{

// 120 bpm at 1 kHz: a beat is 500 samples.
constexpr double s_sampleRate = 1000.0;
constexpr SampleCount s_beat = 500;
constexpr std::size_t s_blockSize = 64;
constexpr std::size_t s_channels = 2;
constexpr ProcessSetup s_setup{.sampleRate = s_sampleRate, .maxBlockSize = s_blockSize};

AutomationLane lane(std::string_view parameter, std::vector<AutomationPoint> points)
{
    return {.parameterId = std::string(parameter),
            .points = immer::flex_vector<AutomationPoint>(points.begin(), points.end())};
}

std::vector<float> fill(const AutomationLane& automation, const TempoMap& tempoMap, SampleCount start,
                        std::size_t frameCount)
{
    const AutomationCurve curve(automation, TimeMap(tempoMap, s_sampleRate));
    std::vector<float> values(frameCount);
    curve.fill(start, values);
    return values;
}

// Adds a constant level, so the mix shows the gain applied to it.
class Level final : public Processor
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
                sample += 1.0f;
            }
        }
    }
};

struct Frame
{
    float left = 0.0f;
    float right = 0.0f;
};

// Plays a project through a mixer from timeline sample 0 on.
class Playback
{
  public:
    explicit Playback(const Project& project)
    {
        update(project);
    }

    bool update(const Project& project)
    {
        std::optional<AudioGraph> graph = m_mixer.update(project, m_sources);
        if (graph)
        {
            m_renderer.publish(std::move(*graph));
        }
        return graph.has_value();
    }

    std::vector<Frame> play(std::size_t frameCount)
    {
        std::vector<Frame> frames;
        AudioBuffer output(s_channels, s_blockSize);
        const AudioBufferView view = output.view();
        while (frames.size() < frameCount)
        {
            m_renderer.render(view, {.position = m_position, .tempo = 120.0, .playing = true});
            for (std::size_t frame = 0; frame < s_blockSize; ++frame)
            {
                frames.push_back({view.channel(0)[frame], view.channel(1)[frame]});
            }
            m_position += static_cast<SampleCount>(s_blockSize);
        }
        m_renderer.collect();
        frames.resize(frameCount);
        return frames;
    }

  private:
    TrackSources m_sources{{1, std::make_shared<Level>()}};
    Mixer m_mixer{s_channels, s_setup};
    GraphRenderer m_renderer{0, 64};
    SampleCount m_position = 0;
};

Project trackWithAutomation(std::vector<AutomationLane> lanes, TrackMixer mixer = {})
{
    return addTrack({}, {.name = "A",
                         .automation = immer::flex_vector<AutomationLane>(lanes.begin(), lanes.end()),
                         .mixer = std::move(mixer)});
}

} // namespace

TEST_CASE("a straight lane renders a straight ramp")
{
    const AutomationLane ramp =
        lane(volumeParameter, {{.position = 0, .value = 0.0}, {.position = ticksPerBeat, .value = 1.0}});

    const std::vector<float> values = fill(ramp, {}, 0, s_beat + 1);

    for (SampleCount sample = 0; sample <= s_beat; ++sample)
    {
        REQUIRE(values[static_cast<std::size_t>(sample)] ==
                Approx(static_cast<double>(sample) / static_cast<double>(s_beat)).margin(1e-6));
    }
}

TEST_CASE("a lane holds its first value before the first point and its last after the last")
{
    const AutomationLane held =
        lane(panParameter, {{.position = ticksPerBeat, .value = 0.25}, {.position = 2 * ticksPerBeat, .value = 0.75}});

    const std::vector<float> before = fill(held, {}, 0, 10);
    const std::vector<float> after = fill(held, {}, 3 * s_beat, 10);

    CHECK(before.front() == 0.25f);
    CHECK(before.back() == 0.25f);
    CHECK(after.front() == 0.75f);
    CHECK(after.back() == 0.75f);
}

TEST_CASE("two points at one position make a step")
{
    const AutomationLane step = lane(volumeParameter, {{.position = 0, .value = 0.2},
                                                       {.position = ticksPerBeat, .value = 0.2},
                                                       {.position = ticksPerBeat, .value = 0.9}});

    const std::vector<float> values = fill(step, {}, s_beat - 2, 4);

    CHECK(values == std::vector<float>{0.2f, 0.2f, 0.9f, 0.9f});
}

TEST_CASE("a curve bends the way between two points")
{
    const auto halfway = [](double curve)
    {
        return fill(lane(volumeParameter,
                         {{.position = 0, .value = 0.0, .curve = curve}, {.position = ticksPerBeat, .value = 1.0}}),
                    {}, s_beat / 2, 1)
            .front();
    };

    // Halfway along a curve of 1, the value has made e^3 - 1 of e^6 - 1 of the way.
    const double slowStart = std::expm1(3.0) / std::expm1(6.0);
    CHECK(halfway(1.0) == Approx(slowStart));
    CHECK(halfway(-1.0) == Approx(1.0 - slowStart));
    CHECK(halfway(0.0) == Approx(0.5));
}

TEST_CASE("points sit where the tempo map puts their beats")
{
    // 120 bpm for the first beat, then 60 bpm: the second beat ends 500 + 1000 samples in.
    const TempoMap tempoMap{
        .tempos = {TempoEvent{.position = 0, .bpm = 120.0}, TempoEvent{.position = ticksPerBeat, .bpm = 60.0}}};
    const AutomationLane ramp =
        lane(volumeParameter, {{.position = ticksPerBeat, .value = 0.0}, {.position = 2 * ticksPerBeat, .value = 1.0}});

    const std::vector<float> values = fill(ramp, tempoMap, s_beat, 1001);

    CHECK(values.front() == 0.0f);
    CHECK(values[500] == Approx(0.5).margin(1e-6));
    CHECK(values.back() == 1.0f);
}

TEST_CASE("a volume lane renders an exact gain ramp through the mixer")
{
    // Normalized 0.5 is unity gain.
    Playback playback(trackWithAutomation(
        {lane(volumeParameter, {{.position = 0, .value = 0.0}, {.position = 2 * ticksPerBeat, .value = 0.5}})}));

    const std::vector<Frame> frames = playback.play(static_cast<std::size_t>(3 * s_beat));

    for (std::size_t frame = 0; frame < frames.size(); ++frame)
    {
        const double expected = std::min(1.0, static_cast<double>(frame) / static_cast<double>(2 * s_beat));
        REQUIRE(frames[frame].left == Approx(expected).margin(1e-6));
        REQUIRE(frames[frame].right == Approx(expected).margin(1e-6));
    }
}

TEST_CASE("a pan lane moves the track from left to right")
{
    Playback playback(trackWithAutomation(
        {lane(panParameter, {{.position = 0, .value = 0.0}, {.position = 2 * ticksPerBeat, .value = 1.0}})}));

    const std::vector<Frame> frames = playback.play(static_cast<std::size_t>(2 * s_beat + 1));
    const Frame start = frames.front();
    const Frame middle = frames[static_cast<std::size_t>(s_beat)];
    const Frame end = frames.back();

    CHECK(start.left == 1.0f);
    CHECK(start.right == Approx(0.0).margin(1e-6));
    CHECK(middle.left == Approx(1.0));
    CHECK(middle.right == Approx(1.0));
    CHECK(end.left == Approx(0.0).margin(1e-6));
    CHECK(end.right == 1.0f);
}

TEST_CASE("a send lane sets the send level")
{
    // The fader is down, so only the pre-fader send reaches the main bus, through the return.
    Project project = addTrack({}, {.name = "Source",
                                    .automation = {lane(sendParameter(2), {{.position = 0, .value = 0.25}})},
                                    .mixer = {.volume = 0.0f, .sends = {Send{.target = 2, .isPreFader = true}}}});
    project = addTrack(project, {.name = "Return"});
    Playback playback(project);

    const std::vector<Frame> frames = playback.play(s_blockSize);

    CHECK(sendParameter(2) == "send/2");
    CHECK(frames.back().left == 0.5f);
}

TEST_CASE("changing automation during playback needs no new graph")
{
    const Project flat = trackWithAutomation({lane(volumeParameter, {{.position = 0, .value = 0.5}})});
    Playback playback(flat);
    playback.play(s_blockSize);

    const bool isRebuilt =
        playback.update(trackWithAutomation({lane(volumeParameter, {{.position = 0, .value = 0.25}})}));
    const std::vector<Frame> frames = playback.play(s_blockSize);

    CHECK_FALSE(isRebuilt);
    CHECK(frames.front().left == 0.5f);
    CHECK(frames.back().left == 0.5f);
}

TEST_CASE("automation overrides the fader and mute still silences")
{
    const AutomationLane loud = lane(volumeParameter, {{.position = 0, .value = 0.5}});

    Playback quietFader(trackWithAutomation({loud}, {.volume = 0.1f}));
    Playback muted(trackWithAutomation({loud}, {.isMuted = true}));

    CHECK(quietFader.play(s_blockSize).back().left == 1.0f);
    CHECK(muted.play(s_blockSize).back().left == 0.0f);
}

TEST_CASE("automation edited while worker threads render only ever plays a whole version")
{
    const auto atLevel = [](double value)
    { return trackWithAutomation({lane(volumeParameter, {{.position = 0, .value = value}})}); };
    const TrackSources sources{{1, std::make_shared<Level>()}};
    Mixer mixer(s_channels, s_setup);
    GraphRenderer renderer(2, 64);
    renderer.publish(*mixer.update(atLevel(0.25), sources));

    std::atomic<bool> isDone{false};
    std::atomic<int> tornFrames{0};
    std::thread audio(
        [&]
        {
            AudioBuffer output(s_channels, s_blockSize);
            const AudioBufferView view = output.view();
            for (SampleCount block = 0; block < 2000; ++block)
            {
                renderer.render(view, {.position = block * static_cast<SampleCount>(s_blockSize), .playing = true});
                const float first = view.channel(0)[0];
                for (const float sample : view.channel(0))
                {
                    if (sample != first || (sample != 0.5f && sample != 1.0f))
                    {
                        ++tornFrames;
                    }
                }
            }
            isDone = true;
        });
    for (int edit = 0; !isDone; ++edit)
    {
        mixer.update(atLevel(edit % 2 == 0 ? 0.5 : 0.25), sources);
        renderer.collect();
    }
    audio.join();

    CHECK(tornFrames == 0);
}
