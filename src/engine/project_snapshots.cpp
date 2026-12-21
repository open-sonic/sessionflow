#include "engine/project_snapshots.hpp"

#include <cassert>
#include <optional>
#include <utility>

namespace sessionflow
{

ProjectSnapshots::ProjectSnapshots(Project initial) : m_current(new Project(std::move(initial)))
{
}

ProjectSnapshots::~ProjectSnapshots()
{
    // Versions still queued never reached the audio thread, so they are ours to free.
    while (const std::optional<const Project*> project = m_published.tryPop())
    {
        delete *project;
    }
    collect();
    delete m_current;
}

void ProjectSnapshots::publish(const Project& project)
{
    m_heldBack = std::make_unique<const Project>(project);
    collect();
}

void ProjectSnapshots::collect()
{
    while (const std::optional<const Project*> project = m_retired.tryPop())
    {
        delete *project;
        --m_versionsWithAudio;
    }
    sendHeldBack();
}

void ProjectSnapshots::sendHeldBack()
{
    if (m_heldBack == nullptr || m_versionsWithAudio == s_capacity)
    {
        return;
    }
    // Cannot fail: the queue never holds more than m_versionsWithAudio - 1 versions.
    [[maybe_unused]] const bool isSent = m_published.tryPush(m_heldBack.get());
    assert(isSent);
    m_heldBack.release();
    ++m_versionsWithAudio;
}

const Project& ProjectSnapshots::acquire() noexcept SESSIONFLOW_NONBLOCKING
{
    while (const std::optional<const Project*> next = m_published.tryPop())
    {
        // Cannot fail: the queue never holds more than m_versionsWithAudio - 1 versions.
        [[maybe_unused]] const bool isRetired = m_retired.tryPush(m_current);
        assert(isRetired);
        m_current = *next;
    }
    return *m_current;
}

} // namespace sessionflow
