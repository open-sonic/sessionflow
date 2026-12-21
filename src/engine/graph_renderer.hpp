#pragma once

#include "core/audio_buffer.hpp"
#include "core/realtime.hpp"
#include "engine/audio_graph.hpp"
#include "engine/processor.hpp"
#include "engine/snapshot_handoff.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <thread>
#include <vector>

namespace sessionflow
{

// Renders the newest published AudioGraph once per block, running nodes whose inputs are done
// in parallel on worker threads and the audio thread itself.
//
// Scheduling is lock-free: every node waits on a counter of unfinished inputs, and the thread
// that finishes a node's last input queues it. Idle workers spin briefly, then sleep until the
// next block. Waking them is the one system call render() makes, a futex or WaitOnAddress wake
// that never blocks.
class GraphRenderer
{
  public:
    // workerCount threads besides the audio thread, 0 to render everything on the audio
    // thread. Graphs may have up to maxNodes nodes.
    GraphRenderer(std::size_t workerCount, std::size_t maxNodes);
    // Control thread, after the audio thread has stopped calling render().
    ~GraphRenderer();

    GraphRenderer(const GraphRenderer&) = delete;
    GraphRenderer& operator=(const GraphRenderer&) = delete;

    // Control thread. The audio thread switches to graph at the start of its next block.
    // Throws std::invalid_argument for a graph with more than maxNodes nodes.
    void publish(AudioGraph graph);

    // Control thread, regularly. Frees graphs the audio thread no longer uses, and with them
    // the processors no newer graph shares.
    void collect();

    // Audio thread. Renders one block of at most the graph's maxBlockSize frames into output.
    void render(AudioBufferView output, const TransportState& transport) noexcept SESSIONFLOW_NONBLOCKING;

  private:
    enum class Pop : std::uint8_t
    {
        Node,
        Wait, // nodes are still running whose successors are not queued yet
        Done, // nothing left to take in this block
    };

    Pop tryPop(std::uint32_t block, std::uint32_t& node) noexcept SESSIONFLOW_NONBLOCKING;
    void push(std::uint32_t block, std::uint32_t node) noexcept SESSIONFLOW_NONBLOCKING;
    void runNode(std::uint32_t block, std::uint32_t node) noexcept SESSIONFLOW_NONBLOCKING;
    void wakeWorkers() noexcept;
    void workerLoop();

    const std::size_t m_maxNodes;
    SnapshotHandoff<AudioGraph> m_graphs;

    // Per block, written by the audio thread before it opens the block by storing m_head.
    // Workers read them only after taking a node of that block, so the block can't end and
    // the audio thread can't overwrite them while they do.
    AudioGraph* m_graph = nullptr;
    std::size_t m_frameCount = 0;
    TransportState m_transport{};
    std::atomic<std::uint32_t> m_nodeCount{0};

    // Ready queue of the current block. A slot holds the block number in its upper half and
    // the node in its lower half, so a slot or head from an earlier block never matches.
    std::unique_ptr<std::atomic<std::uint64_t>[]> m_slots;
    std::atomic<std::uint64_t> m_head{0}; // block << 32 | next slot to take
    std::atomic<std::uint32_t> m_tail{0}; // next slot to fill
    std::unique_ptr<std::atomic<std::uint32_t>[]> m_unfinishedInputs;
    std::atomic<std::uint32_t> m_finished{0};

    std::uint32_t m_block = 0; // audio thread
    std::atomic<std::uint32_t> m_blockStarted{0};
    std::atomic<std::uint32_t> m_sleepingWorkers{0};
    std::atomic<bool> m_isStopping{false};
    std::vector<std::thread> m_workers;
};

} // namespace sessionflow
