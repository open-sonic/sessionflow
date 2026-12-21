#pragma once

#include "core/realtime.hpp"
#include "core/spsc_queue.hpp"
#include "model/project.hpp"

#include <cstddef>
#include <memory>

namespace sessionflow
{

// Hands project versions from the control thread to the audio thread without locks. The
// audio thread only reads versions and hands every one it stops using back, because freeing
// the nodes a version alone holds would block. The control thread frees them in collect().
class ProjectSnapshots
{
  public:
    explicit ProjectSnapshots(Project initial = {});
    // Control thread, after the audio thread has stopped calling acquire().
    ~ProjectSnapshots();

    ProjectSnapshots(const ProjectSnapshots&) = delete;
    ProjectSnapshots& operator=(const ProjectSnapshots&) = delete;

    // Control thread. Sends a version to the audio thread. While the audio thread is not
    // taking versions, holds back only the newest and sends it from a later publish() or
    // collect(), so the audio thread always ends up on the last published version.
    void publish(const Project& project);

    // Control thread, regularly, for example once per UI frame. Frees the versions the audio
    // thread no longer uses and sends a held-back version.
    void collect();

    // Audio thread, at the start of each block. Switches to the newest published version and
    // returns it. The reference stays valid until the next call.
    const Project& acquire() noexcept SESSIONFLOW_NONBLOCKING;

  private:
    // Every version sent replaces one, so keeping no more versions with the audio thread than
    // this guarantees it can always hand the replaced one back without blocking or freeing.
    static constexpr std::size_t s_capacity = 32;

    void sendHeldBack();

    // Shared between the threads.
    SpscQueue<const Project*, s_capacity> m_published;
    SpscQueue<const Project*, s_capacity> m_retired;

    // Audio thread.
    const Project* m_current;

    // Control thread.
    std::unique_ptr<const Project> m_heldBack;
    std::size_t m_versionsWithAudio = 1; // m_current plus both queues
};

} // namespace sessionflow
