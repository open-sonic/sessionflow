#include "engine/audio_graph.hpp"

#include <algorithm>
#include <limits>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>

namespace sessionflow
{

AudioGraph::AudioGraph(const std::vector<GraphNode>& nodes, NodeId output, std::size_t channelCount,
                       const ProcessSetup& setup)
    : m_maxBlockSize(setup.maxBlockSize)
{
    if (nodes.size() > std::numeric_limits<std::uint32_t>::max())
    {
        throw std::invalid_argument("audio graph: too many nodes");
    }

    std::unordered_map<NodeId, std::uint32_t> indexOf;
    for (std::size_t index = 0; index < nodes.size(); ++index)
    {
        if (!indexOf.emplace(nodes[index].id, static_cast<std::uint32_t>(index)).second)
        {
            throw std::invalid_argument("audio graph: duplicate node " + std::to_string(nodes[index].id));
        }
    }
    const auto find = [&](NodeId id, const char* role)
    {
        const auto match = indexOf.find(id);
        if (match == indexOf.end())
        {
            throw std::invalid_argument(std::string("audio graph: unknown ") + role + " " + std::to_string(id));
        }
        return match->second;
    };

    // Kahn's algorithm. Edges count once per listing, so a node listed twice as an input is
    // summed twice and waited for twice. Sidechain inputs follow the main ones.
    std::vector<std::vector<std::uint32_t>> inputs(nodes.size());
    std::vector<std::vector<std::uint32_t>> successors(nodes.size());
    std::vector<std::uint32_t> waiting(nodes.size());
    for (std::size_t index = 0; index < nodes.size(); ++index)
    {
        const auto connect = [&](NodeId input, const char* role)
        {
            const std::uint32_t from = find(input, role);
            inputs[index].push_back(from);
            successors[from].push_back(static_cast<std::uint32_t>(index));
            ++waiting[index];
        };
        for (const NodeId input : nodes[index].inputs)
        {
            connect(input, "input");
        }
        for (const NodeId input : nodes[index].sidechainInputs)
        {
            connect(input, "sidechain input");
        }
    }
    const std::uint32_t outputIndex = find(output, "output");

    std::vector<std::uint32_t> order;
    order.reserve(nodes.size());
    for (std::size_t index = 0; index < nodes.size(); ++index)
    {
        if (waiting[index] == 0)
        {
            order.push_back(static_cast<std::uint32_t>(index));
        }
    }
    for (std::size_t next = 0; next < order.size(); ++next)
    {
        for (const std::uint32_t successor : successors[order[next]])
        {
            if (--waiting[successor] == 0)
            {
                order.push_back(successor);
            }
        }
    }
    if (order.size() != nodes.size())
    {
        throw std::invalid_argument("audio graph: the connections form a cycle");
    }

    // Stored in dependency order, so a single thread can process them front to back.
    std::vector<std::uint32_t> position(nodes.size());
    for (std::size_t index = 0; index < order.size(); ++index)
    {
        position[order[index]] = static_cast<std::uint32_t>(index);
    }
    m_nodes.reserve(nodes.size());
    for (const std::uint32_t original : order)
    {
        const bool hasSidechain = !nodes[original].sidechainInputs.empty();
        Node node{.processor = nodes[original].processor,
                  .inputs = {},
                  .mainInputCount = nodes[original].inputs.size(),
                  .delays = {},
                  .successors = {},
                  .buffer = AudioBuffer(channelCount, setup.maxBlockSize),
                  .sidechain = AudioBuffer(hasSidechain ? channelCount : 0, hasSidechain ? setup.maxBlockSize : 0),
                  .latency = 0};
        // Inputs come earlier in the order, so their latency is known already.
        SampleCount slowestInput = 0;
        for (const std::uint32_t input : inputs[original])
        {
            node.inputs.push_back(position[input]);
            slowestInput = std::max(slowestInput, m_nodes[position[input]].latency);
        }
        for (const std::uint32_t input : node.inputs)
        {
            const auto length = static_cast<std::size_t>(slowestInput - m_nodes[input].latency);
            node.delays.push_back(
                {.length = length, .position = 0, .samples = std::vector<float>(length * channelCount)});
        }
        const SampleCount ownLatency = node.processor == nullptr ? 0 : node.processor->latency();
        node.latency = slowestInput + std::max<SampleCount>(ownLatency, 0);
        for (const std::uint32_t successor : successors[original])
        {
            node.successors.push_back(position[successor]);
        }
        if (node.inputs.empty())
        {
            m_sources.push_back(position[original]);
        }
        m_nodes.push_back(std::move(node));
    }
    m_output = position[outputIndex];
}

void AudioGraph::processNode(std::size_t node, std::size_t frameCount,
                             const TransportState& transport) noexcept SESSIONFLOW_NONBLOCKING
{
    Node& target = m_nodes[node];
    const AudioBufferView audio = target.buffer.view().slice(0, frameCount);
    audio.clear();
    const AudioBufferView sidechain =
        target.sidechain.view().slice(0, target.sidechain.channelCount() == 0 ? 0 : frameCount);
    sidechain.clear();
    for (std::size_t index = 0; index < target.inputs.size(); ++index)
    {
        const AudioBufferView source = m_nodes[target.inputs[index]].buffer.view().slice(0, frameCount);
        addDelayed(index < target.mainInputCount ? audio : sidechain, source, target.delays[index]);
    }
    if (target.processor != nullptr)
    {
        target.processor->process({.audio = audio, .sidechain = sidechain, .midi = {}, .transport = transport});
    }
}

void AudioGraph::addDelayed(AudioBufferView to, AudioBufferView from, DelayLine& delay) noexcept SESSIONFLOW_NONBLOCKING
{
    const std::size_t frameCount = to.frameCount();
    for (std::size_t channel = 0; channel < to.channelCount(); ++channel)
    {
        const std::span<float> target = to.channel(channel);
        const std::span<float> source = from.channel(channel);
        if (delay.length == 0)
        {
            for (std::size_t frame = 0; frame < frameCount; ++frame)
            {
                target[frame] += source[frame];
            }
            continue;
        }
        float* const line = delay.samples.data() + channel * delay.length;
        std::size_t position = delay.position;
        for (std::size_t frame = 0; frame < frameCount; ++frame)
        {
            target[frame] += line[position];
            line[position] = source[frame];
            position = position + 1 == delay.length ? 0 : position + 1;
        }
    }
    if (delay.length != 0)
    {
        delay.position = (delay.position + frameCount) % delay.length;
    }
}

AudioBufferView AudioGraph::output(std::size_t frameCount) noexcept SESSIONFLOW_NONBLOCKING
{
    if (m_nodes.empty())
    {
        return {};
    }
    return m_nodes[m_output].buffer.view().slice(0, frameCount);
}

} // namespace sessionflow
