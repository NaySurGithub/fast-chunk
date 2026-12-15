#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace fast_chunk {

enum class JavaCompression : std::uint8_t { gzip = 1, zlib = 2, none = 3, lz4 = 4 };

std::vector<std::uint8_t> decodeJava(
    JavaCompression compression, std::span<const std::uint8_t> input, std::size_t limit);
// Decompress one complete zlib stream into a known, caller-validated size.
std::vector<std::uint8_t> decodeZlibExact(std::span<const std::uint8_t> input, std::size_t size);

} // namespace fast_chunk
