#pragma once

#include <cstdint>
#include <filesystem>
#include <iosfwd>
#include <optional>
#include <string>

namespace fast_chunk {

// Returns false for a level.dat whose format could not be detected.
bool detectWorldVersion(const std::filesystem::path& level, std::ostream& output);
struct JavaRelease {
    std::int32_t dataVersion = 0;
    std::string name;
};

// The newest supported release up to a DataVersion, which may belong to a snapshot.
JavaRelease nearestJavaRelease(std::int32_t dataVersion);
bool isKnownJavaDataVersion(std::int32_t dataVersion);
std::optional<JavaRelease> detectJavaVersion(const std::filesystem::path& level);

}
