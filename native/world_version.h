#pragma once

#include <cstdint>
#include <filesystem>
#include <iosfwd>
#include <optional>
#include <string>

namespace fast_chunk {

// Returns false for a level.dat whose format could not be detected.
bool detectWorldVersion(const std::filesystem::path& level, std::ostream& output);
bool isKnownJavaDataVersion(std::int32_t dataVersion);
std::optional<std::string> detectJavaRelease(const std::filesystem::path& level);

}
