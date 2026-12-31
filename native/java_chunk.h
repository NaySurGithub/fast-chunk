#pragma once

#include "nbt.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace fast_chunk {

// Palette positions packed into the longs of a Java section.
class PackedPalette {
public:
    PackedPalette(nbt::Tag packed, std::size_t entries, std::size_t keys, unsigned minBits,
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

// The fields of a Java chunk, which older releases nest in "Level".
struct ColumnTags {
    ColumnTags() = default;

    explicit ColumnTags(nbt::Tag root) {
        std::optional<nbt::Tag> level;
        const auto readField = [&](std::string_view name, nbt::Tag tag) {
            if (name == "DataVersion") version = tag;
            else if (name == "Level" && tag.type() == nbt::Type::compound) level = tag;
            else if (name == "Sections") sections = tag;
            else if (name == "sections") {
                sections = tag;
                if (tag.type() == nbt::Type::list) modernSections = tag;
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

    std::optional<nbt::Tag> version, sections, modernSections, tiles, entities, biomes, x, z, status, legacyStatus;
};

// Java also saves chunks which it has not finished generating.
bool isGenerated(const ColumnTags& column);

} // namespace fast_chunk
