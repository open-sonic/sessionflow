#pragma once

#include "core/audio_buffer.hpp"
#include "core/realtime.hpp"

#include <atomic>
#include <cstddef>
#include <memory>

namespace sessionflow
{

// Linear levels, 1.0 is full scale.
struct ChannelLevel
{
    float peak = 0.0f; // highest absolute sample since the last read
    float rms = 0.0f;  // over about the last 300 ms
};

// Measures peak and RMS level per channel on the audio thread. The UI reads them without a
// lock, so a meter never holds up the audio thread.
class LevelMeter
{
  public:
    explicit LevelMeter(std::size_t channelCount);

    std::size_t channelCount() const noexcept
    {
        return m_channelCount;
    }

    // Control thread, before the first process(). Starts from silence.
    void prepare(double sampleRate) noexcept;

    // Audio thread. Channels beyond the meter's are left out.
    void process(AudioBufferView audio) noexcept SESSIONFLOW_NONBLOCKING;

    // One reader thread, usually the UI. Starts the next peak, so a peak between two reads
    // shows exactly once.
    ChannelLevel read(std::size_t channel) noexcept;

    // Any thread. Whether a sample went past full scale since the last resetClip().
    bool hasClipped() const noexcept
    {
        return m_hasClipped.load(std::memory_order_relaxed);
    }

    void resetClip() noexcept
    {
        m_hasClipped.store(false, std::memory_order_relaxed);
    }

  private:
    struct Channel
    {
        std::atomic<float> peak{0.0f};
        std::atomic<float> rms{0.0f};
        double meanSquare = 0.0; // audio thread
    };

    std::unique_ptr<Channel[]> m_channels;
    std::size_t m_channelCount;
    double m_rmsCoefficient = 1.0;
    std::atomic<bool> m_hasClipped{false};
};

} // namespace sessionflow
