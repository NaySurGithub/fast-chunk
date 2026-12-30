#pragma once

#include "nbt.h"

#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace fast_chunk {

struct ConversionVersions {
    std::int32_t java;
    std::int32_t bedrockProtocol;

    std::int32_t bedrockRelease = 0;

    static ConversionVersions fromTables(std::int32_t javaVersion, std::int32_t tableVersion);

    bool operator==(const ConversionVersions&) const = default;
    void validate() const;
};

using ConversionDiagnosticSink = std::function<void(std::string_view type, std::string_view value)>;
using BedrockRecordSink = std::function<void(std::span<const std::uint8_t> key, std::span<const std::uint8_t> payload)>;

struct BedrockPortal {
    std::uint32_t dimension;
    std::int32_t x, y, z;
    std::uint8_t width, xDirection, zDirection;
};

void writeBedrockPortals(std::span<const BedrockPortal> portals, const BedrockRecordSink& sink);

using MapIndices = std::unordered_map<std::int32_t, std::int32_t>;
using MapWriter = std::function<MapIndices(const std::filesystem::path&, const BedrockRecordSink&)>;
struct BlockEntityPosition {
    std::int32_t x, y, z;
};

using ContainerEncoder = std::function<std::vector<std::uint8_t>(nbt::Tag, std::string_view, std::string_view,
                                                                  BlockEntityPosition, const MapIndices&)>;

using ActorEncoder = std::function<std::vector<std::uint8_t>(nbt::Tag, std::string_view type,
    std::uint32_t actorId, std::int32_t columnX, std::int32_t columnZ)>;

struct EncodedFrame {
    std::int32_t x, y, z;
    std::uint8_t facing;
    bool glowing;
    std::vector<std::uint8_t> nbt;
};
using FrameEncoder = std::function<EncodedFrame(nbt::Tag, bool glowing, const MapIndices&)>;

inline constexpr std::array<std::string_view, 3> vanillaDimensionNames{
    "minecraft:overworld", "minecraft:the_nether", "minecraft:the_end"
};
using IdentifierMappings = std::unordered_map<std::string, std::string>;

struct CustomDimension {
    std::string identifier;
    std::string fallbackBiome;
    std::size_t biomeHeight;
};

struct PruningRegion {
    std::int32_t minX, minZ, maxX, maxZ;
};

struct DimensionPruning {
    bool include = true;
    std::vector<PruningRegion> regions;
};

class BlockRemappings;

struct ConversionOptions {
    bool convertMaps = true;
    bool convertLootTables = true;
    bool convertItems = true;
    bool connectAdjacentChunks = true;
    bool customIdentifiers = true;
    bool discardEmptyChunks = false;
    bool compact = false;
    std::shared_ptr<const BlockRemappings> blockRemappings;
    IdentifierMappings dimensionMappings;
    IdentifierMappings biomeRemappings;
    std::unordered_map<std::string, DimensionPruning> pruning;
    std::vector<CustomDimension> customDimensions;
    std::unordered_map<std::string, std::optional<std::string>> worldSettings;
};

struct WorldSettingsOverrides {
    std::optional<std::string> blocks;
    std::optional<std::string> converter;
    std::optional<std::string> dimensions;
    std::optional<std::string> biomes;
    std::optional<std::string> world;
    std::optional<std::string> pruning;
    std::optional<std::string> customDimensions;
};

struct Dimension {
    std::uint32_t id;
    std::string identifier;
    std::filesystem::path directory;
    std::string fallbackBiome;
    std::size_t biomeHeight;
};

class ConversionProfile;

class DimensionRegistry {
public:
    DimensionRegistry(const std::filesystem::path& world, bool namespaced, const ConversionOptions& options);
    std::optional<std::size_t> find(std::string_view name) const;
    const Dimension& fromJava(std::optional<nbt::Tag> tag) const;
    const Dimension* remap(const Dimension& source) const;

    std::vector<Dimension> dimensions;
    std::vector<std::optional<std::size_t>> targets;

private:
    Dimension fallbackOverworld_;
    bool remapping_;
};

Dimension overworldDimension(const std::filesystem::path& world, bool namespaced);

class BedrockBlockStates;
using BlockStateRules = std::function<const BedrockBlockStates&()>;

struct JavaBlockEntityRegistry {
    std::unordered_set<std::string> keys;
    IdentifierMappings legacyNames;
};

struct BedrockLevelData {
    ConversionVersions versions;
    std::uint8_t chunkVersion;
    std::uint8_t blendingVersion;
    std::vector<std::uint8_t> chunkMetadataHash;
    std::vector<std::uint8_t> chunkMetadataDictionary;
    std::vector<std::uint8_t> level;
    std::vector<std::uint8_t> dimensionTable;
    std::optional<std::vector<std::uint8_t>> player;
    std::shared_ptr<const DimensionRegistry> dimensions;
    MapWriter writeMaps;
    std::function<void(const BedrockRecordSink&)> writeLodestones;
    std::optional<JavaBlockEntityRegistry> blockEntityRegistry;
    ContainerEncoder container;
    ActorEncoder actor;
    FrameEncoder frame;
    BlockStateRules blockStateRules;
    bool cavesAndCliffs = false;
    bool normalGenerator = false;
    ConversionOptions options;
    bool preserveDiagnostics = false;
    std::function<std::string_view(std::string_view)> entityDiagnosticName;
    std::function<std::string_view(std::string_view)> biomeDiagnosticName;
    ConversionDiagnosticSink reportMissing;
    ConversionDiagnosticSink reportConversionWarning;
};

bool hasCavesAndCliffsDataPack(const std::filesystem::path& world);

BedrockLevelData convertBedrockWorldSettings(const std::filesystem::path& javaLevel,
                                            const std::shared_ptr<const ConversionProfile>& profile,
                                            std::optional<ConversionOptions> options = std::nullopt,
                                            ConversionDiagnosticSink reportMissing = {},
                                            const WorldSettingsOverrides* overrides = nullptr,
                                            ConversionDiagnosticSink reportConversionWarning = {});

std::vector<std::uint8_t> convertBedrockLevel(const std::filesystem::path& javaLevel,
                                              const std::shared_ptr<const ConversionProfile>& profile);

} // namespace fast_chunk
