#pragma once

#include "core/realtime.hpp"
#include "core/spsc_queue.hpp"

#include <cassert>
#include <cstddef>
#include <memory>
#include <optional>
#include <utility>

namespace sessionflow
{

// Hands versions of T, such as project snapshots or compiled audio graphs, from the control
// thread to the audio thread without locks. Use const T for versions the audio thread only
// reads. Every version the audio thread stops using goes back to the control thread, because
// freeing it on the audio thread would block. The control thread frees it in collect().
template <typename T> class SnapshotHandoff
{
  public:
    explicit SnapshotHandoff(T initial = {}) : m_current(new T(std::move(initial)))
    {
    }

    // Control thread, after the audio thread has stopped calling acquire().
    ~SnapshotHandoff()
    {
        // Versions still queued never reached the audio thread, so they are ours to free.
        while (const std::optional<T*> version = m_published.tryPop())
        {
            delete *version;
        }
        collect();
        delete m_current;
    }

    SnapshotHandoff(const SnapshotHandoff&) = delete;
    SnapshotHandoff& operator=(const SnapshotHandoff&) = delete;

    // Control thread. Sends a version to the audio thread. While the audio thread is not
    // taking versions, holds back only the newest and sends it from a later publish() or
    // collect(), so the audio thread always ends up on the last published version.
    void publish(T version)
    {
        m_heldBack = std::make_unique<T>(std::move(version));
        collect();
    }

    // Control thread, regularly, for example once per UI frame. Frees the versions the audio
    // thread no longer uses and sends a held-back version.
    void collect()
    {
        while (const std::optional<T*> version = m_retired.tryPop())
        {
            delete *version;
            --m_versionsWithAudio;
        }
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

    // Audio thread, at the start of each block. Switches to the newest published version and
    // returns it. The reference stays valid until the next call.
    T& acquire() noexcept SESSIONFLOW_NONBLOCKING
    {
        while (const std::optional<T*> next = m_published.tryPop())
        {
            // Cannot fail: the queue never holds more than m_versionsWithAudio - 1 versions.
            [[maybe_unused]] const bool isRetired = m_retired.tryPush(m_current);
            assert(isRetired);
            m_current = *next;
        }
        return *m_current;
    }

  private:
    // Every version sent replaces one, so keeping no more versions with the audio thread than
    // this guarantees it can always hand the replaced one back without blocking or freeing.
    static constexpr std::size_t s_capacity = 32;

    // Shared between the threads.
    SpscQueue<T*, s_capacity> m_published;
    SpscQueue<T*, s_capacity> m_retired;

    // Audio thread.
    T* m_current;

    // Control thread.
    std::unique_ptr<T> m_heldBack;
    std::size_t m_versionsWithAudio = 1; // m_current plus both queues
};

} // namespace sessionflow
