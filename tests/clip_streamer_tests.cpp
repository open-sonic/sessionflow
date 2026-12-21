#include "engine/clip_streamer.hpp"

#include "core/utf8_path.hpp"
#include "support/temporary_directory.hpp"
#include "support/wav_writer.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstddef>
#include <string>
#include <thread>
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
constexpr SampleCount s_readAhead = 20000;

// Sample i of the file is i / 100000, so every frame of the output tells where it came from.
std::vector<float> rampSamples(std::size_t frameCount)
{
    std::vector<float> samples(frameCount);
    for (std::size_t frame = 0; frame < frameCount; ++frame)
    {
        samples[frame] = static_cast<float>(frame) / 100000.0f;
    }
    return samples;
}

Project trackWithClips(std::vector<AudioClip> clips)
{
    Track track{.name = "Audio"};
    for (const AudioClip& clip : clips)
    {
        track.clips = std::move(track.clips).push_back(clip);
    }
    return addTrack({}, track);
}

struct Frame
{
    float left = 0.0f;
    float right = 0.0f;
};

// Renders the streamer's only player from position on. Waits for the disk thread before every
// block when isWaiting, as an offline render would.
std::vector<Frame> render(ClipStreamer& streamer, SampleCount position, std::size_t frameCount, bool isWaiting = true)
{
    Processor& player = *streamer.sources().begin()->second;
    AudioBuffer buffer(s_channels, s_blockSize);
    std::vector<Frame> frames;
    for (; frames.size() < frameCount; position += static_cast<SampleCount>(s_blockSize))
    {
        if (isWaiting)
        {
            streamer.prefetch(position);
            streamer.waitUntilBuffered();
        }
        const AudioBufferView view = buffer.view();
        for (std::size_t channel = 0; channel < s_channels; ++channel)
        {
            std::ranges::fill(view.channel(channel), 0.0f);
        }
        player.process(
            {.audio = view, .sidechain = {}, .midi = {}, .transport = {.position = position, .playing = true}});
        for (std::size_t frame = 0; frame < s_blockSize; ++frame)
        {
            frames.push_back({view.channel(0)[frame], view.channel(1)[frame]});
        }
    }
    frames.resize(frameCount);
    return frames;
}

} // namespace

TEST_CASE("a clip plays its file at its position with its offset and gain")
{
    TemporaryDirectory directory;
    const auto file = directory.path() / "ramp.wav";
    // Longer than two chunks, so the clip crosses chunk boundaries.
    writeFloatWav(file, 1, rampSamples(60000));
    const TimeMap timeMap({}, s_sampleRate);
    const AudioClip clip{.position = ticksPerBeat,
                         .length = 2 * ticksPerBeat,
                         .filePath = toUtf8(file),
                         .sourceOffset = 100,
                         .gain = 0.5f};
    ClipStreamer streamer(s_channels, s_setup, s_readAhead);
    streamer.update(trackWithClips({clip}), timeMap);
    const SampleCount start = timeMap.sampleAt(clip.position);
    const SampleCount end = timeMap.sampleAt(clip.position + clip.length);
    // The ramp stays exact in float only while the clip stays inside the file.
    REQUIRE(clip.sourceOffset + (end - start) <= 60000);

    const std::vector<Frame> frames = render(streamer, 0, static_cast<std::size_t>(end + 1000));

    for (SampleCount time = 0; time < static_cast<SampleCount>(frames.size()); ++time)
    {
        const bool isInClip = time >= start && time < end;
        const float expected =
            isInClip ? 0.5f * static_cast<float>(clip.sourceOffset + time - start) / 100000.0f : 0.0f;
        const Frame frame = frames[static_cast<std::size_t>(time)];
        REQUIRE(frame.left == expected);
        REQUIRE(frame.right == expected);
    }
    CHECK(streamer.underrunCount() == 0);
}

TEST_CASE("a clip longer than its file is silent past the file's end")
{
    TemporaryDirectory directory;
    const auto file = directory.path() / "short.wav";
    writeFloatWav(file, 1, std::vector<float>(1000, 0.25f));
    ClipStreamer streamer(s_channels, s_setup, s_readAhead);
    streamer.update(trackWithClips({{.position = 0, .length = ticksPerBeat, .filePath = toUtf8(file)}}),
                    TimeMap({}, s_sampleRate));

    const std::vector<Frame> frames = render(streamer, 0, 2000);

    CHECK(frames[999].left == 0.25f);
    CHECK(frames[1000].left == 0.0f);
    CHECK(frames[1999].left == 0.0f);
}

TEST_CASE("a stereo file keeps its channels")
{
    TemporaryDirectory directory;
    const auto file = directory.path() / "stereo.wav";
    writeFloatWav(file, 2, {0.25f, -0.5f, 0.25f, -0.5f});
    ClipStreamer streamer(s_channels, s_setup, s_readAhead);
    streamer.update(trackWithClips({{.position = 0, .length = ticksPerBeat, .filePath = toUtf8(file)}}),
                    TimeMap({}, s_sampleRate));

    const Frame frame = render(streamer, 0, 1).front();

    CHECK(frame.left == 0.25f);
    CHECK(frame.right == -0.5f);
}

TEST_CASE("a file with a non-ascii name plays")
{
    TemporaryDirectory directory;
    // Clip paths are UTF-8, which Windows would misread as its code page.
    const auto file = directory.path() / std::filesystem::path(u8"K\u00e9ys \u266a.wav");
    writeFloatWav(file, 1, std::vector<float>(1000, 0.25f));
    ClipStreamer streamer(s_channels, s_setup, s_readAhead);
    streamer.update(trackWithClips({{.position = 0, .length = ticksPerBeat, .filePath = toUtf8(file)}}),
                    TimeMap({}, s_sampleRate));

    CHECK(streamer.unplayableFiles().empty());
    CHECK(render(streamer, 0, 1).front().left == 0.25f);
}

TEST_CASE("overlapping clips on a track add up")
{
    TemporaryDirectory directory;
    const auto file = directory.path() / "constant.wav";
    writeFloatWav(file, 1, std::vector<float>(1000, 0.25f));
    const AudioClip clip{.position = 0, .length = ticksPerBeat, .filePath = toUtf8(file)};
    ClipStreamer streamer(s_channels, s_setup, s_readAhead);
    streamer.update(trackWithClips({clip, clip}), TimeMap({}, s_sampleRate));

    CHECK(render(streamer, 0, 1).front().left == 0.5f);
}

TEST_CASE("a loop wrap finds the loop start already loaded")
{
    TemporaryDirectory directory;
    const auto file = directory.path() / "long.wav";
    writeFloatWav(file, 1, rampSamples(200000));
    ClipStreamer streamer(s_channels, s_setup, s_readAhead);
    streamer.update(trackWithClips({{.position = 0, .length = 8 * ticksPerBeat, .filePath = toUtf8(file)}}),
                    TimeMap({}, s_sampleRate));
    // Far apart, so the playhead's window can't hold the loop start.
    constexpr SampleCount loopStart = 1000;
    constexpr SampleCount loopEnd = 150000;
    streamer.setLoop(loopStart, loopEnd);

    streamer.prefetch(loopEnd - static_cast<SampleCount>(s_blockSize));
    streamer.waitUntilBuffered();
    const std::vector<Frame> beforeWrap =
        render(streamer, loopEnd - static_cast<SampleCount>(s_blockSize), s_blockSize, false);
    const std::vector<Frame> afterWrap = render(streamer, loopStart, s_blockSize, false);

    CHECK(beforeWrap.back().left == static_cast<float>(loopEnd - 1) / 100000.0f);
    CHECK(afterWrap.front().left == static_cast<float>(loopStart) / 100000.0f);
    CHECK(streamer.underrunCount() == 0);
}

TEST_CASE("files that can't play are reported and leave their track without a player")
{
    TemporaryDirectory directory;
    const auto otherRate = directory.path() / "44100.wav";
    writeFloatWav(otherRate, 1, std::vector<float>(100, 0.25f), 44100);
    const auto missing = directory.path() / "missing.wav";
    ClipStreamer streamer(s_channels, s_setup, s_readAhead);

    streamer.update(trackWithClips({{.position = 0, .length = ticksPerBeat, .filePath = toUtf8(otherRate)},
                                    {.position = 0, .length = ticksPerBeat, .filePath = toUtf8(missing)}}),
                    TimeMap({}, s_sampleRate));

    CHECK(streamer.unplayableFiles() == std::vector<std::filesystem::path>{otherRate, missing});
    CHECK(streamer.sources().empty());
}

TEST_CASE("a track keeps its player when its clips change")
{
    TemporaryDirectory directory;
    const auto file = directory.path() / "constant.wav";
    writeFloatWav(file, 1, std::vector<float>(1000, 0.25f));
    ClipStreamer streamer(s_channels, s_setup, s_readAhead);
    const TimeMap timeMap({}, s_sampleRate);
    streamer.update(trackWithClips({{.position = 0, .length = ticksPerBeat, .filePath = toUtf8(file)}}), timeMap);
    const std::shared_ptr<Processor> player = streamer.sources().begin()->second;

    streamer.update(trackWithClips({{.position = 0, .length = ticksPerBeat, .filePath = toUtf8(file), .gain = 2.0f}}),
                    timeMap);

    CHECK(streamer.sources().begin()->second == player);
    CHECK(render(streamer, 0, 1).front().left == 0.5f);
}

// The done criterion of streaming: 100 clips at once in real time. Hidden, because it paces
// itself by the wall clock and sanitizer builds run too slowly for it.
TEST_CASE("a hundred clips stream in real time without underruns", "[.realtime]")
{
    constexpr std::size_t clipCount = 100;
    constexpr std::size_t fileFrames = 3 * 48000;
    TemporaryDirectory directory;
    Track track{.name = "Many"};
    for (std::size_t clip = 0; clip < clipCount; ++clip)
    {
        const auto file = directory.path() / ("clip" + std::to_string(clip) + ".wav");
        writeFloatWav(file, 2, std::vector<float>(2 * fileFrames, 0.001f));
        track.clips = std::move(track.clips)
                          .push_back(AudioClip{.position = 0, .length = 6 * ticksPerBeat, .filePath = toUtf8(file)});
    }
    ClipStreamer streamer(s_channels, s_setup, 48000);
    streamer.update(addTrack({}, track), TimeMap({}, s_sampleRate));
    streamer.prefetch(0);
    streamer.waitUntilBuffered();

    Processor& player = *streamer.sources().begin()->second;
    AudioBuffer buffer(s_channels, s_blockSize);
    const auto blockDuration = std::chrono::duration<double>(static_cast<double>(s_blockSize) / s_sampleRate);
    const auto started = std::chrono::steady_clock::now();
    for (std::size_t block = 0; block * s_blockSize < fileFrames; ++block)
    {
        std::this_thread::sleep_until(started + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                                                    blockDuration * static_cast<double>(block)));
        player.process({.audio = buffer.view(),
                        .sidechain = {},
                        .midi = {},
                        .transport = {.position = static_cast<SampleCount>(block * s_blockSize), .playing = true}});
    }

    CHECK(streamer.underrunCount() == 0);
}
