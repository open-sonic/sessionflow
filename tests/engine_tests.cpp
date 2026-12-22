#include "engine/engine.hpp"

#include "core/utf8_path.hpp"
#include "support/temporary_directory.hpp"
#include "support/wav_writer.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cstddef>
#include <vector>

using namespace sessionflow;
using sessionflow::test::TemporaryDirectory;
using sessionflow::test::writeFloatWav;

namespace
{

constexpr double s_sampleRate = 48000.0;
constexpr std::size_t s_blockSize = 256;
constexpr std::size_t s_channels = 2;
constexpr ProcessSetup s_setup{.sampleRate = s_sampleRate, .maxBlockSize = s_blockSize};

// Sample i of the file is i / 100000, so every output frame tells where it came from.
std::vector<float> rampSamples(std::size_t frameCount)
{
    std::vector<float> samples(frameCount);
    for (std::size_t frame = 0; frame < frameCount; ++frame)
    {
        samples[frame] = static_cast<float>(frame) / 100000.0f;
    }
    return samples;
}

Project projectPlaying(const std::filesystem::path& file, TickCount length)
{
    Track track{.name = "Audio"};
    track.clips =
        std::move(track.clips).push_back(AudioClip{.position = 0, .length = length, .filePath = toUtf8(file)});
    return addTrack({}, track);
}

// The left channel of frameCount frames, waiting for the disk before every block like an
// offline render.
std::vector<float> render(Engine& engine, std::size_t frameCount)
{
    AudioBuffer output(s_channels, s_blockSize);
    std::vector<float> left;
    while (left.size() < frameCount)
    {
        engine.waitUntilBuffered(engine.transport().position());
        const AudioBufferView view = output.view();
        for (std::size_t channel = 0; channel < s_channels; ++channel)
        {
            std::ranges::fill(view.channel(channel), 0.0f);
        }
        engine.process({}, view);
        left.insert(left.end(), view.channel(0).begin(), view.channel(0).end());
    }
    left.resize(frameCount);
    return left;
}

} // namespace

TEST_CASE("the engine plays a project's audio clip through the mixer")
{
    TemporaryDirectory directory;
    const auto file = directory.path() / "ramp.wav";
    writeFloatWav(file, 1, rampSamples(1000));
    Engine engine(s_channels, 0);
    engine.prepare(s_setup);
    engine.setProject(projectPlaying(file, ticksPerBeat));

    engine.transport().play();
    const std::vector<float> left = render(engine, 2000);

    CHECK(left[0] == 0.0f);
    CHECK(left[999] == 999.0f / 100000.0f);
    CHECK(left[1000] == 0.0f);
    CHECK(engine.unplayableFiles().empty());
}

TEST_CASE("a stopped engine plays nothing")
{
    TemporaryDirectory directory;
    const auto file = directory.path() / "constant.wav";
    writeFloatWav(file, 1, std::vector<float>(1000, 0.25f));
    Engine engine(s_channels, 0);
    engine.prepare(s_setup);
    engine.setProject(projectPlaying(file, ticksPerBeat));

    const std::vector<float> left = render(engine, s_blockSize);

    CHECK(std::ranges::all_of(left, [](float sample) { return sample == 0.0f; }));
}

TEST_CASE("a loop wrap inside a block plays both sides of it")
{
    TemporaryDirectory directory;
    const auto file = directory.path() / "ramp.wav";
    writeFloatWav(file, 1, rampSamples(48000));
    Engine engine(s_channels, 0);
    engine.prepare(s_setup);
    engine.setProject(projectPlaying(file, 4 * ticksPerBeat));
    // A tenth of a beat is 2400 samples at 120 bpm, which no block boundary hits.
    constexpr TickCount loopEnd = ticksPerBeat / 10;
    const SampleCount loopFrames = TimeMap({}, s_sampleRate).sampleAt(loopEnd);
    REQUIRE(loopFrames % static_cast<SampleCount>(s_blockSize) != 0);
    engine.setLoop({.start = 0, .end = loopEnd});
    engine.setLoopEnabled(true);

    engine.transport().play();
    const std::vector<float> left = render(engine, static_cast<std::size_t>(3 * loopFrames));

    for (std::size_t frame = 0; frame < left.size(); ++frame)
    {
        const auto source = static_cast<SampleCount>(frame) % loopFrames;
        REQUIRE(left[frame] == static_cast<float>(source) / 100000.0f);
    }
}
