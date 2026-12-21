#pragma once

#include "model/project.hpp"

#include <filesystem>
#include <vector>

namespace sessionflow
{

// Blocking file I/O, never on the audio thread. Each function that changes the project
// returns a new version and shares every track it didn't touch.

// Where collectAudioFiles() puts copies, inside the project directory.
inline constexpr const char* collectedAudioFolder = "Audio";

// Audio files the clips refer to that don't exist, each once, in the order the clips use them.
std::vector<std::filesystem::path> missingAudioFiles(const Project& project);

// Points every audio clip that plays from at to instead.
Project replaceAudioFile(const Project& project, const std::filesystem::path& from, const std::filesystem::path& to);

struct RelinkResult
{
    Project project;
    std::vector<std::filesystem::path> stillMissing; // found nowhere under the search folder
};

// Looks for every missing audio file under searchFolder, by file name. Of several files with
// the name, takes the one whose parent folders match the missing path's for the most levels,
// so ".../Drums/kick.wav" wins over ".../Toms/kick.wav", then the first in path order.
RelinkResult relinkMissingAudio(const Project& project, const std::filesystem::path& searchFolder);

struct CollectResult
{
    Project project;
    std::vector<std::filesystem::path> missing; // not copied, the clips still point there
};

// Copies every audio file outside projectDirectory into its collectedAudioFolder and points
// the clips at the copies, so the project folder holds everything it plays. A file used by
// several clips is copied once. A name already taken gets a number, "kick 2.wav". Throws
// std::filesystem::filesystem_error when a copy fails; files copied before stay.
CollectResult collectAudioFiles(const Project& project, const std::filesystem::path& projectDirectory);

} // namespace sessionflow
