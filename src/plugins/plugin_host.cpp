#include "plugins/plugin_host.hpp"

#include "plugins/host_protocol.hpp"
#include "plugins/ipc_signal.hpp"
#include "plugins/shared_memory.hpp"

#include <spdlog/spdlog.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <exception>
#include <optional>
#include <span>

#if defined(_WIN32)
#include <windows.h>
#else
#include <cerrno>
#include <cstdlib>
#include <sys/types.h>
#include <thread>
#include <unistd.h>
#if defined(__APPLE__)
#include <sys/event.h>
#endif
#endif

namespace sessionflow
{

namespace
{

constexpr std::chrono::milliseconds s_idleWait{250};

#if defined(__APPLE__)

// Not getppid() as on Linux: an attached debugger becomes the parent here.
void waitForEngineExit(pid_t engine)
{
    const int queue = kqueue();
    struct kevent change{};
    EV_SET(&change, static_cast<uintptr_t>(engine), EVFILT_PROC, EV_ADD | EV_ONESHOT, NOTE_EXIT, 0, nullptr);
    struct kevent event{};
    // An engine that is already gone is reported as an event too.
    while (kevent(queue, &change, 1, &event, 1, nullptr) < 0 && errno == EINTR)
    {
    }
}

#elif !defined(_WIN32)

constexpr std::chrono::milliseconds s_engineCheckInterval{250};

// The engine is the parent process. When it ends, the system assigns another one, so unlike a
// check for a live pid this can't be fooled by a reused one.
void waitForEngineExit(pid_t engine)
{
    while (getppid() == engine)
    {
        std::this_thread::sleep_for(s_engineCheckInterval);
    }
}

#endif

#if !defined(_WIN32)

void exitWithEngine(std::int64_t engineProcessId)
{
    // Detached: it runs until the process ends, and the processing thread may hang in a plugin.
    std::thread(
        [engineProcessId]
        {
            waitForEngineExit(static_cast<pid_t>(engineProcessId));
            std::_Exit(0);
        })
        .detach();
}

#endif

void runBlock(HostSharedBlock& shared, Processor& processor, const HostParameterHandler& onParameter,
              std::array<float*, hostMaxChannels>& channels)
{
    while (const std::optional<HostParameterChange> change = shared.parameters.tryPop())
    {
        onParameter(change->id, change->value);
    }

    if (shared.kind == HostRequest::Prepare)
    {
        processor.prepare(shared.setup);
        return;
    }

    const ProcessBlock block{
        .audio = AudioBufferView(channels.data(), shared.channelCount, shared.frameCount),
        .sidechain = {},
        .midi = std::span<const MidiEvent>(shared.midi.data(), shared.midiCount),
        .transport = shared.transport,
    };
    processor.process(block);
}

} // namespace

void disableCrashDialogs() noexcept
{
#if defined(_WIN32)
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
#endif
}

int runPluginHost(const std::string& connection, Processor& processor, const HostParameterHandler& onParameter)
{
    try
    {
        const SharedMemory memory = SharedMemory::open(hostMemoryName(connection), sizeof(HostSharedBlock));
        // Nobody else opens it. Without a name, a crashing engine can't leave it behind.
        memory.removeName();
        auto& shared = *static_cast<HostSharedBlock*>(memory.data());
        if (shared.version != hostProtocolVersion || shared.blockBytes != sizeof(HostSharedBlock))
        {
            spdlog::error("plugin host: protocol {} with {} bytes does not match {} with {}", shared.version,
                          shared.blockBytes, hostProtocolVersion, sizeof(HostSharedBlock));
            return 2;
        }
#if !defined(_WIN32)
        exitWithEngine(shared.engineProcessId);
#endif
        IpcSignal request(IpcSignal::Mode::Open, hostRequestSignalName(connection), shared.request);
        IpcSignal response(IpcSignal::Mode::Open, hostResponseSignalName(connection), shared.response);

        std::array<float*, hostMaxChannels> channels{};
        for (std::size_t channel = 0; channel < hostMaxChannels; ++channel)
        {
            channels[channel] = shared.audio.data() + channel * hostMaxBlockSize;
        }

        std::uint32_t handled = response.value();
        while (!shared.shutdown.load(std::memory_order_acquire))
        {
            if (request.waitWhile(handled, s_idleWait) == handled)
            {
                continue;
            }
            if (shared.shutdown.load(std::memory_order_acquire))
            {
                break;
            }

            // The engine sends one request at a time and waits for this answer before the next,
            // so every request bumps the counter by exactly one.
            runBlock(shared, processor, onParameter, channels);
            ++handled;
            response.notify();
        }
        return 0;
    }
    catch (const std::exception& error)
    {
        spdlog::error("plugin host: {}", error.what());
        return 1;
    }
}

} // namespace sessionflow
