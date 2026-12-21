#include "engine/audio_graph.hpp"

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
    // summed twice and waited for twice.
    std::vector<std::vector<std::uint32_t>> inputs(nodes.size());
    std::vector<std::vector<std::uint32_t>> successors(nodes.size());
    std::vector<std::uint32_t> waiting(nodes.size());
    for (std::size_t index = 0; index < nodes.size(); ++index)
    {
        for (const NodeId input : nodes[index].inputs)
        {
            const std::uint32_t from = find(input, "input");
            inputs[index].push_back(from);
            successors[from].push_back(static_cast<std::uint32_t>(index));
            ++waiting[index];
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
        Node node{.processor = nodes[original].processor,
                  .inputs = {},
                  .successors = {},
                  .buffer = AudioBuffer(channelCount, setup.maxBlockSize)};
        for (const std::uint32_t input : inputs[original])
        {
            node.inputs.push_back(position[input]);
        }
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
    for (const std::uint32_t input : target.inputs)
    {
        const AudioBufferView source = m_nodes[input].buffer.view().slice(0, frameCount);
        for (std::size_t channel = 0; channel < audio.channelCount(); ++channel)
        {
            const std::span<float> to = audio.channel(channel);
            const std::span<float> from = source.channel(channel);
            for (std::size_t frame = 0; frame < frameCount; ++frame)
            {
                to[frame] += from[frame];
            }
        }
    }
    if (target.processor != nullptr)
    {
        target.processor->process({.audio = audio, .sidechain = {}, .midi = {}, .transport = transport});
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
