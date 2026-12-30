#pragma once

#include "profile_pack.h"

#include <filesystem>
#include <iosfwd>
#include <memory>
#include <string_view>

namespace fast_chunk {

struct WorldSettingsOverrides;

// The tables are either a pack or a directory of generated tables. Returns null for an unknown pair of releases.
std::shared_ptr<const ConversionProfile> findBedrockProfile(const std::filesystem::path& profiles,
    const std::filesystem::path& input, std::string_view format);

bool writeDesktopBedrockWorld(const std::filesystem::path& profiles, const std::filesystem::path& input,
    std::string_view format, const std::filesystem::path& output, std::string_view options, std::ostream& report);

void writeBedrockTerrainDatabase(const std::filesystem::path& input, const std::shared_ptr<const ConversionProfile>& profile,
                                 const std::filesystem::path& database);

void writeBedrockWorld(const std::filesystem::path& input, const std::shared_ptr<const ConversionProfile>& profile,
                       const std::filesystem::path& output,
                       const WorldSettingsOverrides* overrides = nullptr);

} // namespace fast_chunk
