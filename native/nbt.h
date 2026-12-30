#pragma once

#include <bit>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string_view>

namespace fast_chunk::nbt {

enum class Type : std::uint8_t {
    end, byte, shortInteger, integer, longInteger, floatNumber, doubleNumber,
    byteArray, string, list, compound, intArray, longArray
};

// The encoded size of a scalar, or zero for types with a variable size.
std::size_t fixedWidth(Type type);

class Tag {
public:
    static Tag root(std::span<const std::uint8_t> document, std::endian order);

    Type type() const { return type_; }
    std::span<const std::uint8_t> payload() const { return data_; }
    std::optional<Tag> child(std::string_view name) const;
    void forEachChild(const std::function<void(std::string_view, Tag)>& visit) const;
    void forEachListEntry(Type elementType, const std::function<void(Tag)>& visit) const;
    std::optional<Tag> child(std::string_view name, Type expected) const;
    Type listElementType() const;
    std::size_t listSize(Type elementType) const;
    // Read an element of an NBT integer array or a list of integers.
    std::int32_t intAt(std::size_t index) const;
    std::int8_t asByte() const;
    std::int32_t asInt() const;
    std::int64_t asInteger() const;
    double asReal() const;
    std::string_view asString() const;
    std::span<const std::uint8_t> asByteArray() const;
    std::size_t intArraySize() const;
    std::size_t longArraySize() const;
    std::uint64_t longBitsAt(std::size_t index) const;

private:
    Tag(Type type, std::span<const std::uint8_t> data, std::endian order);
    Type type_;
    std::span<const std::uint8_t> data_;
    std::endian order_;
};

} // namespace fast_chunk::nbt
