#include "anvil.h"

#include "compression.h"

#include <span>
#include <stdexcept>
#include <string>

namespace fast_chunk {
namespace {

constexpr std::size_t sectorSize = 4096;
constexpr std::size_t maxChunkBytes = 128 * 1024 * 1024;

std::uint32_t bigInt(std::span<const std::uint8_t, 4> bytes) {
    std::uint32_t result = 0;
    for (const auto byte : bytes) {
        result = (result << 8) | byte;
    }
    return result;
}

void readBytes(std::ifstream& input, std::span<std::uint8_t> bytes) {
    if (!input.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()))) {
        throw std::runtime_error("Truncated Anvil chunk data");
    }
}

std::vector<std::uint8_t> readExternal(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    const auto length = file.tellg();
    if (length < 0 || length > maxChunkBytes) {
        throw std::runtime_error("Cannot open external Anvil chunk or it exceeds the decoding limit");
    }

    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(length));
    file.seekg(0);
    readBytes(file, bytes);
    return bytes;
}

} // namespace

AnvilRegion::AnvilRegion(const std::filesystem::path& path)
    : directory_(path.parent_path()), file_(path, std::ios::binary | std::ios::ate) {
    const auto length = file_.tellg();
    if (length < sectorSize) {
        throw std::runtime_error("Cannot open Anvil region or its location table is truncated");
    }

    size_ = static_cast<std::uint64_t>(length);
    file_.seekg(0);
    readBytes(file_, locations_);
}

std::optional<std::vector<std::uint8_t>> AnvilRegion::readChunk(std::int32_t chunkX, std::int32_t chunkZ) {
    const auto x = static_cast<std::uint32_t>(chunkX) & 31;
    const auto z = static_cast<std::uint32_t>(chunkZ) & 31;
    const auto offset = bigInt(std::span<const std::uint8_t, 4>(locations_.data() + (x + 32 * z) * 4, 4)) >> 8;
    if (offset == 0) return std::nullopt;

    const auto position = static_cast<std::uint64_t>(offset) * sectorSize;
    if (position < 2 * sectorSize || position + 5 > size_) {
        throw std::runtime_error("Anvil chunk points outside the region data");
    }

    file_.clear();
    file_.seekg(static_cast<std::streamoff>(position));
    std::array<std::uint8_t, 5> header;
    readBytes(file_, header);

    const auto storedLength = bigInt(std::span<const std::uint8_t, 4>(header.data(), 4));
    const auto compression = header[4] & 0x7F;
    if (compression == 0) return std::nullopt;

    std::vector<std::uint8_t> compressed;
    if ((header[4] & 0x80) != 0) {
        const auto filename = "c." + std::to_string(chunkX) + "." + std::to_string(chunkZ) + ".mcc";
        compressed = readExternal(directory_ / filename);
    } else {
        if (storedLength < 1 || storedLength > maxChunkBytes || storedLength > size_ - position - 4) {
            throw std::runtime_error("Invalid Anvil chunk length");
        }

        compressed.resize(storedLength - 1);
        readBytes(file_, compressed);
    }

    return decodeJava(static_cast<JavaCompression>(compression), compressed, maxChunkBytes);
}

} // namespace fast_chunk
