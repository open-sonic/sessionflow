#include "engine/engine.hpp"

#include "engine/time_map.hpp"

#include <optional>
#include <span>
#include <stdexcept>
#include <utility>

namespace sessionflow
{

namespace
{

constexpr std::size_t s_maxNodes = 4096;
constexpr double s_readAheadSeconds = 1.0;

} // namespace

Engine::Engine(std::size_t channelCount, std::size_t workerCount)
    : m_channelCount(channelCount), m_workerCount(workerCount)
{
}

Engine::~Engine() = default;

void Engine::prepare(const ProcessSetup& setup)
{
    // The renderer goes first, it holds processors of the mixer and the clip streamer.
    m_renderer.reset();
    m_setup = setup;
    m_transport = std::make_unique<Transport>(std::make_unique<const TimeMap>(m_project.tempoMap, setup.sampleRate));
    m_transport->prepare(setup.maxBlockSize);
    m_transport->setLoop(m_loop);
    m_transport->setLoopEnabled(m_isLoopEnabled);
    m_clips = std::make_unique<ClipStreamer>(m_channelCount, setup,
                                             static_cast<SampleCount>(s_readAheadSeconds * setup.sampleRate));
    m_mixer = std::make_unique<Mixer>(m_channelCount, setup);
    m_renderer = std::make_unique<GraphRenderer>(m_workerCount, s_maxNodes);
    if (m_hasProject)
    {
        setProject(m_project);
    }
    updateStreamerLoop();
}

void Engine::setProject(const Project& project)
{
    if (project.tempoMap != m_project.tempoMap || !m_hasProject)
    {
        m_transport->collect();
        if (!m_transport->setTimeMap(std::make_unique<const TimeMap>(project.tempoMap, m_setup.sampleRate)))
        {
            throw std::runtime_error("the audio thread holds too many tempo maps, call collect() and retry");
        }
    }
    m_clips->update(project, TimeMap(project.tempoMap, m_setup.sampleRate));
    if (std::optional<AudioGraph> graph = m_mixer->update(project, m_clips->sources()))
    {
        m_renderer->publish(std::move(*graph));
    }
    m_project = project;
    m_hasProject = true;
    updateStreamerLoop();
}

void Engine::setLoop(LoopRange loop)
{
    m_transport->setLoop(loop);
    m_loop = loop;
    updateStreamerLoop();
}

void Engine::setLoopEnabled(bool isEnabled)
{
    m_transport->setLoopEnabled(isEnabled);
    m_isLoopEnabled = isEnabled;
    updateStreamerLoop();
}

void Engine::updateStreamerLoop()
{
    if (!m_isLoopEnabled)
    {
        m_clips->setLoop(0, 0);
        return;
    }
    const TimeMap timeMap(m_project.tempoMap, m_setup.sampleRate);
    m_clips->setLoop(timeMap.sampleAt(m_loop.start), timeMap.sampleAt(m_loop.end));
}

void Engine::waitUntilBuffered(SampleCount position)
{
    m_clips->prefetch(position);
    m_clips->waitUntilBuffered();
}

void Engine::collect()
{
    m_transport->collect();
    m_renderer->collect();
}

void Engine::process(AudioBufferView, AudioBufferView output) noexcept SESSIONFLOW_NONBLOCKING
{
    const std::span<const TransportSegment> segments = m_transport->advance(output.frameCount());
    if (segments.empty())
    {
        m_renderer->render(output, {.position = m_transport->position(), .playing = false});
        return;
    }
    for (const TransportSegment& segment : segments)
    {
        m_renderer->render(output.slice(segment.offset, segment.frameCount), m_transport->stateAt(segment));
    }
}

} // namespace sessionflow
