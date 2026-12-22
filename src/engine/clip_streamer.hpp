#pragma once

#include "core/time.hpp"
#include "engine/mixer.hpp"
#include "engine/processor.hpp"
#include "engine/time_map.hpp"
#include "model/project.hpp"

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace sessionflow
{

// Plays the project's audio clips, streaming their files from disk. A disk thread reads the
// files in fixed chunks ahead of the playhead and ahead of the loop start, so a loop wrap finds
// its audio in memory. The audio thread only copies from chunks already loaded. A chunk that
// isn't loaded yet plays as silence and counts as an underrun.
//
// Files play at the engine's sample rate. A file at another rate is reported, not played.
class ClipStreamer
{
  public:
    // readAheadFrames is how far ahead of the playhead the disk thread keeps audio loaded.
    ClipStreamer(std::size_t channelCount, const ProcessSetup& setup, SampleCount readAheadFrames);
    ~ClipStreamer();

    ClipStreamer(const ClipStreamer&) = delete;
    ClipStreamer& operator=(const ClipStreamer&) = delete;

    // Control thread. Places every audio clip on the timeline and hands each track its clips.
    // Opens files not opened before, which blocks on file I/O.
    void update(const Project& project, const TimeMap& timeMap);

    // One player per track with audio clips. A track keeps its player across updates.
    const TrackSources& sources() const noexcept
    {
        return m_sources;
    }

    // Files the last update could not play: missing, unreadable or at another sample rate.
    const std::vector<std::filesystem::path>& unplayableFiles() const noexcept
    {
        return m_unplayableFiles;
    }

    // Control thread. Inactive when end <= start.
    void setLoop(SampleCount start, SampleCount end);

    // Control thread. Moves the read-ahead window to position before playback gets there, for
    // a locate or an offline render.
    void prefetch(SampleCount position);

    // Control thread. Blocks until everything the read-ahead window needs is loaded.
    void waitUntilBuffered();

    // Any thread. Blocks in which a playing clip found its chunk missing, per clip.
    std::uint64_t underrunCount() const noexcept;

  private:
    struct FileStream;
    struct Placement;
    struct Shared;
    class Player;

    void runDiskThread();

    std::size_t m_channelCount;
    ProcessSetup m_setup;
    SampleCount m_readAheadFrames;

    std::shared_ptr<Shared> m_shared;

    // Control thread.
    std::map<std::filesystem::path, std::shared_ptr<FileStream>> m_files;
    std::map<TrackId, std::shared_ptr<Player>> m_players;
    TrackSources m_sources;
    std::vector<std::filesystem::path> m_unplayableFiles;

    // Shared between the control and the disk thread, under m_mutex.
    std::mutex m_mutex;
    std::condition_variable m_requested;
    std::condition_variable m_buffered;
    std::vector<Placement> m_placements;
    std::uint64_t m_requestCount = 0;
    std::uint64_t m_bufferedRequestCount = 0;
    bool m_isStopping = false;

    std::thread m_diskThread;
};

} // namespace sessionflow
