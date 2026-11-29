#include "media/peak_cache.hpp"

#include "core/audio_buffer.hpp"
#include "media/audio_file.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <random>
#include <span>
#include <string>
#include <system_error>
#include <utility>

namespace sessionflow
{

namespace
{

constexpr std::size_t levelCount = 5;
constexpr std::size_t levelFactor = 4;
// A multiple of finestSamplesPerPeak, so only the last block ends in a partial peak.
constexpr std::size_t readFrames = finestSamplesPerPeak * 256;

constexpr std::array<char, 4> magic{'S', 'F', 'P', 'K'};
constexpr std::uint32_t formatVersion = 1;
// The most dr_wav reads.
constexpr std::uint32_t maxChannels = 256;
// Leaves room for the hash and extension below the 255 bytes file systems allow.
constexpr std::size_t maxStemBytes = 128;

static_assert(std::endian::native == std::endian::little, "peak files are written in native byte order");
static_assert(sizeof(Peak) == 4);

bool isValidFormat(std::size_t channelCount, double sampleRate)
{
    return channelCount > 0 && channelCount <= maxChannels && std::isfinite(sampleRate) && sampleRate > 0.0;
}

std::uint64_t dividedRoundingUp(std::uint64_t value, std::uint64_t divisor)
{
    return value / divisor + (value % divisor != 0 ? 1 : 0);
}

std::string toHex(std::uint64_t value)
{
    std::array<char, 17> hex{};
    std::snprintf(hex.data(), hex.size(), "%016llx", static_cast<unsigned long long>(value));
    return hex.data();
}

// Caches in other threads and processes may save the same peak file at the same time.
std::filesystem::path uniqueTemporaryName()
{
    static const std::uint64_t process = []
    {
        std::random_device random;
        return (std::uint64_t{random()} << 32) | random();
    }();
    static std::atomic<std::uint64_t> next = 0;
    return toHex(process) + "-" + std::to_string(next.fetch_add(1)) + ".tmp";
}

std::u8string truncatedStem(const std::filesystem::path& source)
{
    std::u8string stem = source.stem().u8string();
    if (stem.size() > maxStemBytes)
    {
        std::size_t end = maxStemBytes;
        // Cut before a UTF-8 sequence, never inside it.
        while (end > 0 && (stem[end] & 0xC0) == 0x80)
        {
            --end;
        }
        stem.resize(end);
    }
    return stem;
}

std::int16_t toPeakValue(float sample)
{
    return static_cast<std::int16_t>(std::lround(std::clamp(sample, -1.0f, 1.0f) * 32767.0f));
}

PeakLevel coarsen(const PeakLevel& finer, std::size_t channels)
{
    PeakLevel level;
    level.samplesPerPeak = finer.samplesPerPeak * levelFactor;
    level.peakCount = (finer.peakCount + levelFactor - 1) / levelFactor;
    level.peaks.reserve(level.peakCount * channels);
    for (std::size_t index = 0; index < level.peakCount; ++index)
    {
        const std::size_t first = index * levelFactor;
        const std::size_t last = std::min(first + levelFactor, finer.peakCount);
        for (std::size_t channel = 0; channel < channels; ++channel)
        {
            Peak merged = finer.peaks[first * channels + channel];
            for (std::size_t source = first + 1; source < last; ++source)
            {
                const Peak& peak = finer.peaks[source * channels + channel];
                merged.minimum = std::min(merged.minimum, peak.minimum);
                merged.maximum = std::max(merged.maximum, peak.maximum);
            }
            level.peaks.push_back(merged);
        }
    }
    return level;
}

template <typename T> void writeValue(std::ofstream& file, const T& value)
{
    file.write(reinterpret_cast<const char*>(&value), sizeof(T));
}

template <typename T> bool readValue(std::ifstream& file, T& value)
{
    file.read(reinterpret_cast<char*>(&value), sizeof(T));
    return static_cast<bool>(file);
}

} // namespace

std::optional<SourceStamp> stampSource(const std::filesystem::path& source)
{
    std::error_code error;
    const std::uintmax_t size = std::filesystem::file_size(source, error);
    if (error)
    {
        return std::nullopt;
    }
    const std::filesystem::file_time_type modified = std::filesystem::last_write_time(source, error);
    if (error)
    {
        return std::nullopt;
    }
    return SourceStamp{size, static_cast<std::int64_t>(modified.time_since_epoch().count())};
}

const PeakLevel& WaveformPeaks::levelFor(double samplesPerPixel) const noexcept
{
    for (auto level = levels.rbegin(); level != levels.rend(); ++level)
    {
        if (static_cast<double>(level->samplesPerPeak) <= samplesPerPixel)
        {
            return *level;
        }
    }
    static const PeakLevel noLevel;
    return levels.empty() ? noLevel : levels.front();
}

std::optional<WaveformPeaks> buildWaveformPeaks(const std::filesystem::path& source, std::stop_token stop)
{
    std::optional<AudioFileReader> reader = AudioFileReader::open(source);
    if (!reader)
    {
        return std::nullopt;
    }

    WaveformPeaks result;
    result.channelCount = reader->channelCount();
    result.sampleRate = reader->sampleRate();
    if (!isValidFormat(result.channelCount, result.sampleRate))
    {
        return std::nullopt;
    }

    PeakLevel finest;
    // Not reserved from the header's frame count, since a damaged one asks for gigabytes.
    finest.samplesPerPeak = finestSamplesPerPeak;

    AudioBuffer block(result.channelCount, readFrames);
    while (true)
    {
        if (stop.stop_requested())
        {
            return std::nullopt;
        }
        const std::size_t framesRead = reader->read(block.view());
        for (std::size_t start = 0; start < framesRead; start += finestSamplesPerPeak)
        {
            const std::size_t count = std::min(finestSamplesPerPeak, framesRead - start);
            for (std::size_t channel = 0; channel < result.channelCount; ++channel)
            {
                const std::span<float> samples = block.view().channel(channel).subspan(start, count);
                std::ranges::replace_if(samples, [](float sample) { return std::isnan(sample); }, 0.0f);
                const auto [lowest, highest] = std::ranges::minmax(samples);
                finest.peaks.push_back({toPeakValue(lowest), toPeakValue(highest)});
            }
        }
        // A truncated file ends before its header says, so count what was actually read.
        result.frameCount += static_cast<SampleCount>(framesRead);
        if (framesRead < readFrames)
        {
            break;
        }
    }
    finest.peakCount = finest.peaks.size() / result.channelCount;
    finest.peaks.shrink_to_fit();

    result.levels.push_back(std::move(finest));
    while (result.levels.size() < levelCount)
    {
        result.levels.push_back(coarsen(result.levels.back(), result.channelCount));
    }
    return result;
}

bool savePeakFile(const std::filesystem::path& peakFile, const SourceStamp& stamp, const WaveformPeaks& peaks)
{
    std::error_code error;
    std::filesystem::create_directories(peakFile.parent_path(), error);

    // Written aside and renamed, so a crash never leaves a half-written file under the real name.
    const std::filesystem::path temporary = peakFile.parent_path() / uniqueTemporaryName();
    {
        std::ofstream file(temporary, std::ios::binary | std::ios::trunc);
        file.write(magic.data(), static_cast<std::streamsize>(magic.size()));
        writeValue(file, formatVersion);
        writeValue(file, stamp.size);
        writeValue(file, stamp.modified);
        writeValue(file, static_cast<std::uint32_t>(peaks.channelCount));
        writeValue(file, peaks.sampleRate);
        writeValue(file, peaks.frameCount);
        writeValue(file, static_cast<std::uint32_t>(peaks.levels.size()));
        for (const PeakLevel& level : peaks.levels)
        {
            writeValue(file, static_cast<std::uint32_t>(level.samplesPerPeak));
            writeValue(file, static_cast<std::uint64_t>(level.peakCount));
            file.write(reinterpret_cast<const char*>(level.peaks.data()),
                       static_cast<std::streamsize>(level.peaks.size() * sizeof(Peak)));
        }
        file.close();
        if (!file)
        {
            std::filesystem::remove(temporary, error);
            return false;
        }
    }

    std::filesystem::rename(temporary, peakFile, error);
    if (error)
    {
        std::filesystem::remove(temporary, error);
        return false;
    }
    return true;
}

std::optional<WaveformPeaks> loadPeakFile(const std::filesystem::path& peakFile, const SourceStamp& stamp)
{
    std::ifstream file(peakFile, std::ios::binary | std::ios::ate);
    if (!file)
    {
        return std::nullopt;
    }
    const auto fileSize = static_cast<std::uint64_t>(file.tellg());
    file.seekg(0);

    std::array<char, 4> fileMagic{};
    std::uint32_t version = 0;
    SourceStamp fileStamp;
    std::uint32_t channels = 0;
    std::uint32_t levels = 0;
    WaveformPeaks peaks;
    if (!readValue(file, fileMagic) || fileMagic != magic || !readValue(file, version) || version != formatVersion ||
        !readValue(file, fileStamp.size) || !readValue(file, fileStamp.modified) || fileStamp != stamp ||
        !readValue(file, channels) || !readValue(file, peaks.sampleRate) ||
        !isValidFormat(channels, peaks.sampleRate) || !readValue(file, peaks.frameCount) || peaks.frameCount < 0 ||
        !readValue(file, levels) || levels != levelCount)
    {
        return std::nullopt;
    }
    peaks.channelCount = channels;

    std::uint64_t expectedSamplesPerPeak = finestSamplesPerPeak;
    std::uint64_t expectedPeakCount =
        dividedRoundingUp(static_cast<std::uint64_t>(peaks.frameCount), finestSamplesPerPeak);
    for (std::uint32_t index = 0; index < levels; ++index)
    {
        std::uint32_t samplesPerPeak = 0;
        std::uint64_t peakCount = 0;
        if (!readValue(file, samplesPerPeak) || samplesPerPeak != expectedSamplesPerPeak ||
            !readValue(file, peakCount) || peakCount != expectedPeakCount)
        {
            return std::nullopt;
        }
        // Checked before allocating, so a damaged count can't ask for gigabytes.
        const auto remaining = fileSize - static_cast<std::uint64_t>(file.tellg());
        if (peakCount > remaining / (channels * sizeof(Peak)))
        {
            return std::nullopt;
        }

        PeakLevel& level = peaks.levels.emplace_back();
        level.samplesPerPeak = samplesPerPeak;
        level.peakCount = static_cast<std::size_t>(peakCount);
        level.peaks.resize(level.peakCount * channels);
        file.read(reinterpret_cast<char*>(level.peaks.data()),
                  static_cast<std::streamsize>(level.peaks.size() * sizeof(Peak)));
        if (!file)
        {
            return std::nullopt;
        }
        expectedSamplesPerPeak *= levelFactor;
        expectedPeakCount = dividedRoundingUp(expectedPeakCount, levelFactor);
    }
    if (static_cast<std::uint64_t>(file.tellg()) != fileSize)
    {
        return std::nullopt;
    }
    return peaks;
}

std::filesystem::path peakFilePath(const std::filesystem::path& cacheDirectory, const std::filesystem::path& source)
{
    std::error_code error;
    std::filesystem::path absolute = std::filesystem::absolute(source, error);
    if (error)
    {
        absolute = source;
    }

    // FNV-1a instead of std::hash, which differs between standard libraries and releases.
    std::uint64_t hash = 0xcbf29ce484222325;
    for (const char8_t byte : absolute.lexically_normal().generic_u8string())
    {
        hash ^= static_cast<std::uint64_t>(byte);
        hash *= 0x100000001b3;
    }

    std::filesystem::path name = truncatedStem(source);
    name += "-" + toHex(hash) + ".peaks";
    return cacheDirectory / name;
}

PeakCache::PeakCache(std::filesystem::path cacheDirectory)
    : m_cacheDirectory(std::move(cacheDirectory)), m_worker([this](std::stop_token stop) { run(stop); })
{
}

PeakCache::~PeakCache() = default;

PeakLookup PeakCache::find(const std::filesystem::path& source)
{
    const std::scoped_lock lock(m_mutex);
    const auto [entry, inserted] = m_entries.try_emplace(source);
    if (inserted)
    {
        m_queue.push_back(source);
        entry->second.queued = true;
        m_wake.notify_one();
    }
    return entry->second.lookup;
}

void PeakCache::invalidate(const std::filesystem::path& source)
{
    const std::scoped_lock lock(m_mutex);
    const auto found = m_entries.find(source);
    if (found == m_entries.end())
    {
        return;
    }
    Entry& entry = found->second;
    entry.rebuild = true;
    entry.lookup.status = PeakStatus::pending;
    if (!entry.queued)
    {
        m_queue.push_back(source);
        entry.queued = true;
        m_wake.notify_one();
    }
}

std::shared_ptr<const WaveformPeaks> PeakCache::loadOrBuild(const std::filesystem::path& source, bool rebuild,
                                                            std::stop_token stop) const
{
    const std::optional<SourceStamp> stamp = stampSource(source);
    if (!stamp)
    {
        return nullptr;
    }
    const std::filesystem::path peakFile = peakFilePath(m_cacheDirectory, source);
    std::optional<WaveformPeaks> peaks;
    if (!rebuild)
    {
        peaks = loadPeakFile(peakFile, *stamp);
    }
    if (!peaks)
    {
        peaks = buildWaveformPeaks(source, stop);
        if (!peaks)
        {
            return nullptr;
        }
        savePeakFile(peakFile, *stamp, *peaks);
    }
    return std::make_shared<const WaveformPeaks>(std::move(*peaks));
}

void PeakCache::run(std::stop_token stop)
{
    while (true)
    {
        std::filesystem::path source;
        bool rebuild = false;
        {
            std::unique_lock lock(m_mutex);
            // The wait also succeeds after a stop request while sources are queued.
            if (!m_wake.wait(lock, stop, [this] { return !m_queue.empty(); }) || stop.stop_requested())
            {
                return;
            }
            source = std::move(m_queue.front());
            m_queue.pop_front();
            Entry& entry = m_entries.find(source)->second;
            entry.queued = false;
            rebuild = std::exchange(entry.rebuild, false);
        }

        std::shared_ptr<const WaveformPeaks> peaks;
        try
        {
            peaks = loadOrBuild(source, rebuild, stop);
        }
        catch (...)
        {
            // One unusable source, such as one too large for memory, must not end the app.
            peaks = nullptr;
        }

        const std::scoped_lock lock(m_mutex);
        Entry& entry = m_entries.find(source)->second;
        const PeakStatus finished = peaks ? PeakStatus::ready : PeakStatus::failed;
        // Queued again means invalidated during the build.
        entry.lookup = {.status = entry.queued ? PeakStatus::pending : finished, .peaks = std::move(peaks)};
    }
}

} // namespace sessionflow
