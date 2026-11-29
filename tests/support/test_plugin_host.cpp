#include "support/test_plugin_host.hpp"
#include "plugins/hosted_processor.hpp"
#include "plugins/plugin_host.hpp"

#include <chrono>
#include <csignal>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <string_view>
#include <thread>

#if !defined(_WIN32)
#include <fcntl.h>
#endif

using namespace sessionflow;

namespace
{

constexpr std::chrono::milliseconds s_heartbeatInterval{20};

class TestProcessor final : public Processor
{
  public:
    void setGain(float gain) noexcept
    {
        m_gain = gain;
    }

    void prepare(const ProcessSetup&) override
    {
    }

    void process(const ProcessBlock& block) noexcept SESSIONFLOW_NONBLOCKING override
    {
        for (std::size_t channel = 0; channel < block.audio.channelCount(); ++channel)
        {
            for (float& sample : block.audio.channel(channel))
            {
                sample *= m_gain;
            }
        }
    }

  private:
    float m_gain = 1.0f;
};

[[noreturn]] void hang()
{
    while (true)
    {
        if (std::filesystem::exists(test::testHostHeartbeatFile))
        {
            std::ofstream(test::testHostHeartbeatFile, std::ios::app) << '.';
        }
        std::this_thread::sleep_for(s_heartbeatInterval);
    }
}

int writeArguments(int argc, char** argv)
{
    std::ofstream file(argv[2]);
    for (int index = 3; index < argc; ++index)
    {
        file << argv[index] << '\n';
    }
    return 0;
}

int runEngine(const std::filesystem::path& executable, const char* directory)
{
    std::filesystem::current_path(directory);
    const HostDeadline deadline;
    HostedProcessor processor(executable, deadline);
    processor.setParameter(test::testHostHang, 1.0f);
    processor.prepare({});
    while (true)
    {
        std::this_thread::sleep_for(std::chrono::hours(1));
    }
}

} // namespace

int main(int argc, char** argv)
{
    disableCrashDialogs();
    if (argc < 2)
    {
        return 64;
    }
    if (argc > 2 && std::string_view(argv[1]) == test::testHostWriteArguments)
    {
        return writeArguments(argc, argv);
    }
    if (argc > 2 && std::string_view(argv[1]) == test::testHostRunEngine)
    {
        return runEngine(argv[0], argv[2]);
    }

    TestProcessor processor;
    return runPluginHost(argv[1], processor,
                         [&](std::uint32_t id, float value)
                         {
                             switch (id)
                             {
                             case test::testHostGain:
                                 processor.setGain(value);
                                 break;
                             case test::testHostCrash:
                                 std::raise(SIGSEGV);
                                 break;
                             case test::testHostHang:
                                 hang();
                             case test::testHostStall:
                                 std::this_thread::sleep_for(std::chrono::milliseconds(static_cast<int>(value)));
                                 break;
                             case test::testHostCheckFile:
#if !defined(_WIN32)
                                 processor.setGain(fcntl(static_cast<int>(value), F_GETFD) != -1 ? 1.0f : 0.0f);
#endif
                                 break;
                             default:
                                 break;
                             }
                         });
}
