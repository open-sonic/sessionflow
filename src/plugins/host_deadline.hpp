#pragma once

#include <atomic>
#include <chrono>

namespace sessionflow
{

// The point in time until which hosted processors may wait for their hosts in one audio
// callback. All processors of the callback share it, so several hosts that miss at once still
// cost one budget together. Without a deadline set, each processor only has its own limit.
class HostDeadline
{
  public:
    using Clock = std::chrono::steady_clock;

    // Call at the start of every audio callback.
    void set(Clock::time_point deadline) noexcept
    {
        m_deadline.store(deadline.time_since_epoch().count(), std::memory_order_relaxed);
    }

    Clock::time_point get() const noexcept
    {
        return Clock::time_point(Clock::duration(m_deadline.load(std::memory_order_relaxed)));
    }

  private:
    static_assert(std::atomic<Clock::rep>::is_always_lock_free);

    std::atomic<Clock::rep> m_deadline{Clock::time_point::max().time_since_epoch().count()};
};

} // namespace sessionflow
