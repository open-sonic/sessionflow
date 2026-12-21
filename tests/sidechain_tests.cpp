#include "engine/audio_graph.hpp"
#include "engine/graph_renderer.hpp"
#include "engine/mixer.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <cstddef>
#include <memory>
#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>

using namespace sessionflow;

namespace
{

constexpr std::size_t s_channels = 2;
constexpr std::size_t s_blockSize = 64;
constexpr ProcessSetup s_setup{.sampleRate = 48000.0, .maxBlockSize = s_blockSize};
constexpr SampleCount s_kickPeriod = 200;
constexpr SampleCount s_kickLength = 50;
constexpr float s_bassLevel = 0.5f;
constexpr float s_duckedGain = 0.25f;

bool isKickAt(SampleCount frame)
{
    return frame >= 0 && frame % s_kickPeriod < s_kickLength;
}

// Full-scale bursts of s_kickLength frames every s_kickPeriod frames. With latency, it puts
// them out that much later and reports it, like a plugin with lookahead.
class Kick final : public Processor
{
  public:
    explicit Kick(SampleCount latency = 0) : m_latency(latency)
    {
    }

    void prepare(const ProcessSetup&) override
    {
    }

    void process(const ProcessBlock& block) noexcept SESSIONFLOW_NONBLOCKING override
    {
        for (std::size_t frame = 0; frame < block.audio.frameCount(); ++frame)
        {
            const float sample = isKickAt(m_frame++ - m_latency) ? 1.0f : 0.0f;
            for (std::size_t channel = 0; channel < block.audio.channelCount(); ++channel)
            {
                block.audio.channel(channel)[frame] += sample;
            }
        }
    }

    SampleCount latency() const noexcept override
    {
        return m_latency;
    }

  private:
    SampleCount m_latency;
    SampleCount m_frame = 0;
};

// A bass held at s_bassLevel through a compressor with instant attack and release: while the
// sidechain is above half scale, it turns the bass down to s_duckedGain.
class DuckedBass final : public Processor
{
  public:
    void prepare(const ProcessSetup&) override
    {
    }

    void process(const ProcessBlock& block) noexcept SESSIONFLOW_NONBLOCKING override
    {
        for (std::size_t frame = 0; frame < block.audio.frameCount(); ++frame)
        {
            const bool isKeyed =
                block.sidechain.channelCount() > 0 && std::abs(block.sidechain.channel(0)[frame]) > 0.5f;
            const float sample = s_bassLevel * (isKeyed ? s_duckedGain : 1.0f);
            for (std::size_t channel = 0; channel < block.audio.channelCount(); ++channel)
            {
                block.audio.channel(channel)[frame] += sample;
            }
        }
    }
};

// Adds ten times the sidechain to the audio, so both show in the output apart.
class SidechainMix final : public Processor
{
  public:
    void prepare(const ProcessSetup&) override
    {
    }

    void process(const ProcessBlock& block) noexcept SESSIONFLOW_NONBLOCKING override
    {
        sidechainChannels = block.sidechain.channelCount();
        for (std::size_t channel = 0; channel < block.sidechain.channelCount(); ++channel)
        {
            for (std::size_t frame = 0; frame < block.audio.frameCount(); ++frame)
            {
                block.audio.channel(channel)[frame] += 10.0f * block.sidechain.channel(channel)[frame];
            }
        }
    }

    std::size_t sidechainChannels = 99;
};

std::vector<float> render(AudioGraph graph, std::size_t frameCount)
{
    GraphRenderer renderer(0, 64);
    renderer.publish(std::move(graph));
    std::vector<float> left;
    AudioBuffer output(s_channels, s_blockSize);
    const AudioBufferView view = output.view();
    while (left.size() < frameCount)
    {
        renderer.render(view, {});
        left.insert(left.end(), view.channel(0).begin(), view.channel(0).end());
    }
    renderer.collect();
    return left;
}

std::vector<float> renderMix(const Project& project, const TrackSources& sources, std::size_t frameCount)
{
    Mixer mixer(s_channels, s_setup);
    std::optional<AudioGraph> graph = mixer.update(project, sources);
    REQUIRE(graph);
    return render(std::move(*graph), frameCount);
}

// Frames where the output differs from expected, as frame numbers.
template <typename Expected> std::vector<std::size_t> mismatches(const std::vector<float>& output, Expected expected)
{
    std::vector<std::size_t> frames;
    for (std::size_t frame = 0; frame < output.size(); ++frame)
    {
        if (output[frame] != expected(static_cast<SampleCount>(frame)))
        {
            frames.push_back(frame);
        }
    }
    return frames;
}

} // namespace

TEST_CASE("the kick ducks the bass through a sidechained compressor")
{
    Project project = addTrack({}, {.name = "Kick"});
    project = addTrack(project, {.name = "Bass", .mixer = {.sidechain = 1}});

    const std::vector<float> output =
        renderMix(project, {{1, std::make_shared<Kick>()}, {2, std::make_shared<DuckedBass>()}}, 1000);

    CHECK(mismatches(output, [](SampleCount frame)
                     { return isKickAt(frame) ? 1.0f + s_bassLevel * s_duckedGain : s_bassLevel; })
              .empty());
}

TEST_CASE("a muted kick still ducks the bass")
{
    Project project = addTrack({}, {.name = "Kick", .mixer = {.isMuted = true}});
    project = addTrack(project, {.name = "Bass", .mixer = {.sidechain = 1}});

    const std::vector<float> output =
        renderMix(project, {{1, std::make_shared<Kick>()}, {2, std::make_shared<DuckedBass>()}}, 1000);

    CHECK(
        mismatches(output, [](SampleCount frame) { return isKickAt(frame) ? s_bassLevel * s_duckedGain : s_bassLevel; })
            .empty());
}

TEST_CASE("a kick with latency ducks the bass exactly under each hit")
{
    constexpr SampleCount latency = 30;
    Project project = addTrack({}, {.name = "Kick"});
    project = addTrack(project, {.name = "Bass", .mixer = {.sidechain = 1}});

    const std::vector<float> output =
        renderMix(project, {{1, std::make_shared<Kick>(latency)}, {2, std::make_shared<DuckedBass>()}}, 1000);

    CHECK(mismatches(output, [](SampleCount frame)
                     { return isKickAt(frame - latency) ? 1.0f + s_bassLevel * s_duckedGain : s_bassLevel; })
              .empty());
}

TEST_CASE("a sidechain input lines up with the main input")
{
    const auto mix = std::make_shared<SidechainMix>();
    const std::vector<GraphNode> nodes{
        {.id = 1, .processor = std::make_shared<Kick>(), .inputs = {}, .sidechainInputs = {}},
        {.id = 2, .processor = std::make_shared<Kick>(40), .inputs = {}, .sidechainInputs = {}},
        {.id = 3, .processor = mix, .inputs = {1}, .sidechainInputs = {2}},
    };

    const std::vector<float> output = render(AudioGraph(nodes, 3, s_channels, s_setup), 400);

    CHECK(mix->sidechainChannels == s_channels);
    CHECK(mismatches(output, [](SampleCount frame) { return isKickAt(frame - 40) ? 11.0f : 0.0f; }).empty());
}

TEST_CASE("a processor without sidechain inputs gets an empty sidechain")
{
    const auto mix = std::make_shared<SidechainMix>();
    const std::vector<GraphNode> nodes{
        {.id = 1, .processor = std::make_shared<Kick>(), .inputs = {}, .sidechainInputs = {}},
        {.id = 2, .processor = mix, .inputs = {1}, .sidechainInputs = {}},
    };

    const std::vector<float> output = render(AudioGraph(nodes, 2, s_channels, s_setup), 100);

    CHECK(mix->sidechainChannels == 0);
    CHECK(mismatches(output, [](SampleCount frame) { return isKickAt(frame) ? 1.0f : 0.0f; }).empty());
}

TEST_CASE("a sidechain from a missing track or in a loop is refused")
{
    Mixer mixer(s_channels, s_setup);
    Project missing = addTrack({}, {.name = "Bass", .mixer = {.sidechain = 7}});
    // The kick plays into the bass track, whose signal keys the kick's sidechain.
    Project loop = addTrack({}, {.name = "Kick", .mixer = {.output = 2, .sidechain = 2}});
    loop = addTrack(loop, {.name = "Bass"});

    CHECK_THROWS_AS(mixer.update(missing, {}), std::invalid_argument);
    CHECK_THROWS_AS(mixer.update(loop, {}), std::invalid_argument);
}
