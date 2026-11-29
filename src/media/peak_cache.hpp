#pragma once

#include "core/time.hpp"

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <thread>
#include <vector>

namespace sessionflow
{

// Minimum and maximum of one channel over samplesPerPeak frames, scaled so 32767 is full scale.
// Samples beyond full scale are clamped.
struct Peak
{
    std::int16_t minimum = 0;
    std::int16_t maximum = 0;

    bool operator==(const Peak&) const = default;
};

struct PeakLevel
{
    std::size_t samplesPerPeak = 0;
    std::size_t peakCount = 0;
    // Peak-major, channel-minor.
    std::vector<Peak> peaks;
};

struct WaveformPeaks
{
    std::size_t channelCount = 0;
    double sampleRate = 0.0;
    SampleCount frameCount = 0;
    // Finest first, each level four times coarser than the one before.
    std::vector<PeakLevel> levels;

    Peak peak(const PeakLevel& level, std::size_t index, std::size_t channel) const noexcept
    {
        return level.peaks[index * channelCount + channel];
    }

    // The coarsest level that still has at least one peak per pixel. Zoomed in further than
    // the finest level, draw from the samples instead. An empty level if there are no levels.
    const PeakLevel& levelFor(double samplesPerPixel) const noexcept;
};

inline constexpr std::size_t finestSamplesPerPeak = 256;

// Decodes the whole file. Blocking, run it on a worker. Returns nothing for unreadable files,
// for formats a peak file can't hold and when stopped.
std::optional<WaveformPeaks> buildWaveformPeaks(const std::filesystem::path& source, std::stop_token stop = {});

// Size and modification time of a source. A peak file is only read back while both still match.
struct SourceStamp
{
    std::uint64_t size = 0;
    std::int64_t modified = 0;

    bool operator==(const SourceStamp&) const = default;
};

std::optional<SourceStamp> stampSource(const std::filesystem::path& source);

// Take the stamp before building the peaks. A source edited during the build then fails the
// check on the next load instead of keeping stale peaks.
bool savePeakFile(const std::filesystem::path& peakFile, const SourceStamp& stamp, const WaveformPeaks& peaks);
std::optional<WaveformPeaks> loadPeakFile(const std::filesystem::path& peakFile, const SourceStamp& stamp);

// Unique per source path, so two sources with the same name don't share a cache file.
std::filesystem::path peakFilePath(const std::filesystem::path& cacheDirectory, const std::filesystem::path& source);

enum class PeakStatus
{
    pending,
    ready,
    failed,
};

struct PeakLookup
{
    PeakStatus status = PeakStatus::pending;
    // While pending after invalidate(), the peaks from before. Null if there are none.
    std::shared_ptr<const WaveformPeaks> peaks{};
};

// Loads peaks from cacheDirectory, or builds and saves them, on one worker thread. For the UI
// thread: find() never waits for a load or a build.
class PeakCache
{
  public:
    explicit PeakCache(std::filesystem::path cacheDirectory);
    ~PeakCache();

    PeakCache(const PeakCache&) = delete;
    PeakCache& operator=(const PeakCache&) = delete;

    // The first call for a source queues it. Its result then stays until invalidate().
    PeakLookup find(const std::filesystem::path& source);

    // Builds the peaks again after the source was edited, grew or became available. Does
    // nothing for sources find() was never called for.
    void invalidate(const std::filesystem::path& source);

  private:
    struct Entry
    {
        PeakLookup lookup{};
        bool queued = false;
        // Skips the peak file, whose stamp can't tell every edit.
        bool rebuild = false;
    };

    std::shared_ptr<const WaveformPeaks> loadOrBuild(const std::filesystem::path& source, bool rebuild,
                                                     std::stop_token stop) const;
    void run(std::stop_token stop);

    std::filesystem::path m_cacheDirectory;
    std::mutex m_mutex;
    std::condition_variable_any m_wake;
    std::map<std::filesystem::path, Entry> m_entries;
    std::deque<std::filesystem::path> m_queue;
    // Last member, so the worker stops before the state it uses is destroyed.
    std::jthread m_worker;
};

} // namespace sessionflow
