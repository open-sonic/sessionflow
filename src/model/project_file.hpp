#pragma once

#include "model/project.hpp"

#include <filesystem>
#include <stdexcept>
#include <string>
#include <string_view>

namespace sessionflow
{

// Version of the project file format this build writes. It refuses files with a higher version.
// When the format changes, raise it and migrate older files on load.
inline constexpr int projectFileVersion = 1;

// A project file that can't be read, parsed or written. what() says which and why.
class ProjectFileError : public std::runtime_error
{
  public:
    using std::runtime_error::runtime_error;
};

// The project as JSON. Audio clips hold absolute paths in memory. In the file they are
// relative to projectDirectory with forward slashes, so a project folder can move or change
// platform with its audio. A path on another drive stays absolute.
std::string serializeProject(const Project& project, const std::filesystem::path& projectDirectory);

// Reads what serializeProject() writes. Relative audio paths resolve against projectDirectory.
// Throws ProjectFileError for malformed JSON, a newer format and values the model can't hold,
// naming the field, for example "tracks[1].clips[0].notes[3].pitch must be 0 to 127, got 300".
Project parseProject(std::string_view json, const std::filesystem::path& projectDirectory);

// Blocking file I/O, never on the audio thread. Saving writes a temporary file next to file,
// flushes it to disk and renames it over file, so a crash or power loss leaves either the old
// or the new project, never a mix. Both throw ProjectFileError.
void saveProject(const std::filesystem::path& file, const Project& project);
Project loadProject(const std::filesystem::path& file);

} // namespace sessionflow
