#pragma once

#include "model/project.hpp"

#include <chrono>
#include <string>

namespace sessionflow::test
{

inline constexpr std::chrono::milliseconds autosaveWriterInterval{50};
inline constexpr std::chrono::milliseconds autosaveWriterEditPeriod{2};

// The writer's edit number edit adds one track named after it, so a recovered version tells
// which edit it holds.
inline Project autosaveWriterEdit(const Project& project, int edit)
{
    return addTrack(project, {.name = "Edit " + std::to_string(edit)});
}

inline Project autosaveWriterVersion(int edit)
{
    Project project;
    for (int done = 1; done <= edit; ++done)
    {
        project = autosaveWriterEdit(project, done);
    }
    return project;
}

} // namespace sessionflow::test
