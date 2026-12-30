#pragma once

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace fast_chunk {

enum class ProfileTable : std::uint8_t { terrain, level, blockStates };

// The conversion tables for one Java release and one Bedrock release. They are read on demand.
class ConversionProfile {
public:
    virtual ~ConversionProfile() = default;
    virtual bool has(ProfileTable table) const = 0;
    virtual std::vector<std::uint8_t> read(ProfileTable table) const = 0;
};

// Tables stored as separate files, as written by the table generators.
std::shared_ptr<const ConversionProfile> profileFromFiles(std::filesystem::path terrain, std::filesystem::path level);

// Holds the tables for every pair of releases. Most entries only depend on one of both releases, so the pack
// stores one part per Java release and one per Bedrock release, and joins them again while reading.
class ProfilePack : public std::enable_shared_from_this<ProfilePack> {
public:
    static std::shared_ptr<const ProfilePack> open(const std::filesystem::path& path);

    std::vector<std::string> javaReleases() const;
    std::vector<std::string> bedrockReleases() const;
    std::shared_ptr<const ConversionProfile> find(std::string_view java, std::string_view bedrock) const;

private:
    struct Release {
        std::string name;
        std::uint64_t offsets[3]{};
        std::uint32_t sizes[3]{};
    };
    class Profile;

    explicit ProfilePack(const std::filesystem::path& path);
    std::vector<std::uint8_t> block(const Release& release, ProfileTable table) const;

    std::filesystem::path path_;
    std::vector<Release> java_, bedrock_;
};

// Build-time: join the generated directories java-<release>-bedrock-<release> into a pack.
// Tests skip the slow compression.
void packProfiles(const std::filesystem::path& directory, const std::filesystem::path& output, bool fast);
// Build-time: compare every table in a pack with the generated directories.
void verifyProfiles(const std::filesystem::path& directory, const std::filesystem::path& pack);

} // namespace fast_chunk
