#pragma once

#include "java_text.h"

#include <filesystem>
#include <unordered_map>
#include <vector>

namespace fast_chunk {

struct ConversionVersions;
inline constexpr std::int32_t modernBedrockBlockProtocol = 388;

// Reads the registered Bedrock resolver rules emitted alongside a terrain profile.
class BedrockBlockStates {
public:
    BedrockBlockStates(const std::filesystem::path& path, const ConversionVersions& versions);

    nbt::Tag sourceStates(std::uint32_t source) const;

    std::optional<JavaStateMap<BlockStateValue>> resolve(const RemappedBlock& target, std::optional<std::uint32_t> source,
                                       std::optional<bool> customWater) const;

    std::optional<JavaStateMap<BlockStateValue>> resolve(const RemappedBlock& target,
                                                        const BlockStates& source) const;

private:
    using RuleIndex = std::unordered_map<std::string_view, nbt::Tag>;

    struct ResolverRules {
        explicit ResolverRules(nbt::Tag data);
        RuleIndex read;
        RuleIndex write;
        std::optional<std::int32_t> extra;
    };
    nbt::Tag group(std::int32_t index, bool writing) const;
    std::optional<JavaStateMap<BlockStateValue>> resolve(const RemappedBlock& target, const BlockStates& source,
                                                        const ResolverRules& rules) const;

    std::vector<std::uint8_t> document_;
    std::optional<ResolverRules> modern_;
    std::optional<ResolverRules> legacyTerrain_;
    std::vector<nbt::Tag> groups_;
    std::vector<nbt::Tag> source_;
};

BlockStates readBlockStates(nbt::Tag states);

struct EncodedBlockRemapping {
    std::vector<std::uint8_t> document;
    bool waterlogged;
};

EncodedBlockRemapping encodeBedrockBlockStates(std::string_view name, const JavaStateMap<BlockStateValue>& states,
                                                std::optional<std::int32_t> version, bool legacyNbt);

EncodedBlockRemapping encodeVanillaBlockRemapping(const RemappedBlock& mapped,
    const std::optional<JavaStateMap<BlockStateValue>>& resolved, std::optional<std::int32_t> version,
    bool legacyNbt = false);

} // namespace fast_chunk
