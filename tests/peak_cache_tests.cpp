#include "media/peak_cache.hpp"

#include "media/audio_file.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <iterator>
#include <limits>
#include <random>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

using namespace sessionflow;

namespace
{

const std::filesystem::path testData = SESSIONFLOW_TEST_DATA_DIR;

// Unique per run, so other build trees can run the tests at the same time.
struct TemporaryDirectory
{
    std::filesystem::path path;

    explicit TemporaryDirectory(const std::string& name)
        : path(std::filesystem::temp_directory_path() / ("sessionflow_peak_tests_" + name + "_" + randomSuffix()))
    {
        std::filesystem::create_directories(path);
    }

    ~TemporaryDirectory()
    {
        std::error_code error;
        std::filesystem::remove_all(path, error);
    }

    static std::string randomSuffix()
    {
        std::random_device random;
        return std::to_string(random()) + "_" + std::to_string(random());
    }
};

template <typename T> void append(std::string& bytes, T value)
{
    bytes.append(reinterpret_cast<const char*>(&value), sizeof(T));
}

void writeFloatWav(const std::filesystem::path& path, std::uint16_t channels, const std::vector<float>& interleaved)
{
    const auto dataSize = static_cast<std::uint32_t>(interleaved.size() * sizeof(float));
    std::string bytes = "RIFF";
    append(bytes, std::uint32_t{36} + dataSize);
    bytes += "WAVEfmt ";
    append(bytes, std::uint32_t{16});
    append(bytes, std::uint16_t{3});
    append(bytes, channels);
    append(bytes, std::uint32_t{48000});
    append(bytes, std::uint32_t{48000} * channels * 4);
    append(bytes, static_cast<std::uint16_t>(channels * 4));
    append(bytes, std::uint16_t{32});
    bytes += "data";
    append(bytes, dataSize);
    for (const float sample : interleaved)
    {
        append(bytes, sample);
    }
    std::ofstream(path, std::ios::binary).write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

PeakLookup waitUntilDone(PeakCache& cache, const std::filesystem::path& source)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    PeakLookup lookup = cache.find(source);
    while (lookup.status == PeakStatus::pending && std::chrono::steady_clock::now() < deadline)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        lookup = cache.find(source);
    }
    return lookup;
}

std::int16_t expectedPeakValue(float sample)
{
    return static_cast<std::int16_t>(std::lround(sample * 32767.0f));
}

void requireSamePeaks(const WaveformPeaks& actual, const WaveformPeaks& expected)
{
    REQUIRE(actual.channelCount == expected.channelCount);
    REQUIRE(actual.sampleRate == expected.sampleRate);
    REQUIRE(actual.frameCount == expected.frameCount);
    REQUIRE(actual.levels.size() == expected.levels.size());
    for (std::size_t index = 0; index < actual.levels.size(); ++index)
    {
        REQUIRE(actual.levels[index].samplesPerPeak == expected.levels[index].samplesPerPeak);
        REQUIRE(actual.levels[index].peakCount == expected.levels[index].peakCount);
        REQUIRE(actual.levels[index].peaks == expected.levels[index].peaks);
    }
}

} // namespace

TEST_CASE("finest level holds the minimum and maximum of every 256 frames")
{
    std::optional<DecodedAudio> decoded = decodeAudioFile(testData / "sine_24bit.flac");
    std::optional<WaveformPeaks> peaks = buildWaveformPeaks(testData / "sine_24bit.flac");
    REQUIRE(decoded.has_value());
    REQUIRE(peaks.has_value());

    CHECK(peaks->channelCount == 2);
    CHECK(peaks->sampleRate == 44100.0);
    CHECK(peaks->frameCount == 4410);

    const PeakLevel& finest = peaks->levels.front();
    REQUIRE(finest.samplesPerPeak == 256);
    // 4410 frames end in a partial peak.
    REQUIRE(finest.peakCount == 18);
    for (std::size_t index = 0; index < finest.peakCount; ++index)
    {
        for (std::size_t channel = 0; channel < 2; ++channel)
        {
            const std::size_t start = index * 256;
            const std::size_t count = std::min<std::size_t>(256, 4410 - start);
            const auto [lowest, highest] =
                std::ranges::minmax(decoded->samples.view().channel(channel).subspan(start, count));
            const Peak peak = peaks->peak(finest, index, channel);
            REQUIRE(peak.minimum == expectedPeakValue(lowest));
            REQUIRE(peak.maximum == expectedPeakValue(highest));
        }
    }
}

TEST_CASE("each coarser level merges four peaks of the level before")
{
    std::optional<WaveformPeaks> peaks = buildWaveformPeaks(testData / "sine.mp3");
    REQUIRE(peaks.has_value());
    REQUIRE(peaks->levels.size() == 5);

    for (std::size_t index = 1; index < peaks->levels.size(); ++index)
    {
        const PeakLevel& finer = peaks->levels[index - 1];
        const PeakLevel& level = peaks->levels[index];
        REQUIRE(level.samplesPerPeak == finer.samplesPerPeak * 4);
        REQUIRE(level.peakCount == (finer.peakCount + 3) / 4);
        for (std::size_t peak = 0; peak < level.peakCount; ++peak)
        {
            for (std::size_t channel = 0; channel < 2; ++channel)
            {
                Peak expected = peaks->peak(finer, peak * 4, channel);
                for (std::size_t source = peak * 4 + 1; source < std::min(peak * 4 + 4, finer.peakCount); ++source)
                {
                    expected.minimum = std::min(expected.minimum, peaks->peak(finer, source, channel).minimum);
                    expected.maximum = std::max(expected.maximum, peaks->peak(finer, source, channel).maximum);
                }
                REQUIRE(peaks->peak(level, peak, channel) == expected);
            }
        }
    }
}

TEST_CASE("level for a zoom is the coarsest with at least one peak per pixel")
{
    std::optional<WaveformPeaks> peaks = buildWaveformPeaks(testData / "sine.mp3");
    REQUIRE(peaks.has_value());

    CHECK(peaks->levelFor(10.0).samplesPerPeak == 256);
    CHECK(peaks->levelFor(256.0).samplesPerPeak == 256);
    CHECK(peaks->levelFor(1023.9).samplesPerPeak == 256);
    CHECK(peaks->levelFor(1024.0).samplesPerPeak == 1024);
    CHECK(peaks->levelFor(1500.0).samplesPerPeak == 1024);
    CHECK(peaks->levelFor(65535.9).samplesPerPeak == 16384);
    CHECK(peaks->levelFor(65536.0).samplesPerPeak == 65536);
    CHECK(peaks->levelFor(1e9).samplesPerPeak == 65536);
    CHECK(WaveformPeaks{}.levelFor(256.0).peakCount == 0);
}

TEST_CASE("peak file loads back until the source changes")
{
    TemporaryDirectory directory("reload");
    const std::filesystem::path source = directory.path / "clip.flac";
    std::filesystem::copy_file(testData / "sine_24bit.flac", source);
    const std::filesystem::path peakFile = peakFilePath(directory.path / "peaks", source);

    const std::optional<SourceStamp> stamp = stampSource(source);
    REQUIRE(stamp.has_value());
    std::optional<WaveformPeaks> built = buildWaveformPeaks(source);
    REQUIRE(built.has_value());
    REQUIRE(savePeakFile(peakFile, *stamp, *built));

    std::optional<WaveformPeaks> loaded = loadPeakFile(peakFile, *stampSource(source));
    REQUIRE(loaded.has_value());
    requireSamePeaks(*loaded, *built);

    std::filesystem::copy_file(testData / "sine.mp3", source, std::filesystem::copy_options::overwrite_existing);
    const std::optional<SourceStamp> changed = stampSource(source);
    REQUIRE(changed.has_value());
    CHECK_FALSE(loadPeakFile(peakFile, *changed).has_value());
}

TEST_CASE("peak file is rejected when only the modification time changed")
{
    TemporaryDirectory directory("modified");
    const std::filesystem::path source = directory.path / "clip.flac";
    std::filesystem::copy_file(testData / "sine_24bit.flac", source);
    const std::filesystem::path peakFile = peakFilePath(directory.path, source);
    const std::optional<SourceStamp> stamp = stampSource(source);
    std::optional<WaveformPeaks> built = buildWaveformPeaks(source);
    REQUIRE(stamp.has_value());
    REQUIRE(built.has_value());
    REQUIRE(savePeakFile(peakFile, *stamp, *built));

    std::filesystem::last_write_time(source, std::filesystem::last_write_time(source) + std::chrono::seconds(10));
    const std::optional<SourceStamp> changed = stampSource(source);
    REQUIRE(changed.has_value());
    REQUIRE(changed->size == stamp->size);
    CHECK_FALSE(loadPeakFile(peakFile, *changed).has_value());
}

TEST_CASE("peaks clamp samples beyond full scale and count NaN as silence")
{
    TemporaryDirectory directory("extremes");
    const std::filesystem::path source = directory.path / "extremes.wav";
    writeFloatWav(source, 1, {std::numeric_limits<float>::quiet_NaN(), 2.0f, 0.5f, -3.0f});
    std::optional<WaveformPeaks> peaks = buildWaveformPeaks(source);
    REQUIRE(peaks.has_value());
    REQUIRE(peaks->channelCount == 1);
    REQUIRE(peaks->levels.front().peakCount == 1);
    CHECK(peaks->peak(peaks->levels.front(), 0, 0).minimum == -32767);
    CHECK(peaks->peak(peaks->levels.front(), 0, 0).maximum == 32767);

    writeFloatWav(source, 1, {std::numeric_limits<float>::quiet_NaN(), 0.5f, 0.25f});
    peaks = buildWaveformPeaks(source);
    REQUIRE(peaks.has_value());
    CHECK(peaks->peak(peaks->levels.front(), 0, 0).minimum == 0);
    CHECK(peaks->peak(peaks->levels.front(), 0, 0).maximum == expectedPeakValue(0.5f));
}

TEST_CASE("peak files hold every channel count the decoders read")
{
    TemporaryDirectory directory("shapes");
    const std::filesystem::path source = directory.path / "shape.wav";
    const std::filesystem::path peakFile = peakFilePath(directory.path, source);
    const auto requireRoundTrip = [&](std::uint16_t channels, std::size_t frames)
    {
        writeFloatWav(source, channels, std::vector<float>(channels * frames, 0.25f));
        const std::optional<SourceStamp> stamp = stampSource(source);
        std::optional<WaveformPeaks> built = buildWaveformPeaks(source);
        REQUIRE(stamp.has_value());
        REQUIRE(built.has_value());
        REQUIRE(built->frameCount == static_cast<SampleCount>(frames));
        REQUIRE(savePeakFile(peakFile, *stamp, *built));
        std::optional<WaveformPeaks> loaded = loadPeakFile(peakFile, *stamp);
        REQUIRE(loaded.has_value());
        requireSamePeaks(*loaded, *built);
    };

    requireRoundTrip(1, 0);
    requireRoundTrip(1, 257);
    requireRoundTrip(65, 300);
    requireRoundTrip(256, 300);
}

TEST_CASE("peak files with an unexpected layout are rejected")
{
    TemporaryDirectory directory("layout");
    const std::filesystem::path peakFile = directory.path / "clip.peaks";
    const std::optional<WaveformPeaks> built = buildWaveformPeaks(testData / "sine_24bit.flac");
    REQUIRE(built.has_value());
    WaveformPeaks damaged = *built;
    const auto loads = [&]
    {
        REQUIRE(savePeakFile(peakFile, {}, damaged));
        return loadPeakFile(peakFile, {}).has_value();
    };
    REQUIRE(loads());

    SECTION("samples per peak")
    {
        damaged.levels[0].samplesPerPeak = 7;
        CHECK_FALSE(loads());
    }
    SECTION("level order")
    {
        std::swap(damaged.levels[1], damaged.levels[2]);
        CHECK_FALSE(loads());
    }
    SECTION("missing level")
    {
        damaged.levels.pop_back();
        CHECK_FALSE(loads());
    }
    SECTION("negative frame count")
    {
        damaged.frameCount = -1;
        CHECK_FALSE(loads());
    }
    SECTION("frame count beyond the peaks")
    {
        damaged.frameCount = std::numeric_limits<SampleCount>::max();
        CHECK_FALSE(loads());
    }
    SECTION("sample rate")
    {
        damaged.sampleRate = std::numeric_limits<double>::quiet_NaN();
        CHECK_FALSE(loads());
        damaged.sampleRate = -44100.0;
        CHECK_FALSE(loads());
    }
    SECTION("trailing data")
    {
        std::ofstream(peakFile, std::ios::binary | std::ios::app).put('x');
        CHECK_FALSE(loadPeakFile(peakFile, {}).has_value());
    }
}

TEST_CASE("a FLAC header that promises too many frames does not decide the memory used")
{
    TemporaryDirectory directory("header");
    const std::filesystem::path source = directory.path / "liar.flac";
    std::filesystem::copy_file(testData / "sine_24bit.flac", source);
    {
        // The total sample count is the low half of byte 21 and the four bytes after it.
        std::fstream file(source, std::ios::binary | std::ios::in | std::ios::out);
        file.seekg(21);
        const auto shared = static_cast<char>(file.get() | 0x0F);
        file.seekp(21);
        file.put(shared);
        file.write("\xFF\xFF\xFF\xFF", 4);
    }
    std::optional<AudioFileReader> reader = AudioFileReader::open(source);
    REQUIRE(reader.has_value());
    REQUIRE(reader->frameCount() == (SampleCount{1} << 36) - 1);

    std::optional<WaveformPeaks> peaks = buildWaveformPeaks(source);
    REQUIRE(peaks.has_value());
    CHECK(peaks->frameCount == 4410);
    CHECK(peaks->levels.front().peaks.capacity() < 1000);
}

TEST_CASE("long source names fit into a peak file name")
{
    const std::filesystem::path cache = "cache";
    CHECK(peakFilePath(cache, std::string(240, 'x') + ".wav").filename().u8string().size() < 200);

    // Two bytes per character after the first, so the limit falls inside one.
    std::u8string name = u8"a";
    for (int index = 0; index < 100; ++index)
    {
        name += u8"\u00e4";
    }
    const std::u8string stem = peakFilePath(cache, name + u8".wav").stem().u8string();
    CHECK(stem.size() == 127 + 17);
    CHECK(name.starts_with(stem.substr(0, 127)));
}

TEST_CASE("saving one peak file from several threads leaves one intact file")
{
    TemporaryDirectory directory("concurrent");
    const std::filesystem::path peakFile = directory.path / "clip.peaks";
    const std::optional<WaveformPeaks> built = buildWaveformPeaks(testData / "sine_24bit.flac");
    REQUIRE(built.has_value());
    {
        std::vector<std::jthread> threads;
        for (std::uint64_t thread = 0; thread < 4; ++thread)
        {
            threads.emplace_back(
                [&, thread]
                {
                    for (int index = 0; index < 50; ++index)
                    {
                        savePeakFile(peakFile, {.size = thread}, *built);
                    }
                });
        }
    }

    bool loads = false;
    for (std::uint64_t thread = 0; thread < 4; ++thread)
    {
        loads = loads || loadPeakFile(peakFile, {.size = thread}).has_value();
    }
    CHECK(loads);
    // No temporary files left behind.
    CHECK(std::distance(std::filesystem::directory_iterator(directory.path), std::filesystem::directory_iterator()) ==
          1);
}

TEST_CASE("truncated peak files are rejected")
{
    TemporaryDirectory directory("truncated");
    const std::filesystem::path source = testData / "sine_24bit.flac";
    const std::filesystem::path peakFile = peakFilePath(directory.path, source);
    const std::optional<SourceStamp> stamp = stampSource(source);
    std::optional<WaveformPeaks> built = buildWaveformPeaks(source);
    REQUIRE(stamp.has_value());
    REQUIRE(built.has_value());
    REQUIRE(savePeakFile(peakFile, *stamp, *built));

    std::filesystem::resize_file(peakFile, std::filesystem::file_size(peakFile) - 1);
    CHECK_FALSE(loadPeakFile(peakFile, *stamp).has_value());
}

TEST_CASE("sources with the same name get different peak files")
{
    const std::filesystem::path cache = "cache";
    const std::filesystem::path first = peakFilePath(cache, "/a/kick.wav");
    const std::filesystem::path second = peakFilePath(cache, "/b/kick.wav");

    CHECK(first != second);
    CHECK(first == peakFilePath(cache, "/a/kick.wav"));
    CHECK(first.parent_path() == cache);
    CHECK(first.filename().string().starts_with("kick-"));
}

TEST_CASE("peak cache builds in the background and reuses the file next time")
{
    TemporaryDirectory directory("background");
    const std::filesystem::path source = testData / "sine.mp3";
    {
        PeakCache cache(directory.path);
        const PeakLookup built = waitUntilDone(cache, source);
        REQUIRE(built.status == PeakStatus::ready);
        REQUIRE(built.peaks);
        CHECK(cache.find(source).peaks == built.peaks);
    }

    // A build would not produce this value, so it proves the file was loaded.
    const std::filesystem::path peakFile = peakFilePath(directory.path, source);
    const std::optional<SourceStamp> stamp = stampSource(source);
    REQUIRE(stamp.has_value());
    std::optional<WaveformPeaks> marked = loadPeakFile(peakFile, *stamp);
    REQUIRE(marked.has_value());
    marked->levels.front().peaks.front() = {-12345, 12345};
    REQUIRE(savePeakFile(peakFile, *stamp, *marked));

    PeakCache cache(directory.path);
    const PeakLookup loaded = waitUntilDone(cache, source);
    REQUIRE(loaded.peaks);
    requireSamePeaks(*loaded.peaks, *marked);
}

TEST_CASE("peak cache reports sources it can't read as failed")
{
    TemporaryDirectory directory("failed");
    PeakCache cache(directory.path / "peaks");
    const std::filesystem::path broken = directory.path / "broken.wav";
    std::ofstream(broken) << "not audio";

    const PeakLookup lookup = waitUntilDone(cache, broken);
    CHECK(lookup.status == PeakStatus::failed);
    CHECK_FALSE(lookup.peaks);
}

TEST_CASE("invalidating picks up a source that became available")
{
    TemporaryDirectory directory("available");
    PeakCache cache(directory.path / "peaks");
    const std::filesystem::path source = directory.path / "late.flac";
    REQUIRE(waitUntilDone(cache, source).status == PeakStatus::failed);

    std::filesystem::copy_file(testData / "sine_24bit.flac", source);
    cache.invalidate(source);
    CHECK(waitUntilDone(cache, source).status == PeakStatus::ready);
}

TEST_CASE("invalidating rebuilds an edited source even when its stamp is unchanged")
{
    TemporaryDirectory directory("edited");
    PeakCache cache(directory.path / "peaks");
    const std::filesystem::path source = directory.path / "take.wav";
    writeFloatWav(source, 1, std::vector<float>(1000, 0.25f));
    const std::filesystem::file_time_type modified = std::filesystem::last_write_time(source);
    REQUIRE(waitUntilDone(cache, source).peaks);

    writeFloatWav(source, 1, std::vector<float>(1000, 0.5f));
    std::filesystem::last_write_time(source, modified);
    cache.invalidate(source);
    // The old waveform stays visible until the new one replaces it.
    CHECK(cache.find(source).peaks);

    const PeakLookup after = waitUntilDone(cache, source);
    REQUIRE(after.status == PeakStatus::ready);
    CHECK(after.peaks->peak(after.peaks->levels.front(), 0, 0).maximum == expectedPeakValue(0.5f));
}

#ifdef _WIN32
TEST_CASE("an exception on the worker fails only its source")
{
    TemporaryDirectory directory("exception");
    // Legal on NTFS, but a lone surrogate has no UTF-8 form, so naming the peak file throws.
    const std::filesystem::path source = directory.path / L"\xD800.mp3";
    std::filesystem::copy_file(testData / "sine.mp3", source);
    REQUIRE_THROWS(peakFilePath(directory.path, source));

    PeakCache cache(directory.path / "peaks");
    CHECK(waitUntilDone(cache, source).status == PeakStatus::failed);
    CHECK(waitUntilDone(cache, testData / "sine.mp3").status == PeakStatus::ready);
}
#endif

TEST_CASE("peak cache stops while sources are still queued")
{
    TemporaryDirectory directory("stop");
    const std::filesystem::path cacheDirectory = directory.path / "peaks";
    std::vector<std::filesystem::path> sources;
    for (int index = 0; index < 100; ++index)
    {
        sources.push_back(directory.path / (std::to_string(index) + ".mp3"));
        std::filesystem::copy_file(testData / "sine.mp3", sources.back());
    }
    {
        PeakCache cache(cacheDirectory);
        for (const std::filesystem::path& source : sources)
        {
            cache.find(source);
        }
    }

    CHECK_FALSE(std::filesystem::exists(peakFilePath(cacheDirectory, sources.back())));
}
