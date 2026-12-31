#pragma once

#include "bedrock_level.h"

#include <cstdint>
#include <filesystem>
#include <iosfwd>
#include <utility>
#include <vector>

namespace fast_chunk {

// The dimensions which a Java world holds, with the vanilla ones first.
std::vector<Dimension> worldDimensions(const std::filesystem::path& world);
std::vector<std::pair<std::int32_t, std::int32_t>> regionFiles(const Dimension& dimension, bool entities);

// Draw one PNG per region of a Java world, and list the drawn chunks in map.bin. Reports the percentage of regions.
void writeWorldPreview(const std::filesystem::path& world, const std::filesystem::path& output, std::ostream& progress);

// Write data.json with the settings and dimensions of a Java world for the desktop app.
void writeWorldSettings(const std::filesystem::path& world, const std::filesystem::path& output);

} // namespace fast_chunk
