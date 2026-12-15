#include "compression.h"

#include <lz4.h>
#include <miniz.h>
#define XXH_NAMESPACE LZ4_
#include <xxhash.h>

#include <algorithm>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <string_view>

namespace fast_chunk {
namespace {

using Bytes = std::span<const std::uint8_t>;

std::uint32_t littleInt(Bytes bytes) {
    return static_cast<std::uint32_t>(bytes[0]) |
           static_cast<std::uint32_t>(bytes[1]) << 8 |
           static_cast<std::uint32_t>(bytes[2]) << 16 |
           static_cast<std::uint32_t>(bytes[3]) << 24;
}

std::size_t gzipPayloadOffset(Bytes input) {
    if (input.size() < 18 || input[2] != 8 || (input[3] & 0xE0) != 0) {
        throw std::runtime_error("Invalid GZIP header");
    }

    std::size_t offset = 10;
    const auto flags = input[3];
    if ((flags & 4) != 0) {
        offset += 2 + input[offset] + (static_cast<std::size_t>(input[offset + 1]) << 8);
    }

    // Filename and comment are optional zero-terminated strings.
    for (const int flag : {8, 16}) {
        if ((flags & flag) != 0) {
            while (offset < input.size() && input[offset] != 0) {
                ++offset;
            }
            ++offset;
        }
    }

    if ((flags & 2) != 0) {
        if (offset > input.size() - 2 ||
            (mz_crc32(0, input.data(), offset) & 0xFFFF) != (input[offset] | (input[offset + 1] << 8))) {
            throw std::runtime_error("Invalid GZIP header checksum");
        }
        offset += 2;
    }
    if (offset > input.size() - 8) {
        throw std::runtime_error("Truncated GZIP data");
    }
    return offset;
}

struct InflateOutput {
    std::vector<std::uint8_t>& bytes;
    std::size_t limit;
};

int collectInflated(const void* buffer, int size, void* context) {
    const auto& sink = *static_cast<InflateOutput*>(context);
    if (static_cast<std::size_t>(size) > sink.limit - sink.bytes.size()) {
        return 0;
    }
    const auto first = static_cast<const std::uint8_t*>(buffer);
    try {
        sink.bytes.insert(sink.bytes.end(), first, first + size);
        return 1;
    } catch (const std::bad_alloc&) {
        return 0;
    }
}

std::vector<std::uint8_t> inflateGzip(Bytes input, std::size_t limit) {
    std::vector<std::uint8_t> result;
    InflateOutput output{result, limit};
    do {
        input = input.subspan(gzipPayloadOffset(input));
        auto consumed = input.size();
        const auto start = result.size();
        if (!tinfl_decompress_mem_to_callback(input.data(), &consumed, collectInflated, &output, 0)
            || input.size() - consumed < 8) {
            throw std::runtime_error("Cannot decompress GZIP block");
        }

        const auto member = Bytes(result).subspan(start);
        const auto footer = input.subspan(consumed, 8);
        if (littleInt(footer) != mz_crc32(0, member.data(), member.size()) ||
            littleInt(footer.subspan(4)) != member.size()) {
            throw std::runtime_error("Invalid GZIP data checksum");
        }
        input = input.subspan(consumed + 8);
    } while (input.size() > 2 && input[0] == 0x1F && input[1] == 0x8B);

    return result;
}

std::vector<std::uint8_t> inflateZlib(Bytes input, std::size_t limit) {
    std::vector<std::uint8_t> result;
    InflateOutput output{result, limit};
    auto consumed = input.size();
    if (!tinfl_decompress_mem_to_callback(input.data(), &consumed, collectInflated, &output,
                                          TINFL_FLAG_PARSE_ZLIB_HEADER)) {
        throw std::runtime_error("Cannot decompress zlib block");
    }
    return result;
}

std::vector<std::uint8_t> unpackLz4Blocks(Bytes input, std::size_t limit) {
    // Java region files use lz4-java's block stream and its XXH32 checksum,
    // which is distinct from the LZ4 frame format.
    constexpr std::string_view magic = "LZ4Block";
    constexpr std::size_t headerSize = 21;
    constexpr unsigned raw = 0x10;
    constexpr unsigned lz4 = 0x20;
    constexpr std::uint32_t seed = 0x9747B28C;
    std::vector<std::uint8_t> result;

    for (;;) {
        if (input.size() < headerSize || std::memcmp(input.data(), magic.data(), magic.size()) != 0) {
            throw std::runtime_error("Invalid Java LZ4 block header");
        }

        const auto method = input[8] & 0xF0;
        const auto blockSize = 1U << (10 + (input[8] & 0x0F));
        const auto compressedSize = littleInt(input.subspan(9, 4));
        const auto plainSize = littleInt(input.subspan(13, 4));
        const auto checksum = littleInt(input.subspan(17, 4));
        input = input.subspan(headerSize);

        if ((method != raw && method != lz4) || compressedSize > input.size()
            || plainSize > blockSize || plainSize > limit - result.size()
            || (method == raw && compressedSize != plainSize)) {
            throw std::runtime_error("Invalid Java LZ4 block size");
        }

        if (compressedSize == 0 || plainSize == 0) {
            if (compressedSize == 0 && plainSize == 0 && checksum == 0) return result;
            throw std::runtime_error("Invalid Java LZ4 end marker");
        }

        const auto previousSize = result.size();
        result.resize(previousSize + plainSize);
        auto* output = result.data() + previousSize;
        if (method == raw) {
            std::copy_n(input.data(), plainSize, output);
        } else {
            // The input size must fit the decoder's signed length parameter.
            if (compressedSize > static_cast<unsigned int>(LZ4_MAX_INPUT_SIZE)
                || LZ4_decompress_safe(reinterpret_cast<const char*>(input.data()), reinterpret_cast<char*>(output),
                                       static_cast<int>(compressedSize), static_cast<int>(plainSize))
                    != static_cast<int>(plainSize)) {
                throw std::runtime_error("Cannot decompress Java LZ4 block");
            }
        }

        if ((XXH32(output, plainSize, seed) & 0x0FFFFFFF) != checksum) {
            throw std::runtime_error("Invalid Java LZ4 block checksum");
        }
        input = input.subspan(compressedSize);
    }
}

} // namespace

std::vector<std::uint8_t> decodeJava(JavaCompression compression, Bytes input, std::size_t limit) {
    switch (compression) {
        case JavaCompression::gzip: return inflateGzip(input, limit);
        case JavaCompression::zlib: return inflateZlib(input, limit);
        case JavaCompression::lz4: return unpackLz4Blocks(input, limit);
        case JavaCompression::none:
            if (input.size() > limit) throw std::runtime_error("NBT payload exceeds the decoding limit");
            return {input.begin(), input.end()};
    }
    throw std::runtime_error("Unsupported Anvil chunk compression");
}

std::vector<std::uint8_t> decodeZlibExact(std::span<const std::uint8_t> input, std::size_t size) {
    if (input.size() > std::numeric_limits<mz_ulong>::max() || size > std::numeric_limits<mz_ulong>::max()) {
        throw std::runtime_error("Zlib data exceeds the supported size");
    }
    std::vector<std::uint8_t> result(size);
    auto consumed = static_cast<mz_ulong>(input.size());
    auto written = static_cast<mz_ulong>(size);
    if (mz_uncompress2(result.data(), &written, input.data(), &consumed) != MZ_OK ||
        written != size || consumed != input.size()) {
        throw std::runtime_error("Invalid compressed block mappings");
    }
    return result;
}

} // namespace fast_chunk
