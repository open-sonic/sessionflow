#pragma once

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace sessionflow::test
{

// Writes a 32-bit float WAV file from interleaved samples.
inline void writeFloatWav(const std::filesystem::path& path, std::uint16_t channels,
                          const std::vector<float>& interleaved, std::uint32_t sampleRate = 48000)
{
    std::string bytes = "RIFF";
    const auto append = [&bytes](auto value) { bytes.append(reinterpret_cast<const char*>(&value), sizeof(value)); };
    const auto dataSize = static_cast<std::uint32_t>(interleaved.size() * sizeof(float));
    append(std::uint32_t{36} + dataSize);
    bytes += "WAVEfmt ";
    append(std::uint32_t{16});
    append(std::uint16_t{3});
    append(channels);
    append(sampleRate);
    append(sampleRate * channels * 4);
    append(static_cast<std::uint16_t>(channels * 4));
    append(std::uint16_t{32});
    bytes += "data";
    append(dataSize);
    for (const float sample : interleaved)
    {
        append(sample);
    }
    std::ofstream(path, std::ios::binary).write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

} // namespace sessionflow::test
