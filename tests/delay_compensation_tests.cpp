#include "engine/audio_graph.hpp"
#include "engine/graph_renderer.hpp"
#include "engine/mixer.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <map>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

using namespace sessionflow;

namespace
{

constexpr std::size_t s_channels = 2;
constexpr std::size_t s_blockSize = 64;
constexpr ProcessSetup s_setup{.sampleRate = 48000.0, .maxBlockSize = s_blockSize};
constexpr SampleCount s_firstClick = 10;
constexpr SampleCount s_clickPeriod = 400;

// A click track: a 1.0 impulse every s_clickPeriod frames from s_firstClick on. With latency,
// it puts each click out that much later and reports it, like a plugin with lookahead.
class Click final : public Processor
{
  public:
    explicit Click(SampleCount latency = 0) : m_latency(latency)
    {
    }

    // Between blocks, on the thread that renders.
    void setLatency(SampleCount latency)
    {
        m_latency = latency;
    }

    void prepare(const ProcessSetup&) override
    {
    }

    void process(const ProcessBlock& block) noexcept SESSIONFLOW_NONBLOCKING override
    {
        for (std::size_t frame = 0; frame < block.audio.frameCount(); ++frame)
        {
            const SampleCount sinceFirst = m_frame++ - m_latency - s_firstClick;
            if (sinceFirst >= 0 && sinceFirst % s_clickPeriod == 0)
            {
                for (std::size_t channel = 0; channel < block.audio.channelCount(); ++channel)
                {
                    block.audio.channel(channel)[frame] += 1.0f;
                }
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

// Delays what it gets and reports that as latency, like a linear phase EQ.
class Latent final : public Processor
{
  public:
    explicit Latent(SampleCount latency) : m_latency(static_cast<std::size_t>(latency)), m_line(s_channels * m_latency)
    {
    }

    void prepare(const ProcessSetup&) override
    {
    }

    void process(const ProcessBlock& block) noexcept SESSIONFLOW_NONBLOCKING override
    {
        for (std::size_t frame = 0; frame < block.audio.frameCount(); ++frame)
        {
            for (std::size_t channel = 0; channel < block.audio.channelCount(); ++channel)
            {
                float& stored = m_line[channel * m_latency + m_position];
                const float delayed = stored;
                stored = block.audio.channel(channel)[frame];
                block.audio.channel(channel)[frame] = delayed;
            }
            m_position = (m_position + 1) % m_latency;
        }
    }

    SampleCount latency() const noexcept override
    {
        return static_cast<SampleCount>(m_latency);
    }

  private:
    std::size_t m_latency;
    std::size_t m_position = 0;
    std::vector<float> m_line;
};

// Renders frameCount frames of the newest published graph and returns the non-zero samples of
// the left channel by frame.
std::map<SampleCount, float> renderImpulses(GraphRenderer& renderer, SampleCount& frame, std::size_t frameCount)
{
    std::map<SampleCount, float> impulses;
    AudioBuffer output(s_channels, s_blockSize);
    for (std::size_t done = 0; done < frameCount; done += s_blockSize)
    {
        const AudioBufferView view = output.view();
        renderer.render(view, {});
        for (const float sample : view.channel(0))
        {
            if (sample != 0.0f)
            {
                impulses[frame] = sample;
            }
            ++frame;
        }
    }
    renderer.collect();
    return impulses;
}

std::map<SampleCount, float> renderGraph(AudioGraph graph, std::size_t frameCount)
{
    GraphRenderer renderer(0, 64);
    renderer.publish(std::move(graph));
    SampleCount frame = 0;
    return renderImpulses(renderer, frame, frameCount);
}

} // namespace

TEST_CASE("a dry path lines up with a path through a latent processor")
{
    const std::vector<GraphNode> nodes{
        {.id = 1, .processor = std::make_shared<Click>(), .inputs = {}},
        {.id = 2, .processor = std::make_shared<Latent>(100), .inputs = {1}},
        {.id = 3, .processor = std::make_shared<Click>(), .inputs = {}},
        {.id = 4, .processor = nullptr, .inputs = {2, 3}},
    };
    const AudioGraph graph(nodes, 4, s_channels, s_setup);

    CHECK(graph.latency() == 100);
    CHECK(renderGraph(AudioGraph(nodes, 4, s_channels, s_setup), 256) ==
          std::map<SampleCount, float>{{s_firstClick + 100, 2.0f}});
}

TEST_CASE("paths with different latencies line up with the slowest")
{
    const std::vector<GraphNode> nodes{
        {.id = 1, .processor = std::make_shared<Click>(), .inputs = {}},
        {.id = 2, .processor = std::make_shared<Click>(30), .inputs = {}},
        {.id = 3, .processor = std::make_shared<Click>(100), .inputs = {}},
        {.id = 4, .processor = std::make_shared<Click>(30), .inputs = {}},
        {.id = 5, .processor = std::make_shared<Latent>(50), .inputs = {4}},
        {.id = 6, .processor = nullptr, .inputs = {1, 2, 3, 5}},
    };

    CHECK(renderGraph(AudioGraph(nodes, 6, s_channels, s_setup), 256) ==
          std::map<SampleCount, float>{{s_firstClick + 100, 4.0f}});
}

TEST_CASE("latency adds up along a chain")
{
    const std::vector<GraphNode> nodes{
        {.id = 1, .processor = std::make_shared<Click>(20), .inputs = {}},
        {.id = 2, .processor = std::make_shared<Latent>(30), .inputs = {1}},
        {.id = 3, .processor = nullptr, .inputs = {2}},
    };
    const AudioGraph graph(nodes, 3, s_channels, s_setup);

    CHECK(graph.latency() == 50);
    CHECK(renderGraph(AudioGraph(nodes, 3, s_channels, s_setup), 128) ==
          std::map<SampleCount, float>{{s_firstClick + 50, 1.0f}});
}

TEST_CASE("a click through group and return effects with different latencies stays aligned with a dry copy")
{
    Project project = addTrack({}, {.name = "Group"});
    project = addTrack(project, {.name = "Return"});
    project = addTrack(project, {.name = "Through both", .mixer = {.output = 1, .sends = {Send{.target = 2}}}});
    project = addTrack(project, {.name = "Dry"});
    // Through both: 70 on the track, then 40 in the group, or 25 more on the return.
    const TrackSources sources{{1, std::make_shared<Latent>(40)},
                               {2, std::make_shared<Latent>(25)},
                               {3, std::make_shared<Click>(70)},
                               {4, std::make_shared<Click>()}};
    Mixer mixer(s_channels, s_setup);
    std::optional<AudioGraph> graph = mixer.update(project, sources);
    REQUIRE(graph);

    CHECK(graph->latency() == 110);
    CHECK(renderGraph(std::move(*graph), 640) ==
          std::map<SampleCount, float>{{s_firstClick + 110, 3.0f}, {s_firstClick + 110 + s_clickPeriod, 3.0f}});
}

TEST_CASE("a source's new latency rebuilds the graph and lines the paths up again")
{
    Project project = addTrack({}, {.name = "Latent"});
    project = addTrack(project, {.name = "Dry"});
    const auto latent = std::make_shared<Click>(20);
    const TrackSources sources{{1, latent}, {2, std::make_shared<Click>()}};
    Mixer mixer(s_channels, s_setup);
    GraphRenderer renderer(0, 64);
    renderer.publish(*mixer.update(project, sources));
    SampleCount frame = 0;
    renderImpulses(renderer, frame, 128);

    const bool isRebuiltBefore = mixer.update(project, sources).has_value();
    latent->setLatency(90);
    std::optional<AudioGraph> graph = mixer.update(project, sources);
    REQUIRE(graph);
    CHECK(graph->latency() == 90);
    renderer.publish(std::move(*graph));
    // Skips the click that was under way while the latency changed.
    renderImpulses(renderer, frame, static_cast<std::size_t>(s_clickPeriod));
    const std::map<SampleCount, float> impulses = renderImpulses(renderer, frame, 2 * s_clickPeriod);

    CHECK_FALSE(isRebuiltBefore);
    const SampleCount nextClick = s_firstClick + 90 + 2 * s_clickPeriod;
    CHECK(impulses == std::map<SampleCount, float>{{nextClick, 2.0f}, {nextClick + s_clickPeriod, 2.0f}});
}
