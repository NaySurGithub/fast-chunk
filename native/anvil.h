#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <vector>

namespace fast_chunk {

class AnvilRegion {
public:
    explicit AnvilRegion(const std::filesystem::path& path);

    // Coordinates are world-relative. An absent chunk produces nullopt.
    std::optional<std::vector<std::uint8_t>> readChunk(std::int32_t chunkX, std::int32_t chunkZ);

private:
    std::filesystem::path directory_;
    std::ifstream file_;
    std::uint64_t size_;
    std::array<std::uint8_t, 4096> locations_{};
};

} // namespace fast_chunk
