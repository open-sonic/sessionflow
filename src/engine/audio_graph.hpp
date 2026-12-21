#pragma once

#include "core/audio_buffer.hpp"
#include "core/realtime.hpp"
#include "engine/processor.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace sessionflow
{

using NodeId = std::uint64_t;

struct GraphNode
{
    NodeId id = 0;
    // Shared, so a rebuilt graph keeps the same instance and its state, such as a filter's
    // memory or an oscillator's phase. That keeps a graph change during playback from
    // clicking. Null for a node that only sums its inputs, like a bus.
    std::shared_ptr<Processor> processor{};
    // Summed into this node's buffer in this order before it processes.
    std::vector<NodeId> inputs{};
};

// A compiled processing graph: nodes in dependency order, each with its own buffer. Built on
// the control thread, then handed to a GraphRenderer, which runs independent nodes in parallel.
// The graph decides what each node does, the renderer only in which order and on which thread.
class AudioGraph
{
  public:
    // Renders silence.
    AudioGraph() = default;

    // The processors must be prepared for setup. output is the node the device plays. Throws
    // std::invalid_argument for a duplicate id, an unknown input or output, or a cycle.
    AudioGraph(const std::vector<GraphNode>& nodes, NodeId output, std::size_t channelCount, const ProcessSetup& setup);

    std::size_t nodeCount() const noexcept
    {
        return m_nodes.size();
    }

    std::size_t maxBlockSize() const noexcept
    {
        return m_maxBlockSize;
    }

    // Nodes without inputs, which can start as soon as a block does.
    std::span<const std::uint32_t> sources() const noexcept
    {
        return m_sources;
    }

    // Nodes that have node as an input, once per listing.
    std::span<const std::uint32_t> successors(std::size_t node) const noexcept
    {
        return m_nodes[node].successors;
    }

    // How many inputs node waits for, once per listing.
    std::uint32_t inputCount(std::size_t node) const noexcept
    {
        return static_cast<std::uint32_t>(m_nodes[node].inputs.size());
    }

    // Any thread, once every input of node has processed in this block. Sums the inputs into
    // node's buffer and runs its processor on it.
    void processNode(std::size_t node, std::size_t frameCount,
                     const TransportState& transport) noexcept SESSIONFLOW_NONBLOCKING;

    // After every node has processed. Empty for a graph without nodes.
    AudioBufferView output(std::size_t frameCount) noexcept SESSIONFLOW_NONBLOCKING;

  private:
    struct Node
    {
        std::shared_ptr<Processor> processor;
        std::vector<std::uint32_t> inputs;
        std::vector<std::uint32_t> successors;
        AudioBuffer buffer;
    };

    std::vector<Node> m_nodes;
    std::vector<std::uint32_t> m_sources;
    std::uint32_t m_output = 0;
    std::size_t m_maxBlockSize = 0;
};

} // namespace sessionflow
