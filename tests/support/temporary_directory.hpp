#pragma once

#include <filesystem>
#include <random>
#include <string>
#include <system_error>

namespace sessionflow::test
{

// An empty directory under the system temp directory, removed with everything in it.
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
    static std::string uniqueName()
    {
        std::random_device random;
        return "sf-test-" + std::to_string(random()) + "-" + std::to_string(random());
    }

    std::filesystem::path m_path;
};

} // namespace sessionflow::test
