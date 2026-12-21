#pragma once

#include "model/project.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace sessionflow
{

// Identifies one continuous gesture, such as dragging a fader, so its commits merge into one
// undo step. Any value other than noGesture works, for example the address of the control.
using GestureId = std::uintptr_t;
inline constexpr GestureId noGesture = 0;

// Undo history of project versions. An edit command is a function that takes a Project and
// returns the next one, like addTrack(). The caller commits the result here. Versions share
// everything they don't change, so a step costs only what the edit touched, and undo and
// redo just move between stored versions.
//
// Control thread only. Publish current() to the audio thread after each change.
class History
{
  public:
    explicit History(Project initial = {});

    const Project& current() const noexcept
    {
        return m_steps[m_position].project;
    }

    // Makes next the current version and drops everything that could be redone. label names
    // the step for the Edit menu, for example "Move Clip". Commits with the same gesture
    // replace each other's version, so the whole gesture undoes in one step back to where it
    // started. undo(), redo(), endGesture() or a commit with another gesture ends it.
    void commit(Project next, std::string label, GestureId gesture = noGesture);

    // Call when the gesture ends, for example on mouse up, so the next drag of the same
    // control becomes its own step.
    void endGesture() noexcept;

    bool canUndo() const noexcept;
    bool canRedo() const noexcept;

    // Labels of the steps undo() and redo() would move across. Empty when there is none.
    const std::string& undoLabel() const noexcept;
    const std::string& redoLabel() const noexcept;

    // Each returns false and changes nothing when there is no step to move across.
    bool undo() noexcept;
    bool redo() noexcept;

  private:
    struct Step
    {
        Project project;
        std::string label; // of the edit that produced project
    };

    std::vector<Step> m_steps;
    std::size_t m_position = 0;
    GestureId m_openGesture = noGesture;
};

} // namespace sessionflow
