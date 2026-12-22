#include "engine/mixer.hpp"

#include "core/smoother.hpp"
#include "engine/level_meter.hpp"

#include <array>
#include <atomic>
#include <cmath>
#include <numbers>
#include <stdexcept>
#include <string>
#include <unordered_set>

namespace sessionflow
{

namespace
{

constexpr double s_rampSeconds = 0.02;

struct Gains
{
    float left = 1.0f;
    float right = 1.0f;
};

// Balance: centered, both sides play at the track's volume. Turning toward one side lowers the
// other along a quarter cosine, down to silence at the end. Only stereo is panned.
Gains panned(float volume, float pan, std::size_t channelCount)
{
    if (channelCount != 2)
    {
        return {volume, volume};
    }
    const auto lowered = [volume](float amount)
    { return volume * static_cast<float>(std::cos(static_cast<double>(amount) * std::numbers::pi / 2.0)); };
    return {pan > 0.0f ? lowered(pan) : volume, pan < 0.0f ? lowered(-pan) : volume};
}

// Tracks that play. Muted tracks don't. While any track is soloed, the rest play only when
// needed to hear a soloed one: its members, the groups it plays through to the main bus, and
// return tracks, which its sends may feed. Outputs must not form a loop.
std::unordered_set<TrackId> audibleTracks(const Project& project)
{
    std::unordered_map<TrackId, const Track*> tracks;
    std::unordered_set<TrackId> returnTracks;
    bool isAnySoloed = false;
    for (const Track& track : project.tracks)
    {
        tracks.emplace(track.id, &track);
        isAnySoloed = isAnySoloed || track.mixer.isSoloed;
        for (const Send& send : track.mixer.sends)
        {
            returnTracks.insert(send.target);
        }
    }

    // The track itself, then every group it plays through.
    const auto forEachOnPath = [&tracks](const Track& from, auto visit)
    {
        for (const Track* track = &from; track != nullptr;)
        {
            visit(*track);
            const auto output = track->mixer.output ? tracks.find(*track->mixer.output) : tracks.end();
            track = output == tracks.end() ? nullptr : output->second;
        }
    };

    std::unordered_set<TrackId> neededForSolo;
    for (const Track& track : project.tracks)
    {
        if (track.mixer.isSoloed || returnTracks.contains(track.id))
        {
            forEachOnPath(track, [&](const Track& onPath) { neededForSolo.insert(onPath.id); });
        }
    }

    std::unordered_set<TrackId> audible;
    for (const Track& track : project.tracks)
    {
        bool isInSoloedGroup = false;
        forEachOnPath(track, [&](const Track& onPath) { isInSoloedGroup = isInSoloedGroup || onPath.mixer.isSoloed; });
        if (!track.mixer.isMuted && (!isAnySoloed || isInSoloedGroup || neededForSolo.contains(track.id)))
        {
            audible.insert(track.id);
        }
    }
    return audible;
}

} // namespace

// Scales each channel by a ramped gain. Track faders, sends and the main bus all use it.
// Faders and the main bus also meter what they put out.
class Mixer::Strip final : public Processor
{
  public:
    explicit Strip(std::shared_ptr<LevelMeter> meter = nullptr) : m_meter(std::move(meter))
    {
    }

    const std::shared_ptr<LevelMeter>& meter() const noexcept
    {
        return m_meter;
    }

    // Any thread. Channels past the second take the left gain.
    void setGains(Gains gains) noexcept
    {
        m_targets[0].store(gains.left, std::memory_order_relaxed);
        m_targets[1].store(gains.right, std::memory_order_relaxed);
    }

    void prepare(const ProcessSetup& setup) override
    {
        for (std::size_t side = 0; side < m_gains.size(); ++side)
        {
            m_gains[side].prepare(setup.sampleRate, s_rampSeconds);
            m_gains[side].snapTo(m_targets[side].load(std::memory_order_relaxed));
        }
        if (m_meter != nullptr)
        {
            m_meter->prepare(setup.sampleRate);
        }
    }

    void process(const ProcessBlock& block) noexcept SESSIONFLOW_NONBLOCKING override
    {
        for (std::size_t side = 0; side < m_gains.size(); ++side)
        {
            m_gains[side].setTarget(m_targets[side].load(std::memory_order_relaxed));
        }
        const AudioBufferView audio = block.audio;
        for (std::size_t frame = 0; frame < audio.frameCount(); ++frame)
        {
            const float left = m_gains[0].next();
            const float right = m_gains[1].next();
            for (std::size_t channel = 0; channel < audio.channelCount(); ++channel)
            {
                audio.channel(channel)[frame] *= channel == 1 ? right : left;
            }
        }
        if (m_meter != nullptr)
        {
            m_meter->process(audio);
        }
    }

  private:
    std::shared_ptr<LevelMeter> m_meter;
    std::array<std::atomic<float>, 2> m_targets{};
    std::array<LinearSmoother, 2> m_gains{};
};

Mixer::Mixer(std::size_t channelCount, const ProcessSetup& setup)
    : m_channelCount(channelCount), m_setup(setup),
      m_main(std::make_shared<Strip>(std::make_shared<LevelMeter>(channelCount)))
{
}

Mixer::~Mixer() = default;

std::optional<AudioGraph> Mixer::update(const Project& project, const TrackSources& sources)
{
    std::vector<TrackRouting> routing;
    routing.reserve(project.tracks.size());
    for (const Track& track : project.tracks)
    {
        const auto source = sources.find(track.id);
        TrackRouting& entry = routing.emplace_back(TrackRouting{
            .id = track.id,
            .output = track.mixer.output,
            .source = source == sources.end() ? nullptr : source->second.get(),
            .sourceLatency = source == sources.end() ? 0 : source->second->latency(),
            .sends = {},
            .sidechain = track.mixer.sidechain,
        });
        for (const Send& send : track.mixer.sends)
        {
            entry.sends.emplace_back(send.target, send.isPreFader);
        }
    }

    if (m_hasGraph && routing == m_routing)
    {
        applyLevels(project);
        return std::nullopt;
    }

    for (const Track& track : project.tracks)
    {
        // A sidechain runs from the other track into this one, outputs and sends the other way.
        const auto requireRoute = [&](TrackId from, TrackId to)
        {
            const TrackId other = from == track.id ? to : from;
            if (findTrack(project, other) == nullptr)
            {
                throw std::invalid_argument("track " + std::to_string(track.id) + " routes to missing track " +
                                            std::to_string(other));
            }
            if (feeds(project, to, from))
            {
                throw std::invalid_argument("track " + std::to_string(track.id) + " routes back into itself");
            }
        };
        if (track.mixer.output)
        {
            requireRoute(track.id, *track.mixer.output);
        }
        for (const Send& send : track.mixer.sends)
        {
            requireRoute(track.id, send.target);
        }
        if (track.mixer.sidechain)
        {
            requireRoute(*track.mixer.sidechain, track.id);
        }
    }

    // Processors of tracks and sends that stay are kept, with their ramps. New ones are
    // prepared once their levels are set, so they start there instead of ramping up.
    std::unordered_map<TrackId, std::shared_ptr<Strip>> faders;
    std::map<SendKey, std::shared_ptr<Strip>> sends;
    std::vector<Strip*> added;
    const auto keep = [this, &added](auto& from, const auto& key, bool isMetered)
    {
        const auto existing = from.find(key);
        if (existing != from.end())
        {
            return existing->second;
        }
        auto strip = std::make_shared<Strip>(isMetered ? std::make_shared<LevelMeter>(m_channelCount) : nullptr);
        added.push_back(strip.get());
        return strip;
    };
    for (const Track& track : project.tracks)
    {
        faders.emplace(track.id, keep(m_faders, track.id, true));
        for (const Send& send : track.mixer.sends)
        {
            const SendKey key{track.id, send.target};
            sends.emplace(key, keep(m_sends, key, false));
        }
    }
    if (!m_hasGraph)
    {
        added.push_back(m_main.get());
    }

    m_faders = std::move(faders);
    m_sends = std::move(sends);
    applyLevels(project);
    for (Strip* strip : added)
    {
        strip->prepare(m_setup);
    }

    AudioGraph graph = buildGraph(project, sources);
    m_routing = std::move(routing);
    m_hasGraph = true;
    return graph;
}

std::shared_ptr<LevelMeter> Mixer::trackMeter(TrackId track) const
{
    const auto fader = m_faders.find(track);
    return fader == m_faders.end() ? nullptr : fader->second->meter();
}

std::shared_ptr<LevelMeter> Mixer::mainMeter() const
{
    return m_main->meter();
}

void Mixer::applyLevels(const Project& project)
{
    const std::unordered_set<TrackId> audible = audibleTracks(project);
    for (const Track& track : project.tracks)
    {
        const bool isAudible = audible.contains(track.id);
        const float volume = isAudible ? track.mixer.volume : 0.0f;
        m_faders.at(track.id)->setGains(panned(volume, track.mixer.pan, m_channelCount));
        for (const Send& send : track.mixer.sends)
        {
            const float level = isAudible ? send.level : 0.0f;
            m_sends.at({track.id, send.target})->setGains({level, level});
        }
    }
    m_main->setGains({project.mainVolume, project.mainVolume});
}

AudioGraph Mixer::buildGraph(const Project& project, const TrackSources& sources) const
{
    // Two nodes per track. The input sums what members and sends feed the track and runs its
    // source. The fader applies volume and pan, and feeds a group track or the main bus. A
    // sidechain taps the other track's input node, after its source and before its fader.
    std::unordered_map<TrackId, NodeId> inputNodes;
    std::unordered_map<TrackId, NodeId> faderNodes;
    NodeId nextNode = 0;
    for (const Track& track : project.tracks)
    {
        inputNodes.emplace(track.id, nextNode++);
        faderNodes.emplace(track.id, nextNode++);
    }

    std::vector<GraphNode> nodes;
    std::unordered_map<TrackId, std::vector<NodeId>> feeding;
    GraphNode main{.id = nextNode++, .processor = m_main, .inputs = {}};
    for (const Track& track : project.tracks)
    {
        const NodeId fader = faderNodes.at(track.id);
        nodes.push_back({.id = fader, .processor = m_faders.at(track.id), .inputs = {inputNodes.at(track.id)}});
        if (track.mixer.output)
        {
            feeding[*track.mixer.output].push_back(fader);
        }
        else
        {
            main.inputs.push_back(fader);
        }
        for (const Send& send : track.mixer.sends)
        {
            const NodeId tap = send.isPreFader ? inputNodes.at(track.id) : fader;
            nodes.push_back({.id = nextNode, .processor = m_sends.at({track.id, send.target}), .inputs = {tap}});
            feeding[send.target].push_back(nextNode++);
        }
    }
    for (const Track& track : project.tracks)
    {
        const auto source = sources.find(track.id);
        const auto fed = feeding.find(track.id);
        nodes.push_back({
            .id = inputNodes.at(track.id),
            .processor = source == sources.end() ? nullptr : source->second,
            .inputs = fed == feeding.end() ? std::vector<NodeId>{} : fed->second,
            .sidechainInputs = track.mixer.sidechain ? std::vector<NodeId>{inputNodes.at(*track.mixer.sidechain)}
                                                     : std::vector<NodeId>{},
        });
    }
    const NodeId output = main.id;
    nodes.push_back(std::move(main));
    return AudioGraph(nodes, output, m_channelCount, m_setup);
}

} // namespace sessionflow
