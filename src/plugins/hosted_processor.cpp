#include "plugins/hosted_processor.hpp"

#include "plugins/child_process.hpp"
#include "plugins/host_protocol.hpp"
#include "plugins/ipc_signal.hpp"
#include "plugins/shared_memory.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <new>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace sessionflow
{

namespace
{

using Clock = HostDeadline::Clock;

constexpr std::chrono::seconds s_prepareTimeout{2};
constexpr std::chrono::seconds s_shutdownTimeout{1};
constexpr std::chrono::milliseconds s_shutdownPollInterval{10};
constexpr std::size_t s_connectionNameDigits = 16;

// Random: a name built from the process id can belong to a crashed engine that had the same id.
// Short: macOS limits shared memory names to 31 characters.
std::string makeConnectionName()
{
    constexpr std::string_view digits = "0123456789abcdef";
    std::random_device random;
    std::uniform_int_distribution<std::size_t> digit(0, digits.size() - 1);
    std::string name = "sf-";
    for (std::size_t index = 0; index < s_connectionNameDigits; ++index)
    {
        name += digits[digit(random)];
    }
    return name;
}

} // namespace

struct HostedProcessor::Connection
{
    explicit Connection(const std::string& name)
        : memory(SharedMemory::create(hostMemoryName(name), sizeof(HostSharedBlock))),
          shared(*new (memory.data()) HostSharedBlock{}),
          request(IpcSignal::Mode::Create, hostRequestSignalName(name), shared.request),
          response(IpcSignal::Mode::Create, hostResponseSignalName(name), shared.response)
    {
        shared.blockBytes = sizeof(HostSharedBlock);
        shared.engineProcessId = currentProcessId();
    }

    SharedMemory memory;
    HostSharedBlock& shared;
    IpcSignal request;
    IpcSignal response;
    std::unique_ptr<ChildProcess> process;
    ProcessSetup setup{};
};

HostedProcessor::HostedProcessor(const std::filesystem::path& hostExecutable, const HostDeadline& deadline)
    : m_deadline(deadline)
{
    const std::string name = makeConnectionName();
    m_connection = std::make_unique<Connection>(name);
    m_connection->process = std::make_unique<ChildProcess>(hostExecutable, std::vector<std::string>{name});
    try
    {
        m_watchdog = std::thread([this] { watchHost(); });
    }
    catch (...)
    {
        m_connection->process->kill();
        m_connection->process->waitForExit();
        throw;
    }
}

HostedProcessor::~HostedProcessor()
{
    Connection& connection = *m_connection;
    connection.shared.shutdown.store(true, std::memory_order_release);
    connection.request.notify();

    const Clock::time_point deadline = Clock::now() + s_shutdownTimeout;
    while (state() != HostState::Crashed && Clock::now() < deadline)
    {
        std::this_thread::sleep_for(s_shutdownPollInterval);
    }
    connection.process->kill();
    m_watchdog.join();
}

void HostedProcessor::prepare(const ProcessSetup& setup)
{
    if (!std::isfinite(setup.sampleRate) || setup.sampleRate <= 0.0)
    {
        throw std::invalid_argument("hosted processor: sample rate must be positive");
    }
    if (setup.maxBlockSize > hostMaxBlockSize)
    {
        throw std::invalid_argument("hosted processor: block size is above the host's limit");
    }

    Connection& connection = *m_connection;
    connection.setup = setup;
    if (state() == HostState::Crashed)
    {
        return;
    }

    // A block the host missed must finish before the request area can be reused.
    if (!waitForResponse(Clock::now() + s_prepareTimeout))
    {
        HostState running = HostState::Running;
        m_state.compare_exchange_strong(running, HostState::Unresponsive);
        return;
    }

    connection.shared.kind = HostRequest::Prepare;
    connection.shared.setup = setup;
    connection.request.notify();

    const bool answered = waitForResponse(Clock::now() + s_prepareTimeout);
    HostState from = answered ? HostState::Unresponsive : HostState::Running;
    m_state.compare_exchange_strong(from, answered ? HostState::Running : HostState::Unresponsive);
}

void HostedProcessor::process(const ProcessBlock& block) noexcept SESSIONFLOW_NONBLOCKING
{
    Connection& connection = *m_connection;
    HostSharedBlock& shared = connection.shared;

    const std::size_t frames = block.audio.frameCount();
    const std::size_t channels = block.audio.channelCount();
    if (frames == 0)
    {
        return;
    }
    if (frames > connection.setup.maxBlockSize || channels > hostMaxChannels)
    {
        silence(block);
        return;
    }

    HostState current = m_state.load(std::memory_order_acquire);
    if (current == HostState::Crashed)
    {
        silence(block);
        return;
    }
    if (connection.response.value() != connection.request.value())
    {
        // Still busy with a block it missed. Writing now would race with the host.
        m_state.compare_exchange_strong(current, HostState::Unresponsive);
        silence(block);
        return;
    }
    if (current == HostState::Unresponsive)
    {
        m_state.compare_exchange_strong(current, HostState::Running);
    }

    for (std::size_t channel = 0; channel < channels; ++channel)
    {
        std::ranges::copy(block.audio.channel(channel),
                          shared.audio.begin() + static_cast<std::ptrdiff_t>(channel * hostMaxBlockSize));
    }
    const std::size_t midiCount = std::min(block.midi.size(), hostMaxMidiEvents);
    std::ranges::copy(block.midi.first(midiCount), shared.midi.begin());

    shared.kind = HostRequest::Process;
    shared.transport = block.transport;
    shared.frameCount = static_cast<std::uint32_t>(frames);
    shared.channelCount = static_cast<std::uint32_t>(channels);
    shared.midiCount = static_cast<std::uint32_t>(midiCount);

    if (!exchangeBlock(frames))
    {
        HostState running = HostState::Running;
        m_state.compare_exchange_strong(running, HostState::Unresponsive);
        silence(block);
        return;
    }

    for (std::size_t channel = 0; channel < channels; ++channel)
    {
        const auto source = shared.audio.begin() + static_cast<std::ptrdiff_t>(channel * hostMaxBlockSize);
        std::copy(source, source + static_cast<std::ptrdiff_t>(frames), block.audio.channel(channel).begin());
    }
}

// The wait for the host process is the one deliberate blocking call on the audio thread: the
// block can't be finished without the host's output. It is bounded by half a block and by the
// deadline of the callback.
#if defined(__clang__)
#pragma clang diagnostic push
#if __has_warning("-Wfunction-effects")
#pragma clang diagnostic ignored "-Wfunction-effects"
#endif
#endif

bool HostedProcessor::exchangeBlock(std::size_t frames) noexcept SESSIONFLOW_NONBLOCKING
{
    Connection& connection = *m_connection;
    connection.request.notify();

    const std::chrono::duration<double> share(static_cast<double>(frames) / connection.setup.sampleRate / 2.0);
    return waitForResponse(
        std::min(Clock::now() + std::chrono::duration_cast<Clock::duration>(share), m_deadline.get()));
}

#if defined(__clang__)
#pragma clang diagnostic pop
#endif

bool HostedProcessor::setParameter(std::uint32_t id, float value) noexcept
{
    return m_connection->shared.parameters.tryPush({.id = id, .value = value});
}

HostState HostedProcessor::state() const noexcept
{
    return m_state.load(std::memory_order_acquire);
}

void HostedProcessor::watchHost() noexcept
{
    m_connection->process->waitForExit();
    m_state.store(HostState::Crashed, std::memory_order_release);
}

bool HostedProcessor::waitForResponse(Clock::time_point deadline) noexcept
{
    Connection& connection = *m_connection;
    const std::uint32_t expected = connection.request.value();

    std::uint32_t seen = connection.response.value();
    while (seen != expected)
    {
        const Clock::duration remaining = deadline - Clock::now();
        if (remaining <= Clock::duration::zero() || state() == HostState::Crashed)
        {
            return false;
        }
        seen = connection.response.waitWhile(seen, remaining);
    }
    return true;
}

void HostedProcessor::silence(const ProcessBlock& block) noexcept SESSIONFLOW_NONBLOCKING
{
    block.audio.clear();
}

} // namespace sessionflow
