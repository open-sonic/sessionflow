#include "plugins/child_process.hpp"
#include "plugins/host_protocol.hpp"
#include "plugins/hosted_processor.hpp"
#include "plugins/ipc_signal.hpp"
#include "plugins/shared_memory.hpp"
#include "support/signals.hpp"
#include "support/test_plugin_host.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <random>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#if !defined(_WIN32)
#include <fcntl.h>
#include <unistd.h>
#endif

using namespace sessionflow;

namespace
{

using Clock = std::chrono::steady_clock;

// A long block, so a busy machine doesn't make a healthy host miss its 256 ms.
constexpr ProcessSetup s_setup{.sampleRate = 8000.0, .maxBlockSize = hostMaxBlockSize};
constexpr std::chrono::milliseconds s_share{256};
constexpr float s_stallMilliseconds = 1000.0f;
constexpr std::chrono::seconds s_waitLimit{10};
constexpr std::chrono::milliseconds s_pollInterval{20};

const HostDeadline s_noDeadline;

// Runs one block of constant 1.0 through processor and returns the output peak.
float processOnes(HostedProcessor& processor, AudioBuffer& buffer)
{
    test::fillConstant(buffer.view(), 1.0f);
    processor.process({.audio = buffer.view(), .sidechain = {}, .midi = {}, .transport = {}});
    return test::peak(buffer.view());
}

template <typename Condition> bool waitUntil(Condition condition)
{
    const Clock::time_point deadline = Clock::now() + s_waitLimit;
    while (!condition())
    {
        if (Clock::now() >= deadline)
        {
            return false;
        }
        std::this_thread::sleep_for(s_pollInterval);
    }
    return true;
}

std::string uniqueName()
{
    std::random_device random;
    return "sf-test-" + std::to_string(random());
}

class TemporaryDirectory
{
  public:
    TemporaryDirectory() : m_path(std::filesystem::temp_directory_path() / uniqueName())
    {
        std::filesystem::create_directory(m_path);
    }

    ~TemporaryDirectory()
    {
        std::error_code ignored;
        std::filesystem::remove_all(m_path, ignored);
    }

    TemporaryDirectory(const TemporaryDirectory&) = delete;
    TemporaryDirectory& operator=(const TemporaryDirectory&) = delete;

    const std::filesystem::path& path() const noexcept
    {
        return m_path;
    }

  private:
    std::filesystem::path m_path;
};

} // namespace

TEST_CASE("audio runs through the host process")
{
    HostedProcessor processor(SESSIONFLOW_TEST_PLUGIN_HOST, s_noDeadline);
    processor.prepare(s_setup);
    REQUIRE(processor.state() == HostState::Running);

    AudioBuffer buffer(2, s_setup.maxBlockSize);
    REQUIRE(processor.setParameter(test::testHostGain, 0.5f));

    CHECK(processOnes(processor, buffer) == 0.5f);
    CHECK(processor.state() == HostState::Running);
}

TEST_CASE("a crashing host silences its track and the others keep playing")
{
    HostedProcessor crashing(SESSIONFLOW_TEST_PLUGIN_HOST, s_noDeadline);
    HostedProcessor healthy(SESSIONFLOW_TEST_PLUGIN_HOST, s_noDeadline);
    crashing.prepare(s_setup);
    healthy.prepare(s_setup);

    AudioBuffer buffer(2, s_setup.maxBlockSize);
    REQUIRE(processOnes(crashing, buffer) == 1.0f);

    crashing.setParameter(test::testHostCrash, 1.0f);

    const auto deadline = Clock::now() + s_waitLimit;
    bool crashingSilent = true;
    bool healthyPlaying = true;
    while (crashing.state() != HostState::Crashed && Clock::now() < deadline)
    {
        crashingSilent = crashingSilent && processOnes(crashing, buffer) == 0.0f;
        healthyPlaying = healthyPlaying && processOnes(healthy, buffer) == 1.0f;
    }

    CHECK(crashing.state() == HostState::Crashed);
    CHECK(crashingSilent);
    CHECK(healthyPlaying);
    CHECK(processOnes(crashing, buffer) == 0.0f);
    CHECK(processOnes(healthy, buffer) == 1.0f);
}

TEST_CASE("a hanging host misses its deadline without stalling later blocks")
{
    HostedProcessor processor(SESSIONFLOW_TEST_PLUGIN_HOST, s_noDeadline);
    processor.prepare(s_setup);
    AudioBuffer buffer(2, s_setup.maxBlockSize);

    processor.setParameter(test::testHostHang, 1.0f);
    CHECK(processOnes(processor, buffer) == 0.0f);
    CHECK(processor.state() == HostState::Unresponsive);

    const auto start = Clock::now();
    CHECK(processOnes(processor, buffer) == 0.0f);
    CHECK(Clock::now() - start < s_share / 2);
}

TEST_CASE("hosts that miss in the same callback share one deadline")
{
    HostDeadline deadline;
    HostedProcessor first(SESSIONFLOW_TEST_PLUGIN_HOST, deadline);
    HostedProcessor second(SESSIONFLOW_TEST_PLUGIN_HOST, deadline);
    first.prepare(s_setup);
    second.prepare(s_setup);
    AudioBuffer buffer(2, s_setup.maxBlockSize);
    first.setParameter(test::testHostHang, 1.0f);
    second.setParameter(test::testHostHang, 1.0f);

    const auto start = Clock::now();
    deadline.set(start + s_share);
    CHECK(processOnes(first, buffer) == 0.0f);
    CHECK(processOnes(second, buffer) == 0.0f);

    CHECK(Clock::now() - start < 2 * s_share - s_share / 4);
    CHECK(first.state() == HostState::Unresponsive);
    CHECK(second.state() == HostState::Unresponsive);
}

TEST_CASE("a host that answers late plays again")
{
    HostedProcessor processor(SESSIONFLOW_TEST_PLUGIN_HOST, s_noDeadline);
    processor.prepare(s_setup);
    AudioBuffer buffer(2, s_setup.maxBlockSize);

    processor.setParameter(test::testHostStall, s_stallMilliseconds);
    CHECK(processOnes(processor, buffer) == 0.0f);
    REQUIRE(processor.state() == HostState::Unresponsive);

    CHECK(waitUntil([&] { return processOnes(processor, buffer) == 1.0f; }));
    CHECK(processor.state() == HostState::Running);
}

TEST_CASE("prepare waits for a busy host")
{
    HostedProcessor processor(SESSIONFLOW_TEST_PLUGIN_HOST, s_noDeadline);
    processor.prepare(s_setup);
    AudioBuffer buffer(2, s_setup.maxBlockSize);

    processor.setParameter(test::testHostStall, s_stallMilliseconds);
    CHECK(processOnes(processor, buffer) == 0.0f);

    processor.prepare(s_setup);
    CHECK(processor.state() == HostState::Running);
    CHECK(processOnes(processor, buffer) == 1.0f);
}

TEST_CASE("an empty block leaves the host running")
{
    HostedProcessor processor(SESSIONFLOW_TEST_PLUGIN_HOST, s_noDeadline);
    processor.prepare(s_setup);
    AudioBuffer empty(2, 0);
    AudioBuffer buffer(2, s_setup.maxBlockSize);

    processor.process({.audio = empty.view(), .sidechain = {}, .midi = {}, .transport = {}});
    CHECK(processor.state() == HostState::Running);
    CHECK(processOnes(processor, buffer) == 1.0f);
}

TEST_CASE("blocks beyond the host's limits are silenced whole")
{
    HostedProcessor processor(SESSIONFLOW_TEST_PLUGIN_HOST, s_noDeadline);
    processor.prepare(s_setup);

    AudioBuffer tooLong(2, hostMaxBlockSize + 1);
    CHECK(processOnes(processor, tooLong) == 0.0f);
    AudioBuffer tooWide(hostMaxChannels + 1, s_setup.maxBlockSize);
    CHECK(processOnes(processor, tooWide) == 0.0f);

    AudioBuffer widest(hostMaxChannels, s_setup.maxBlockSize);
    CHECK(processOnes(processor, widest) == 1.0f);
    CHECK(processor.state() == HostState::Running);
}

TEST_CASE("prepare rejects a setup the host can't run")
{
    HostedProcessor processor(SESSIONFLOW_TEST_PLUGIN_HOST, s_noDeadline);

    CHECK_THROWS_AS(processor.prepare({.sampleRate = 0.0, .maxBlockSize = 512}), std::invalid_argument);
    CHECK_THROWS_AS(processor.prepare({.sampleRate = std::numeric_limits<double>::quiet_NaN(), .maxBlockSize = 512}),
                    std::invalid_argument);
    CHECK_THROWS_AS(processor.prepare({.sampleRate = 48000.0, .maxBlockSize = hostMaxBlockSize + 1}),
                    std::invalid_argument);
}

TEST_CASE("a hanging host ends when the engine is killed")
{
    const TemporaryDirectory directory;
    const std::filesystem::path heartbeat = directory.path() / test::testHostHeartbeatFile;
    std::ofstream(heartbeat).close();

    ChildProcess engine(SESSIONFLOW_TEST_PLUGIN_HOST, {test::testHostRunEngine, directory.path().string()});
    const bool hanging = waitUntil([&] { return std::filesystem::file_size(heartbeat) > 0; });
    engine.kill();
    engine.waitForExit();
    REQUIRE(hanging);

    CHECK(waitUntil(
        [&]
        {
            const std::uintmax_t before = std::filesystem::file_size(heartbeat);
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            return std::filesystem::file_size(heartbeat) == before;
        }));
}

TEST_CASE("a child process gets its arguments unchanged")
{
    const TemporaryDirectory directory;
    const std::filesystem::path file = directory.path() / "arguments";
    const std::vector<std::string> expected{"plain", "with space", "a \"quoted\" word", "C:\\folder with space\\",
                                            "\\\"",  "",           "back\\slash"};
    std::vector<std::string> arguments{test::testHostWriteArguments, file.string()};
    arguments.insert(arguments.end(), expected.begin(), expected.end());

    ChildProcess process(SESSIONFLOW_TEST_PLUGIN_HOST, arguments);
    process.waitForExit();

    std::vector<std::string> received;
    std::ifstream stream(file);
    for (std::string line; std::getline(stream, line);)
    {
        received.push_back(line);
    }
    CHECK(received == expected);
}

#if !defined(_WIN32)
TEST_CASE("a host does not inherit the engine's open files")
{
    const int null = open("/dev/null", O_RDONLY);
    REQUIRE(null >= 0);
    // Far from any descriptor the host opens itself.
    const int file = fcntl(null, F_DUPFD, 100);
    close(null);
    REQUIRE(file >= 100);

    HostedProcessor processor(SESSIONFLOW_TEST_PLUGIN_HOST, s_noDeadline);
    processor.prepare(s_setup);
    AudioBuffer buffer(2, s_setup.maxBlockSize);
    processor.setParameter(test::testHostCheckFile, static_cast<float>(file));
    CHECK(processOnes(processor, buffer) == 0.0f);
    CHECK(processor.state() == HostState::Running);
    close(file);
}
#endif

TEST_CASE("shared memory smaller than requested can't be opened")
{
    const std::string name = hostMemoryName(uniqueName());
    const SharedMemory memory = SharedMemory::create(name, 4096);

    CHECK_NOTHROW(SharedMemory::open(name, 4096));
    CHECK_THROWS_AS(SharedMemory::open(name, 1024 * 1024), std::system_error);
    CHECK_THROWS_AS(SharedMemory::create(name, 4096), std::system_error);

#if !defined(_WIN32)
    memory.removeName();
    CHECK_THROWS_AS(SharedMemory::open(name, 4096), std::system_error);
#endif
}

#if defined(_WIN32)
TEST_CASE("a signal wait times out close to its limit")
{
    std::atomic<std::uint32_t> counter{0};
    IpcSignal signal(IpcSignal::Mode::Create, hostMemoryName(uniqueName()), counter);

    constexpr std::chrono::milliseconds timeout{2};
    std::array<Clock::duration, 21> waits{};
    for (Clock::duration& wait : waits)
    {
        const auto start = Clock::now();
        CHECK(signal.waitWhile(0, timeout) == 0);
        wait = Clock::now() - start;
    }
    std::ranges::nth_element(waits, waits.begin() + 10);

    CHECK(waits[10] >= timeout);
    // The default Windows timer period of 15.6 ms would show here.
    CHECK(waits[10] < std::chrono::milliseconds(8));
}

TEST_CASE("a signal name can be created once")
{
    std::atomic<std::uint32_t> counter{0};
    const std::string name = hostMemoryName(uniqueName());
    CHECK_THROWS_AS(IpcSignal(IpcSignal::Mode::Open, name, counter), std::system_error);

    const IpcSignal signal(IpcSignal::Mode::Create, name, counter);
    CHECK_THROWS_AS(IpcSignal(IpcSignal::Mode::Create, name, counter), std::system_error);
    CHECK_NOTHROW(IpcSignal(IpcSignal::Mode::Open, name, counter));
}
#endif
