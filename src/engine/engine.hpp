#pragma once

#include "engine/audio_callback.hpp"
#include "engine/clip_streamer.hpp"
#include "engine/graph_renderer.hpp"
#include "engine/mixer.hpp"
#include "engine/transport.hpp"
#include "model/project.hpp"

#include <cstddef>
#include <filesystem>
#include <memory>
#include <vector>

namespace sessionflow
{

// Plays a project on the audio device: the transport moves the playhead, the clip streamer
// feeds the tracks, the mixer routes them and the graph renderer runs it all.
//
// The control thread calls prepare() and every other function except process(). prepare()
// builds the engine for a sample rate, so the transport starts over at the timeline start.
class Engine final : public AudioCallback
{
  public:
    // workerCount graph threads besides the audio thread.
    Engine(std::size_t channelCount, std::size_t workerCount);
    ~Engine() override;

    Engine(const Engine&) = delete;
    Engine& operator=(const Engine&) = delete;

    // After prepare(). Plays project from the next block. Throws std::invalid_argument for
    // routing the mixer refuses.
    void setProject(const Project& project);

    // After prepare(). Also tells the clip streamer, so it loads the loop start ahead.
    void setLoop(LoopRange loop);
    void setLoopEnabled(bool isEnabled);

    // After prepare(). Set the loop through the engine, not here.
    Transport& transport() noexcept
    {
        return *m_transport;
    }

    // Files of the last project the engine could not play.
    const std::vector<std::filesystem::path>& unplayableFiles() const noexcept
    {
        return m_clips->unplayableFiles();
    }

    // Blocks until the clip audio from position on is loaded, for a locate or an offline
    // render that must not underrun.
    void waitUntilBuffered(SampleCount position);

    // Regularly, for example once per UI frame. Frees what the audio thread let go of.
    void collect();

    void prepare(const ProcessSetup& setup) override;
    void process(AudioBufferView input, AudioBufferView output) noexcept SESSIONFLOW_NONBLOCKING override;

  private:
    void updateStreamerLoop();

    std::size_t m_channelCount;
    std::size_t m_workerCount;
    ProcessSetup m_setup;
    std::unique_ptr<Transport> m_transport;
    std::unique_ptr<ClipStreamer> m_clips;
    std::unique_ptr<Mixer> m_mixer;
    std::unique_ptr<GraphRenderer> m_renderer;
    Project m_project;
    bool m_hasProject = false;
    LoopRange m_loop;
    bool m_isLoopEnabled = false;
};

} // namespace sessionflow
