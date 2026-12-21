#pragma once

#include "core/realtime.hpp"
#include "core/time.hpp"
#include "engine/time_map.hpp"
#include "model/project.hpp"

#include <span>
#include <vector>

namespace sessionflow
{

// An automation lane on the sample timeline, for the audio thread to read sample by sample.
// Built off the audio thread, then read-only.
//
// Points are placed through the time map once, on the sample where anything else at their
// tick plays too. Between two points the value moves with time, so across a tempo change
// inside a segment it follows the clock rather than the beats.
class AutomationCurve
{
  public:
    // No points: isEmpty().
    AutomationCurve() = default;

    // The lane's points must be sorted by position.
    AutomationCurve(const AutomationLane& lane, const TimeMap& timeMap);

    bool isEmpty() const noexcept
    {
        return m_points.empty();
    }

    // Normalized values for consecutive timeline samples from start on, one per element.
    // Before the first point the curve holds the first value, after the last the last.
    void fill(SampleCount start, std::span<float> values) const noexcept SESSIONFLOW_NONBLOCKING;

  private:
    struct Point
    {
        double sample = 0.0;
        double value = 0.0;
        double curve = 0.0;
    };

    std::vector<Point> m_points;
};

} // namespace sessionflow
