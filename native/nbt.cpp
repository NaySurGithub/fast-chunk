#include "nbt.h"

#include <stdexcept>

namespace fast_chunk::nbt {
namespace {

class Cursor {
public:
    Cursor(std::span<const std::uint8_t> data, std::endian order) : data_(data), order_(order) {}

    std::span<const std::uint8_t> read(std::size_t size) {
        if (size > data_.size()) {
            throw std::runtime_error("Truncated NBT tag");
        }
        auto result = data_.first(size);
        data_ = data_.subspan(size);
        return result;
    }

    std::uint64_t integer(std::size_t size) {
        const auto bytes = read(size);
        std::uint64_t value = 0;
        for (std::size_t i = 0; i < size; ++i) {
            const auto offset = order_ == std::endian::little ? i : size - i - 1;
            value |= static_cast<std::uint64_t>(bytes[offset]) << (8 * i);
        }
        return value;
    }

    Type type() {
        const auto value = integer(1);
        if (value > static_cast<std::uint8_t>(Type::longArray)) {
            throw std::runtime_error("Unknown NBT tag type");
        }
        return static_cast<Type>(value);
    }

    std::string_view string() {
        const auto size = integer(2);
        const auto bytes = read(size);
        return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
    }

    std::size_t count() {
        const auto value = std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(integer(4)));
        if (value < 0) {
            throw std::runtime_error("Negative NBT array or list length");
        }
        return static_cast<std::size_t>(value);
    }

    void array(std::size_t count, std::size_t width) {
        if (count > data_.size() / width) {
            throw std::runtime_error("Truncated NBT array or list");
        }
        read(count * width);
    }

    std::span<const std::uint8_t> remaining() const {
        return data_;
    }

private:
    std::span<const std::uint8_t> data_;
    std::endian order_;
};

std::size_t fixedWidth(Type type) {
    switch (type) {
        case Type::byte: return 1;
        case Type::shortInteger: return 2;
        case Type::integer:
        case Type::floatNumber: return 4;
        case Type::longInteger:
        case Type::doubleNumber: return 8;
        default: return 0;
    }
}

void skipPayload(Cursor& cursor, Type type, unsigned depth) {
    if (depth > 512) {
        throw std::runtime_error("NBT nesting limit exceeded");
    }
    const auto width = fixedWidth(type);
    if (width != 0) {
        cursor.read(width);
        return;
    }

    switch (type) {
        case Type::byteArray:
            cursor.array(cursor.count(), 1);
            return;
        case Type::intArray:
            cursor.array(cursor.count(), 4);
            return;
        case Type::longArray:
            cursor.array(cursor.count(), 8);
            return;
        case Type::string:
            cursor.string();
            return;
        case Type::list: {
            const auto item = cursor.type();
            const auto length = cursor.count();
            if (item == Type::end) return;
            const auto itemWidth = fixedWidth(item);
            if (itemWidth != 0) {
                cursor.array(length, itemWidth);
            } else {
                for (std::size_t i = 0; i < length; ++i) {
                    skipPayload(cursor, item, depth + 1);
                }
            }
            return;
        }
        case Type::compound:
            for (auto child = cursor.type(); child != Type::end; child = cursor.type()) {
                cursor.string();
                skipPayload(cursor, child, depth + 1);
            }
            return;
        default:
            throw std::runtime_error("Invalid NBT tag payload");
    }
}

} // namespace

Tag::Tag(Type type, std::span<const std::uint8_t> data, std::endian order)
    : type_(type), data_(data), order_(order) {}

Tag Tag::root(std::span<const std::uint8_t> document, std::endian order) {
    Cursor cursor(document, order);
    if (cursor.type() != Type::compound) {
        throw std::runtime_error("Expected an NBT compound root");
    }
    cursor.string();
    return {Type::compound, cursor.remaining(), order};
}

void Tag::forEachChild(const std::function<void(std::string_view, Tag)>& visit) const {
    if (type_ != Type::compound) {
        throw std::runtime_error("Expected an NBT compound");
    }
    Cursor cursor(data_, order_);
    for (auto childType = cursor.type(); childType != Type::end; childType = cursor.type()) {
        const auto name = cursor.string();
        const auto bytes = cursor.remaining();
        skipPayload(cursor, childType, 1);
        visit(name, Tag(childType, bytes.first(bytes.size() - cursor.remaining().size()), order_));
    }
}

void Tag::forEachListEntry(Type elementType, const std::function<void(Tag)>& visit) const {
    const auto length = listSize(elementType);
    Cursor cursor(data_.subspan(5), order_);
    for (std::size_t i = 0; i < length; ++i) {
        const auto bytes = cursor.remaining();
        skipPayload(cursor, elementType, 1);
        visit(Tag(elementType, bytes.first(bytes.size() - cursor.remaining().size()), order_));
    }
}

std::optional<Tag> Tag::child(std::string_view name) const {
    std::optional<Tag> result;
    forEachChild([&](std::string_view childName, Tag tag) {
        // Chunker's compound map uses the last occurrence of a duplicate name.
        if (childName == name) result = tag;
    });
    return result;
}

std::optional<Tag> Tag::child(std::string_view name, Type expected) const {
    const auto result = child(name);
    if (result && result->type() != expected) {
        throw std::runtime_error("Unexpected NBT type for " + std::string(name));
    }
    return result;
}

Type Tag::listElementType() const {
    if (type_ != Type::list) throw std::runtime_error("Expected an NBT list");
    return Cursor(data_, order_).type();
}

std::size_t Tag::listSize(Type elementType) const {
    if (type_ != Type::list) {
        throw std::runtime_error("Expected an NBT list");
    }

    Cursor cursor(data_, order_);
    const auto item = cursor.type();
    const auto length = cursor.count();
    if (item == Type::end || length == 0) return 0;
    if (item != elementType) {
        throw std::runtime_error("Unexpected NBT list element type");
    }
    return length;
}

std::int32_t Tag::intAt(std::size_t index) const {
    const bool array = type_ == Type::intArray;
    const auto size = array ? Cursor(data_, order_).count() : listSize(Type::integer);
    if (index >= size) throw std::runtime_error("NBT integer index out of bounds");

    Cursor cursor(data_.subspan(array ? 4 : 5), order_);
    cursor.array(index, 4);
    return std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(cursor.integer(4)));
}

std::int8_t Tag::asByte() const {
    if (type_ != Type::byte) {
        throw std::runtime_error("Expected an NBT byte");
    }
    return std::bit_cast<std::int8_t>(data_.front());
}

std::int32_t Tag::asInt() const {
    if (type_ != Type::integer) {
        throw std::runtime_error("Expected an NBT integer");
    }
    Cursor cursor(data_, order_);
    return std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(cursor.integer(4)));
}

std::int64_t Tag::asInteger() const {
    Cursor cursor(data_, order_);
    switch (type_) {
        case Type::byte: return asByte();
        case Type::shortInteger: return std::bit_cast<std::int16_t>(static_cast<std::uint16_t>(cursor.integer(2)));
        case Type::integer: return asInt();
        case Type::longInteger: return std::bit_cast<std::int64_t>(cursor.integer(8));
        default: throw std::runtime_error("Expected a signed NBT integer");
    }
}

double Tag::asReal() const {
    Cursor cursor(data_, order_);
    if (type_ == Type::floatNumber) return std::bit_cast<float>(static_cast<std::uint32_t>(cursor.integer(4)));
    if (type_ == Type::doubleNumber) return std::bit_cast<double>(cursor.integer(8));
    throw std::runtime_error("Expected a floating-point NBT number");
}

std::string_view Tag::asString() const {
    if (type_ != Type::string) {
        throw std::runtime_error("Expected an NBT string");
    }
    return Cursor(data_, order_).string();
}

std::span<const std::uint8_t> Tag::asByteArray() const {
    if (type_ != Type::byteArray) {
        throw std::runtime_error("Expected an NBT byte array");
    }
    Cursor cursor(data_, order_);
    return cursor.read(cursor.count());
}

std::size_t Tag::intArraySize() const {
    if (type_ != Type::intArray) throw std::runtime_error("Expected NBT integer array");
    return (data_.size() - 4) / 4;
}

std::size_t Tag::longArraySize() const {
    if (type_ != Type::longArray) {
        throw std::runtime_error("Expected an NBT long array");
    }
    return Cursor(data_, order_).count();
}

std::uint64_t Tag::longBitsAt(std::size_t index) const {
    if (index >= longArraySize()) {
        throw std::runtime_error("NBT long array index out of bounds");
    }
    return Cursor(data_.subspan(4 + index * 8), order_).integer(8);
}

} // namespace fast_chunk::nbt
