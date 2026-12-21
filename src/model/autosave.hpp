#pragma once

#include "model/project.hpp"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <thread>

namespace sessionflow
{

// Where the autosave of projectFile lives: next to it, so relative audio paths stay valid.
// An untitled project needs a projectFile too, for example one in the app's data folder.
std::filesystem::path autosavePath(const std::filesystem::path& projectFile);

// The work an earlier session of projectFile left unsaved, if it ended without closing its
// Autosave, as after a crash. Throws ProjectFileError if the autosave can't be read.
std::optional<Project> findRecovery(const std::filesystem::path& projectFile);

// Deletes what findRecovery() would return, for when the user declines to restore it.
void discardRecovery(const std::filesystem::path& projectFile);

// Saves the latest project version in the background while a project is open.
//
// An autosave file exists only while there are unsaved edits. It is deleted when the user
// saves and when the Autosave closes, so one left behind means the session crashed. A crash
// loses at most the edits of one interval plus the time a save takes.
//
// Control thread only. Saving runs on a worker thread and never blocks update().
class Autosave
{
  public:
    // Removes temporary files an earlier crash during an autosave left behind. Keeps an
    // existing autosave, so call findRecovery() first.
    Autosave(std::filesystem::path projectFile, std::chrono::milliseconds interval);

    // A clean close: stops the worker and deletes the autosave. The caller has already saved
    // or discarded the edits.
    ~Autosave();

    Autosave(const Autosave&) = delete;
    Autosave& operator=(const Autosave&) = delete;

    // The current version, after every edit. The worker saves the newest one each interval.
    void update(const Project& project);

    // The user saved the last version passed to update() to the project file, so there is
    // nothing to recover. Waits for an autosave in progress to finish.
    void saved();

  private:
    void run();

    const std::filesystem::path m_autosave;
    const std::chrono::milliseconds m_interval;

    // Held while the worker writes, so saved() can't delete the file mid-write.
    std::mutex m_fileMutex;

    // Guards everything below.
    std::mutex m_stateMutex;
    std::condition_variable m_wake;
    bool m_isStopping = false;
    std::optional<Project> m_latest;
    std::uint64_t m_latestGeneration = 0;
    std::uint64_t m_writtenGeneration = 0; // in the autosave file
    std::uint64_t m_savedGeneration = 0;   // in the project file

    std::thread m_worker;
};

} // namespace sessionflow
