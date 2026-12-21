#include "model/audio_files.hpp"

#include "core/utf8_path.hpp"

#include <algorithm>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <system_error>
#include <variant>

namespace sessionflow
{

namespace
{

// The project with every audio clip's file passed through change, which returns the new file
// or nothing to keep it. Tracks without a change stay shared with project.
template <typename Change> Project withAudioFiles(const Project& project, Change change)
{
    Project result = project;
    for (std::size_t trackIndex = 0; trackIndex < project.tracks.size(); ++trackIndex)
    {
        Track track = project.tracks[trackIndex];
        bool isChanged = false;
        for (std::size_t clipIndex = 0; clipIndex < track.clips.size(); ++clipIndex)
        {
            const auto* audio = std::get_if<AudioClip>(&track.clips[clipIndex]);
            if (audio == nullptr)
            {
                continue;
            }
            const std::optional<std::filesystem::path> file = change(fromUtf8(audio->filePath));
            if (!file)
            {
                continue;
            }
            AudioClip clip = *audio;
            clip.filePath = toUtf8(*file);
            track.clips = track.clips.set(clipIndex, clip);
            isChanged = true;
        }
        if (isChanged)
        {
            result.tracks = result.tracks.set(trackIndex, track);
        }
    }
    return result;
}

std::vector<std::filesystem::path> audioFiles(const Project& project)
{
    std::vector<std::filesystem::path> files;
    std::set<std::filesystem::path> seen;
    for (const Track& track : project.tracks)
    {
        for (const Clip& clip : track.clips)
        {
            if (const auto* audio = std::get_if<AudioClip>(&clip))
            {
                std::filesystem::path file = fromUtf8(audio->filePath);
                if (seen.insert(file).second)
                {
                    files.push_back(std::move(file));
                }
            }
        }
    }
    return files;
}

bool isPresent(const std::filesystem::path& file)
{
    std::error_code error;
    return std::filesystem::is_regular_file(file, error);
}

// How many parent folders, counted from the file up, have the same name in both paths.
int matchingFolders(const std::filesystem::path& missing, const std::filesystem::path& candidate)
{
    std::filesystem::path left = missing.parent_path();
    std::filesystem::path right = candidate.parent_path();
    int count = 0;
    while (left.has_filename() && right.has_filename() && left.filename() == right.filename())
    {
        ++count;
        left = left.parent_path();
        right = right.parent_path();
    }
    return count;
}

bool isInside(const std::filesystem::path& file, const std::filesystem::path& directory)
{
    const std::filesystem::path relative = file.lexically_normal().lexically_relative(directory);
    return !relative.empty() && *relative.begin() != "..";
}

std::filesystem::path unusedName(const std::filesystem::path& folder, const std::filesystem::path& name)
{
    std::filesystem::path target = folder / name;
    for (int number = 2; std::filesystem::exists(target); ++number)
    {
        std::filesystem::path numbered = name.stem();
        numbered += " " + std::to_string(number);
        numbered += name.extension();
        target = folder / numbered;
    }
    return target;
}

} // namespace

std::vector<std::filesystem::path> missingAudioFiles(const Project& project)
{
    std::vector<std::filesystem::path> missing = audioFiles(project);
    std::erase_if(missing, isPresent);
    return missing;
}

Project replaceAudioFile(const Project& project, const std::filesystem::path& from, const std::filesystem::path& to)
{
    return withAudioFiles(project,
                          [&](const std::filesystem::path& file) -> std::optional<std::filesystem::path>
                          {
                              if (file != from)
                              {
                                  return std::nullopt;
                              }
                              return to;
                          });
}

RelinkResult relinkMissingAudio(const Project& project, const std::filesystem::path& searchFolder)
{
    const std::vector<std::filesystem::path> missing = missingAudioFiles(project);
    std::map<std::filesystem::path, std::vector<std::filesystem::path>> candidates;
    for (const std::filesystem::path& file : missing)
    {
        candidates.try_emplace(file.filename());
    }

    // One walk for all missing files. Throws if searchFolder can't be read at all.
    for (const std::filesystem::directory_entry& entry : std::filesystem::recursive_directory_iterator(
             searchFolder, std::filesystem::directory_options::skip_permission_denied))
    {
        std::error_code error;
        if (!entry.is_regular_file(error))
        {
            continue;
        }
        const auto match = candidates.find(entry.path().filename());
        if (match != candidates.end())
        {
            match->second.push_back(entry.path());
        }
    }

    std::map<std::filesystem::path, std::filesystem::path> found;
    RelinkResult result;
    for (const std::filesystem::path& file : missing)
    {
        std::vector<std::filesystem::path>& matches = candidates.at(file.filename());
        if (matches.empty())
        {
            result.stillMissing.push_back(file);
            continue;
        }
        std::ranges::sort(matches);
        found[file] = *std::ranges::max_element(matches, {}, [&](const std::filesystem::path& match)
                                                { return matchingFolders(file, match); });
    }

    result.project = withAudioFiles(project,
                                    [&](const std::filesystem::path& file) -> std::optional<std::filesystem::path>
                                    {
                                        const auto match = found.find(file);
                                        if (match == found.end())
                                        {
                                            return std::nullopt;
                                        }
                                        return match->second;
                                    });
    return result;
}

CollectResult collectAudioFiles(const Project& project, const std::filesystem::path& projectDirectory)
{
    const std::filesystem::path directory = std::filesystem::absolute(projectDirectory).lexically_normal();
    const std::filesystem::path folder = directory / collectedAudioFolder;

    CollectResult result;
    std::map<std::filesystem::path, std::filesystem::path> copies;
    for (const std::filesystem::path& file : audioFiles(project))
    {
        if (isInside(file, directory))
        {
            continue;
        }
        if (!isPresent(file))
        {
            result.missing.push_back(file);
            continue;
        }
        std::filesystem::create_directories(folder);
        const std::filesystem::path copy = unusedName(folder, file.filename());
        std::filesystem::copy_file(file, copy);
        copies[file] = copy;
    }

    result.project = withAudioFiles(project,
                                    [&](const std::filesystem::path& file) -> std::optional<std::filesystem::path>
                                    {
                                        const auto copy = copies.find(file);
                                        if (copy == copies.end())
                                        {
                                            return std::nullopt;
                                        }
                                        return copy->second;
                                    });
    return result;
}

} // namespace sessionflow
