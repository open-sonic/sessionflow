#include "engine/level_meter.hpp"

#include <algorithm>
#include <cmath>

namespace sessionflow
{

namespace
{

// Time constant of the mean square, as in common RMS and VU meters.
constexpr double s_rmsSeconds = 0.3;
// Below about -300 dB. Flushing there keeps a decaying mean square out of denormals, which
// are slow on x86.
constexpr double s_silentMeanSquare = 1e-30;

} // namespace

LevelMeter::LevelMeter(std::size_t channelCount)
    : m_channels(std::make_unique<Channel[]>(channelCount)), m_channelCount(channelCount)
{
}

void LevelMeter::prepare(double sampleRate) noexcept
{
    m_rmsCoefficient = 1.0 - std::exp(-1.0 / (s_rmsSeconds * sampleRate));
    for (std::size_t index = 0; index < m_channelCount; ++index)
    {
        Channel& channel = m_channels[index];
        channel.meanSquare = 0.0;
        channel.peak.store(0.0f, std::memory_order_relaxed);
        channel.rms.store(0.0f, std::memory_order_relaxed);
    }
}

void LevelMeter::process(AudioBufferView audio) noexcept SESSIONFLOW_NONBLOCKING
{
    bool hasClipped = false;
    for (std::size_t index = 0; index < std::min(m_channelCount, audio.channelCount()); ++index)
    {
        Channel& channel = m_channels[index];
        float blockPeak = 0.0f;
        double meanSquare = channel.meanSquare;
        for (const float sample : audio.channel(index))
        {
            const float magnitude = std::abs(sample);
            blockPeak = std::max(blockPeak, magnitude);
            meanSquare += (static_cast<double>(sample) * sample - meanSquare) * m_rmsCoefficient;
        }
        hasClipped = hasClipped || blockPeak > 1.0f;
        // A NaN from a broken plugin would otherwise stick in the mean square for good.
        if (!std::isfinite(meanSquare) || meanSquare < s_silentMeanSquare)
        {
            meanSquare = 0.0;
        }
        channel.meanSquare = meanSquare;
        channel.rms.store(static_cast<float>(std::sqrt(meanSquare)), std::memory_order_relaxed);

        float shown = channel.peak.load(std::memory_order_relaxed);
        while (blockPeak > shown && !channel.peak.compare_exchange_weak(shown, blockPeak, std::memory_order_relaxed))
        {
        }
    }
    if (hasClipped)
    {
        m_hasClipped.store(true, std::memory_order_relaxed);
    }
}

ChannelLevel LevelMeter::read(std::size_t channel) noexcept
{
    Channel& source = m_channels[channel];
    return {
        .peak = source.peak.exchange(0.0f, std::memory_order_relaxed),
        .rms = source.rms.load(std::memory_order_relaxed),
    };
}

} // namespace sessionflow
