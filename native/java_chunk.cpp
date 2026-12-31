#include "java_chunk.h"

namespace fast_chunk {

bool isGenerated(const ColumnTags& column) {
    if (!column.x || !column.z) return false;
    const auto& status = column.status ? column.status : column.legacyStatus;
    if (!status) return true;
    auto name = status->asString();
    if (name.starts_with("minecraft:")) name.remove_prefix(10);
    constexpr std::array<std::string_view, 10> unfinished{
        "empty", "structure_starts", "structure_references", "noise_biomes", "biomes",
        "noise", "surface", "carvers", "liquid_carvers", "terrain"};
    return std::ranges::find(unfinished, name) == unfinished.end();
}

} // namespace fast_chunk
