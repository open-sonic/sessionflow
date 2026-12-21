#pragma once

#include <filesystem>
#include <string>

namespace sessionflow
{

// Paths are stored as UTF-8 in std::string. Constructing a path from std::string directly
// would read it in the Windows code page instead.

inline std::string toUtf8(const std::filesystem::path& path)
{
    const std::u8string utf8 = path.u8string();
    return {reinterpret_cast<const char*>(utf8.data()), utf8.size()};
}

inline std::filesystem::path fromUtf8(const std::string& text)
{
    return std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(text.data()), text.size()));
}

} // namespace sessionflow
