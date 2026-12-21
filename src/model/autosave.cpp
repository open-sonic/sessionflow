#include "model/autosave.hpp"

#include "core/utf8_path.hpp"
#include "model/project_file.hpp"

#include <spdlog/spdlog.h>

#include <string>
#include <system_error>
#include <utility>

namespace sessionflow
{

namespace
{

void removeAutosave(const std::filesystem::path& autosave)
{
    std::error_code error;
    std::filesystem::remove(autosave, error);
    if (error)
    {
        spdlog::warn("autosave: cannot delete {}: {}", toUtf8(autosave), error.message());
    }
}

// saveProject() names its temporary file after the target, so these are what a crash
// during an autosave leaves behind.
void removeTemporaryFiles(const std::filesystem::path& autosave)
{
    const std::string prefix = toUtf8(autosave.filename()) + ".";
    std::error_code error;
    for (std::filesystem::directory_iterator entry(autosave.parent_path(), error), end; !error && entry != end;
         entry.increment(error))
    {
        const std::string name = toUtf8(entry->path().filename());
        if (name.starts_with(prefix) && name.ends_with(".tmp"))
        {
            std::error_code ignored;
            std::filesystem::remove(entry->path(), ignored);
        }
    }
}

} // namespace

std::filesystem::path autosavePath(const std::filesystem::path& projectFile)
{
    std::filesystem::path path = std::filesystem::absolute(projectFile);
    path += ".autosave";
    return path;
}

std::optional<Project> findRecovery(const std::filesystem::path& projectFile)
{
    const std::filesystem::path autosave = autosavePath(projectFile);
    if (!std::filesystem::exists(autosave))
    {
        return std::nullopt;
    }
    return loadProject(autosave);
}

void discardRecovery(const std::filesystem::path& projectFile)
{
    removeAutosave(autosavePath(projectFile));
}

Autosave::Autosave(std::filesystem::path projectFile, std::chrono::milliseconds interval)
    : m_autosave(autosavePath(projectFile)), m_interval(interval)
{
    removeTemporaryFiles(m_autosave);
    m_worker = std::thread([this] { run(); });
}

Autosave::~Autosave()
{
    {
        const std::lock_guard state(m_stateMutex);
        m_isStopping = true;
    }
    m_wake.notify_one();
    m_worker.join();
    removeAutosave(m_autosave);
}

void Autosave::update(const Project& project)
{
    {
        const std::lock_guard state(m_stateMutex);
        m_latest = project;
        ++m_latestGeneration;
    }
}

void Autosave::saved()
{
    const std::lock_guard file(m_fileMutex);
    {
        const std::lock_guard state(m_stateMutex);
        m_savedGeneration = m_latestGeneration;
        m_writtenGeneration = m_latestGeneration;
    }
    removeAutosave(m_autosave);
}

void Autosave::run()
{
    std::unique_lock state(m_stateMutex);
    while (!m_wake.wait_for(state, m_interval, [this] { return m_isStopping; }))
    {
        state.unlock();
        {
            // File before state, the same order as saved().
            const std::lock_guard file(m_fileMutex);
            std::optional<Project> unsaved;
            std::uint64_t generation = 0;
            {
                const std::lock_guard latest(m_stateMutex);
                if (m_latestGeneration != m_writtenGeneration && m_latestGeneration != m_savedGeneration)
                {
                    unsaved = m_latest;
                    generation = m_latestGeneration;
                }
            }
            if (unsaved)
            {
                try
                {
                    saveProject(m_autosave, *unsaved);
                    const std::lock_guard written(m_stateMutex);
                    m_writtenGeneration = generation;
                }
                catch (const ProjectFileError& error)
                {
                    // Tried again next interval. The previous autosave stays intact.
                    spdlog::warn("autosave: {}", error.what());
                }
            }
        }
        state.lock();
    }
}

} // namespace sessionflow
