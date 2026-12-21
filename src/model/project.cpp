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
    std::unordered_map<TrackId, const Track*> tracks;
    for (const Track& track : project.tracks)
    {
        tracks.emplace(track.id, &track);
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
        const auto track = tracks.find(current);
        if (track == tracks.end())
        {
            continue;
        }
        const TrackMixer& mixer = track->second->mixer;
        auto visit = [&](TrackId next)
        {
            if (visited.insert(next).second)
            {
                pending.push_back(next);
            }
        };
        if (mixer.output)
        {
            visit(*mixer.output);
        }
        for (const Send& send : mixer.sends)
        {
            visit(send.target);
        }
    }
    return false;
}

} // namespace sessionflow
