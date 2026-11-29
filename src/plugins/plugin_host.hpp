#pragma once

#include "engine/processor.hpp"

#include <cstdint>
#include <functional>
#include <string>

namespace sessionflow
{

// Called on the host's processing thread, before the block it applies to.
using HostParameterHandler = std::function<void(std::uint32_t id, float value)>;

// Makes a crash end the process instead of leaving it waiting on a system error dialog. Call it
// first in a host's main(), before plugin code is loaded.
void disableCrashDialogs() noexcept;

// The loop inside a plugin host process. Connects to the engine that started this process,
// then prepares and runs processor for every request until the engine shuts the connection
// down. Returns the process exit code. The process ends with the engine, even while plugin code
// hangs.
int runPluginHost(const std::string& connection, Processor& processor, const HostParameterHandler& onParameter);

} // namespace sessionflow
