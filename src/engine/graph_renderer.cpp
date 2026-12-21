#include "engine/graph_renderer.hpp"

#include <algorithm>
#include <cassert>
#include <stdexcept>
#include <string>
#include <utility>

#if defined(_MSC_VER)
#include <intrin.h>
#endif

#if defined(__has_feature)
#if __has_feature(realtime_sanitizer)
#include <sanitizer/rtsan_interface.h>
#define SESSIONFLOW_HAS_RTSAN 1
#endif
#endif

namespace sessionflow
{

namespace
{

// About 1 to 10 microseconds, short enough to give the core back soon when a block is done,
// long enough to catch a node its siblings are about to finish.
constexpr int s_spinsBeforeSleep = 2000;

// Tells the CPU this is a spin loop. Unlike yielding, it stays in user space, so it is safe on
// the audio thread.
inline void cpuRelax() noexcept SESSIONFLOW_NONBLOCKING
{
#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
    _mm_pause();
#elif defined(_MSC_VER) && defined(_M_ARM64)
    __yield();
#elif defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(__aarch64__)
    asm volatile("yield");
#endif
}

constexpr std::uint64_t tagged(std::uint32_t block, std::uint32_t value) noexcept
{
    return (std::uint64_t{block} << 32) | value;
}

constexpr std::uint32_t blockOf(std::uint64_t taggedValue) noexcept
{
    return static_cast<std::uint32_t>(taggedValue >> 32);
}

constexpr std::uint32_t valueOf(std::uint64_t taggedValue) noexcept
{
    return static_cast<std::uint32_t>(taggedValue);
}

} // namespace

GraphRenderer::GraphRenderer(std::size_t workerCount, std::size_t maxNodes)
    : m_maxNodes(maxNodes), m_slots(new std::atomic<std::uint64_t>[maxNodes]),
      m_unfinishedInputs(new std::atomic<std::uint32_t>[maxNodes])
{
    for (std::size_t index = 0; index < maxNodes; ++index)
    {
        m_slots[index].store(0, std::memory_order_relaxed);
        m_unfinishedInputs[index].store(0, std::memory_order_relaxed);
    }
    m_workers.reserve(workerCount);
    for (std::size_t index = 0; index < workerCount; ++index)
    {
        m_workers.emplace_back([this] { workerLoop(); });
    }
}

GraphRenderer::~GraphRenderer()
{
    m_isStopping.store(true);
    m_blockStarted.fetch_add(1);
    m_blockStarted.notify_all();
    for (std::thread& worker : m_workers)
    {
        worker.join();
    }
}

void GraphRenderer::publish(AudioGraph graph)
{
    if (graph.nodeCount() > m_maxNodes)
    {
        throw std::invalid_argument("graph renderer: graph has " + std::to_string(graph.nodeCount()) +
                                    " nodes, at most " + std::to_string(m_maxNodes) + " fit");
    }
    m_graphs.publish(std::move(graph));
}

void GraphRenderer::collect()
{
    m_graphs.collect();
}

void GraphRenderer::render(AudioBufferView output, const TransportState& transport) noexcept SESSIONFLOW_NONBLOCKING
{
    AudioGraph& graph = m_graphs.acquire();
    const std::size_t nodeCount = graph.nodeCount();
    if (nodeCount == 0)
    {
        output.clear();
        return;
    }
    assert(output.frameCount() <= graph.maxBlockSize());

    // Block 0 never runs, so a zeroed slot or head never belongs to a block.
    const std::uint32_t block = ++m_block == 0 ? ++m_block : m_block;
    m_graph = &graph;
    m_frameCount = output.frameCount();
    m_transport = transport;
    m_nodeCount.store(static_cast<std::uint32_t>(nodeCount), std::memory_order_relaxed);
    for (std::size_t node = 0; node < nodeCount; ++node)
    {
        m_unfinishedInputs[node].store(graph.inputCount(node), std::memory_order_relaxed);
    }
    m_finished.store(0, std::memory_order_relaxed);
    m_tail.store(0, std::memory_order_relaxed);
    for (const std::uint32_t source : graph.sources())
    {
        push(block, source);
    }

    // Opens the block: everything above becomes visible to a worker that sees this head.
    m_head.store(tagged(block, 0), std::memory_order_release);
    if (!m_workers.empty())
    {
        m_blockStarted.store(block, std::memory_order_seq_cst);
        if (m_sleepingWorkers.load(std::memory_order_seq_cst) > 0)
        {
            wakeWorkers();
        }
    }

    while (m_finished.load(std::memory_order_acquire) < nodeCount)
    {
        std::uint32_t node = 0;
        if (tryPop(block, node) == Pop::Node)
        {
            runNode(block, node);
        }
        else
        {
            cpuRelax();
        }
    }

    const AudioBufferView result = graph.output(output.frameCount());
    for (std::size_t channel = 0; channel < output.channelCount(); ++channel)
    {
        const std::span<float> to = output.channel(channel);
        if (channel < result.channelCount())
        {
            std::ranges::copy(result.channel(channel), to.begin());
        }
        else
        {
            std::ranges::fill(to, 0.0f);
        }
    }
}

GraphRenderer::Pop GraphRenderer::tryPop(std::uint32_t block, std::uint32_t& node) noexcept SESSIONFLOW_NONBLOCKING
{
    std::uint64_t head = m_head.load(std::memory_order_acquire);
    while (true)
    {
        if (blockOf(head) != block || valueOf(head) >= m_nodeCount.load(std::memory_order_relaxed))
        {
            return Pop::Done;
        }
        const std::uint64_t slot = m_slots[valueOf(head)].load(std::memory_order_acquire);
        if (blockOf(slot) != block)
        {
            return Pop::Wait;
        }
        if (m_head.compare_exchange_weak(head, head + 1, std::memory_order_acq_rel, std::memory_order_acquire))
        {
            node = valueOf(slot);
            return Pop::Node;
        }
    }
}

void GraphRenderer::push(std::uint32_t block, std::uint32_t node) noexcept SESSIONFLOW_NONBLOCKING
{
    // Every node is queued once per block, so the slots never run out.
    const std::uint32_t slot = m_tail.fetch_add(1, std::memory_order_relaxed);
    m_slots[slot].store(tagged(block, node), std::memory_order_release);
}

void GraphRenderer::runNode(std::uint32_t block, std::uint32_t node) noexcept SESSIONFLOW_NONBLOCKING
{
    m_graph->processNode(node, m_frameCount, m_transport);
    for (const std::uint32_t successor : m_graph->successors(node))
    {
        if (m_unfinishedInputs[successor].fetch_sub(1, std::memory_order_acq_rel) == 1)
        {
            push(block, successor);
        }
    }
    m_finished.fetch_add(1, std::memory_order_release);
}

void GraphRenderer::wakeWorkers() noexcept
{
#if defined(SESSIONFLOW_HAS_RTSAN)
    // The futex or WaitOnAddress wake is a system call, but it never blocks.
    const __rtsan::ScopedDisabler allowWake;
#endif
    m_blockStarted.notify_all();
}

void GraphRenderer::workerLoop()
{
    std::uint32_t seen = 0;
    while (true)
    {
        int spins = 0;
        while (m_blockStarted.load(std::memory_order_seq_cst) == seen)
        {
            if (++spins < s_spinsBeforeSleep)
            {
                cpuRelax();
                continue;
            }
            // Counted before checking the value inside wait(), so render() either sees a
            // sleeper and wakes it or the sleeper sees the new block. Both use seq_cst.
            m_sleepingWorkers.fetch_add(1, std::memory_order_seq_cst);
            m_blockStarted.wait(seen, std::memory_order_seq_cst);
            m_sleepingWorkers.fetch_sub(1, std::memory_order_seq_cst);
        }
        if (m_isStopping.load())
        {
            return;
        }
        seen = m_blockStarted.load(std::memory_order_seq_cst);

        std::uint32_t node = 0;
        for (Pop pop = tryPop(seen, node); pop != Pop::Done; pop = tryPop(seen, node))
        {
            if (pop == Pop::Node)
            {
                runNode(seen, node);
            }
            else
            {
                cpuRelax();
            }
        }
    }
}

} // namespace sessionflow
