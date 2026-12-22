#include "model/project.hpp"

#include <algorithm>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace sessionflow
{

Project addTrack(const Project& project, Track track)
{
    TrackId highest = 0;
    for (const Track& existing : project.tracks)
    {
        highest = std::max(highest, existing.id);
    }
    track.id = highest + 1;

    Project result = project;
    result.tracks = std::move(result.tracks).push_back(std::move(track));
    return result;
}

std::string sendParameter(TrackId target)
{
    return "send/" + std::to_string(target);
}

const Track* findTrack(const Project& project, TrackId id)
{
    for (const Track& track : project.tracks)
    {
        if (track.id == id)
        {
            return &track;
        }
    }
    return nullptr;
}

bool feeds(const Project& project, TrackId from, TrackId to)
{
    std::unordered_map<TrackId, std::vector<TrackId>> destinations;
    for (const Track& track : project.tracks)
    {
        std::vector<TrackId>& next = destinations[track.id];
        if (track.mixer.output)
        {
            next.push_back(*track.mixer.output);
        }
        for (const Send& send : track.mixer.sends)
        {
            next.push_back(send.target);
        }
        if (track.mixer.sidechain)
        {
            destinations[*track.mixer.sidechain].push_back(track.id);
        }
    }

    std::vector<TrackId> pending{from};
    std::unordered_set<TrackId> visited{from};
    while (!pending.empty())
    {
        const TrackId current = pending.back();
        pending.pop_back();
        if (current == to)
        {
            return true;
        }
        const auto next = destinations.find(current);
        if (next == destinations.end())
        {
            continue;
        }
        for (const TrackId destination : next->second)
        {
            if (visited.insert(destination).second)
            {
                pending.push_back(destination);
            }
        }
    }
    return false;
}

} // namespace sessionflow
