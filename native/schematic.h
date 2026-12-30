#pragma once

#include <cstdint>
#include <filesystem>

namespace fast_chunk {

// The tallest build that fits worlds from before Java 1.18 and Bedrock 1.18.
constexpr std::int32_t classicWorldHeight = 256;

bool isSchematic(const std::filesystem::path& input);

// Unpack a Sponge .schem or MCEdit .schematic file into a Java world of the release it was saved with.
// Memory use follows the detail of the build instead of its volume. Returns the height of the build in blocks.
std::int32_t writeSchematicWorld(const std::filesystem::path& schematic, const std::filesystem::path& world);

} // namespace fast_chunk
