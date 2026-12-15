#pragma once

#include <filesystem>
#include <iosfwd>
#include <optional>
#include <string_view>

namespace fast_chunk {

struct WorldSettingsOverrides;

std::optional<std::filesystem::path> findBedrockProfile(const std::filesystem::path& profiles,
    const std::filesystem::path& input, std::string_view format);

bool writeDesktopBedrockWorld(const std::filesystem::path& profiles, const std::filesystem::path& input,
    std::string_view format, const std::filesystem::path& output, std::string_view options, std::ostream& report);

void writeBedrockTerrainDatabase(const std::filesystem::path& input, const std::filesystem::path& mappings,
                                 const std::filesystem::path& database);

void writeBedrockWorld(const std::filesystem::path& input, const std::filesystem::path& mappings,
                       const std::filesystem::path& levelRules, const std::filesystem::path& output,
                       const WorldSettingsOverrides* overrides = nullptr);

} // namespace fast_chunk
