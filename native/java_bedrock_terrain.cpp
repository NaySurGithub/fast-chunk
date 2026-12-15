#include "java_bedrock_terrain.h"
#include "java_text.h"

#include "anvil.h"
#include "bedrock_block_states.h"
#include "compression.h"
#include "nbt.h"

#include <algorithm>
#include <array>
#include <bit>
#include <bitset>
#include <charconv>
#include <compare>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <forward_list>
#include <limits>
#include <map>
#include <optional>
#include <ostream>
#include <span>
#include <stdexcept>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace fast_chunk {
namespace {

using Bytes = std::vector<std::uint8_t>;
using nbt::Tag;
using nbt::Type;

constexpr std::size_t blocksPerSection = 4096;
constexpr std::size_t maxTerrainMappingsBytes = 32 * 1024 * 1024;
constexpr std::uint32_t compressedTerrainMagic = 0x4643425A; // FCBZ
constexpr std::uint8_t subchunkKeyType = 0x2F;
constexpr std::uint8_t biomeKeyType = 0x2B;
constexpr std::uint8_t solidBlock = 64;
constexpr std::uint8_t redstoneConnectable = 128;


class MappingReader {
public:
    explicit MappingReader(std::span<const std::uint8_t> bytes) : bytes_(bytes) {}

    std::span<const std::uint8_t> take(std::size_t size) {
        if (size > bytes_.size()) throw std::runtime_error("Truncated block mappings");
        const auto result = bytes_.first(size);
        bytes_ = bytes_.subspan(size);
        return result;
    }

    std::uint32_t integer(unsigned width) {
        std::uint32_t value = 0;
        for (const auto byte : take(width)) value = (value << 8) | byte;
        return value;
    }

    std::string_view text() {
        const auto bytes = take(integer(2));
        return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
    }

    std::string_view name() {
        const auto value = text();
        if (value.empty()) throw std::runtime_error("Empty mapping name");
        return value;
    }

    bool empty() const { return bytes_.empty(); }

private:
    std::span<const std::uint8_t> bytes_;
};

constexpr unsigned javaGeneratedTile = 8;
constexpr unsigned bedrockGeneratedTile = 16;
constexpr unsigned unsupportedBlock = 32;
constexpr unsigned noLegacyRemapping = 65536;
constexpr std::uint32_t remappedIdentityBase = 100'000;

struct TileTemplate {
    std::span<const std::uint8_t> document;
    std::array<std::uint16_t, 3> coordinates;
    std::string_view diagnostic;
};

struct BlockMapping {
    std::uint32_t identity;
    bool waterlogged;
    bool air;
    bool slab;
    std::uint8_t flags;
    std::span<const std::uint8_t> bedrockNbt;
    std::string_view javaName;
    const TileTemplate* tile = nullptr;
    unsigned legacyRemapping = noLegacyRemapping;
};

struct BiomeMapping {
    std::uint32_t identity;
    std::array<std::uint32_t, vanillaDimensionNames.size()> bedrockIds;
};

bool isSimpleTerrainBlock(std::string_view name);

void appendLittle(Bytes& output, std::uint32_t value);

bool isCustomWaterlogged(const BlockStateValue& value) {
    return value == BlockStateValue(true) || value == BlockStateValue(std::int32_t{1}) ||
           value == BlockStateValue(std::u16string(u"true"));
}

void putCanonicalCustomState(JavaStateMap<BlockStateValue>& canonical, const std::u16string& key,
                             const BlockStateValue& value) {
    if (key == u"waterlogged") {
        canonical.put(key, isCustomWaterlogged(value));
    } else {
        canonical.put(key, value);
    }
}

JavaStateMap<BlockStateValue> canonicalCustomStates(const JavaStateMap<BlockStateValue>& input) {
    JavaStateMap<BlockStateValue> canonical(input.size());
    input.forEach([&](const auto& entry) { putCanonicalCustomState(canonical, entry.first, entry.second); });
    return canonical;
}

JavaStateMap<BlockStateValue> bedrockCustomStates(const JavaStateMap<BlockStateValue>& canonical) {
    JavaStateMap<BlockStateValue> output(canonical.size());
    canonical.forEach([&](const auto& state) {
        if (state.first != u"waterlogged" || std::get<bool>(state.second)) output.put(state.first, state.second);
    });
    return output;
}

struct CustomStateKey {
    std::u16string_view name;
    std::string_view vanillaField;

    bool operator==(const CustomStateKey&) const = default;
};

struct CustomStateKeyHash {
    std::uint32_t operator()(const CustomStateKey& key) const { return JavaStringHash{}(key.name); }
};

std::u16string_view vanillaStateName(std::string_view field) {
    static constexpr std::pair<std::string_view, std::u16string_view> names[]{
#include "vanilla_block_state_names.inc"
    };
    const auto entry = std::ranges::lower_bound(names, field, {}, [](const auto& entry) { return entry.first; });
    if (entry == std::end(names) || entry->first != field) throw std::runtime_error("Unknown canonical Java block state");
    return entry->second;
}

JavaStateMap<BlockStateValue> resolveRemappedCustomStates(const RemappedBlock& mapped, std::optional<Tag> sourceStates,
                                                          std::optional<bool> customWater) {
    // Vanilla and custom states can hash to the same bucket even when their names
    // are identical. Only waterlogged is shared between the two key types.
    constexpr CustomStateKey waterlogged{u"waterlogged", "WATERLOGGED"};
    JavaStateMap<bool, CustomStateKey, CustomStateKeyHash> canonical(mapped.states.size());
    for (const auto& name : mapped.stateOrder) {
        if (name == waterlogged.name) canonical.put(waterlogged, isCustomWaterlogged(mapped.states.at(name)));
        else canonical.put({name, {}}, false);
    }
    JavaStateMap<bool, CustomStateKey, CustomStateKeyHash> merged(canonical.size());
    merged.putAll(canonical);
    if (sourceStates) {
        sourceStates->forEachChild([&](std::string_view field, Tag value) {
            merged.put({vanillaStateName(field), field}, field == waterlogged.vanillaField && value.asInt() == 1);
        });
    } else if (customWater) {
        merged.put(waterlogged, *customWater);
    }
    JavaStateMap<BlockStateValue> output(merged.size());
    merged.forEach([&](const auto& entry) {
        const auto& [key, wet] = entry;
        if (key.vanillaField.empty()) output.put(std::u16string(key.name), mapped.states.at(std::u16string(key.name)));
        else if (wet) output.put(std::u16string(waterlogged.name), true);
    });
    return output;
}

std::string blockName(std::string_view id, std::optional<Tag> properties);

class TerrainMappings {
public:
    explicit TerrainMappings(const std::filesystem::path& path, bool world = false,
                             const BlockRemappings* remapping = nullptr, BlockStateRules rules = {},
                             bool customIdentifiers = true, ConversionDiagnosticSink diagnostics = {})
        : remapping_(remapping), customIdentifiers_(customIdentifiers), sharedRules_(std::move(rules)),
          diagnostics_(std::move(diagnostics)), rulesPath_(path.parent_path() / "block-states.nbt.zlib") {
        std::ifstream file(path, std::ios::binary | std::ios::ate);
        if (!file) throw std::runtime_error("Cannot open block mappings");
        const auto size = file.tellg();
        if (size < 0 || size > static_cast<std::streamoff>(maxTerrainMappingsBytes)) {
            throw std::runtime_error("Block mappings exceed the supported size");
        }
        bytes_.resize(static_cast<std::size_t>(size));
        file.seekg(0);
        if (!file.read(reinterpret_cast<char*>(bytes_.data()), size)) {
            throw std::runtime_error("Truncated block mappings");
        }
        MappingReader envelope(bytes_);
        if (envelope.integer(4) == compressedTerrainMagic) {
            const auto decompressedSize = envelope.integer(4);
            if (decompressedSize == 0 || decompressedSize > maxTerrainMappingsBytes) {
                throw std::runtime_error("Decompressed block mappings exceed the supported size");
            }
            bytes_ = decodeZlibExact(envelope.take(bytes_.size() - 8), decompressedSize);
        }
        MappingReader input(bytes_);
        const auto format = input.integer(4);
        const bool hasTileDiagnostics = format == 0x46434238;
        hasBlockDiagnostics_ = hasTileDiagnostics || format == 0x46434237;
        const bool hasStatelessTargets = hasBlockDiagnostics_ || format == 0x46434236 || format == 0x46434235;
        const bool fullBlocks = hasStatelessTargets || format == 0x46434234;
        dimensionBiomes_ = fullBlocks || format == 0x46434233;
        if (!dimensionBiomes_ && format != 0x46434232) throw std::runtime_error("Invalid block mappings format");
        const auto dataVersion = static_cast<std::int32_t>(input.integer(4));
        const bool hasNumericNames = format == 0x46434236 || (hasBlockDiagnostics_ && dataVersion < 1519);
        versions_ = ConversionVersions::fromTables(dataVersion, static_cast<std::int32_t>(input.integer(4)));
        versions_.validate();
        const auto count = input.integer(4);
        if (count > 100'000) throw std::runtime_error("Block mappings exceed the supported size");
        if (!world || fullBlocks) blocks_.reserve(count);
        if (versions_.java < 1519) numericBlocks_.resize(65536);
        for (std::uint32_t i = 0; i < count; ++i) {
            const auto name = input.name();
            const auto identity = input.integer(4);
            const auto flags = input.integer(1);
            const auto nbt = input.take(input.integer(2));
            if (flags > (fullBlocks ? (versions_.java < 1519 ? 255U : 63U) : 7U) || nbt.empty()) {
                throw std::runtime_error("Invalid block mappings entry");
            }
            if (world && !fullBlocks && !isSimpleTerrainBlock(name) && !name.starts_with("#frame/")) continue;
            const auto generator = flags & (javaGeneratedTile | bedrockGeneratedTile);
            const TileTemplate* tile = nullptr;
            if (generator != 0) {
                if (generator == (javaGeneratedTile | bedrockGeneratedTile) || (flags & unsupportedBlock)) {
                    throw std::runtime_error("Invalid generated block entity flags");
                }
                const auto document = input.take(input.integer(2));
                const auto root = Tag::root(document, std::endian::little);
                TileTemplate entry{document, {}, hasTileDiagnostics ? input.text() : std::string_view{}};
                constexpr std::array coordinateNames{"x", "y", "z"};
                for (std::size_t axis = 0; axis < coordinateNames.size(); ++axis) {
                    const auto field = root.child(coordinateNames[axis], Type::integer);
                    if (!field) throw std::runtime_error("Missing generated block entity coordinate");
                    entry.coordinates[axis] = static_cast<std::uint16_t>(field->payload().data() - document.data());
                }
                tile = &tiles_.emplace_front(entry);
            }
            BlockMapping block{identity, (flags & 1) != 0, (flags & 2) != 0, (flags & 4) != 0,
                               static_cast<std::uint8_t>(flags), nbt, name, tile};
            std::optional<unsigned> numeric;
            if (name.starts_with("#block/")) {
                const auto slash = name.find('/', 7);
                if (slash == std::string_view::npos) throw std::runtime_error("Invalid numeric Java block mapping");
                unsigned id;
                const auto end = name.data() + slash;
                const auto parsed = std::from_chars(name.data() + 7, end, id);
                if (parsed.ec != std::errc{} || parsed.ptr != end || id >= numericBlocks_.size() ||
                    numericBlocks_[id]) {
                    throw std::runtime_error("Invalid numeric Java block mapping");
                }
                numeric = id;
                block.javaName = name.substr(slash + 1);
            }
            const auto [entry, inserted] = blocks_.emplace(name, block);
            if (!inserted) throw std::runtime_error("Invalid block mappings entry");
            if (numeric) numericBlocks_[*numeric] = &entry->second;
        }
        const auto biomeCount = input.integer(4);
        if (biomeCount > 4096) throw std::runtime_error("Biome mappings exceed the supported size");
        for (std::uint32_t i = 0; i < biomeCount; ++i) {
            const auto name = input.name();
            const auto identity = input.integer(4);
            const auto overworldId = input.integer(4);
            const BiomeMapping biome{identity, {overworldId,
                dimensionBiomes_ ? input.integer(4) : overworldId,
                dimensionBiomes_ ? input.integer(4) : overworldId}};
            if (!biomes_.emplace(name, biome).second) throw std::runtime_error("Duplicate biome mapping");
        }
        if (hasStatelessTargets) {
            const auto targetCount = input.integer(4);
            if (targetCount > 100'000) throw std::runtime_error("Invalid stateless Bedrock block table");
            for (std::uint32_t i = 0; i < targetCount; ++i) {
                const auto name = input.name();
                if (remapping_) stateless_.insert(name);
            }
        }
        if (hasNumericNames) {
            const auto count = input.integer(4);
            if (count > 4096 || numericBlocks_.empty()) throw std::runtime_error("Invalid numeric Java block names");
            if (remapping_) numericNames_.resize(4096);
            for (std::uint32_t i = 0; i < count; ++i) {
                const auto id = input.integer(2);
                const auto name = input.name();
                if (id >= 4096 || name.empty()) throw std::runtime_error("Invalid numeric Java block name");
                if (remapping_) numericNames_[id] = name;
            }
        } else if (remapping_ && !numericBlocks_.empty()) {
            throw std::runtime_error("Conversion profile has no numeric Java block names");
        }
        if (hasBlockDiagnostics_) {
            const auto diagnosed = input.integer(4);
            if (diagnosed > count) throw std::runtime_error("Invalid Bedrock block diagnostics");
            if (diagnostics_) blockDiagnostics_.reserve(diagnosed);
            for (std::uint32_t i = 0; i < diagnosed; ++i) {
                const auto identity = input.integer(4);
                const auto message = input.name();
                if (identity >= count) throw std::runtime_error("Invalid Bedrock block diagnostic identity");
                if (diagnostics_) blockDiagnostics_.emplace(identity, message);
            }
        }
        if (!input.empty()) throw std::runtime_error("Unexpected extra block mappings data");
        if (remapping_ || customIdentifiers_) {
            const auto air = Tag::root(block("minecraft:air").bedrockNbt, std::endian::little);
            if (const auto version = air.child("version", Type::integer)) blockVersion_ = version->asInt();
        }
    }

    TerrainMappings(const TerrainMappings&) = delete;
    TerrainMappings& operator=(const TerrainMappings&) = delete;

    const BlockMapping& block(const std::string& name) const {
        if (const auto* found = findBlock(name)) return *found;
        throw std::runtime_error("No Bedrock mapping for Java block " + name);
    }

    const BlockMapping& paletteBlock(Tag state) const {
        auto identifier = state.child("id", Type::string);
        if (!identifier) identifier = state.child("Name", Type::string);
        if (!identifier) throw std::runtime_error("Missing Java block identifier");
        const auto name = identifier->asString();
        auto properties = state.child("properties", Type::compound);
        if (!properties) properties = state.child("Properties", Type::compound);
        if (isCustomBlockIdentifier(name)) return customBlock(name, properties, state);

        auto key = blockName(name, properties);
        if (!remapping_) return block(key);
        if (const auto cached = remapped_.find(key); cached != remapped_.end()) return cached->second.block;
        auto mapped = remapJavaBlock(*remapping_, name, properties);
        if (!mapped) return block(key);
        const auto* source = findBlock(key);
        if (!source) throw std::runtime_error("Missing native source states for " + std::string(name));
        const auto cached = remapped_.try_emplace(std::move(key)).first;
        return encodeRemapped(cached->second, cached->first, source, *mapped, std::nullopt);
    }

private:
    struct RemappedEntry {
        Bytes nbt;
        BlockMapping block{};
    };

    const BlockMapping& customBlock(std::string_view name, std::optional<Tag> properties, Tag original) const {
        const auto mapped = remapping_ ? remapJavaBlock(*remapping_, name, properties) : std::nullopt;
        if (!customIdentifiers_ && !mapped) {
            if (diagnostics_) {
                std::string snbt;
                appendJavaDiagnosticSnbt(snbt, original);
                diagnostics_("BLOCK", snbt);
            }
            return block("#air-fallback");
        }

        const auto canonical = canonicalCustomStates(readJavaBlockStates(properties));
        BlockStates sourceStates;
        canonical.forEach([&](const auto& entry) { sourceStates.insert(entry); });
        auto identityKey = std::tuple(javaStringToUtf8(name), std::move(sourceStates),
                                     mapped ? mapped->name : std::string{}, mapped ? mapped->states : BlockStates{});
        const auto [cached, inserted] = customBlocks_.try_emplace(std::move(identityKey));
        if (!inserted) return cached->second.block;
        const auto& id = std::get<0>(cached->first);
        auto& entry = cached->second;
        if (mapped) {
            if (!customIdentifiers_) return encodeRemapped(entry, id, &block("#stone-placeholder"), *mapped, std::nullopt);
            const auto water = canonical.get(u"waterlogged");
            return encodeRemapped(entry, id, nullptr, *mapped, water ? std::optional(std::get<bool>(*water)) : std::nullopt,
                                  noLegacyRemapping, nextIdentity_++);
        }

        auto encoded = encodeBedrockBlockStates(id, bedrockCustomStates(canonical), blockVersion_,
                                                versions_.bedrockProtocol < modernBedrockBlockProtocol);
        entry.nbt = std::move(encoded.document);
        entry.block = {nextIdentity_++, encoded.waterlogged, false, false, 0, entry.nbt, id};
        return entry.block;
    }

    const BedrockBlockStates& blockStateRules() const {
        if (sharedRules_) return sharedRules_();
        if (!stateRules_) stateRules_.emplace(rulesPath_, versions_);
        return *stateRules_;
    }

    const BlockMapping& encodeRemapped(RemappedEntry& entry, std::string_view key, const BlockMapping* source,
                                      const RemappedBlock& mapped, std::optional<bool> customWater,
                                      unsigned legacy = noLegacyRemapping,
                                      std::optional<std::uint32_t> customIdentity = std::nullopt) const {
        if (source && (source->flags & unsupportedBlock)) {
            throw std::runtime_error("Native remapping for generated actors is unavailable");
        }
        const bool stateless = stateless_.contains(mapped.name);
        const bool custom = isCustomBlockIdentifier(mapped.name);
        const bool sourceWater = source ? source->waterlogged : customWater.value_or(false);

        // Chunker compacts by the source identity plus the preserved identifier.
        // Two different source blocks may therefore write identical Bedrock palette entries.
        if (!customIdentity) {
            const auto [identity, allocated] = identities_.try_emplace({source->identity, mapped.name, mapped.states}, nextIdentity_);
            if (allocated) ++nextIdentity_;
            customIdentity = identity->second;
        }
        const bool legacyNbt = versions_.bedrockProtocol < modernBedrockBlockProtocol;
        Bytes serialized;
        bool wet;
        if (!custom) {
            std::optional<JavaStateMap<BlockStateValue>> resolved;
            if (stateless) {
                resolved.emplace(1);
                resolved->put(u"waterlogged", sourceWater);
            } else {
                const auto canonicalSource = source ? std::optional(source->identity) : std::nullopt;
                resolved = blockStateRules().resolve(mapped, canonicalSource, source ? std::nullopt : customWater);
            }
            auto encoded = encodeVanillaBlockRemapping(mapped, resolved, blockVersion_, legacyNbt);
            serialized = std::move(encoded.document);
            wet = encoded.waterlogged;
        } else if (!customIdentifiers_) {
            auto encoded = encodeVanillaBlockRemapping(mapped, std::nullopt, blockVersion_, legacyNbt);
            serialized = std::move(encoded.document);
            wet = encoded.waterlogged;
        } else {
            const bool explicitWater = mapped.states.contains(u"waterlogged");
            const auto visibleStates = mapped.states.size() - explicitWater;
            std::optional<JavaStateMap<BlockStateValue>> resolved;
            if (visibleStates > 1) {
                const auto sourceStates = source ? std::optional(blockStateRules().sourceStates(source->identity)) : std::nullopt;
                resolved = resolveRemappedCustomStates(mapped, sourceStates, customWater);
            } else if (sourceWater && !explicitWater) {
                // With at most one serialized state, map order cannot affect the NBT.
                resolved.emplace(1);
                resolved->put(u"waterlogged", true);
            }
            auto encoded = encodeVanillaBlockRemapping(mapped, resolved, blockVersion_, legacyNbt);
            serialized = std::move(encoded.document);
            wet = encoded.waterlogged;
        }
        entry.nbt = std::move(serialized);
        entry.block = {*customIdentity, wet, source && source->air, source && source->slab,
                       static_cast<std::uint8_t>(source ? source->flags : 0), entry.nbt,
                       key,
                       source && mapped.name != "minecraft:air" ? source->tile : nullptr, legacy};
        return entry.block;
    }

public:
    void trimBlockRemappingCache() const {
        // Palette entries retain pointers into the cache until the column is written.
        if (remapped_.size() + numericEncoded_.size() + customBlocks_.size() < 4096) return;
        remapped_.clear();
        numericEncoded_.clear();
        customBlocks_.clear();
        identities_.clear();
        nextIdentity_ = remappedIdentityBase;
    }

    const BiomeMapping& biome(std::string name) const {
        if (name.find(':') == std::string::npos) name.insert(0, "minecraft:");
        const auto found = biomes_.find(name);
        if (found == biomes_.end()) throw std::runtime_error("No Bedrock mapping for Java biome " + name);
        return found->second;
    }

    const BiomeMapping& vanillaBiome(std::string_view name) const {
        const auto found = biomes_.find("#vanilla/" + std::string(name));
        if (found == biomes_.end()) throw std::runtime_error("No native biome remapping for " + std::string(name));
        return found->second;
    }

    const BlockMapping* findBlock(const std::string& key) const {
        const auto found = blocks_.find(key);
        if (found != blocks_.end()) return &found->second;
        const auto stateStart = key.find('[');
        const auto name = std::string_view(key).substr(0, stateStart);
        if (name == "minecraft:cauldron" && stateStart != std::string::npos && blocks_.contains("minecraft:water_cauldron")) {
            const auto state = std::string_view(key).substr(stateStart);
            if (state.size() == 9 && state.starts_with("[level=") && state.back() == ']' &&
                state[7] >= '0' && state[7] <= '3') {
                // Java 1.17 split water cauldrons into their own identifier. Its reader ignores the old level on the empty kind.
                const auto empty = blocks_.find(name);
                if (empty != blocks_.end()) return &empty->second;
            }
        }
        constexpr std::string_view rails[]{"minecraft:rail", "minecraft:activator_rail",
            "minecraft:detector_rail", "minecraft:powered_rail"};
        if (stateStart != std::string::npos && std::ranges::find(rails, name) != std::end(rails) &&
            key.find("waterlogged=", stateStart) == std::string::npos) {
            std::string dryRail(key);
            dryRail.insert(dryRail.size() - 1, ",waterlogged=false");
            const auto mapped = blocks_.find(dryRail);
            if (mapped != blocks_.end()) return &mapped->second;
        }
        const auto alias = renamedJavaBlock(name);
        if (alias.empty()) return nullptr;
        std::string canonical(alias);
        if (stateStart != std::string::npos) canonical.append(key, stateStart, std::string::npos);
        const auto renamed = blocks_.find(canonical);
        return renamed == blocks_.end() ? nullptr : &renamed->second;
    }

    const BlockMapping& numericBlock(unsigned id, const BlockMapping& air) const {
        if (numericBlocks_.empty() || !numericBlocks_[16]) {
            throw std::runtime_error("Numeric Java blocks require mappings generated with numeric IDs");
        }
        const auto* entry = numericBlocks_[id];
        if (!numericNames_.empty()) {
            const auto name = numericNames_[id >> 4];
            if (!name.empty()) {
                const auto [rule, inserted] = numericRemappings_.try_emplace(id);
                if (inserted) rule->second = remapJavaLegacyBlock(*remapping_, name, id & 15);
                if (rule->second) {
                    const auto& source = entry ? *entry : (id < 16 ? air : block("#stone-placeholder"));
                    return remappedNumericBlock(id, source, *rule->second);
                }
            }
        }
        return entry ? *entry : air;
    }

    const BlockMapping& legacyReplacement(const BlockMapping& original, const BlockMapping& replacement) const {
        if (original.legacyRemapping == noLegacyRemapping) return replacement;
        const auto id = original.legacyRemapping;
        return remappedNumericBlock(id, replacement, *numericRemappings_.at(id));
    }

    const BiomeMapping& numericBiome(int id, const Dimension& dimension, const BiomeMapping& fallback) const {
        if (!biomes_.contains("#biome/0/1")) {
            throw std::runtime_error("Numeric Java biomes require mappings generated with numeric IDs");
        }
        const auto sourceId = dimension.id < vanillaDimensionNames.size() ? dimension.id : 0;
        const auto name = "#biome/" + std::to_string(sourceId) + "/" + std::to_string(id);
        const auto found = biomes_.find(name);
        return found == biomes_.end() ? fallback : found->second;
    }

    ConversionVersions versions() const { return versions_; }

    bool hasBlockDiagnostics() const { return hasBlockDiagnostics_; }

    void reportBedrockBlocks(std::span<const BlockMapping* const> palette) const {
        if (blockDiagnostics_.empty()) return;
        for (const auto* block : palette) {
            if (const auto found = blockDiagnostics_.find(block->identity); found != blockDiagnostics_.end()) {
                diagnostics_("BLOCK", found->second);
            }
        }
    }

    void reportTileDiagnostic(const TileTemplate& tile) const {
        if (!tile.diagnostic.empty() && diagnostics_) diagnostics_("BLOCK", tile.diagnostic);
    }

    bool hasDimensionBiomes() const { return dimensionBiomes_; }

private:
    const BlockMapping& remappedNumericBlock(unsigned id, const BlockMapping& source, const RemappedBlock& mapping) const {
        const auto key = (std::uint64_t{id} << 32) | source.identity;
        const auto [cached, inserted] = numericEncoded_.try_emplace(key);
        if (!inserted) return cached->second.block;
        return encodeRemapped(cached->second, source.javaName, &source, mapping, std::nullopt, id);
    }

    ConversionVersions versions_{};
    bool dimensionBiomes_ = false;
    bool hasBlockDiagnostics_ = false;
    Bytes bytes_;
    std::forward_list<TileTemplate> tiles_;
    std::unordered_map<std::string_view, BlockMapping> blocks_;
    std::vector<const BlockMapping*> numericBlocks_;
    std::vector<std::string_view> numericNames_;
    mutable std::unordered_map<unsigned, std::optional<RemappedBlock>> numericRemappings_;
    const BlockRemappings* remapping_;
    bool customIdentifiers_;
    BlockStateRules sharedRules_;
    ConversionDiagnosticSink diagnostics_;
    std::unordered_map<std::uint32_t, std::string_view> blockDiagnostics_;
    std::filesystem::path rulesPath_;
    mutable std::optional<BedrockBlockStates> stateRules_;
    std::unordered_set<std::string_view> stateless_;
    std::optional<std::int32_t> blockVersion_;
    mutable std::unordered_map<std::string, RemappedEntry> remapped_;
    mutable std::unordered_map<std::uint64_t, RemappedEntry> numericEncoded_;
    mutable std::map<std::tuple<std::string, BlockStates, std::string, BlockStates>, RemappedEntry> customBlocks_;
    mutable std::map<std::tuple<std::uint32_t, std::string, BlockStates>, std::uint32_t> identities_;
    mutable std::uint32_t nextIdentity_ = remappedIdentityBase;
    std::unordered_map<std::string_view, BiomeMapping> biomes_;
};

Tag require(Tag parent, std::string_view name, Type type) {
    auto field = parent.child(name, type);
    if (!field) throw std::runtime_error("Missing NBT field " + std::string(name));
    return *field;
}

std::string blockName(std::string_view id, std::optional<Tag> properties) {
    std::string name(id);
    if (!properties) return name;

    std::map<std::string_view, std::string_view> sorted;
    properties->forEachChild([&](std::string_view key, Tag value) {
        sorted.insert_or_assign(key, value.asString());
    });

    char separator = '[';
    for (const auto& [key, value] : sorted) {
        name += separator;
        name += key;
        name += '=';
        name += value;
        separator = ',';
    }
    if (!sorted.empty()) name += ']';
    return name;
}

struct Section {
    std::vector<const BlockMapping*> palette;
    // The offset is (x * 16 + y) * 16 + z, which is Chunker's order for compacting.
    std::array<std::uint16_t, blocksPerSection> values{};
};

class PackedPalette {
public:
    PackedPalette(Tag packed, std::size_t entries, std::size_t keys, unsigned minBits,
                  bool allowContinuous = false)
        : bits_(std::max<unsigned>(minBits, std::bit_width(keys - 1))),
          perWord_(64 / bits_) {
        const auto count = packed.longArraySize();
        if (count != (entries + perWord_ - 1) / perWord_) {
            // Older block palettes pack entries across word boundaries. Chunker detects
            // this layout by length, because section data may predate the chunk version.
            const auto continuousBits = count * 64 / entries;
            if (!allowContinuous || continuousBits < bits_ || continuousBits > 16 ||
                count != (entries * continuousBits + 63) / 64) {
                throw std::runtime_error("Unexpected packed Java palette length");
            }
            bits_ = static_cast<unsigned>(continuousBits);
            perWord_ = 0;
        }
        mask_ = (std::uint64_t{1} << bits_) - 1;
        words_.reserve(count);
        for (std::size_t i = 0; i < count; ++i) words_.push_back(packed.longBitsAt(i));
    }

    std::size_t index(std::size_t cell) const {
        if (perWord_ != 0) return (words_[cell / perWord_] >> (cell % perWord_ * bits_)) & mask_;
        const auto bit = cell * bits_;
        const auto offset = bit % 64;
        auto value = words_[bit / 64] >> offset;
        if (offset + bits_ > 64) value |= words_[bit / 64 + 1] << (64 - offset);
        return value & mask_;
    }

private:
    unsigned bits_;
    unsigned perWord_;
    std::uint64_t mask_;
    std::vector<std::uint64_t> words_;
};

std::string_view blockEntityId(std::string_view state) {
    constexpr std::pair<std::string_view, std::string_view> blocks[]{
        {"minecraft:barrel", "Barrel"},
        {"minecraft:beacon", "Beacon"},
        {"minecraft:bee_nest", "Beehive"},
        {"minecraft:beehive", "Beehive"},
        {"minecraft:bell", "Bell"},
        {"minecraft:blast_furnace", "BlastFurnace"},
        {"minecraft:brewing_stand", "BrewingStand"},
        {"minecraft:calibrated_sculk_sensor", "CalibratedSculkSensor"},
        {"minecraft:campfire", "Campfire"},
        {"minecraft:chain_command_block", "CommandBlock"},
        {"minecraft:chest", "Chest"},
        {"minecraft:chiseled_bookshelf", "ChiseledBookshelf"},
        {"minecraft:command_block", "CommandBlock"},
        {"minecraft:comparator", "Comparator"},
        {"minecraft:conduit", "Conduit"},
        {"minecraft:copper_golem_statue", "CopperGolemStatue"},
        {"minecraft:crafter", "Crafter"},
        {"minecraft:creaking_heart", "CreakingHeart"},
        {"minecraft:daylight_detector", "DaylightDetector"},
        {"minecraft:decorated_pot", "DecoratedPot"},
        {"minecraft:dispenser", "Dispenser"},
        {"minecraft:dropper", "Dropper"},
        {"minecraft:enchanting_table", "EnchantTable"},
        {"minecraft:end_gateway", "EndGateway"},
        {"minecraft:end_portal", "EndPortal"},
        {"minecraft:ender_chest", "EnderChest"},
        {"minecraft:furnace", "Furnace"},
        {"minecraft:hopper", "Hopper"},
        {"minecraft:jigsaw", "JigsawBlock"},
        {"minecraft:jukebox", "Jukebox"},
        {"minecraft:lectern", "Lectern"},
        {"minecraft:potent_sulfur", "PotentSulfurBlock"},
        {"minecraft:repeating_command_block", "CommandBlock"},
        {"minecraft:sculk_catalyst", "SculkCatalyst"},
        {"minecraft:sculk_sensor", "SculkSensor"},
        {"minecraft:sculk_shrieker", "SculkShrieker"},
        {"minecraft:smoker", "Smoker"},
        {"minecraft:soul_campfire", "Campfire"},
        {"minecraft:spawner", "MobSpawner"},
        {"minecraft:structure_block", "StructureBlock"},
        {"minecraft:suspicious_gravel", "BrushableBlock"},
        {"minecraft:suspicious_sand", "BrushableBlock"},
        {"minecraft:shelf", "Shelf"},
        {"minecraft:trapped_chest", "Chest"},
        {"minecraft:trial_spawner", "TrialSpawner"},
        {"minecraft:vault", "Vault"}
    };
    const auto name = state.substr(0, state.find('['));
    if (name == "minecraft:shulker_box" || (name.starts_with("minecraft:") && name.ends_with("_shulker_box"))) {
        return "ShulkerBox";
    }
    if (name.starts_with("minecraft:")) {
        if (name.ends_with("_shelf")) return "Shelf";
        if (name.ends_with("_copper_golem_statue")) return "CopperGolemStatue";
    }
    for (const auto& [java, bedrock] : blocks) {
        if (java == name) return bedrock;
    }
    return {};
}

bool isColoredBlock(std::string_view state, std::string_view suffix) {
    const auto name = state.substr(0, state.find('['));
    return name.starts_with("minecraft:") && name.ends_with(suffix);
}

bool isSimpleTerrainBlock(std::string_view name) {
    using namespace std::string_view_literals;
    if (!name.starts_with("minecraft:")) return false;
    auto base = name.substr(10);
    base = base.substr(0, base.find('['));
    if (base == "stone" || base == "bedrock" || base == "dirt" || base == "grass_block" || base == "air") {
        return true;
    }
    constexpr std::array supported{
        "andesite"sv, "basalt"sv, "blackstone"sv, "calcite"sv, "cave_air"sv, "clay"sv,
        "coal_ore"sv, "coarse_dirt"sv, "cobbled_deepslate"sv, "cobblestone"sv, "copper_ore"sv,
        "deepslate"sv, "deepslate_coal_ore"sv, "deepslate_copper_ore"sv, "deepslate_diamond_ore"sv,
        "deepslate_emerald_ore"sv, "deepslate_gold_ore"sv, "deepslate_iron_ore"sv, "deepslate_lapis_ore"sv,
        "deepslate_redstone_ore"sv, "diamond_ore"sv, "diorite"sv, "emerald_ore"sv, "end_stone"sv,
        "gold_ore"sv, "granite"sv, "gravel"sv, "ice"sv, "iron_ore"sv, "lapis_ore"sv, "lava"sv,
        "magma_block"sv, "mud"sv, "nether_gold_ore"sv, "nether_quartz_ore"sv, "netherrack"sv,
        "oak_planks"sv, "oak_slab"sv, "obsidian"sv, "packed_ice"sv, "podzol"sv, "red_sand"sv,
        "red_sandstone"sv, "redstone_ore"sv, "sand"sv, "sandstone"sv, "smooth_basalt"sv,
        "snow_block"sv, "soul_sand"sv, "soul_soil"sv, "terracotta"sv, "tuff"sv, "void_air"sv, "water"sv
    };
    return std::ranges::binary_search(supported, base) || !blockEntityId(name).empty();
}

Section decodeNumericSection(Tag section, Tag blocksTag, const TerrainMappings& mappings, const BlockMapping& air,
                             bool world, bool preserveDiagnostics) {
    const auto blocks = blocksTag.asByteArray();
    const auto nibbleArray = [&](std::string_view name) {
        const auto tag = section.child(name, Type::byteArray);
        if (!tag) return std::span<const std::uint8_t>{};
        const auto data = tag->asByteArray();
        if (data.size() != blocksPerSection / 2) throw std::runtime_error("Invalid numeric Java block metadata length");
        return data;
    };
    if (blocks.size() != blocksPerSection) throw std::runtime_error("Invalid numeric Java block array length");
    const auto data = nibbleArray("Data");
    const auto extra = nibbleArray("Add");
    const auto nibble = [](std::span<const std::uint8_t> bytes, std::size_t i) -> unsigned {
        return bytes.empty() ? 0 : (bytes[i / 2] >> ((i % 2) * 4)) & 15;
    };

    Section decoded;
    std::unordered_map<unsigned, std::uint16_t> indices;
    std::unordered_map<std::uint32_t, std::uint16_t> compacted;
    for (std::size_t i = 0; i < decoded.values.size(); ++i) {
        const auto javaIndex = ((i >> 4) & 15) * 256 + (i & 15) * 16 + (i >> 8);
        const auto id = (blocks[javaIndex] << 4) | (nibble(extra, javaIndex) << 12) | nibble(data, javaIndex);
        const auto [index, newId] = indices.try_emplace(id);
        if (newId) {
            const auto& block = mappings.numericBlock(id, air);
            if (preserveDiagnostics && block.legacyRemapping == noLegacyRemapping && (id >> 4) != 0 &&
                (&block == &air || (!mappings.hasBlockDiagnostics() && !block.air &&
                                  std::ranges::equal(block.bedrockNbt, air.bedrockNbt)))) {
                throw std::runtime_error("Missing native numeric block diagnostics");
            }
            if (world && (block.flags & unsupportedBlock)) {
                throw std::runtime_error("Unsupported Java block generation for " + std::string(block.javaName));
            }
            const auto [entry, inserted] = compacted.try_emplace(block.identity, decoded.palette.size());
            if (inserted) decoded.palette.push_back(&block);
            index->second = entry->second;
        }
        decoded.values[i] = index->second;
    }
    return decoded;
}

Section decodeSection(Tag section, const TerrainMappings& mappings, const BlockMapping& air, bool world,
                      bool preserveDiagnostics = false) {
    const auto blockStates = section.child("block_states", Type::compound);
    const auto paletteTag = blockStates ? std::optional{require(*blockStates, "palette", Type::list)}
                                        : section.child("Palette", Type::list);
    if (!paletteTag) {
        if (const auto blocks = section.child("Blocks", Type::byteArray)) {
            return decodeNumericSection(section, *blocks, mappings, air, world, preserveDiagnostics);
        }
        // Java may store sections above or below the terrain with lighting alone.
        Section lightOnly;
        lightOnly.palette.push_back(&air);
        return lightOnly;
    }

    const auto size = paletteTag->listSize(Type::compound);
    if (size > blocksPerSection) throw std::runtime_error("Java block palette has too many entries");

    std::vector<const BlockMapping*> inputPalette;
    inputPalette.reserve(size);
    paletteTag->forEachListEntry(Type::compound, [&](Tag state) {
        inputPalette.push_back(&mappings.paletteBlock(state));
    });
    if (inputPalette.empty()) return {};

    const auto verifyBlock = [&](const BlockMapping& block) {
        if (preserveDiagnostics && !mappings.hasBlockDiagnostics() && !block.air && block.identity < remappedIdentityBase &&
            std::ranges::equal(block.bedrockNbt, air.bedrockNbt)) {
            throw std::runtime_error("Missing native block diagnostics");
        }
        if (world && (block.flags & unsupportedBlock)) {
            throw std::runtime_error("Unsupported Java block generation for " + std::string(block.javaName));
        }
    };
    const auto packed = blockStates ? blockStates->child("data", Type::longArray)
                                    : section.child("BlockStates", Type::longArray);
    Section decoded;
    if (inputPalette.size() == 1 || !packed) {
        verifyBlock(*inputPalette.front());
        decoded.palette.push_back(inputPalette.front());
        return decoded;
    }

    const PackedPalette source(*packed, blocksPerSection, size, 4, true);
    std::unordered_map<std::uint32_t, std::uint16_t> compacted;
    compacted.reserve(size);
    constexpr auto unused = std::numeric_limits<std::uint16_t>::max();
    // The final index handles out-of-range Java entries, which Chunker reads as air.
    std::vector<std::uint16_t> indices(size + 1, unused);
    for (std::size_t i = 0; i < decoded.values.size(); ++i) {
        const std::size_t javaIndex = ((i >> 4) & 15) * 256 + (i & 15) * 16 + (i >> 8);
        const auto srcId = std::min(source.index(javaIndex), size);
        auto& dstId = indices[srcId];
        if (dstId == unused) {
            const auto& block = srcId == size ? air : *inputPalette[srcId];
            verifyBlock(block);
            const auto [entry, inserted] = compacted.try_emplace(block.identity, decoded.palette.size());
            if (inserted) decoded.palette.push_back(&block);
            dstId = entry->second;
        }
        decoded.values[i] = dstId;
    }
    return decoded;
}

void appendLittle(Bytes& output, std::uint32_t value) {
    for (unsigned shift = 0; shift < 32; shift += 8) output.push_back(static_cast<std::uint8_t>(value >> shift));
}

void appendGeneratedTiles(const Section& section, std::int32_t chunkX, std::int8_t sectionY,
                          std::int32_t chunkZ, const std::bitset<blocksPerSection>& explicitBeds,
                          std::map<int, Bytes>& records, const TerrainMappings& mappings) {
    if (std::ranges::none_of(section.palette, [](const BlockMapping* block) { return block->tile; })) return;

    for (std::size_t index = 0; index < section.values.size(); ++index) {
        const auto& block = *section.palette[section.values[index]];
        if (!block.tile || explicitBeds[index]) continue;
        const int phase = (block.flags & bedrockGeneratedTile) ? 256 : 0;
        auto& output = records[phase + static_cast<int>(sectionY)];
        const auto offset = output.size();
        const auto& tile = *block.tile;
        mappings.reportTileDiagnostic(tile);
        output.insert(output.end(), tile.document.begin(), tile.document.end());
        const std::array coordinates{
            static_cast<std::uint32_t>(chunkX) * 16 + static_cast<std::uint32_t>(index >> 8),
            static_cast<std::uint32_t>(sectionY) * 16 + static_cast<std::uint32_t>((index >> 4) & 15),
            static_cast<std::uint32_t>(chunkZ) * 16 + static_cast<std::uint32_t>(index & 15)
        };
        for (std::size_t axis = 0; axis < coordinates.size(); ++axis) {
            for (unsigned byte = 0; byte < 4; ++byte) {
                output[offset + tile.coordinates[axis] + byte] = static_cast<std::uint8_t>(coordinates[axis] >> (8 * byte));
            }
        }
    }
}

template<class Lookup>
void appendIndices(Bytes& output, std::size_t keyCount, bool runtime, Lookup lookup) {
    if (keyCount <= 1) {
        // Chunker writes a one-bit storage with 128 zero words even for a uniform palette.
        output.push_back(static_cast<std::uint8_t>(2 | runtime));
        output.resize(output.size() + blocksPerSection / 8, 0);
        appendLittle(output, static_cast<std::uint32_t>(keyCount));
        return;
    }

    constexpr std::array bitWidths{1u, 2u, 3u, 4u, 5u, 6u, 8u, 16u};
    const auto bits = *std::find_if(bitWidths.begin(), bitWidths.end(), [&](unsigned width) {
        return keyCount <= (1u << width);
    });
    output.push_back(static_cast<std::uint8_t>((bits << 1) | runtime));
    const std::size_t perWord = 32 / bits;
    for (std::size_t i = 0; i < blocksPerSection;) {
        const auto count = std::min(perWord, blocksPerSection - i);
        std::uint32_t word = 0;
        for (std::size_t j = 0; j < count; ++j, ++i) {
            word |= static_cast<std::uint32_t>(lookup(i)) << (j * bits);
        }
        appendLittle(output, word);
    }
    appendLittle(output, static_cast<std::uint32_t>(keyCount));
}

void appendPalette(Bytes& output, const Section& section) {
    appendIndices(output, section.palette.size(), false, [&](std::size_t i) {
        // Bedrock increases y first, then z, then x.
        const auto index = (i & 0xF00) | ((i & 15) << 4) | ((i >> 4) & 15);
        return section.values[index];
    });
    for (const auto* block : section.palette) {
        output.insert(output.end(), block->bedrockNbt.begin(), block->bedrockNbt.end());
    }
}

Bytes encodeSubchunk(const Section& section, std::int8_t y, const BlockMapping& air, const BlockMapping& water,
                     bool indexed = true) {
    const bool wet = std::any_of(section.palette.begin(), section.palette.end(), [](const BlockMapping* block) {
        return block->waterlogged;
    });
    Bytes output{static_cast<std::uint8_t>(indexed ? 9 : 8), static_cast<std::uint8_t>(wet ? 2 : 1)};
    if (indexed) output.push_back(static_cast<std::uint8_t>(y));
    appendPalette(output, section);
    if (wet) {
        Section liquid;
        liquid.palette = {&air, &water};
        for (std::size_t i = 0; i < liquid.values.size(); ++i) {
            liquid.values[i] = section.palette[section.values[i]]->waterlogged;
        }
        appendPalette(output, liquid);
    }
    return output;
}


struct Biomes {
    std::vector<const BiomeMapping*> palette;
    // Keep older 4x4x4 biome data at its original resolution.
    std::array<std::uint8_t, 64> clusters{};
    std::optional<PackedPalette> blocks;
    std::vector<std::uint8_t> columns;

    std::uint16_t index(std::size_t cell) const {
        if (!columns.empty()) return columns[(cell & 0xF0) + (cell >> 8)];
        if (blocks) {
            // Java stores x first, then z, then y. Bedrock stores y first.
            const auto javaCell = ((cell & 15) << 8) | (cell & 0xF0) | (cell >> 8);
            const auto value = blocks->index(javaCell);
            if (value >= palette.size()) throw std::runtime_error("Invalid Java biome palette index");
            return static_cast<std::uint16_t>(value);
        }
        const auto cluster = ((cell >> 10) << 4) | ((cell >> 2) & 3) << 2 | ((cell >> 6) & 3);
        return clusters[cluster];
    }
};

bool hasPerBlockBiomes(std::optional<Tag> sections) {
    if (!sections) return false;
    bool found = false;
    sections->forEachListEntry(Type::compound, [&](Tag section) {
        if (found) return;
        if (section.child("noise_biomes")) {
            found = true;
        } else if (const auto biomes = section.child("biomes", Type::compound)) {
            const auto data = biomes->child("data", Type::longArray);
            found = data && data->longArraySize() >= 64;
        }
    });
    return found;
}

Biomes readBiomes(Tag section, const TerrainMappings& mappings, bool perBlock) {
    Biomes output;
    auto biomes = section.child("biomes", Type::compound);
    if (!biomes && perBlock) {
        biomes = section.child("noise_biomes", Type::compound);
        perBlock = false;
    } else if (!biomes) {
        biomes = section;
    }
    if (!biomes) return output;
    const auto paletteTag = biomes->child("palette", Type::list);
    if (!paletteTag) return output;
    const auto size = paletteTag->listSize(Type::string);
    const auto cells = perBlock ? blocksPerSection : output.clusters.size();
    if (size > cells) throw std::runtime_error("Java biome palette has too many entries");

    std::vector<const BiomeMapping*> input;
    input.reserve(size);
    paletteTag->forEachListEntry(Type::string, [&](Tag biome) {
        input.push_back(&mappings.biome(std::string(biome.asString())));
    });
    if (input.empty()) return output;

    const auto data = biomes->child("data", Type::longArray);
    if (size == 1 || !data) {
        output.palette.push_back(input.front());
        return output;
    }

    if (perBlock) {
        // Chunker preserves the original biome palette. Keep its indices packed
        // until writing Bedrock's order, even when several sections coexist in a column.
        output.palette = std::move(input);
        output.blocks.emplace(*data, cells, size, 1);
        return output;
    }

    const PackedPalette source(*data, cells, size, 1);
    std::unordered_map<std::uint32_t, std::uint8_t> identities;
    for (std::size_t i = 0; i < cells; ++i) {
        const auto sourceIndex = source.index(((i >> 2) & 3) * 16 + (i & 3) * 4 + (i >> 4));
        if (sourceIndex >= input.size()) throw std::runtime_error("Invalid Java biome palette index");
        const auto* biome = input[sourceIndex];
        const auto [it, inserted] = identities.try_emplace(biome->identity, output.palette.size());
        if (inserted) output.palette.push_back(biome);
        output.clusters[i] = it->second;
    }
    return output;
}

std::vector<Biomes> readColumnBiomes(Tag tag, const TerrainMappings& mappings, const Dimension& dimension,
                                    const BiomeMapping& fallback, bool padBelow) {
    constexpr std::size_t sectionCount = 16;
    constexpr std::size_t cells = 64;
    const auto bytes = tag.type() == Type::byteArray ? tag.asByteArray() : std::span<const std::uint8_t>{};
    const auto length = tag.type() == Type::intArray ? tag.intArraySize() : bytes.size();
    std::vector<Biomes> output;
    output.reserve(sectionCount + (padBelow ? 4 : 0));
    std::unordered_map<int, const BiomeMapping*> ids;
    if (length != 256 && (length != sectionCount * cells || !bytes.empty())) {
        throw std::runtime_error("Unsupported Java column biome layout");
    }
    const bool horizontal = length == 256;
    for (std::size_t section = 0; section < (horizontal ? 1 : sectionCount); ++section) {
        Biomes biomes;
        std::unordered_map<std::uint32_t, std::uint8_t> identities;
        if (horizontal) biomes.columns.resize(length);
        for (std::size_t i = 0; i < (horizontal ? length : cells); ++i) {
            const auto sourceCell = horizontal ? i : section * cells + ((i >> 2) & 3) * 16 + (i & 3) * 4 + (i >> 4);
            const auto id = bytes.empty() ? tag.intAt(sourceCell) : bytes[sourceCell];
            const auto [mapping, newId] = ids.try_emplace(id);
            if (newId) mapping->second = &mappings.numericBiome(id, dimension, fallback);
            const auto* biome = mapping->second;
            const auto [index, inserted] = identities.try_emplace(biome->identity, biomes.palette.size());
            if (inserted) biomes.palette.push_back(biome);
            if (horizontal) biomes.columns[i] = index->second;
            else biomes.clusters[i] = index->second;
        }
        output.push_back(std::move(biomes));
    }
    if (padBelow) {
        const auto bottom = output.front();
        output.insert(output.begin(), 4, bottom);
    }
    return output;
}

struct ColumnTerrain {
    std::array<std::optional<std::int16_t>, 256> heights;
    std::vector<Biomes> biomes;
};

void updateHeights(ColumnTerrain& column, Tag section, const Section& blocks, std::int8_t height) {
    if (blocks.palette.empty() || std::all_of(blocks.palette.begin(), blocks.palette.end(),
                                                [](const BlockMapping* block) { return block->air; })) return;
    const auto sky = section.child("SkyLight", Type::byteArray);
    const auto block = section.child("BlockLight", Type::byteArray);
    const auto light = [](const std::optional<Tag>& tag) {
        const auto bytes = tag ? tag->asByteArray() : std::span<const std::uint8_t>{};
        if (tag && bytes.size() != blocksPerSection / 2) {
            throw std::runtime_error("Unexpected Java light array length");
        }
        return bytes;
    };
    const auto skyLight = light(sky);
    const auto blockLight = light(block);
    if (skyLight.empty() && blockLight.empty()
        && std::ranges::none_of(blocks.palette, [](const BlockMapping* kind) { return kind->slab; })) {
        return;
    }
    for (std::size_t z = 0; z < 16; ++z) {
        for (std::size_t x = 0; x < 16; ++x) {
            auto& highest = column.heights[z * 16 + x];
            for (int localY = 15; localY >= 0; --localY) {
                const auto y = static_cast<std::size_t>(localY);
                const auto blockHeight = static_cast<std::int16_t>(height * 16 + localY + 1);
                if (highest && *highest >= blockHeight) break;
                const auto& kind = *blocks.palette[blocks.values[x * 256 + y * 16 + z]];
                if (kind.air) continue;

                const auto lightIndex = y * 256 + z * 16 + x;
                const auto mask = (lightIndex & 1) == 0 ? 0x0F : 0xF0;
                if (kind.slab || (!skyLight.empty() && (skyLight[lightIndex / 2] & mask))
                              || (!blockLight.empty() && (blockLight[lightIndex / 2] & mask))) {
                    highest = blockHeight;
                    break;
                }
            }
        }
    }
}

class BiomeWriter {
public:
    BiomeWriter() = default;

    BiomeWriter(const TerrainMappings& mappings, const BedrockLevelData& settings)
        : report_(settings.reportMissing) {
        for (const auto& [source, target] : settings.options.biomeRemappings) {
            const auto& from = mappings.vanillaBiome(source);
            const auto& to = mappings.vanillaBiome(target);
            constexpr auto unsupported = std::numeric_limits<std::uint32_t>::max();
            std::string_view message;
            if (to.bedrockIds.front() == unsupported) {
                if (settings.biomeDiagnosticName) message = settings.biomeDiagnosticName(target);
                if (report_ && message.empty()) throw std::runtime_error("Missing native biome diagnostics");
            }
            const auto inserted = remappings_.try_emplace(from.identity, &to, std::string(message)).second;
            if (!inserted) throw std::runtime_error("Duplicate native biome remapping");
        }
    }

    std::uint32_t id(const BiomeMapping& biome, const BiomeMapping& fallback, const Dimension& dimension) const {
        const auto outputIndex = dimension.id < vanillaDimensionNames.size() ? dimension.id : 0;
        if (!remappings_.empty()) {
            const auto mapped = remappings_.find(biome.identity);
            if (mapped != remappings_.end()) {
                const auto id = mapped->second.target->bedrockIds[outputIndex];
                if (id != std::numeric_limits<std::uint32_t>::max()) return id;
                if (report_) report_("BIOME", mapped->second.message);
                return fallback.bedrockIds[outputIndex];
            }
        }
        // Unavailable biomes in the base table contain the three respective vanilla fallbacks.
        if (dimension.id >= vanillaDimensionNames.size() &&
            !std::ranges::all_of(biome.bedrockIds, [&](auto id) { return id == biome.bedrockIds.front(); })) {
            return fallback.bedrockIds[outputIndex];
        }
        return biome.bedrockIds[outputIndex];
    }

private:
    struct Mapping {
        const BiomeMapping* target;
        std::string message;
    };
    std::unordered_map<std::uint32_t, Mapping> remappings_;
    ConversionDiagnosticSink report_;
};

Bytes encodeColumn(const ColumnTerrain& column, const BiomeMapping& fallback, const Dimension& dimension, bool columnBiomes,
                   const BiomeWriter& biomes) {
    Bytes output;
    output.reserve(columnBiomes ? 768 : 512 + dimension.biomeHeight * 521);
    for (auto height : column.heights) {
        const auto value = static_cast<std::uint16_t>(height.value_or(0));
        output.push_back(static_cast<std::uint8_t>(value));
        output.push_back(static_cast<std::uint8_t>(value >> 8));
    }
    if (columnBiomes) {
        const auto* bottom = column.biomes.empty() ? nullptr : &column.biomes.front();
        for (std::size_t z = 0; z < 16; ++z) {
            for (std::size_t x = 0; x < 16; ++x) {
                const auto* biome = bottom && !bottom->palette.empty()
                    ? bottom->palette[bottom->index(x * 256 + z * 16)] : &fallback;
                output.push_back(static_cast<std::uint8_t>(biomes.id(*biome, fallback, dimension)));
            }
        }
        return output;
    }
    const auto count = std::min<std::size_t>(64, std::max(dimension.biomeHeight, column.biomes.size()));
    const auto present = std::min(count, column.biomes.size());
    const Biomes plains{{&fallback}, {}, {}, {}};
    std::size_t topOffset = output.size();
    for (std::size_t y = 0; y < present; ++y) {
        const auto& stored = column.biomes[y];
        const auto& palette = stored.palette.empty() ? plains : stored;
        topOffset = output.size();
        appendIndices(output, palette.palette.size(), true, [&](std::size_t i) { return palette.index(i); });
        for (const auto* entry : palette.palette) appendLittle(output, biomes.id(*entry, fallback, dimension));
    }
    const auto remaining = count - present;
    if (remaining > 0) {
        if (column.biomes.empty() || column.biomes.back().palette.empty()) {
            output.resize(output.size() + remaining, 0xFF);
        } else {
            // Padded sections repeat the encoded top palette verbatim.
            const auto end = output.size();
            const auto size = end - topOffset;
            output.resize(end + size * remaining);
            for (std::size_t y = 0; y < remaining; ++y) {
                std::copy_n(output.data() + topOffset, size, output.data() + end + size * y);
            }
        }
    }
    return output;
}

std::int32_t regionOrigin(std::string_view component) {
    std::int32_t value;
    const auto [end, error] = std::from_chars(component.data(), component.data() + component.size(), value);
    if (error != std::errc{} || end != component.data() + component.size()
        || value < std::numeric_limits<std::int32_t>::min() / 32
        || value > std::numeric_limits<std::int32_t>::max() / 32) {
        throw std::runtime_error("Invalid Anvil region coordinate");
    }
    return value * 32;
}

std::pair<std::int32_t, std::int32_t> regionPosition(const std::filesystem::path& path) {
    const auto name = path.filename().string();
    if (!name.starts_with("r.") || !name.ends_with(".mca")) {
        throw std::runtime_error("Expected a region named r.<x>.<z>.mca");
    }
    const auto coordinates = std::string_view(name).substr(2, name.size() - 6);
    const auto split = coordinates.find('.');
    if (split == std::string_view::npos) throw std::runtime_error("Missing Anvil region coordinates");
    return {regionOrigin(coordinates.substr(0, split)), regionOrigin(coordinates.substr(split + 1))};
}

void emitRecord(const BedrockRecordSink& sink, std::int32_t x, std::int32_t z, const Dimension& dimension,
                std::uint8_t kind, std::optional<std::int8_t> y, std::span<const std::uint8_t> payload) {
    std::array<std::uint8_t, 14> key{};
    const auto putLittle = [&](std::size_t offset, std::uint32_t value) {
        for (unsigned i = 0; i < 4; ++i) key[offset + i] = static_cast<std::uint8_t>(value >> (i * 8));
    };
    putLittle(0, static_cast<std::uint32_t>(x));
    putLittle(4, static_cast<std::uint32_t>(z));
    std::size_t size = 8;
    if (dimension.id != 0) {
        putLittle(size, dimension.id);
        size += 4;
    }
    key[size++] = kind;
    if (y) key[size++] = static_cast<std::uint8_t>(*y);
    sink(std::span(key).first(size), payload);
}

struct ColumnTags {
    ColumnTags() = default;

    explicit ColumnTags(Tag root) {
        std::optional<Tag> level;
        const auto readField = [&](std::string_view name, Tag tag) {
            if (name == "DataVersion") version = tag;
            else if (name == "Level" && tag.type() == Type::compound) level = tag;
            else if (name == "Sections") sections = tag;
            else if (name == "sections") {
                sections = tag;
                if (tag.type() == Type::list) modernSections = tag;
                else modernSections.reset();
            }
            else if (name == "TileEntities" || name == "block_entities") tiles = tag;
            else if (name == "Biomes") biomes = tag;
            else if (name == "Entities") entities = tag;
            else if (name == "xPos") x = tag;
            else if (name == "zPos") z = tag;
            else if (name == "status") status = tag;
            else if (name == "Status") legacyStatus = tag;
        };
        root.forEachChild(readField);
        if (level) {
            modernSections.reset();
            level->forEachChild(readField);
        }
    }

    std::optional<Tag> version, sections, modernSections, tiles, entities, biomes, x, z, status, legacyStatus;
};

bool shouldWriteColumn(const ColumnTags& column, std::int32_t x, std::int32_t z) {
    if (!column.x || !column.z) return false;
    if (column.x->asInt() != x || column.z->asInt() != z) {
        throw std::runtime_error("Java chunk coordinates do not match its region");
    }
    const auto& status = column.status ? column.status : column.legacyStatus;
    if (!status) return true;
    auto name = status->asString();
    if (name.starts_with("minecraft:")) name.remove_prefix(10);
    constexpr std::array<std::string_view, 10> unfinished{
        "empty", "structure_starts", "structure_references", "noise_biomes", "biomes",
        "noise", "surface", "carvers", "liquid_carvers", "terrain"};
    return std::ranges::find(unfinished, name) == unfinished.end();
}

struct ExplicitTile {
    Tag nbt;
    BlockEntityPosition position;
    std::string_view bedrockId;
    std::string_view blockState;
    bool omitted = false;
};

std::string_view legacyBlockEntityId(std::string_view name) {
    constexpr std::pair<std::string_view, std::string_view> ids[]{
        {"Airportal", "EndPortal"}, {"Banner", "Banner"}, {"Beacon", "Beacon"}, {"Bed", "Bed"},
        {"Cauldron", "BrewingStand"}, {"Chest", "Chest"}, {"Comparator", "Comparator"},
        {"Control", "CommandBlock"}, {"DLDetector", "DaylightDetector"}, {"Dropper", "Dropper"},
        {"EnchantTable", "EnchantTable"}, {"EndGateway", "EndGateway"}, {"EnderChest", "EnderChest"},
        {"Furnace", "Furnace"}, {"Hopper", "Hopper"}, {"MobSpawner", "MobSpawner"}, {"RecordPlayer", "Jukebox"},
        {"Shulker", "ShulkerBox"}, {"Sign", "Sign"}, {"Skull", "Skull"}, {"Structure", "StructureBlock"},
        {"Trap", "Dispenser"}, {"TrappedChest", "Chest"}
    };
    const auto match = std::ranges::find(ids, name, [](const auto& entry) { return entry.first; });
    return match == std::end(ids) ? std::string_view{} : match->second;
}

std::optional<std::string> registeredTileKey(std::string_view id, const BedrockLevelData& settings) {
    auto name = javaStringToUtf8(id);
    const auto javaVersion = settings.versions.java;
    if (javaVersion >= 1519) {
        for (auto& ch : name) {
            if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
            if (static_cast<unsigned char>(ch) >= 0x80) throw std::runtime_error("Cannot normalize a non-ASCII Java block entity identifier");
        }
    }
    if (javaVersion >= 819 && name.find(':') == name.npos) name.insert(0, "minecraft:");
    if (javaVersion < 1519) {
        const auto& aliases = settings.blockEntityRegistry->legacyNames;
        if (const auto found = aliases.find(name); found != aliases.end()) return found->second;
        if (javaVersion >= 819) return std::nullopt;
    }
    return name;
}

void reportUnknownTile(std::optional<std::string> name, Tag tile, const ConversionDiagnosticSink& report) {
    if (!name) {
        name.emplace();
        appendJavaDiagnosticSnbt(*name, tile);
    }
    report("BLOCK_ENTITY", *name);
}

std::vector<ExplicitTile> readExplicitTiles(std::optional<Tag> entities, std::int32_t x, std::int32_t z,
                                           const BedrockLevelData& settings) {
    std::vector<ExplicitTile> result;
    const auto javaVersion = settings.versions.java;
    if (entities) {
        entities->forEachListEntry(Type::compound, [&](Tag tile) {
            std::optional<Tag> id, tileX, tileY, tileZ;
            tile.forEachChild([&](std::string_view field, Tag value) {
                if (field == "id") id = value;
                else if (field == "x") tileX = value;
                else if (field == "y") tileY = value;
                else if (field == "z") tileZ = value;
            });
            if (id && id->type() != Type::string) id.reset();
            std::optional<std::string> key;
            if (settings.blockEntityRegistry) {
                if (id) key = registeredTileKey(id->asString(), settings);
                if (!key || !settings.blockEntityRegistry->keys.contains(*key)) {
                    const auto& report = settings.reportMissing ? settings.reportMissing : settings.reportConversionWarning;
                    if (report) reportUnknownTile(std::move(key), tile, report);
                    return;
                }
            }
            const std::string_view name = key ? std::string_view(*key) : (id ? id->asString() : std::string_view{});
            const bool legacyKey = javaVersion < 819 || (key && javaVersion < 1519);
            // Chunker drops Java's transient moving-piston block entity when converting formats.
            if (name == "minecraft:piston" || (legacyKey && name == "Piston")) return;
            auto bedrockId = blockEntityId(name);
            if (bedrockId.empty() && legacyKey) bedrockId = legacyBlockEntityId(name);
            if (name == "minecraft:brushable_block") bedrockId = "BrushableBlock";
            if (name == "minecraft:mob_spawner") bedrockId = "MobSpawner";
            if (name == "minecraft:bed") bedrockId = "Bed";
            if (name == "minecraft:banner") bedrockId = "Banner";
            if (name == "minecraft:skull") bedrockId = "Skull";
            if (name == "minecraft:sign") bedrockId = "Sign";
            if (name == "minecraft:flower_pot" || name == "FlowerPot") bedrockId = "FlowerPot";
            if (name == "minecraft:noteblock" || name == "Music") bedrockId = "Music";
            if (name == "minecraft:hanging_sign") bedrockId = "HangingSign";
            if (bedrockId.empty()) {
                throw std::runtime_error("Unsupported Java block entities: " +
                                         std::string(name.empty() ? "(missing id)" : name));
            }
            const auto coordinate = [](std::optional<Tag> field) {
                if (!field || field->type() != Type::integer) throw std::runtime_error("Invalid Java block entity coordinates");
                return field->asInt();
            };
            ExplicitTile item{tile, {coordinate(tileX), coordinate(tileY), coordinate(tileZ)}, bedrockId, {}};
            if ((item.position.x >> 4) != x || (item.position.z >> 4) != z) {
                throw std::runtime_error("Native block entity coordinates do not match its Java column");
            }
            result.push_back(item);
        });
    }
    return result;
}

std::bitset<blocksPerSection> matchExplicitTiles(std::vector<ExplicitTile>& tiles, const Section& blocks,
                                                std::int8_t sectionY, const BlockMapping& air) {
    constexpr std::string_view independentTileTypes[]{
        "Barrel", "BlastFurnace", "BrewingStand", "Dispenser", "Dropper", "EnderChest",
        "Furnace", "HangingSign", "Hopper", "Sign", "Smoker"
    };
    std::bitset<blocksPerSection> explicitBeds;
    if (blocks.palette.empty()) return explicitBeds;
    for (auto& tile : tiles) {
        if ((tile.position.y >> 4) != sectionY) continue;
        const auto index = ((tile.position.x & 15) * 16 + (tile.position.y & 15)) * 16 + (tile.position.z & 15);
        const auto& mapping = *blocks.palette[blocks.values[index]];
        const bool mappedToAir = [&] {
            if (mapping.identity < remappedIdentityBase) return false;
            const auto bedrock = Tag::root(mapping.bedrockNbt, std::endian::little);
            const auto name = bedrock.child("name", Type::string);
            return name && name->asString() == "minecraft:air";
        }();
        if (mapping.air || mappedToAir || std::ranges::equal(mapping.bedrockNbt, air.bedrockNbt)) {
            tile.omitted = true;
            continue;
        }
        const auto state = mapping.javaName;
        if (tile.bedrockId == "Bed" && isColoredBlock(state, "_bed")) {
            tile.blockState = state;
            explicitBeds.set(index);
        } else if ((tile.bedrockId == "Banner" && isColoredBlock(state, "_banner"))
                   || (tile.bedrockId == "Skull" && (isColoredBlock(state, "_skull") || isColoredBlock(state, "_head")))
                   || blockEntityId(state) == tile.bedrockId) {
            tile.blockState = state;
        } else if (tile.bedrockId == "Chest") {
            // Chunker still writes the inventory when a world editor left the
            // chest NBT under a different block. There is no paired chest state.
            tile.blockState = "minecraft:chest[type=single]";
        } else if (std::ranges::find(independentTileTypes, tile.bedrockId) != std::end(independentTileTypes)) {
            // These payloads use the block entity's fields even after its original block is replaced.
            tile.blockState = state;
        }
    }
    return explicitBeds;
}

struct Actor {
    std::uint32_t id;
    Bytes nbt;
};

struct ColumnEntities {
    std::vector<Actor> actors;
    std::vector<EncodedFrame> frames;
};

struct WorldWriting {
    const BedrockLevelData& settings;
    const MapIndices& maps;
    const BedrockRecordSink& merge;
    std::uint32_t nextActor = 0;
};

ColumnEntities readEntities(std::optional<Tag> entities, std::int32_t x, std::int32_t z, WorldWriting& world) {
    ColumnEntities output;
    if (!entities) return output;
    entities->forEachListEntry(Type::compound, [&](Tag entity) {
        const auto name = entity.child("id", Type::string);
        if (!name) {
            if (world.settings.reportMissing) throw std::runtime_error("Missing native entity diagnostics");
            return;
        }
        auto id = name->asString();
        if (id.starts_with("minecraft:")) id.remove_prefix(10);
        if (world.settings.versions.java < 819) {
            if (id == "ItemFrame") id = "item_frame";
            if (id == "Painting") id = "painting";
        }
        if (id == "item_frame" || id == "glow_item_frame") {
            auto frame = world.settings.frame(entity, id == "glow_item_frame", world.maps);
            if (frame.nbt.empty()) {
                const auto& warn = world.settings.reportMissing ? world.settings.reportMissing
                                                                : world.settings.reportConversionWarning;
                if (warn) warn("BLOCK_ENTITY", "BedrockGlowItemFrameBlockEntity");
            }
            // Chunker places the frame block at the local X/Z within the entity's
            // column while writing the original coordinates into the block entity.
            if ((frame.y >> 4) < -128 || (frame.y >> 4) > 127) {
                throw std::runtime_error("Item frame tile height exceeds the Bedrock subchunk index");
            }
            output.frames.push_back(std::move(frame));
        } else if (id == "painting" || (id == "cushion" && world.settings.versions.java >= 5023 &&
                                        world.settings.versions.bedrockProtocol >= 2168)) {
            if (!world.settings.actor) throw std::runtime_error("Native world rules are missing actor mappings");
            if (world.nextActor == std::numeric_limits<std::uint32_t>::max()) {
                throw std::runtime_error("Too many Bedrock actors");
            }
            auto nbt = world.settings.actor(entity, id, world.nextActor, x, z);
            output.actors.push_back({world.nextActor++, std::move(nbt)});
        } else if (world.settings.reportMissing) {
            const auto& lookup = world.settings.entityDiagnosticName;
            const auto diagnostic = lookup ? lookup(name->asString()) : std::string_view{};
            if (diagnostic.empty()) throw std::runtime_error("Missing native entity diagnostics");
            world.settings.reportMissing("ENTITY", diagnostic);
        }
    });
    return output;
}

void compactPalette(Section& section) {
    constexpr auto unused = std::numeric_limits<std::uint16_t>::max();
    std::vector<std::uint16_t> indices(section.palette.size(), unused);
    std::vector<const BlockMapping*> palette;
    palette.reserve(section.palette.size());
    for (auto& index : section.values) {
        auto& next = indices[index];
        if (next == unused) {
            next = static_cast<std::uint16_t>(palette.size());
            palette.push_back(section.palette[index]);
        }
        index = next;
    }
    section.palette = std::move(palette);
}

std::string_view blockType(std::string_view state) {
    return state.substr(0, state.find('['));
}

std::string blockWithProperties(std::string_view state, std::string_view type,
                                std::initializer_list<std::pair<std::string_view, std::string_view>> replacements) {
    std::map<std::string_view, std::string_view> properties;
    const auto offset = state.find('[');
    if (offset != std::string_view::npos && state.ends_with(']')) {
        auto props = state.substr(offset + 1, state.size() - offset - 2);
        while (!props.empty()) {
            const auto entry = props.substr(0, props.find(','));
            const auto equal = entry.find('=');
            if (equal != std::string_view::npos) properties.emplace(entry.substr(0, equal), entry.substr(equal + 1));
            if (entry.size() == props.size()) break;
            props.remove_prefix(entry.size() + 1);
        }
    }
    for (const auto& [key, value] : replacements) properties.insert_or_assign(key, value);
    std::string result(type);
    if (properties.empty()) return result;
    result.push_back('[');
    for (const auto& [key, value] : properties) {
        result.append(key).append("=").append(value).append(",");
    }
    result.back() = ']';
    return result;
}

void replaceBlock(Section& section, std::size_t position, const BlockMapping& replacement) {
    const auto entry = std::ranges::find(section.palette, replacement.identity, &BlockMapping::identity);
    section.values[position] = static_cast<std::uint16_t>(entry - section.palette.begin());
    if (entry == section.palette.end()) section.palette.push_back(&replacement);
}

using LegacySections = std::map<int, Section>;

LegacySections readLegacySections(std::optional<Tag> sections, const TerrainMappings& mappings, const BlockMapping& air,
                                  bool world, bool preserveDiagnostics = false) {
    LegacySections result;
    if (sections) sections->forEachListEntry(Type::compound, [&](Tag section) {
        const auto height = section.child("Y");
        if (!height) return;
        const auto y = static_cast<std::int8_t>(height->asInteger());
        auto blocks = decodeSection(section, mappings, air, world, preserveDiagnostics);
        if (!result.try_emplace(y, std::move(blocks)).second) throw std::runtime_error("Duplicate Java section height");
    });
    return result;
}

bool keepColumn(const DimensionPruning* pruning, std::int32_t x, std::int32_t z) {
    if (!pruning) return true;
    const auto contains = std::ranges::any_of(pruning->regions, [&](const PruningRegion& region) {
        return x >= region.minX && x <= region.maxX && z >= region.minZ && z <= region.maxZ;
    });
    return contains == pruning->include;
}

bool keepRegion(const DimensionPruning* pruning, std::int32_t x, std::int32_t z) {
    if (!pruning) return true;
    const auto maxX = x + 31;
    const auto maxZ = z + 31;
    if (pruning->include) {
        return std::ranges::any_of(pruning->regions, [&](const PruningRegion& region) {
            return maxX >= region.minX && x <= region.maxX && maxZ >= region.minZ && z <= region.maxZ;
        });
    }
    return std::ranges::none_of(pruning->regions, [&](const PruningRegion& region) {
        return x >= region.minX && maxX <= region.maxX && z >= region.minZ && maxZ <= region.maxZ;
    });
}

class LegacyNeighborhood {
public:
    LegacyNeighborhood(const std::filesystem::path& region, AnvilRegion* terrain, const TerrainMappings& mappings,
                       const BlockMapping& air, int x, int z, LegacySections center, const DimensionPruning* pruning)
        : region_(region), terrain_(terrain), mappings_(mappings), air_(air), chunkX_(x), chunkZ_(z),
          center_(std::move(center)), pruning_(pruning) {}

    const Section& section(int y) const { return center_.at(y); }

    const BlockMapping& block(int x, int y, int z) {
        const auto dx = x >> 4;
        const auto dz = z >> 4;
        const auto& column = dx == 0 && dz == 0 ? center_ : neighbor(dx, dz);
        const auto section = column.find(y >> 4);
        if (section == column.end() || section->second.palette.empty()) return air_;
        const auto& blocks = section->second;
        return *blocks.palette[blocks.values[((x & 15) * 16 + (y & 15)) * 16 + (z & 15)]];
    }

private:
    const LegacySections& neighbor(int dx, int dz) {
        auto [entry, newNeighbor] = neighbors_.try_emplace({dx, dz});
        if (!newNeighbor || !terrain_) return entry->second;
        const auto x = chunkX_ + dx;
        const auto z = chunkZ_ + dz;
        if (!keepColumn(pruning_, x, z)) return entry->second;
        std::optional<Bytes> nbt;
        if ((x >> 5) == (chunkX_ >> 5) && (z >> 5) == (chunkZ_ >> 5)) {
            nbt = terrain_->readChunk(x, z);
        } else {
            const auto path = region_.parent_path() / ("r." + std::to_string(x >> 5) + "." + std::to_string(z >> 5) + ".mca");
            if (std::filesystem::is_regular_file(path)) nbt = AnvilRegion(path).readChunk(x, z);
        }
        if (nbt) {
            const auto tags = ColumnTags(Tag::root(*nbt, std::endian::big));
            entry->second = readLegacySections(tags.sections, mappings_, air_, false);
        }
        return entry->second;
    }

    const std::filesystem::path& region_;
    AnvilRegion* terrain_;
    const TerrainMappings& mappings_;
    const BlockMapping& air_;
    int chunkX_;
    int chunkZ_;
    LegacySections center_;
    const DimensionPruning* pruning_;
    std::map<std::pair<int, int>, LegacySections> neighbors_;
};

constexpr std::array<std::string_view, 4> facingNames{"north", "east", "south", "west"};
constexpr std::array<std::pair<int, int>, 4> facingOffsets{{{0, -1}, {1, 0}, {0, 1}, {-1, 0}}};

std::string legacyDoorState(const BlockMapping& current, const BlockMapping& other) {
    if (!blockType(other.javaName).ends_with("_door")) return {};
    const auto top = blockProperty(current.javaName, "half") == "upper";
    const auto& bottom = top ? other : current;
    const auto& upper = top ? current : other;
    return std::string(blockType(current.javaName)) + "[facing=" + std::string(blockProperty(bottom.javaName, "facing"))
        + (top ? ",half=upper" : ",half=lower") + ",hinge=" + std::string(blockProperty(upper.javaName, "hinge"))
        + ",open=" + std::string(blockProperty(bottom.javaName, "open"))
        + ",powered=" + std::string(blockProperty(current.javaName, "powered")) + "]";
}

std::string legacyChestState(const BlockMapping& chest, LegacyNeighborhood& neighborhood, int x, int y, int z) {
    const auto facing = std::ranges::find(facingNames, blockProperty(chest.javaName, "facing"));
    if (facing == facingNames.end()) return {};
    const auto facingIndex = facing - facingNames.begin();
    const auto name = blockType(chest.javaName);
    for (const int turn : {3, 1}) {
        const auto [dx, dz] = facingOffsets[(facingIndex + turn) % facingOffsets.size()];
        if (blockType(neighborhood.block(x + dx, y, z + dz).javaName) == name) {
            return std::string(name) + "[facing=" + std::string(*facing)
                + (turn == 3 ? ",type=right" : ",type=left") + ",waterlogged=false]";
        }
    }
    return {};
}

std::string legacyWallState(std::string_view name, LegacyNeighborhood& neighborhood, int x, int y, int z) {
    const auto& above = neighborhood.block(x, y + 1, z);
    const auto aboveType = blockType(above.javaName);
    std::array<std::string_view, 4> heights;
    unsigned sides = 0;
    for (std::size_t i = 0; i < heights.size(); ++i) {
        const auto [dx, dz] = facingOffsets[i];
        const auto& adjacent = neighborhood.block(x + dx, y, z + dz);
        const auto adjacentType = blockType(adjacent.javaName);
        if (adjacentType.ends_with("_wall")) {
            const auto adjacentAbove = blockType(neighborhood.block(x + dx, y + 1, z + dz).javaName);
            heights[i] = aboveType.ends_with("_wall") && adjacentAbove.ends_with("_wall") ? "tall" : "low";
        } else if ((adjacent.flags & solidBlock) || adjacentType.ends_with("_pane") ||
                   adjacentType.ends_with("_fence_gate") || adjacentType == "minecraft:iron_bars") {
            heights[i] = "low";
        } else {
            heights[i] = "none";
        }
        if (heights[i] != "none") sides |= 1U << i;
    }
    const auto straight = sides == 0b0101 || sides == 0b1010;
    const auto post = !straight || (above.flags & solidBlock) || aboveType.ends_with("_wall") ||
        (aboveType.ends_with("_fence") && aboveType != "minecraft:nether_brick_fence");
    return std::string(name) + "[east=" + std::string(heights[1]) + ",north=" + std::string(heights[0])
        + ",south=" + std::string(heights[2]) + (post ? ",up=true" : ",up=false")
        + ",waterlogged=false,west=" + std::string(heights[3]) + "]";
}

bool isPane(std::string_view name) {
    return name.ends_with("_pane") || name == "minecraft:iron_bars";
}

bool isTallPlant(std::string_view name) {
    constexpr std::array plants{"minecraft:sunflower", "minecraft:lilac", "minecraft:tall_grass",
                                "minecraft:large_fern", "minecraft:rose_bush", "minecraft:peony"};
    return std::ranges::find(plants, name) != plants.end();
}

std::string legacyFenceOrPane(const BlockMapping& block, LegacyNeighborhood& neighborhood, int x, int y, int z) {
    const auto type = blockType(block.javaName);
    std::array<std::string_view, 4> sides;
    for (std::size_t i = 0; i < sides.size(); ++i) {
        const auto [dx, dz] = facingOffsets[i];
        const auto& adjacent = neighborhood.block(x + dx, y, z + dz);
        const auto neighbor = blockType(adjacent.javaName);
        bool connect = (adjacent.flags & solidBlock) != 0;
        if (isPane(type)) {
            connect = connect || isPane(neighbor) || neighbor.ends_with("_wall");
        } else if (neighbor.ends_with("_fence_gate")) {
            const auto facing = blockProperty(adjacent.javaName, "facing");
            connect = (facing == "north" || facing == "south") != (i % 2 == 0);
        } else if (neighbor.ends_with("_fence")) {
            constexpr auto netherFence = "minecraft:nether_brick_fence";
            connect = (type == netherFence) == (neighbor == netherFence);
        }
        sides[i] = connect ? "true" : "false";
    }
    return blockWithProperties(block.javaName, type, {{"east", sides[1]}, {"north", sides[0]},
                                                     {"south", sides[2]}, {"west", sides[3]}});
}

std::string legacyStairState(const BlockMapping& stair, LegacyNeighborhood& neighborhood, int x, int y, int z) {
    const auto facing = std::ranges::find(facingNames, blockProperty(stair.javaName, "facing"));
    if (facing == facingNames.end()) return {};
    const auto index = facing - facingNames.begin();
    const auto half = blockProperty(stair.javaName, "half");
    for (const auto turn : {0, 2}) {
        const auto [dx, dz] = facingOffsets[(index + turn) % 4];
        const auto& relative = neighborhood.block(x + dx, y, z + dz);
        if (!blockType(relative.javaName).ends_with("_stairs") || blockProperty(relative.javaName, "half") != half) continue;
        const auto direction = std::ranges::find(facingNames, blockProperty(relative.javaName, "facing"));
        if (direction == facingNames.end()) continue;
        const auto side = direction - facingNames.begin();
        if ((side % 2) == (index % 2)) continue;
        const auto [ox, oz] = facingOffsets[(side + turn) % 4];
        const auto& opposite = neighborhood.block(x + ox, y, z + oz);
        if (blockType(opposite.javaName).ends_with("_stairs") &&
            blockProperty(opposite.javaName, "facing") == *direction &&
            blockProperty(opposite.javaName, "half") == half) continue;
        const auto left = side == (index + 3) % 4;
        const auto shape = turn == 0 ? (left ? "outer_left" : "outer_right") : (left ? "inner_left" : "inner_right");
        return blockWithProperties(stair.javaName, blockType(stair.javaName), {{"shape", shape}});
    }
    return {};
}

std::string legacyChorusState(const BlockMapping& block, LegacyNeighborhood& neighborhood, int x, int y, int z) {
    const auto connects = [](const BlockMapping& adjacent) {
        const auto type = blockType(adjacent.javaName);
        return type == "minecraft:chorus_plant" || type == "minecraft:chorus_flower";
    };
    const auto& below = neighborhood.block(x, y - 1, z);
    return blockWithProperties(block.javaName, blockType(block.javaName),
        {{"down", connects(below) || blockType(below.javaName) == "minecraft:end_stone" ? "true" : "false"},
         {"east", connects(neighborhood.block(x + 1, y, z)) ? "true" : "false"},
         {"north", connects(neighborhood.block(x, y, z - 1)) ? "true" : "false"},
         {"south", connects(neighborhood.block(x, y, z + 1)) ? "true" : "false"},
         {"up", connects(neighborhood.block(x, y + 1, z)) ? "true" : "false"},
         {"west", connects(neighborhood.block(x - 1, y, z)) ? "true" : "false"}});
}

std::string legacyRedstoneState(const BlockMapping& block, LegacyNeighborhood& neighborhood, int x, int y, int z) {
    const auto connects = [](const BlockMapping& neighbor, std::size_t direction) {
        if (!(neighbor.flags & redstoneConnectable)) return false;
        const auto name = blockType(neighbor.javaName);
        const auto facing = blockProperty(neighbor.javaName, "facing");
        if (name == "minecraft:repeater") {
            return (direction % 2 == 0) == (facing == "north" || facing == "south");
        }
        if (name == "minecraft:observer") return facing == facingNames[direction];
        return true;
    };
    const auto ceiling = (neighborhood.block(x, y + 1, z).flags & solidBlock) != 0;
    std::array<std::string_view, 4> sides;
    for (std::size_t i = 0; i < sides.size(); ++i) {
        const auto [dx, dz] = facingOffsets[i];
        const auto& adjacent = neighborhood.block(x + dx, y, z + dz);
        if (connects(adjacent, i)) sides[i] = "side";
        else if (!ceiling && connects(neighborhood.block(x + dx, y + 1, z + dz), i)) sides[i] = "up";
        else if (!(adjacent.flags & solidBlock) && connects(neighborhood.block(x + dx, y - 1, z + dz), i)) sides[i] = "side";
        else sides[i] = "none";
    }
    const auto noNorthSouth = sides[0] == "none" && sides[2] == "none";
    const auto noEastWest = sides[1] == "none" && sides[3] == "none";
    for (std::size_t i = 0; i < sides.size(); ++i) {
        if (sides[i] == "none" && (i % 2 == 0 ? noEastWest : noNorthSouth)) sides[i] = "side";
    }
    return blockWithProperties(block.javaName, blockType(block.javaName),
                               {{"east", sides[1]}, {"north", sides[0]}, {"south", sides[2]}, {"west", sides[3]}});
}

bool hasSnowState(std::string_view name) {
    return name == "minecraft:grass_block" || name == "minecraft:podzol" || name == "minecraft:mycelium";
}

void updateLegacyConnections(Section& section, std::int8_t sectionY, LegacyNeighborhood& neighborhood,
                             const TerrainMappings& mappings) {
    const auto needsUpdate = [](const BlockMapping* block) {
        const auto name = blockType(block->javaName);
        return name.ends_with("_door") || name.ends_with("_wall") || name.ends_with("_fence") ||
            name.ends_with("_stairs") || isPane(name) || isTallPlant(name) ||
            name == "minecraft:chest" || name == "minecraft:trapped_chest" || hasSnowState(name) ||
            name == "minecraft:chorus_plant" || name == "minecraft:redstone_wire";
    };
    std::vector<std::uint8_t> changes;
    changes.reserve(section.palette.size());
    for (const auto* block : section.palette) changes.push_back(needsUpdate(block));
    if (std::ranges::none_of(changes, [](auto change) { return change != 0; })) return;
    bool changed = false;
    for (std::size_t i = 0; i < section.values.size(); ++i) {
        const auto index = section.values[i];
        if (!changes[index]) continue;
        const auto* original = section.palette[index];
        const auto* preserveFrom = original;
        const int x = i >> 8;
        const int y = sectionY * 16 + ((i >> 4) & 15);
        const int z = i & 15;
        const auto type = blockType(original->javaName);
        std::string state;
        if (type.ends_with("_door")) {
            const auto offset = blockProperty(original->javaName, "half") == "upper" ? -1 : 1;
            state = legacyDoorState(*original, neighborhood.block(x, y + offset, z));
        } else if (type.ends_with("_wall")) {
            state = legacyWallState(type, neighborhood, x, y, z);
        } else if (isPane(type) || type.ends_with("_fence")) {
            state = legacyFenceOrPane(*original, neighborhood, x, y, z);
        } else if (type.ends_with("_stairs")) {
            state = legacyStairState(*original, neighborhood, x, y, z);
        } else if (hasSnowState(type)) {
            const auto above = blockType(neighborhood.block(x, y + 1, z).javaName);
            const std::string_view snowy = above == "minecraft:snow" || above == "minecraft:snow_block" ? "true" : "false";
            if (blockProperty(original->javaName, "snowy") != snowy) {
                state = blockWithProperties(original->javaName, type, {{"snowy", snowy}});
            }
        } else if (type == "minecraft:chorus_plant") {
            state = legacyChorusState(*original, neighborhood, x, y, z);
        } else if (type == "minecraft:redstone_wire") {
            state = legacyRedstoneState(*original, neighborhood, x, y, z);
        } else if (isTallPlant(type)) {
            if (blockProperty(original->javaName, "half") == "upper") {
                const auto& below = neighborhood.block(x, y - 1, z);
                const auto plant = blockType(below.javaName);
                if (isTallPlant(plant)) {
                    preserveFrom = &below;
                    state = blockWithProperties(below.javaName, plant, {{"half", "upper"}});
                }
            }
        } else {
            state = legacyChestState(*original, neighborhood, x, y, z);
        }
        if (state.empty()) continue;
        replaceBlock(section, i, mappings.legacyReplacement(*preserveFrom, mappings.block(state)));
        changed = true;
    }
    if (changed) compactPalette(section);
}

bool isLegacyTile(std::string_view id) {
    return id == "FlowerPot" || id == "Music";
}

void placeLegacyTiles(Section& section, std::int8_t y, const std::vector<ExplicitTile>& tiles,
                     const TerrainMappings& mappings, const BlockMapping& air) {
    bool placed = false;
    for (const auto& tile : tiles) {
        if ((tile.position.y >> 4) != y) continue;
        if (!isLegacyTile(tile.bedrockId) && tile.bedrockId != "Bed" && tile.bedrockId != "Banner" &&
            tile.bedrockId != "Skull") continue;
        const auto position = ((tile.position.x & 15) * 16 + (tile.position.y & 15)) * 16 + (tile.position.z & 15);
        const BlockMapping* replacement = nullptr;
        if (tile.bedrockId == "FlowerPot") {
            if (const auto plant = tile.nbt.child("Item", Type::string)) {
                const auto data = tile.nbt.child("Data", Type::integer);
                const auto key = "#pot/" + std::string(plant->asString()) + "/" + std::to_string(data ? data->asInt() : 0);
                replacement = mappings.findBlock(key);
            }
        } else if (!section.palette.empty()) {
            const auto& original = *section.palette[section.values[position]];
            const auto state = original.javaName;
            const auto name = blockType(state);
            if (tile.bedrockId == "Music" && name == "minecraft:note_block") {
                const auto note = tile.nbt.child("note", Type::byte);
                replacement = mappings.findBlock("#note/" + std::to_string(note ? note->asByte() : 0));
            } else if (tile.bedrockId == "Skull" && (name.ends_with("_skull") || name.ends_with("_head"))) {
                constexpr std::array<std::string_view, 6> heads{"skeleton", "wither_skeleton", "zombie", "player", "creeper", "dragon"};
                const auto skull = tile.nbt.child("SkullType", Type::byte);
                const auto id = skull ? skull->asByte() : 0;
                if (id >= 0 && static_cast<std::size_t>(id) < heads.size()) {
                    const auto wall = !blockProperty(state, "facing").empty();
                    const auto type = "minecraft:" + std::string(heads[id]) + (wall ? "_wall" : "") + (id < 2 ? "_skull" : "_head");
                    const auto angle = tile.nbt.child("Rot", Type::byte);
                    if (wall) {
                        replacement = mappings.findBlock(blockWithProperties(state, type, {}));
                    } else {
                        const auto rotation = std::to_string((angle ? angle->asByte() : 0) & 15);
                        replacement = mappings.findBlock(blockWithProperties(state, type, {{"rotation", rotation}}));
                    }
                }
            } else if ((tile.bedrockId == "Banner" && name.ends_with("_banner")) ||
                       (tile.bedrockId == "Bed" && name.ends_with("_bed"))) {
                constexpr std::array<std::string_view, 16> colors{"white", "orange", "magenta", "light_blue", "yellow", "lime",
                    "pink", "gray", "light_gray", "cyan", "purple", "blue", "brown", "green", "red", "black"};
                const auto banner = tile.bedrockId == "Banner";
                const auto color = tile.nbt.child(banner ? "Base" : "color", Type::integer);
                const auto number = color ? color->asInt() : 0;
                if (number >= 0 && static_cast<std::size_t>(number) < colors.size() && (color || !banner)) {
                    const auto suffix = banner ? (name.ends_with("_wall_banner") ? "_wall_banner" : "_banner") : "_bed";
                    const auto type = "minecraft:" + std::string(colors[banner ? 15 - number : number]) + suffix;
                    replacement = mappings.findBlock(blockWithProperties(state, type, {}));
                }
            }
        }
        if (!replacement) continue;
        if (section.palette.empty()) section.palette.push_back(&air);
        if (tile.bedrockId != "FlowerPot") {
            replacement = &mappings.legacyReplacement(*section.palette[section.values[position]], *replacement);
        }
        replaceBlock(section, position, *replacement);
        placed = true;
    }
    if (placed) compactPalette(section);
}

void placeFrames(Section& section, std::int8_t y, const std::vector<EncodedFrame>& frames,
                 const TerrainMappings& mappings, const BlockMapping& air) {
    bool placed = false;
    for (const auto& frame : frames) {
        if ((frame.y >> 4) != y) continue;
        if (section.palette.empty()) section.palette.push_back(&air);
        const auto index = ((frame.x & 15) * 16 + (frame.y & 15)) * 16 + (frame.z & 15);
        const auto original = section.palette[section.values[index]];
        const auto flags = (frame.glowing ? 2 : 0) | (original->waterlogged ? 1 : 0);
        const auto& mapping = mappings.block("#frame/" + std::to_string(frame.facing) + "/" + std::to_string(flags));
        const auto found = std::ranges::find(section.palette, &mapping);
        section.values[index] = static_cast<std::uint16_t>(found - section.palette.begin());
        if (found == section.palette.end()) section.palette.push_back(&mapping);
        placed = true;
    }
    if (!placed) return;

    compactPalette(section);
}

void emitActors(const BedrockRecordSink& sink, std::int32_t protocol, const std::vector<Actor>& actors, std::int32_t x, std::int32_t z,
                const Dimension& dimension) {
    if (protocol < 503) {
        Bytes entities;
        for (const auto& actor : actors) entities.insert(entities.end(), actor.nbt.begin(), actor.nbt.end());
        emitRecord(sink, x, z, dimension, 0x32, std::nullopt, entities);
        return;
    }
    Bytes digestKey{'d', 'i', 'g', 'p'};
    appendLittle(digestKey, static_cast<std::uint32_t>(x));
    appendLittle(digestKey, static_cast<std::uint32_t>(z));
    if (dimension.id != 0) appendLittle(digestKey, dimension.id);
    Bytes digest;
    for (const auto& actor : actors) {
        const auto storageKey = 0x100000000ULL | actor.id;
        constexpr std::string_view prefix = "actorprefix";
        Bytes key(prefix.begin(), prefix.end());
        for (int shift = 56; shift >= 0; shift -= 8) key.push_back(static_cast<std::uint8_t>(storageKey >> shift));
        sink(key, actor.nbt);
        digest.insert(digest.end(), key.begin() + prefix.size(), key.end());
    }
    sink(digestKey, digest);
}

void writeRegion(const std::filesystem::path& region, const TerrainMappings& mappings,
                 const BedrockRecordSink& sink, const Dimension& source, const Dimension& dimension, const BiomeWriter& biomes,
                 WorldWriting* world, std::bitset<1024>* mergedColumns = nullptr) {
    const auto [originX, originZ] = regionPosition(region);
    const auto* settings = world ? &world->settings : nullptr;
    const auto findPruning = [&]() -> const DimensionPruning* {
        if (!settings || settings->options.pruning.empty()) return nullptr;
        const auto found = settings->options.pruning.find(source.identifier);
        return found == settings->options.pruning.end() || found->second.regions.empty() ? nullptr : &found->second;
    };
    const auto* pruning = findPruning();
    if (!keepRegion(pruning, originX, originZ)) return;
    const auto protocol = mappings.versions().bedrockProtocol;
    const bool indexedSubchunks = protocol >= 465;
    const auto& air = mappings.block("minecraft:air");
    const auto& sourceWater = mappings.block("minecraft:water[level=0]");
    const auto getFallback = [&](const Dimension& entry) -> const BiomeMapping& {
        if (entry.id < vanillaDimensionNames.size()) return mappings.biome(entry.fallbackBiome);
        const auto& biome = mappings.vanillaBiome(entry.fallbackBiome);
        if (biome.bedrockIds.front() == std::numeric_limits<std::uint32_t>::max()) {
            throw std::runtime_error("Custom dimension fallback biome is unavailable in Bedrock");
        }
        return biome;
    };
    const auto& fallback = getFallback(dimension);
    const auto& sourceFallback = dimension.id == source.id ? fallback : getFallback(source);
    std::optional<AnvilRegion> terrain, entities;
    if (!world || std::filesystem::exists(region)) terrain.emplace(region);
    if (world) {
        const auto external = region.parent_path().parent_path() / "entities" / region.filename();
        if (std::filesystem::exists(external)) entities.emplace(external);
    }
    for (std::int32_t z = 0; z < 32; ++z) {
        for (std::int32_t x = 0; x < 32; ++x) {
            const auto chunkX = originX + x;
            const auto chunkZ = originZ + z;
            if (!keepColumn(pruning, chunkX, chunkZ)) continue;
            const auto columnIndex = z * 32 + x;
            const auto& columnSink = mergedColumns && mergedColumns->test(columnIndex) ? world->merge : sink;
            const auto writeSubchunk = [&](std::int8_t y, const Section& blocks) {
                const auto caves = settings && settings->cavesAndCliffs;
                if (protocol < 475 && !(protocol >= 440 && caves) && (y < 0 || y >= 16)) return;
                if (settings && settings->options.discardEmptyChunks &&
                    std::ranges::all_of(blocks.palette, [](const BlockMapping* block) { return block->air; })) return;
                const auto offset = protocol >= 440 && protocol < 465 && caves && dimension.id == 0 &&
                    settings->normalGenerator ? 4 : 0;
                mappings.reportBedrockBlocks(blocks.palette);
                emitRecord(columnSink, chunkX, chunkZ, dimension, subchunkKeyType, static_cast<std::int8_t>(y + offset),
                           encodeSubchunk(blocks, y, air, sourceWater, indexedSubchunks));
            };
            const auto bytes = terrain ? terrain->readChunk(chunkX, chunkZ) : std::nullopt;
            const auto entitiesData = entities ? entities->readChunk(chunkX, chunkZ) : std::nullopt;
            if (!bytes && !entitiesData) continue;
            mappings.trimBlockRemappingCache();

            const auto entityRoot = entitiesData ? std::optional{Tag::root(*entitiesData, std::endian::big)} : std::nullopt;
            ColumnTags tags;
            if (bytes) {
                tags = ColumnTags(Tag::root(*bytes, std::endian::big));
                // Chunker's world reader selects the resolver from level.dat.
                // Keep the map version check for standalone terrain extraction.
                if (!settings && tags.version && tags.version->asInt() > mappings.versions().java) {
                    throw std::runtime_error("Java chunk DataVersion does not match the terrain mappings");
                }
                if (settings && !shouldWriteColumn(tags, chunkX, chunkZ)) continue;
            } else {
                // Java saves entities independently from terrain. Chunker constructs an empty
                // column for entries with a position even if the corresponding terrain is absent.
                const auto position = entityRoot->child("Position", Type::intArray);
                if (!position) continue;
                if (position->intAt(0) != chunkX || position->intAt(1) != chunkZ) {
                    throw std::runtime_error("Java entity chunk coordinates do not match its region");
                }
            }

            if (mergedColumns) mergedColumns->set(columnIndex);

            ColumnEntities columnEntities;
            if (world) {
                auto source = tags.entities;
                if (entityRoot) {
                    const auto external = entityRoot->child("Entities", Type::list);
                    if (external) source = external;
                }
                columnEntities = readEntities(source, chunkX, chunkZ, *world);
            }
            auto tiles = settings ? readExplicitTiles(tags.tiles, chunkX, chunkZ, *settings) : std::vector<ExplicitTile>{};
            std::map<int, Bytes> generatedTiles;
            std::array<bool, 256> seen{};
            ColumnTerrain column;
            std::optional<LegacyNeighborhood> legacy;
            if (mappings.versions().java < 1519) {
                auto* adjacent = terrain && (!settings || settings->options.connectAdjacentChunks) ? &*terrain : nullptr;
                legacy.emplace(region, adjacent, mappings, air, chunkX, chunkZ,
                               readLegacySections(tags.sections, mappings, air, settings != nullptr,
                                                  settings && settings->preserveDiagnostics), pruning);
            }
            const bool useSectionBiomes = mappings.versions().java >= 2860 && tags.modernSections;
            if (useSectionBiomes) tags.sections = tags.modernSections;
            const bool perBlockBiomes = mappings.versions().java >= 5128 && hasPerBlockBiomes(tags.sections);
            if (tags.sections) tags.sections->forEachListEntry(Type::compound, [&](Tag section) {
                // In modern columns the biome rows follow the list, even when a row has no terrain.
                if (useSectionBiomes) column.biomes.push_back(readBiomes(section, mappings, perBlockBiomes));
                const auto height = section.child("Y");
                if (!height) return;
                if (height->type() != Type::byte && height->type() != Type::integer) {
                    throw std::runtime_error("Invalid Java section height type");
                }
                // Omit empty markers containing only Y: tag type, name length, name and end byte.
                constexpr std::size_t heightTagOverhead = 5;
                if (section.payload().size() == height->payload().size() + heightTagOverhead) return;
                const auto y = static_cast<std::int8_t>(height->asInteger());
                const auto index = static_cast<std::uint8_t>(y);
                if (seen[index]) throw std::runtime_error("Duplicate Java section height");
                seen[index] = true;
                auto blocks = legacy ? legacy->section(y) : decodeSection(section, mappings, air, settings != nullptr,
                                                                           settings && settings->preserveDiagnostics);
                if (legacy) updateLegacyConnections(blocks, y, *legacy, mappings);
                if (settings) {
                    if (mappings.versions().java < 1519) placeLegacyTiles(blocks, y, tiles, mappings, air);
                    const auto explicitBeds = matchExplicitTiles(tiles, blocks, y, air);
                    appendGeneratedTiles(blocks, chunkX, y, chunkZ, explicitBeds, generatedTiles, mappings);
                }
                // Chunker handles existing block entities before frames replace their blocks.
                placeFrames(blocks, y, columnEntities.frames, mappings, air);
                updateHeights(column, section, blocks, y);
                if (!useSectionBiomes && !tags.biomes) column.biomes.push_back(readBiomes(section, mappings, perBlockBiomes));
                writeSubchunk(y, blocks);
            });
            for (const auto& frame : columnEntities.frames) {
                const auto y = static_cast<std::int8_t>(frame.y >> 4);
                const auto index = static_cast<std::uint8_t>(y);
                if (seen[index]) continue;
                seen[index] = true;
                Section blocks;
                placeFrames(blocks, y, columnEntities.frames, mappings, air);
                writeSubchunk(y, blocks);
            }
            if (!useSectionBiomes && tags.biomes) {
                column.biomes = readColumnBiomes(*tags.biomes, mappings, source, sourceFallback,
                                                 settings && !settings->cavesAndCliffs);
            }
            const auto columnBiomes = protocol < 465;
            emitRecord(columnSink, chunkX, chunkZ, dimension, columnBiomes ? 0x2D : biomeKeyType, std::nullopt,
                       encodeColumn(column, fallback, dimension, columnBiomes, biomes));
            if (settings) {
                if (protocol >= 475 || (protocol >= 440 && settings->cavesAndCliffs)) {
                    const auto version = static_cast<std::uint8_t>(protocol < 503 ? 37 : settings->chunkVersion);
                    emitRecord(columnSink, chunkX, chunkZ, dimension, 0x2C, std::nullopt, Bytes{version});
                    emitRecord(columnSink, chunkX, chunkZ, dimension, 0x3D, std::nullopt, Bytes{0});
                    if (protocol >= 503) {
                        if (!settings->chunkMetadataHash.empty()) {
                            emitRecord(columnSink, chunkX, chunkZ, dimension, 0x3F, std::nullopt, settings->chunkMetadataHash);
                        }
                        emitRecord(columnSink, chunkX, chunkZ, dimension, 0x40, std::nullopt, Bytes{0, settings->blendingVersion});
                    }
                }
                emitRecord(columnSink, chunkX, chunkZ, dimension, 0x76, std::nullopt, Bytes{7});
                Bytes blockEntities;
                for (const auto& tile : tiles) {
                    if (tile.omitted) continue;
                    if (mappings.versions().java < 1519 && isLegacyTile(tile.bedrockId)) continue;
                    if (tile.blockState.empty()) {
                        const auto tileSection = tile.position.y >> 4;
                        // Chunker drops block entities in absent sections because their block resolves to air.
                        if (tileSection < -128 || tileSection > 127 || !seen[static_cast<std::uint8_t>(tileSection)]) continue;
                        throw std::runtime_error("Unsupported or mismatched Java block entity");
                    }
                    const auto record = settings->container(tile.nbt, tile.bedrockId, tile.blockState, tile.position, world->maps);
                    blockEntities.insert(blockEntities.end(), record.begin(), record.end());
                }
                for (const auto& [order, records] : generatedTiles) {
                    blockEntities.insert(blockEntities.end(), records.begin(), records.end());
                }
                for (const auto& frame : columnEntities.frames) {
                    blockEntities.insert(blockEntities.end(), frame.nbt.begin(), frame.nbt.end());
                }
                emitRecord(columnSink, chunkX, chunkZ, dimension, 0x31, std::nullopt, blockEntities);
                emitActors(columnSink, protocol, columnEntities.actors, chunkX, chunkZ, dimension);
            }
        }
    }
}

std::vector<std::filesystem::path> regionFiles(const std::filesystem::path& directory) {
    std::vector<std::filesystem::path> regions;
    if (!std::filesystem::exists(directory)) return regions;
    for (const auto& entry : std::filesystem::directory_iterator(directory)) {
        if (entry.is_regular_file() && entry.path().extension() == ".mca") regions.push_back(entry.path());
    }
    std::sort(regions.begin(), regions.end());
    return regions;
}

struct PortalPoint {
    std::int64_t y, x, z;
    auto operator<=>(const PortalPoint&) const = default;
};

struct PortalPointHash {
    std::size_t operator()(const PortalPoint& point) const noexcept {
        std::size_t result = 0;
        for (const auto coordinate : {point.y, point.x, point.z}) {
            result ^= std::hash<std::int64_t>{}(coordinate) + 0x9e3779b9U + (result << 6) + (result >> 2);
        }
        return result;
    }
};

struct PortalGroup {
    PortalPoint bottom;
    std::optional<PortalPoint> next{};
    std::size_t width = 1;

    void add(PortalPoint point) {
        if (point.y < bottom.y) width = 1;
        if (point.y == bottom.y) ++width;
        if (point < bottom) {
            next = bottom;
            bottom = point;
        } else if (!next || point < *next) {
            next = point;
        }
    }
};

void collectPortals(const std::filesystem::path& directory, const Dimension& dimension, const DimensionPruning* pruning,
                    std::vector<BedrockPortal>& output) {
    std::unordered_map<PortalPoint, std::size_t, PortalPointHash> groupByPoint;
    std::vector<PortalGroup> groups;
    const auto add = [&](PortalPoint point) {
        std::size_t group = groups.size();
        // Match Chunker's first previously seen group within Manhattan distance two.
        // Inspect only nearby coordinates, without rescanning all existing groups.
        for (std::int64_t dy = -2; dy <= 2; ++dy) {
            const auto across = 2 - std::abs(dy);
            for (auto dx = -across; dx <= across; ++dx) {
                const auto depth = across - std::abs(dx);
                for (auto dz = -depth; dz <= depth; ++dz) {
                    const auto found = groupByPoint.find({point.y + dy, point.x + dx, point.z + dz});
                    if (found != groupByPoint.end()) group = std::min(group, found->second);
                }
            }
        }
        groupByPoint.insert_or_assign(point, group);
        if (group == groups.size()) groups.push_back({point});
        else groups[group].add(point);
    };

    struct PortalRegion {
        std::filesystem::path path;
        std::int32_t x, z;
    };
    std::vector<PortalRegion> regions;
    for (const auto& path : regionFiles(directory)) {
        if (!path.filename().string().starts_with("r.") || std::filesystem::file_size(path) < 4096) continue;
        try {
            const auto [x, z] = regionPosition(path);
            regions.push_back({path, x, z});
        } catch (const std::runtime_error&) {
            // Chunker skips region filenames without valid coordinates.
        }
    }
    std::ranges::sort(regions, {}, [](const PortalRegion& region) { return std::pair{region.z, region.x}; });
    for (const auto& [path, originX, originZ] : regions) {
        if (!keepRegion(pruning, originX, originZ)) continue;
        AnvilRegion region(path);
        for (int z = 0; z < 32; ++z) {
            for (int x = 0; x < 32; ++x) {
                if (!keepColumn(pruning, originX + x, originZ + z)) continue;
                const auto bytes = region.readChunk(originX + x, originZ + z);
                if (!bytes) continue;
                const auto sections = Tag::root(*bytes, std::endian::big).child("Sections", Type::compound);
                if (!sections) continue;
                sections->forEachChild([&](std::string_view, Tag section) {
                    if (section.type() != Type::compound) return;
                    const auto valid = section.child("Valid", Type::byte);
                    if (!valid || valid->asByte() != 1) return;
                    const auto records = section.child("Records");
                    if (!records || (records->type() == Type::longArray && records->longArraySize() == 0)) return;
                    records->forEachListEntry(Type::compound, [&](Tag record) {
                        const auto type = record.child("type", Type::string);
                        if (!type || type->asString() != "minecraft:nether_portal") return;
                        const auto position = record.child("pos", Type::intArray);
                        if (position && position->payload().size() == 16) {
                            add({position->intAt(1), position->intAt(0), position->intAt(2)});
                        }
                    });
                });
            }
        }
    }
    for (const auto& group : groups) {
        if (!group.next) continue;
        const auto& base = group.bottom;
        output.push_back({
            dimension.id, static_cast<std::int32_t>(base.x), static_cast<std::int32_t>(base.y),
            static_cast<std::int32_t>(base.z), static_cast<std::uint8_t>(group.width),
            static_cast<std::uint8_t>(std::abs(base.x - group.next->x)),
            static_cast<std::uint8_t>(std::abs(base.z - group.next->z))
        });
    }
}

} // namespace

void streamBedrockTerrain(const std::filesystem::path& input, const std::filesystem::path& mappingFile,
                          const BedrockRecordSink& sink) {
    const TerrainMappings mappings(mappingFile);
    const auto dimension = overworldDimension(input, mappings.versions().java >= 4786);
    const BiomeWriter biomes;
    if (!std::filesystem::is_directory(input)) {
        writeRegion(input, mappings, sink, dimension, dimension, biomes, nullptr);
        return;
    }
    for (const auto& region : regionFiles(dimension.directory / "region")) {
        writeRegion(region, mappings, sink, dimension, dimension, biomes, nullptr);
    }
}

void streamBedrockWorldTerrain(const std::filesystem::path& mappingFile,
                               const BedrockRecordSink& sink, const BedrockRecordSink& mergeRecords,
                               const BedrockLevelData& settings,
                               const MapIndices& maps) {
    const TerrainMappings mappings(mappingFile, true, settings.options.blockRemappings.get(), settings.blockStateRules,
                                   settings.options.customIdentifiers,
                                   settings.reportMissing ? settings.reportMissing : settings.reportConversionWarning);
    if (mappings.versions() != settings.versions) {
        throw std::runtime_error("Terrain mappings and world rules target different conversion versions");
    }
    WorldWriting world{settings, maps, mergeRecords};
    const BiomeWriter biomes(mappings, settings);
    for (const auto& custom : settings.options.customDimensions) mappings.vanillaBiome(custom.fallbackBiome);
    std::vector<BedrockPortal> portals;
    const auto& registry = *settings.dimensions;
    std::vector<std::map<std::pair<std::int32_t, std::int32_t>, std::bitset<1024>>> mergedRegions(registry.dimensions.size());
    std::vector<unsigned> inbound(registry.dimensions.size());
    for (const auto target : registry.targets) {
        if (target) ++inbound[*target];
    }
    for (std::size_t index = 0; index < registry.dimensions.size(); ++index) {
        const auto target = registry.targets[index];
        if (!target) continue;
        const auto& source = registry.dimensions[index];
        const auto& dimension = registry.dimensions[*target];
        const bool merge = inbound[*target] > 1;
        const auto& directory = source.directory;
        const auto pruning = settings.options.pruning.find(source.identifier);
        const auto* filter = pruning == settings.options.pruning.end() || pruning->second.regions.empty()
            ? nullptr : &pruning->second;
        collectPortals(directory / "poi", dimension, filter, portals);
        const auto terrain = directory / "region";
        const auto convert = [&](const std::filesystem::path& region) {
            if ((source.id != 0 || dimension.id != 0) && !mappings.hasDimensionBiomes()) {
                throw std::runtime_error("This world requires terrain mappings with dimension-specific biomes");
            }
            auto* written = merge ? &mergedRegions[*target][regionPosition(region)] : nullptr;
            writeRegion(region, mappings, sink, source, dimension, biomes, &world, written);
        };
        for (const auto& region : regionFiles(terrain)) convert(region);
        for (const auto& entityRegion : regionFiles(directory / "entities")) {
            const auto correspondingTerrain = terrain / entityRegion.filename();
            if (!std::filesystem::exists(correspondingTerrain)) convert(correspondingTerrain);
        }
    }
    writeBedrockPortals(portals, sink);
}

void writeBedrockTerrain(const std::filesystem::path& input, const std::filesystem::path& mappingFile,
                         std::ostream& output) {
    streamBedrockTerrain(input, mappingFile, [&](auto key, auto payload) {
        std::array<char, 5> header{};
        for (unsigned i = 0; i < 4; ++i) header[i] = static_cast<char>(payload.size() >> (i * 8));
        header[4] = static_cast<char>(key.size());
        output.write(header.data(), header.size());
        output.write(reinterpret_cast<const char*>(key.data()), static_cast<std::streamsize>(key.size()));
        output.write(reinterpret_cast<const char*>(payload.data()), static_cast<std::streamsize>(payload.size()));
        if (!output) throw std::runtime_error("Cannot write Bedrock terrain record");
    });
}

} // namespace fast_chunk
