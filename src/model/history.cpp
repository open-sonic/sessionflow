#include "model/history.hpp"

#include <utility>

namespace sessionflow
{

namespace
{

const std::string s_noLabel;

} // namespace

History::History(Project initial)
{
    m_steps.push_back({.project = std::move(initial), .label = {}});
}

void History::commit(Project next, std::string label, GestureId gesture)
{
    m_steps.resize(m_position + 1);

    if (gesture != noGesture && gesture == m_openGesture)
    {
        m_steps[m_position] = {.project = std::move(next), .label = std::move(label)};
        return;
    }

    m_steps.push_back({.project = std::move(next), .label = std::move(label)});
    ++m_position;
    m_openGesture = gesture;
}

void History::endGesture() noexcept
{
    m_openGesture = noGesture;
}

bool History::canUndo() const noexcept
{
    return m_position > 0;
}

bool History::canRedo() const noexcept
{
    return m_position + 1 < m_steps.size();
}

const std::string& History::undoLabel() const noexcept
{
    return canUndo() ? m_steps[m_position].label : s_noLabel;
}

const std::string& History::redoLabel() const noexcept
{
    return canRedo() ? m_steps[m_position + 1].label : s_noLabel;
}

bool History::undo() noexcept
{
    m_openGesture = noGesture;
    if (!canUndo())
    {
        return false;
    }
    --m_position;
    return true;
}

bool History::redo() noexcept
{
    m_openGesture = noGesture;
    if (!canRedo())
    {
        return false;
    }
    ++m_position;
    return true;
}

} // namespace sessionflow
