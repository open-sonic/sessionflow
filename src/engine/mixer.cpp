#include "engine/mixer.hpp"

#include "core/smoother.hpp"
#include "engine/automation.hpp"
#include "engine/level_meter.hpp"
#include "engine/snapshot_handoff.hpp"

#include <array>
#include <atomic>
#include <cmath>
#include <limits>
#include <numbers>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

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

// Applies volume, pan and mute, ramped. Track faders, sends and the main bus all use it.
// Faders and the main bus also meter what they put out. Automation, where a strip has it,
// sets volume and pan sample by sample instead.
class Mixer::Strip final : public Processor
{
  public:
    Strip(std::size_t channelCount, std::shared_ptr<LevelMeter> meter)
        : m_channelCount(channelCount), m_meter(std::move(meter))
    {
    }

    const std::shared_ptr<LevelMeter>& meter() const noexcept
    {
        return m_meter;
    }

    // Any thread.
    void setLevels(float volume, float pan, bool isAudible) noexcept
    {
        m_targetVolume.store(volume, std::memory_order_relaxed);
        m_targetPan.store(pan, std::memory_order_relaxed);
        m_targetAudibility.store(isAudible ? 1.0f : 0.0f, std::memory_order_relaxed);
    }

    // Control thread. Hands new curves to the audio thread when the lanes or the tempo map
    // changed, and frees curves it no longer uses.
    void setAutomation(const AutomationLane& volume, const AutomationLane& pan, const TempoMap& tempoMap,
                       double sampleRate)
    {
        m_automation.collect();
        if (volume == m_volumeLane && pan == m_panLane && tempoMap == m_tempoMap)
        {
            return;
        }
        m_volumeLane = volume;
        m_panLane = pan;
        m_tempoMap = tempoMap;
        const TimeMap timeMap(tempoMap, sampleRate);
        m_automation.publish({.volume = AutomationCurve(volume, timeMap), .pan = AutomationCurve(pan, timeMap)});
    }

    void prepare(const ProcessSetup& setup) override
    {
        const auto start = [&](LinearSmoother& smoother, const std::atomic<float>& target)
        {
            smoother.prepare(setup.sampleRate, s_rampSeconds);
            smoother.snapTo(target.load(std::memory_order_relaxed));
        };
        start(m_volume, m_targetVolume);
        start(m_pan, m_targetPan);
        start(m_audibility, m_targetAudibility);
        m_automatedVolume.assign(setup.maxBlockSize, 0.0f);
        m_automatedPan.assign(setup.maxBlockSize, 0.0f);
        if (m_meter != nullptr)
        {
            m_meter->prepare(setup.sampleRate);
        }
    }

    void process(const ProcessBlock& block) noexcept SESSIONFLOW_NONBLOCKING override
    {
        m_volume.setTarget(m_targetVolume.load(std::memory_order_relaxed));
        m_pan.setTarget(m_targetPan.load(std::memory_order_relaxed));
        m_audibility.setTarget(m_targetAudibility.load(std::memory_order_relaxed));

        const AudioBufferView audio = block.audio;
        const std::size_t frameCount = audio.frameCount();
        const Automation& automation = m_automation.acquire();
        const std::span<float> automatedVolume(m_automatedVolume.data(), frameCount);
        const std::span<float> automatedPan(m_automatedPan.data(), frameCount);
        automation.volume.fill(block.transport.position, automatedVolume);
        automation.pan.fill(block.transport.position, automatedPan);

        float balancedPan = std::numeric_limits<float>::quiet_NaN();
        Gains balance;
        for (std::size_t frame = 0; frame < frameCount; ++frame)
        {
            float volume = m_volume.next();
            float pan = m_pan.next();
            const float audibility = m_audibility.next();
            if (!automation.volume.isEmpty())
            {
                volume = automatedVolume[frame] * maxVolume;
            }
            if (!automation.pan.isEmpty())
            {
                pan = automatedPan[frame] * 2.0f - 1.0f;
            }
            // Pan rarely moves within a block, and the cosine is the expensive part.
            if (pan != balancedPan)
            {
                balance = panned(1.0f, pan, m_channelCount);
                balancedPan = pan;
            }
            const float gain = volume * audibility;
            for (std::size_t channel = 0; channel < audio.channelCount(); ++channel)
            {
                audio.channel(channel)[frame] *= gain * (channel == 1 ? balance.right : balance.left);
            }
        }
        if (m_meter != nullptr)
        {
            m_meter->process(audio);
        }
    }

  private:
    struct Automation
    {
        AutomationCurve volume;
        AutomationCurve pan;
    };

    std::size_t m_channelCount;
    std::shared_ptr<LevelMeter> m_meter;

    std::atomic<float> m_targetVolume{1.0f};
    std::atomic<float> m_targetPan{0.0f};
    std::atomic<float> m_targetAudibility{1.0f};
    SnapshotHandoff<const Automation> m_automation;

    // Control thread: what the published curves were built from.
    AutomationLane m_volumeLane;
    AutomationLane m_panLane;
    TempoMap m_tempoMap;

    // Audio thread.
    LinearSmoother m_volume;
    LinearSmoother m_pan;
    LinearSmoother m_audibility;
    std::vector<float> m_automatedVolume;
    std::vector<float> m_automatedPan;
};

Mixer::Mixer(std::size_t channelCount, const ProcessSetup& setup)
    : m_channelCount(channelCount), m_setup(setup),
      m_main(std::make_shared<Strip>(channelCount, std::make_shared<LevelMeter>(channelCount)))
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
        auto strip =
            std::make_shared<Strip>(m_channelCount, isMetered ? std::make_shared<LevelMeter>(m_channelCount) : nullptr);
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
    static const AutomationLane none;
    const auto lane = [](const Track& track, std::string_view parameter) -> const AutomationLane&
    {
        for (const AutomationLane& candidate : track.automation)
        {
            if (candidate.parameterId == parameter)
            {
                return candidate;
            }
        }
        return none;
    };

    const std::unordered_set<TrackId> audible = audibleTracks(project);
    const double sampleRate = m_setup.sampleRate;
    for (const Track& track : project.tracks)
    {
        const bool isAudible = audible.contains(track.id);
        Strip& fader = *m_faders.at(track.id);
        fader.setLevels(track.mixer.volume, track.mixer.pan, isAudible);
        fader.setAutomation(lane(track, volumeParameter), lane(track, panParameter), project.tempoMap, sampleRate);
        for (const Send& send : track.mixer.sends)
        {
            Strip& level = *m_sends.at({track.id, send.target});
            level.setLevels(send.level, 0.0f, isAudible);
            level.setAutomation(lane(track, sendParameter(send.target)), none, project.tempoMap, sampleRate);
        }
    }
    m_main->setLevels(project.mainVolume, 0.0f, true);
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
