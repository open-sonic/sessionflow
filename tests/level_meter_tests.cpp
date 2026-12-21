#include "engine/graph_renderer.hpp"
#include "engine/level_meter.hpp"
#include "engine/mixer.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <cstddef>
#include <functional>
#include <limits>
#include <memory>
#include <numbers>

using namespace sessionflow;
using Catch::Approx;

namespace
{

constexpr double s_sampleRate = 48000.0;
constexpr std::size_t s_blockSize = 480;

// Feeds the meter seconds of wave, in blocks.
void meterSignal(LevelMeter& meter, double seconds, const std::function<float(std::size_t channel, double time)>& wave)
{
    AudioBuffer buffer(meter.channelCount(), s_blockSize);
    const auto frames = static_cast<std::size_t>(seconds * s_sampleRate);
    for (std::size_t start = 0; start < frames; start += s_blockSize)
    {
        for (std::size_t channel = 0; channel < meter.channelCount(); ++channel)
        {
            for (std::size_t frame = 0; frame < s_blockSize; ++frame)
            {
                buffer.view().channel(channel)[frame] =
                    wave(channel, static_cast<double>(start + frame) / s_sampleRate);
            }
        }
        meter.process(buffer.view());
    }
}

float sine(double amplitude, double frequency, double time)
{
    return static_cast<float>(amplitude * std::sin(2.0 * std::numbers::pi * frequency * time));
}

} // namespace

TEST_CASE("a sine meters its amplitude as peak and amplitude over root two as rms")
{
    LevelMeter meter(1);
    meter.prepare(s_sampleRate);

    meterSignal(meter, 2.0, [](std::size_t, double time) { return sine(0.5, 1000.0, time); });
    const ChannelLevel level = meter.read(0);

    CHECK(level.peak == Approx(0.5).epsilon(0.001));
    CHECK(level.rms == Approx(0.5 / std::numbers::sqrt2).epsilon(0.005));
}

TEST_CASE("a full scale square wave meters 1 as peak and rms")
{
    LevelMeter meter(1);
    meter.prepare(s_sampleRate);

    meterSignal(meter, 2.0, [](std::size_t, double time) { return std::fmod(time * 100.0, 1.0) < 0.5 ? 1.0f : -1.0f; });
    const ChannelLevel level = meter.read(0);

    CHECK(level.peak == 1.0f);
    CHECK(level.rms == Approx(1.0).epsilon(0.001));
    CHECK_FALSE(meter.hasClipped());
}

TEST_CASE("silence meters zero")
{
    LevelMeter meter(1);
    meter.prepare(s_sampleRate);

    meterSignal(meter, 0.1, [](std::size_t, double) { return 0.0f; });
    const ChannelLevel level = meter.read(0);

    CHECK(level.peak == 0.0f);
    CHECK(level.rms == 0.0f);
}

TEST_CASE("rms falls with a 300 ms time constant")
{
    LevelMeter meter(1);
    meter.prepare(s_sampleRate);
    meterSignal(meter, 3.0, [](std::size_t, double) { return 1.0f; });

    meterSignal(meter, 0.3, [](std::size_t, double) { return 0.0f; });

    // The mean square falls to 1/e in 300 ms, so the rms falls to its root.
    CHECK(meter.read(0).rms == Approx(std::exp(-0.5)).epsilon(0.01));
}

TEST_CASE("a peak shows once at the next read, then the meter starts over")
{
    LevelMeter meter(1);
    meter.prepare(s_sampleRate);
    meterSignal(meter, 0.01, [](std::size_t, double time) { return time == 0.0 ? -0.9f : 0.1f; });
    meterSignal(meter, 0.01, [](std::size_t, double) { return 0.2f; });

    const ChannelLevel first = meter.read(0);
    meterSignal(meter, 0.01, [](std::size_t, double) { return 0.3f; });
    const ChannelLevel second = meter.read(0);
    const ChannelLevel third = meter.read(0);

    CHECK(first.peak == 0.9f);
    CHECK(second.peak == 0.3f);
    CHECK(third.peak == 0.0f);
}

TEST_CASE("channels are metered apart")
{
    LevelMeter meter(2);
    meter.prepare(s_sampleRate);

    meterSignal(meter, 1.0, [](std::size_t channel, double) { return channel == 0 ? 0.25f : 0.75f; });

    CHECK(meter.read(0).peak == 0.25f);
    CHECK(meter.read(1).peak == 0.75f);
}

TEST_CASE("a sample past full scale sets the clip indicator until it is reset")
{
    LevelMeter meter(1);
    meter.prepare(s_sampleRate);
    meterSignal(meter, 0.01, [](std::size_t, double) { return -1.0f; });
    const bool isFullScaleClipped = meter.hasClipped();

    meterSignal(meter, 0.01, [](std::size_t, double time) { return time == 0.0 ? -1.01f : 0.0f; });
    meterSignal(meter, 0.01, [](std::size_t, double) { return 0.0f; });
    const bool isPastFullScaleClipped = meter.hasClipped();
    meter.resetClip();

    CHECK_FALSE(isFullScaleClipped);
    CHECK(isPastFullScaleClipped);
    CHECK_FALSE(meter.hasClipped());
}

TEST_CASE("a NaN sample doesn't stick in the rms")
{
    LevelMeter meter(1);
    meter.prepare(s_sampleRate);
    meterSignal(meter, 0.01, [](std::size_t, double) { return std::numeric_limits<float>::quiet_NaN(); });

    meterSignal(meter, 2.0, [](std::size_t, double) { return 0.5f; });

    CHECK(meter.read(0).rms == Approx(0.5).epsilon(0.001));
}

TEST_CASE("the mixer meters each track after its fader and the main bus after its volume")
{
    constexpr ProcessSetup setup{.sampleRate = s_sampleRate, .maxBlockSize = s_blockSize};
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
    Project project = addTrack({}, {.name = "A", .mixer = {.volume = 0.5f, .pan = -1.0f}});
    project = addTrack(project, {.name = "B", .mixer = {.volume = 0.25f}});
    project.mainVolume = 2.0f;
    const TrackSources sources{{1, std::make_shared<Level>()}, {2, std::make_shared<Level>()}};
    Mixer mixer(2, setup);
    GraphRenderer renderer(0, 64);
    renderer.publish(*mixer.update(project, sources));
    const std::shared_ptr<LevelMeter> meterA = mixer.trackMeter(1);

    AudioBuffer output(2, s_blockSize);
    renderer.render(output.view(), {});
    project = addTrack(project, {.name = "C"});
    renderer.publish(*mixer.update(project, sources));
    renderer.render(output.view(), {});

    CHECK(mixer.trackMeter(1) == meterA);
    CHECK(meterA->read(0).peak == 0.5f);
    CHECK(meterA->read(1).peak == Approx(0.0f).margin(1e-6));
    CHECK(mixer.trackMeter(2)->read(1).peak == 0.25f);
    CHECK(mixer.mainMeter()->read(0).peak == 1.5f);
    CHECK(mixer.mainMeter()->hasClipped());
    CHECK(mixer.trackMeter(99) == nullptr);
}
