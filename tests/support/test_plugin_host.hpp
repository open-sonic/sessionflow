#pragma once

#include <cstdint>

namespace sessionflow::test
{

// Parameters of the test plugin host, which multiplies audio by the gain.
enum TestHostParameter : std::uint32_t
{
    testHostGain,
    testHostCrash,
    // Appends to testHostHeartbeatFile while hanging, if that file exists in the working directory.
    testHostHang,
    // Sleeps once, for the value in milliseconds.
    testHostStall,
    // Sets the gain to 1 when the value is an open file descriptor in the host, else to 0.
    testHostCheckFile,
};

inline constexpr const char* testHostHeartbeatFile = "heartbeat";

// Other modes of the executable, selected by the first argument.
// Writes the arguments that follow the file name to that file, one per line.
inline constexpr const char* testHostWriteArguments = "--write-arguments";
// Acts as an engine in the given directory: starts a host, hangs it and then waits forever.
inline constexpr const char* testHostRunEngine = "--run-engine";

} // namespace sessionflow::test
