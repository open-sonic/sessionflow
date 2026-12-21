#include "engine/audio_graph.hpp"
#include "engine/graph_renderer.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <memory>
#include <numbers>
#include <random>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace sessionflow;
using Catch::Matchers::ContainsSubstring;

namespace
{

constexpr std::size_t s_channels = 2;
constexpr std::size_t s_blockSize = 64;
constexpr ProcessSetup s_setup{.sampleRate = 48000.0, .maxBlockSize = s_blockSize};

// Adds offset to every sample, so a source node puts out a known level.
class Offset final : public Processor
{
  public:
    explicit Offset(float offset) : m_offset(offset)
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
                sample += m_offset;
            }
        }
    }

  private:
    float m_offset;
};

class Gain final : public Processor
{
  public:
    explicit Gain(float gain) : m_gain(gain)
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
                sample *= m_gain;
            }
        }
    }

  private:
    float m_gain;
};

// A sine whose phase runs on from block to block, so a restart or a skipped block shows up as
// a jump in its output.
class Sine final : public Processor
{
  public:
    void prepare(const ProcessSetup&) override
    {
    }

    void process(const ProcessBlock& block) noexcept SESSIONFLOW_NONBLOCKING override
    {
        for (std::size_t frame = 0; frame < block.audio.frameCount(); ++frame)
        {
            const auto sample = static_cast<float>(std::sin(s_phaseStep * static_cast<double>(m_frame++)));
            for (std::size_t channel = 0; channel < block.audio.channelCount(); ++channel)
            {
                block.audio.channel(channel)[frame] += sample;
            }
        }
    }

    static float expected(std::uint64_t frame)
    {
        return static_cast<float>(std::sin(s_phaseStep * static_cast<double>(frame)));
    }

  private:
    static constexpr double s_phaseStep = 2.0 * std::numbers::pi * 440.0 / 48000.0;
    std::uint64_t m_frame = 0;
};

// Burns about the CPU time of a plugin and records which thread ran it.
class Busy final : public Processor
{
  public:
    void prepare(const ProcessSetup&) override
    {
    }

    void process(const ProcessBlock& block) noexcept SESSIONFLOW_NONBLOCKING override
    {
        float value = block.audio.channel(0)[0];
        for (int step = 0; step < 20000; ++step)
        {
            value = value * 0.999f + 0.001f;
        }
        block.audio.channel(0)[0] = value;
        thread = std::this_thread::get_id();
    }

    std::thread::id thread{};
};

std::shared_ptr<Processor> offset(float value)
{
    return std::make_shared<Offset>(value);
}

std::shared_ptr<Processor> gain(float value)
{
    return std::make_shared<Gain>(value);
}

std::vector<float> renderBlock(GraphRenderer& renderer, std::size_t frameCount = s_blockSize)
{
    AudioBuffer output(s_channels, frameCount);
    renderer.render(output.view(), {});
    const std::span<const float> left = output.view().channel(0);
    return {left.begin(), left.end()};
}

std::string buildError(const std::vector<GraphNode>& nodes, NodeId output)
{
    try
    {
        AudioGraph graph(nodes, output, s_channels, s_setup);
    }
    catch (const std::invalid_argument& error)
    {
        return error.what();
    }
    return "no error";
}

} // namespace

TEST_CASE("a renderer without a graph renders silence")
{
    GraphRenderer renderer(0, 16);
    AudioBuffer output(s_channels, s_blockSize);
    output.view().channel(0)[3] = 1.0f;

    renderer.render(output.view(), {});

    const std::span<const float> left = output.view().channel(0);
    CHECK(std::vector<float>(left.begin(), left.end()) == std::vector<float>(s_blockSize, 0.0f));
}

TEST_CASE("a chain processes in order")
{
    GraphRenderer renderer(0, 16);
    renderer.publish(AudioGraph({{.id = 1, .processor = offset(1.0f)},
                                 {.id = 2, .processor = gain(3.0f), .inputs = {1}},
                                 {.id = 3, .processor = offset(0.5f), .inputs = {2}}},
                                3, s_channels, s_setup));

    CHECK(renderBlock(renderer) == std::vector<float>(s_blockSize, 3.5f));
}

TEST_CASE("a node sums all its inputs, also one listed twice")
{
    GraphRenderer renderer(0, 16);
    // 1 feeds 2 (times 2) and 3 (times 3). The bus sums 2, 3 and 3 again: 2 + 3 + 3.
    renderer.publish(AudioGraph({{.id = 1, .processor = offset(1.0f)},
                                 {.id = 2, .processor = gain(2.0f), .inputs = {1}},
                                 {.id = 3, .processor = gain(3.0f), .inputs = {1}},
                                 {.id = 4, .inputs = {2, 3, 3}}},
                                4, s_channels, s_setup));

    CHECK(renderBlock(renderer) == std::vector<float>(s_blockSize, 8.0f));
}

TEST_CASE("nodes may be listed in any order")
{
    GraphRenderer renderer(0, 16);
    renderer.publish(AudioGraph({{.id = 3, .processor = offset(0.5f), .inputs = {2}},
                                 {.id = 2, .processor = gain(3.0f), .inputs = {1}},
                                 {.id = 1, .processor = offset(1.0f)}},
                                3, s_channels, s_setup));

    CHECK(renderBlock(renderer) == std::vector<float>(s_blockSize, 3.5f));
}

TEST_CASE("a short block renders only its frames")
{
    GraphRenderer renderer(0, 16);
    renderer.publish(AudioGraph({{.id = 1, .processor = offset(1.0f)}}, 1, s_channels, s_setup));

    CHECK(renderBlock(renderer, 7) == std::vector<float>(7, 1.0f));
}

TEST_CASE("graphs that can't be rendered are refused")
{
    CHECK_THAT(buildError({{.id = 1}, {.id = 1}}, 1), ContainsSubstring("duplicate node 1"));
    CHECK_THAT(buildError({{.id = 1, .inputs = {9}}}, 1), ContainsSubstring("unknown input 9"));
    CHECK_THAT(buildError({{.id = 1}}, 9), ContainsSubstring("unknown output 9"));
    CHECK_THAT(buildError({{.id = 1, .inputs = {3}}, {.id = 2, .inputs = {1}}, {.id = 3, .inputs = {2}}, {.id = 4}}, 4),
               ContainsSubstring("cycle"));

    GraphRenderer renderer(0, 2);
    CHECK_THROWS_AS(renderer.publish(AudioGraph({{.id = 1}, {.id = 2}, {.id = 3}}, 1, s_channels, s_setup)),
                    std::invalid_argument);
}

TEST_CASE("workers render the same samples as the audio thread alone")
{
    // A random graph of 200 nodes where each node takes up to 3 earlier ones as inputs. Sums
    // happen in listing order on every thread, so the results match bit for bit.
    std::mt19937 random(42);
    std::vector<GraphNode> nodes;
    for (NodeId id = 0; id < 200; ++id)
    {
        GraphNode node{.id = id};
        const bool isSource = id < 8 || random() % 4 == 0;
        node.processor = isSource ? offset(static_cast<float>(random() % 100) / 37.0f)
                                  : gain(0.5f + static_cast<float>(random() % 100) / 101.0f);
        for (std::uint32_t input = 0; !isSource && input < 1 + random() % 3; ++input)
        {
            node.inputs.push_back(random() % id);
        }
        nodes.push_back(node);
    }
    nodes.push_back({.id = 1000, .inputs = {197, 198, 199}});

    GraphRenderer alone(0, 256);
    GraphRenderer parallel(3, 256);
    alone.publish(AudioGraph(nodes, 1000, s_channels, s_setup));
    parallel.publish(AudioGraph(nodes, 1000, s_channels, s_setup));

    for (int block = 0; block < 50; ++block)
    {
        REQUIRE(renderBlock(parallel) == renderBlock(alone));
    }
}

TEST_CASE("independent nodes run on several threads")
{
    if (std::thread::hardware_concurrency() < 2)
    {
        SKIP("needs at least 2 cores");
    }
    std::vector<std::shared_ptr<Busy>> tracks;
    std::vector<GraphNode> nodes;
    GraphNode master{.id = 1000};
    for (NodeId id = 0; id < 64; ++id)
    {
        tracks.push_back(std::make_shared<Busy>());
        nodes.push_back({.id = id, .processor = tracks.back()});
        master.inputs.push_back(id);
    }
    nodes.push_back(master);
    GraphRenderer renderer(3, 128);
    renderer.publish(AudioGraph(nodes, 1000, s_channels, s_setup));

    std::set<std::thread::id> threads;
    for (int block = 0; block < 20; ++block)
    {
        renderBlock(renderer);
        for (const std::shared_ptr<Busy>& track : tracks)
        {
            threads.insert(track->thread);
        }
    }

    CHECK(threads.size() > 1);
}

TEST_CASE("changing the graph during playback keeps processors running without a jump")
{
    // The same sine processor in every graph, with and without a bus and extra tracks in
    // between. If a change restarted it or dropped a block, the output would jump.
    const auto sine = std::make_shared<Sine>();
    const std::vector<GraphNode> direct{{.id = 1, .processor = sine}};
    const std::vector<GraphNode> throughBus{{.id = 1, .processor = sine},
                                            {.id = 2, .processor = offset(0.0f)},
                                            {.id = 3, .processor = gain(1.0f), .inputs = {1}},
                                            {.id = 4, .inputs = {3, 2}}};

    GraphRenderer renderer(2, 16);
    renderer.publish(AudioGraph(direct, 1, s_channels, s_setup));
    constexpr int s_blocks = 2000;
    std::vector<float> rendered;
    rendered.reserve(s_blocks * s_blockSize);
    std::atomic<bool> isPlaying{true};

    std::thread audio(
        [&]
        {
            AudioBuffer output(s_channels, s_blockSize);
            for (int block = 0; block < s_blocks; ++block)
            {
                renderer.render(output.view(), {});
                const std::span<const float> left = output.view().channel(0);
                rendered.insert(rendered.end(), left.begin(), left.end());
            }
            isPlaying.store(false);
        });
    for (int change = 0; isPlaying.load(); ++change)
    {
        renderer.publish(change % 2 == 0 ? AudioGraph(direct, 1, s_channels, s_setup)
                                         : AudioGraph(throughBus, 4, s_channels, s_setup));
        renderer.collect();
    }
    audio.join();

    REQUIRE(rendered.size() == s_blocks * s_blockSize);
    for (std::size_t frame = 0; frame < rendered.size(); ++frame)
    {
        REQUIRE(rendered[frame] == Sine::expected(frame));
    }
}

TEST_CASE("a hundred tracks render faster with workers", "[.benchmark]")
{
    std::vector<GraphNode> nodes;
    GraphNode master{.id = 1000};
    for (NodeId id = 0; id < 100; ++id)
    {
        nodes.push_back({.id = id, .processor = std::make_shared<Busy>()});
        master.inputs.push_back(id);
    }
    nodes.push_back(master);
    const auto timeBlocks = [&](std::size_t workers)
    {
        GraphRenderer renderer(workers, 128);
        renderer.publish(AudioGraph(nodes, 1000, s_channels, s_setup));
        renderBlock(renderer);
        const auto start = std::chrono::steady_clock::now();
        for (int block = 0; block < 200; ++block)
        {
            renderBlock(renderer);
        }
        return std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count() / 200.0;
    };

    const double alone = timeBlocks(0);
    const std::size_t workers = std::max(1u, std::thread::hardware_concurrency()) - 1;
    const double parallel = timeBlocks(workers);
    WARN("100 tracks: " << alone << " us per block alone, " << parallel << " us with " << workers
                        << " workers, speedup " << alone / parallel);
    CHECK(parallel < alone);
}
