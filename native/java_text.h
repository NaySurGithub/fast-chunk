#pragma once

#include "java_state_map.h"
#include "nbt.h"

#include <cstdint>
#include <map>
#include <string>
#include <variant>
#include <vector>

namespace fast_chunk {

struct ConversionOptions;
class BlockRemappings;

inline bool isCustomBlockIdentifier(std::string_view id) {
    return id.find(':') != id.npos && !id.starts_with("minecraft:");
}

std::string_view renamedJavaBlock(std::string_view name);

using BlockStateValue = std::variant<std::u16string, std::int32_t, bool>;
using BlockStates = std::map<std::u16string, BlockStateValue>;

struct RemappedBlock {
    std::string name;
    BlockStates states;
    std::vector<std::u16string> stateOrder;
};

JavaStateMap<BlockStateValue> readJavaBlockStates(std::optional<nbt::Tag> properties);

void parseBlockMappings(std::string_view json, ConversionOptions& options);
std::optional<RemappedBlock> remapJavaBlock(const BlockRemappings& mappings, std::string_view input,
                                           std::optional<nbt::Tag> properties);
bool hasIdentifierRule(const BlockRemappings& mappings, std::string_view input);
std::optional<RemappedBlock> remapJavaItem(const BlockRemappings& mappings, std::string_view input,
                                           std::int32_t data, bool allowBlockRule);
std::optional<RemappedBlock> remapJavaLegacyBlock(const BlockRemappings& mappings, std::string_view input,
                                                std::int32_t data);
std::string blockStateUtf8(std::u16string_view text);
std::u16string blockStateUtf16(std::string_view text);

// Project a Java text component to the legacy formatting used by Bedrock.
std::string javaLegacyText(nbt::Tag component);
std::string javaStringToUtf8(std::string_view value);
void appendJavaDiagnosticSnbt(std::string& output, nbt::Tag tag);
bool isCavesAndCliffsDimension(std::string_view json);
ConversionOptions parseConversionOptions(std::string_view json, bool desktop = true);
void parseDimensionMappings(std::string_view json, ConversionOptions& options);
void parseBiomeMappings(std::string_view json, ConversionOptions& options);
void parsePruning(std::string_view json, ConversionOptions& options);
void parseWorldSettings(std::string_view json, ConversionOptions& options);
void parseCustomDimensions(std::string_view json, ConversionOptions& options);

} // namespace fast_chunk
