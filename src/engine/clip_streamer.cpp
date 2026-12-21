#include "engine/clip_streamer.hpp"

#include "core/utf8_path.hpp"
#include "engine/snapshot_handoff.hpp"
#include "media/audio_file.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <optional>
#include <span>
#include <utility>

namespace sessionflow
{

namespace
{

constexpr SampleCount s_chunkFrames = 8192;
// How long the disk thread sleeps when nothing is missing. Playback moves the playhead without
// waking it, so this bounds how late it notices.
constexpr auto s_idleWait = std::chrono::milliseconds(2);

} // namespace

struct ClipStreamer::FileStream
{
    FileStream(AudioFileReader fileReader, std::size_t channelCount)
        : reader(std::move(fileReader)), frameCount(reader.frameCount()), engineChannels(channelCount),
          chunks(static_cast<std::size_t>((frameCount + s_chunkFrames - 1) / s_chunkFrames))
    {
    }

    ~FileStream()
    {
        for (std::atomic<const float*>& chunk : chunks)
        {
            delete[] chunk.load(std::memory_order_relaxed);
        }
    }

    FileStream(const FileStream&) = delete;
    FileStream& operator=(const FileStream&) = delete;

    // Disk thread. Planar, engineChannels times s_chunkFrames, zero past the end of the file.
    float* load(std::size_t chunk, AudioBuffer& scratch)
    {
        auto* samples = new float[engineChannels * static_cast<std::size_t>(s_chunkFrames)]();
        const SampleCount first = static_cast<SampleCount>(chunk) * s_chunkFrames;
        if (!reader.seek(first))
        {
            return samples;
        }
        const std::size_t frameCountRead = reader.read(scratch.view());
        const std::size_t fileChannels = reader.channelCount();
        for (std::size_t channel = 0; channel < engineChannels; ++channel)
        {
            // A mono file plays on every channel, extra file channels are dropped.
            const std::span<const float> source = scratch.view().channel(std::min(channel, fileChannels - 1));
            std::copy_n(source.begin(), frameCountRead, samples + channel * static_cast<std::size_t>(s_chunkFrames));
        }
        return samples;
    }

    AudioFileReader reader; // disk thread only
    SampleCount frameCount;
    std::size_t engineChannels;
    std::vector<std::atomic<const float*>> chunks;
    // Audio threads reading chunks right now. The disk thread frees a chunk it took out of
    // chunks only once it sees this at zero, so no reader still holds it.
    std::atomic<int> readerCount{0};
};

struct ClipStreamer::Placement
{
    std::shared_ptr<FileStream> file;
    SampleCount start = 0; // timeline samples
    SampleCount end = 0;
    SampleCount sourceOffset = 0;
    float gain = 1.0f;
};

struct ClipStreamer::Shared
{
    std::atomic<SampleCount> playhead{0};
    std::atomic<SampleCount> loopStart{0};
    std::atomic<SampleCount> loopEnd{0};
    std::atomic<std::uint64_t> underrunCount{0};
};

class ClipStreamer::Player final : public Processor
{
  public:
    explicit Player(std::shared_ptr<Shared> shared) : m_shared(std::move(shared))
    {
    }

    // Control thread.
    void setClips(std::vector<Placement> clips)
    {
        m_clips.publish(std::move(clips));
    }

    void prepare(const ProcessSetup&) override
    {
    }

    void process(const ProcessBlock& block) noexcept SESSIONFLOW_NONBLOCKING override
    {
        const std::vector<Placement>& clips = m_clips.acquire();
        const SampleCount blockStart = block.transport.position;
        m_shared->playhead.store(blockStart, std::memory_order_relaxed);
        if (!block.transport.playing)
        {
            return;
        }
        const auto blockEnd = blockStart + static_cast<SampleCount>(block.audio.frameCount());
        for (const Placement& clip : clips)
        {
            const SampleCount from = std::max(blockStart, clip.start);
            const SampleCount to = std::min(blockEnd, clip.end);
            if (from < to)
            {
                play(clip, from, to, blockStart, block.audio);
            }
        }
    }

  private:
    void play(const Placement& clip, SampleCount from, SampleCount to, SampleCount blockStart,
              AudioBufferView audio) noexcept SESSIONFLOW_NONBLOCKING
    {
        FileStream& file = *clip.file;
        file.readerCount.fetch_add(1);
        bool isUnderrun = false;
        for (SampleCount time = from; time < to;)
        {
            const SampleCount source = clip.sourceOffset + (time - clip.start);
            if (source >= file.frameCount)
            {
                break;
            }
            const SampleCount within = source % s_chunkFrames;
            const SampleCount runLength = std::min({to - time, s_chunkFrames - within, file.frameCount - source});
            const float* chunk = file.chunks[static_cast<std::size_t>(source / s_chunkFrames)].load();
            if (chunk == nullptr)
            {
                isUnderrun = true;
            }
            else
            {
                const auto offset = static_cast<std::size_t>(time - blockStart);
                for (std::size_t channel = 0; channel < audio.channelCount(); ++channel)
                {
                    const float* samples =
                        chunk + channel * static_cast<std::size_t>(s_chunkFrames) + static_cast<std::size_t>(within);
                    float* destination = audio.channel(channel).data() + offset;
                    for (SampleCount frame = 0; frame < runLength; ++frame)
                    {
                        destination[frame] += clip.gain * samples[frame];
                    }
                }
            }
            time += runLength;
        }
        file.readerCount.fetch_sub(1);
        if (isUnderrun)
        {
            m_shared->underrunCount.fetch_add(1, std::memory_order_relaxed);
        }
    }

    std::shared_ptr<Shared> m_shared;
    SnapshotHandoff<const std::vector<Placement>> m_clips;
};

ClipStreamer::ClipStreamer(std::size_t channelCount, const ProcessSetup& setup, SampleCount readAheadFrames)
    : m_channelCount(channelCount), m_setup(setup), m_readAheadFrames(readAheadFrames),
      m_shared(std::make_shared<Shared>()), m_diskThread([this] { runDiskThread(); })
{
}

ClipStreamer::~ClipStreamer()
{
    {
        const std::scoped_lock lock(m_mutex);
        m_isStopping = true;
    }
    m_requested.notify_one();
    m_diskThread.join();
}

void ClipStreamer::update(const Project& project, const TimeMap& timeMap)
{
    std::vector<std::filesystem::path> unplayable;
    std::map<std::filesystem::path, std::shared_ptr<FileStream>> files;
    const auto open = [&](const std::filesystem::path& path) -> std::shared_ptr<FileStream>
    {
        if (const auto opened = files.find(path); opened != files.end())
        {
            return opened->second;
        }
        if (const auto existing = m_files.find(path); existing != m_files.end())
        {
            return files[path] = existing->second;
        }
        std::optional<AudioFileReader> reader = AudioFileReader::open(path);
        if (!reader || reader->sampleRate() != m_setup.sampleRate)
        {
            if (std::ranges::find(unplayable, path) == unplayable.end())
            {
                unplayable.push_back(path);
            }
            return nullptr;
        }
        return files[path] = std::make_shared<FileStream>(std::move(*reader), m_channelCount);
    };

    std::vector<Placement> placements;
    std::map<TrackId, std::shared_ptr<Player>> players;
    TrackSources sources;
    for (const Track& track : project.tracks)
    {
        std::vector<Placement> clips;
        for (const Clip& clip : track.clips)
        {
            const auto* audio = std::get_if<AudioClip>(&clip);
            if (audio == nullptr)
            {
                continue;
            }
            std::shared_ptr<FileStream> file = open(fromUtf8(audio->filePath));
            if (file == nullptr)
            {
                continue;
            }
            clips.push_back({
                .file = std::move(file),
                .start = timeMap.sampleAt(audio->position),
                .end = timeMap.sampleAt(audio->position + audio->length),
                .sourceOffset = audio->sourceOffset,
                .gain = audio->gain,
            });
        }
        if (clips.empty())
        {
            continue;
        }
        const auto existing = m_players.find(track.id);
        std::shared_ptr<Player> player =
            existing == m_players.end() ? std::make_shared<Player>(m_shared) : existing->second;
        placements.insert(placements.end(), clips.begin(), clips.end());
        player->setClips(std::move(clips));
        players.emplace(track.id, player);
        sources.emplace(track.id, std::move(player));
    }

    m_files = std::move(files);
    m_players = std::move(players);
    m_sources = std::move(sources);
    m_unplayableFiles = std::move(unplayable);
    {
        const std::scoped_lock lock(m_mutex);
        m_placements = std::move(placements);
        ++m_requestCount;
    }
    m_requested.notify_one();
}

void ClipStreamer::setLoop(SampleCount start, SampleCount end)
{
    m_shared->loopStart.store(start, std::memory_order_relaxed);
    m_shared->loopEnd.store(end, std::memory_order_relaxed);
    {
        const std::scoped_lock lock(m_mutex);
        ++m_requestCount;
    }
    m_requested.notify_one();
}

void ClipStreamer::prefetch(SampleCount position)
{
    m_shared->playhead.store(position, std::memory_order_relaxed);
    {
        const std::scoped_lock lock(m_mutex);
        ++m_requestCount;
    }
    m_requested.notify_one();
}

void ClipStreamer::waitUntilBuffered()
{
    std::unique_lock lock(m_mutex);
    const std::uint64_t request = m_requestCount;
    m_buffered.wait(lock, [&] { return m_bufferedRequestCount >= request; });
}

std::uint64_t ClipStreamer::underrunCount() const noexcept
{
    return m_shared->underrunCount.load(std::memory_order_relaxed);
}

void ClipStreamer::runDiskThread()
{
    struct Retired
    {
        std::shared_ptr<FileStream> file;
        std::unique_ptr<const float[]> chunk;
    };
    std::vector<Retired> retired;
    std::vector<Placement> placements;
    std::uint64_t request = 0;
    const auto maxBlock = static_cast<SampleCount>(m_setup.maxBlockSize);

    while (true)
    {
        {
            std::unique_lock lock(m_mutex);
            if (m_isStopping)
            {
                return;
            }
            placements = m_placements;
            request = m_requestCount;
        }

        // Chunks the windows need, nearest to their window's start first.
        const SampleCount playhead = m_shared->playhead.load(std::memory_order_relaxed);
        const SampleCount loopStart = m_shared->loopStart.load(std::memory_order_relaxed);
        const SampleCount loopEnd = m_shared->loopEnd.load(std::memory_order_relaxed);
        std::vector<std::pair<SampleCount, SampleCount>> windows{{playhead - maxBlock, playhead + m_readAheadFrames}};
        if (loopEnd > loopStart)
        {
            windows.emplace_back(loopStart, loopStart + m_readAheadFrames);
        }
        struct Needed
        {
            SampleCount distance = 0;
            FileStream* file = nullptr;
            std::size_t chunk = 0;
        };
        std::vector<Needed> needed;
        std::map<FileStream*, std::vector<bool>> isNeeded;
        for (const Placement& clip : placements)
        {
            std::vector<bool>& fileNeeds = isNeeded[clip.file.get()];
            fileNeeds.resize(clip.file->chunks.size());
            for (const auto& [windowStart, windowEnd] : windows)
            {
                const SampleCount from = std::max(windowStart, clip.start);
                const SampleCount to = std::min(windowEnd, clip.end);
                if (from >= to)
                {
                    continue;
                }
                const SampleCount sourceFrom = clip.sourceOffset + (from - clip.start);
                const SampleCount sourceTo = std::min(clip.sourceOffset + (to - clip.start), clip.file->frameCount);
                for (SampleCount source = sourceFrom - sourceFrom % s_chunkFrames; source < sourceTo;
                     source += s_chunkFrames)
                {
                    const auto chunk = static_cast<std::size_t>(source / s_chunkFrames);
                    fileNeeds[chunk] = true;
                    const SampleCount distance =
                        std::max(clip.start + (source - clip.sourceOffset), from) - windowStart;
                    needed.push_back({distance, clip.file.get(), chunk});
                }
            }
        }
        std::ranges::sort(needed, {}, &Needed::distance);

        // Take out chunks no window needs any more.
        for (const Placement& clip : placements)
        {
            const std::vector<bool>& fileNeeds = isNeeded.at(clip.file.get());
            for (std::size_t chunk = 0; chunk < clip.file->chunks.size(); ++chunk)
            {
                if (!fileNeeds[chunk])
                {
                    if (const float* samples = clip.file->chunks[chunk].exchange(nullptr))
                    {
                        retired.push_back({clip.file, std::unique_ptr<const float[]>(samples)});
                    }
                }
            }
        }
        std::erase_if(retired, [](const Retired& entry) { return entry.file->readerCount.load() == 0; });

        bool isMissingAny = false;
        std::optional<AudioBuffer> scratch;
        for (const Needed& entry : needed)
        {
            if (entry.file->chunks[entry.chunk].load() != nullptr)
            {
                continue;
            }
            // After a locate, the old window's chunks matter less than the new one's. Plain
            // playback moving on doesn't count, the window still covers most of the way.
            const SampleCount moved = m_shared->playhead.load(std::memory_order_relaxed) - playhead;
            if (moved < 0 || moved > m_readAheadFrames / 2)
            {
                isMissingAny = true;
                break;
            }
            const std::size_t fileChannels = entry.file->reader.channelCount();
            if (!scratch || scratch->view().channelCount() != fileChannels)
            {
                scratch.emplace(fileChannels, static_cast<std::size_t>(s_chunkFrames));
            }
            entry.file->chunks[entry.chunk].store(entry.file->load(entry.chunk, *scratch));
        }
        if (isMissingAny)
        {
            continue;
        }

        std::unique_lock lock(m_mutex);
        if (m_requestCount == request)
        {
            m_bufferedRequestCount = request;
            m_buffered.notify_all();
            m_requested.wait_for(lock, s_idleWait, [&] { return m_isStopping || m_requestCount != request; });
        }
    }
}

} // namespace sessionflow
