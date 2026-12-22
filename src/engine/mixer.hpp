#pragma once

#include "engine/audio_graph.hpp"
#include "engine/level_meter.hpp"
#include "engine/processor.hpp"
#include "model/project.hpp"

#include <cstddef>
#include <map>
#include <memory>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

namespace sessionflow
{

// What plays on a track before its volume and pan: clip players, instruments, devices. It
// processes the sum of what member tracks and sends feed the track, and must be prepared for
// the mixer's setup. A track without one passes that sum on unchanged.
using TrackSources = std::unordered_map<TrackId, std::shared_ptr<Processor>>;

// Builds the mixer part of the audio graph from a project: volume, pan, mute and solo per
// track, sends, group tracks, sidechains and the main bus.
//
// Volume, pan, mute, solo and send levels reach the running processors without a new graph
// and ramp over 20 ms instead of clicking. A rebuilt graph keeps the processors, so a routing
// change doesn't restart a ramp either.
class Mixer
{
  public:
    Mixer(std::size_t channelCount, const ProcessSetup& setup);
    ~Mixer();

    Mixer(const Mixer&) = delete;
    Mixer& operator=(const Mixer&) = delete;

    // Control thread. Returns a graph for GraphRenderer::publish() when tracks, routing,
    // sources or their latency changed since the last call, nothing otherwise. Call it again
    // when a source reports a new latency, so the graph compensates it. Throws std::invalid_argument
    // when outputs, sends and sidechains form a loop or name a missing track, and changes
    // nothing then.
    std::optional<AudioGraph> update(const Project& project, const TrackSources& sources);

    // Control thread. Levels after volume and pan, for any thread to read. Null for a track
    // the last update() didn't have. A track keeps its meter across updates.
    std::shared_ptr<LevelMeter> trackMeter(TrackId track) const;
    std::shared_ptr<LevelMeter> mainMeter() const;

  private:
    class Strip;

    struct TrackRouting
    {
        TrackId id = 0;
        std::optional<TrackId> output;
        const Processor* source = nullptr;
        SampleCount sourceLatency = 0;
        std::vector<std::pair<TrackId, bool>> sends; // target, is pre-fader
        std::optional<TrackId> sidechain;

        bool operator==(const TrackRouting&) const = default;
    };

    using SendKey = std::pair<TrackId, TrackId>; // source track, target track

    void applyLevels(const Project& project);
    AudioGraph buildGraph(const Project& project, const TrackSources& sources) const;

    std::size_t m_channelCount;
    ProcessSetup m_setup;
    std::shared_ptr<Strip> m_main;
    std::unordered_map<TrackId, std::shared_ptr<Strip>> m_faders;
    std::map<SendKey, std::shared_ptr<Strip>> m_sends;
    std::vector<TrackRouting> m_routing; // of the last graph
    bool m_hasGraph = false;
};

} // namespace sessionflow
