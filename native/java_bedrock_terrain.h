#pragma once

#include "bedrock_level.h"
#include "profile_pack.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <iosfwd>
#include <span>
#include <string_view>

namespace fast_chunk {

inline std::string_view blockProperty(std::string_view state, std::string_view name) {
    const auto start = state.find('[');
    if (start == std::string_view::npos || !state.ends_with(']')) return {};
    state = state.substr(start + 1, state.size() - start - 2);
    while (!state.empty()) {
        const auto separator = state.find(',');
        const auto property = state.substr(0, separator);
        const auto equal = property.find('=');
        if (equal != std::string_view::npos && property.substr(0, equal) == name) {
            return property.substr(equal + 1);
        }
        if (separator == std::string_view::npos) break;
        state.remove_prefix(separator + 1);
    }
    return {};
}


void streamBedrockTerrain(const std::filesystem::path& input, const std::shared_ptr<const ConversionProfile>& profile,
                          const BedrockRecordSink& sink);

void streamBedrockWorldTerrain(const std::shared_ptr<const ConversionProfile>& profile,
                               const BedrockRecordSink& sink, const BedrockRecordSink& merge,
                               const BedrockLevelData& settings,
                               const MapIndices& maps);

// Stream raw Bedrock terrain records from an Overworld region or world directory.
void writeBedrockTerrain(const std::filesystem::path& input, const std::shared_ptr<const ConversionProfile>& profile,
                         std::ostream& output);

} // namespace fast_chunk
