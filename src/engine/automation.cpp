#include "engine/automation.hpp"

#include <algorithm>
#include <cmath>

namespace sessionflow
{

namespace
{

// How far a curve of 1 bends: at the middle of the way, the value has covered about 5 %.
constexpr double s_maxBend = 6.0;

// Maps progress through a segment, 0 to 1, onto the share of the value change made by then.
double bent(double progress, double curve) noexcept
{
    const double bend = curve * s_maxBend;
    if (bend == 0.0)
    {
        return progress;
    }
    return std::expm1(bend * progress) / std::expm1(bend);
}

} // namespace

AutomationCurve::AutomationCurve(const AutomationLane& lane, const TimeMap& timeMap)
{
    m_points.reserve(lane.points.size());
    for (const AutomationPoint& point : lane.points)
    {
        m_points.push_back({
            .sample = static_cast<double>(timeMap.sampleAt(point.position)),
            .value = point.value,
            .curve = point.curve,
        });
    }
}

void AutomationCurve::fill(SampleCount start, std::span<float> values) const noexcept SESSIONFLOW_NONBLOCKING
{
    if (m_points.empty())
    {
        return;
    }
    // The first point after the sample, so a step of two points at one position takes the
    // second value from that position on.
    auto next = std::upper_bound(m_points.begin(), m_points.end(), static_cast<double>(start),
                                 [](double sample, const Point& point) { return sample < point.sample; });
    for (std::size_t frame = 0; frame < values.size(); ++frame)
    {
        const auto sample = static_cast<double>(start + static_cast<SampleCount>(frame));
        while (next != m_points.end() && next->sample <= sample)
        {
            ++next;
        }
        if (next == m_points.begin())
        {
            values[frame] = static_cast<float>(next->value);
            continue;
        }
        const Point& from = *(next - 1);
        if (next == m_points.end())
        {
            values[frame] = static_cast<float>(from.value);
            continue;
        }
        const double progress = (sample - from.sample) / (next->sample - from.sample);
        values[frame] = static_cast<float>(from.value + (next->value - from.value) * bent(progress, from.curve));
    }
}

} // namespace sessionflow
