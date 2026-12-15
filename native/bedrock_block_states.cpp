#include "bedrock_block_states.h"

#include "bedrock_level.h"
#include "compression.h"

#include <fstream>
#include <stdexcept>

namespace fast_chunk {
namespace {

using nbt::Tag;
using nbt::Type;

std::vector<std::uint8_t> readDocument(const std::filesystem::path& path) {
    constexpr std::size_t limit = 32 * 1024 * 1024;
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    const auto length = file.tellg();
    if (length <= 0 || length > limit) throw std::runtime_error("Cannot read Bedrock block state rules");
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(length));
    file.seekg(0);
    if (!file.read(reinterpret_cast<char*>(bytes.data()), length)) {
        throw std::runtime_error("Truncated Bedrock block state rules");
    }
    return decodeJava(JavaCompression::zlib, bytes, limit);
}

Tag field(Tag parent, std::string_view key, Type type) {
    const auto value = parent.child(key, type);
    if (!value) throw std::runtime_error("Missing field in Bedrock block state rules");
    return *value;
}

BlockStateValue valueOf(Tag value) {
    if (value.type() == Type::byte) return value.asByte() == 1;
    if (value.type() == Type::integer) return value.asInt();
    if (value.type() == Type::string) return blockStateUtf16(value.asString());
    throw std::runtime_error("Invalid value in Bedrock block state rules");
}

BlockStates decodedStates(Tag input) {
    BlockStates states;
    input.forEachChild([&](std::string_view name, Tag value) {
        states.insert_or_assign(blockStateUtf16(name), valueOf(value));
    });
    return states;
}

bool matches(Tag conditions, const BlockStates& input, const BlockStates& defaults, bool useDefaults) {
    bool match = true;
    conditions.forEachChild([&](std::string_view key, Tag expected) {
        if (!match) return;
        const auto name = blockStateUtf16(key);
        if (const auto actual = input.find(name); actual != input.end()) {
            match = actual->second == valueOf(expected);
        } else if (useDefaults) {
            const auto fallback = defaults.find(name);
            match = fallback != defaults.end() && fallback->second == valueOf(expected);
        } else {
            match = false;
        }
    });
    return match;
}

std::optional<Tag> selectRule(Tag rules, const BlockStates& states, const BlockStates& defaults, bool useDefaults) {
    std::optional<Tag> selected;
    rules.forEachListEntry(Type::compound, [&](Tag rule) {
        if (!selected && matches(field(rule, "when", Type::compound), states, defaults, useDefaults)) {
            selected = rule;
        }
    });
    return selected;
}

template <typename Add>
void applyTransfers(Tag group, const BlockStates& input, const BlockStates& defaults, const Add& add) {
    const auto visit = [&](std::string_view key, Tag value) { add(blockStateUtf16(key), valueOf(value)); };
    field(group, "apply", Type::list).forEachListEntry(Type::compound, [&](Tag transfer) {
        const auto useDefaults = field(transfer, "allowDefaults", Type::byte).asByte() == 1;
        const auto row = selectRule(field(transfer, "rows", Type::list), input, defaults, useDefaults);
        const auto values = row ? row->child("set", Type::compound) : transfer.child("fallback", Type::compound);
        if (values) values->forEachChild(visit);
    });
    field(group, "defaults", Type::compound).forEachChild(visit);
}

} // namespace

BedrockBlockStates::ResolverRules::ResolverRules(Tag data) {
    field(data, "read", Type::compound).forEachChild([&](std::string_view name, Tag value) { read.emplace(name, value); });
    field(data, "write", Type::compound).forEachChild([&](std::string_view name, Tag value) { write.emplace(name, value); });
    if (const auto found = data.child("extra", Type::integer)) extra = found->asInt();
}

BedrockBlockStates::BedrockBlockStates(const std::filesystem::path& path, const ConversionVersions& versions)
    : document_(readDocument(path)) {
    const auto root = Tag::root(document_, std::endian::little);
    if (ConversionVersions::fromTables(field(root, "javaVersion", Type::integer).asInt(),
                                       field(root, "bedrockVersion", Type::integer).asInt()) != versions) {
        throw std::runtime_error("Bedrock block state rules target a different conversion version");
    }
    modern_.emplace(root);
    if (versions.bedrockProtocol < modernBedrockBlockProtocol) legacyTerrain_.emplace(field(root, "legacyTerrain", Type::compound));
    field(root, "groups", Type::list).forEachListEntry(Type::compound, [&](Tag group) { groups_.push_back(group); });
    const auto source = field(root, "source", Type::list);
    source_.reserve(source.listSize(Type::compound));
    source.forEachListEntry(Type::compound, [&](Tag states) { source_.push_back(states); });
}

Tag BedrockBlockStates::group(std::int32_t index, bool writing) const {
    if (index < 0 || static_cast<std::size_t>(index) >= groups_.size()) {
        throw std::runtime_error("Invalid Bedrock block state rule group");
    }
    return field(groups_[index], writing ? "write" : "read", Type::compound);
}

BlockStates readBlockStates(Tag input) {
    return decodedStates(input);
}

Tag BedrockBlockStates::sourceStates(std::uint32_t source) const {
    if (source >= source_.size()) throw std::runtime_error("Missing Java canonical block states");
    return source_[source];
}

std::optional<JavaStateMap<BlockStateValue>> BedrockBlockStates::resolve(const RemappedBlock& target,
        std::optional<std::uint32_t> source, std::optional<bool> customWater) const {
    const auto& rules = legacyTerrain_ ? *legacyTerrain_ : *modern_;
    if (source) return resolve(target, decodedStates(sourceStates(*source)), rules);
    BlockStates states;
    if (customWater) states.emplace(u"WATERLOGGED", static_cast<std::int32_t>(*customWater));
    return resolve(target, states, rules);
}

std::optional<JavaStateMap<BlockStateValue>> BedrockBlockStates::resolve(const RemappedBlock& target,
                                                                        const BlockStates& source) const {
    return resolve(target, source, *modern_);
}

std::optional<JavaStateMap<BlockStateValue>> BedrockBlockStates::resolve(const RemappedBlock& target,
        const BlockStates& source, const ResolverRules& rules) const {
    const auto reader = rules.read.find(target.name);
    if (reader == rules.read.end()) return std::nullopt;
    const auto readRule = selectRule(field(reader->second, "rules", Type::list), target.states, {}, false);
    if (!readRule) return std::nullopt;

    auto canonical = decodedStates(field(*readRule, "set", Type::compound));
    const auto setCanonical = [&](std::u16string key, BlockStateValue value) {
        canonical.try_emplace(std::move(key), std::move(value));
    };
    if (const auto id = readRule->child("group", Type::integer)) {
        applyTransfers(group(id->asInt(), false), target.states, {}, setCanonical);
    }
    if (rules.extra) applyTransfers(group(*rules.extra, false), target.states, {}, setCanonical);

    for (const auto& [key, value] : source) canonical.insert_or_assign(key, value);

    const auto writer = rules.write.find(field(*readRule, "target", Type::string).asString());
    if (writer == rules.write.end()) return std::nullopt;
    const auto defaults = decodedStates(field(writer->second, "defaults", Type::compound));
    const auto useDefaults = field(writer->second, "allowDefaults", Type::byte).asByte() == 1;
    const auto writeRule = selectRule(field(writer->second, "rules", Type::list), canonical, defaults, useDefaults);
    if (!writeRule) return std::nullopt;
    const auto initial = field(*writeRule, "set", Type::compound);
    std::size_t count = 0;
    initial.forEachChild([&](std::string_view, Tag) { ++count; });
    JavaStateMap<BlockStateValue> states(count);
    initial.forEachChild([&](std::string_view key, Tag value) { states.put(blockStateUtf16(key), valueOf(value)); });
    const auto setState = [&](std::u16string key, BlockStateValue value) {
        states.put(std::move(key), std::move(value), false);
    };
    if (const auto id = writeRule->child("group", Type::integer)) {
        applyTransfers(group(id->asInt(), true), canonical, defaults, setState);
    }
    if (rules.extra) applyTransfers(group(*rules.extra, true), canonical, defaults, setState);

    // fromBoxed() builds a new Identifier map from the resolver's result.
    JavaStateMap<BlockStateValue> identifier(states.size());
    identifier.putAll(states);
    return identifier;
}

namespace {

void appendStateInteger(std::vector<std::uint8_t>& output, std::uint32_t value) {
    for (unsigned shift = 0; shift < 32; shift += 8) output.push_back(static_cast<std::uint8_t>(value >> shift));
}

void appendNbtText(std::vector<std::uint8_t>& output, std::string_view text) {
    if (text.size() > UINT16_MAX) throw std::runtime_error("Block state string exceeds NBT length limit");
    output.push_back(static_cast<std::uint8_t>(text.size()));
    output.push_back(static_cast<std::uint8_t>(text.size() >> 8));
    output.insert(output.end(), text.begin(), text.end());
}

std::vector<std::uint8_t> remappedBlockHeader(std::string_view blockName, std::optional<std::int32_t> version,
                                             bool legacy, const BlockStateValue* data, bool hasStates) {
    std::vector<std::uint8_t> result{static_cast<std::uint8_t>(Type::compound), 0, 0, static_cast<std::uint8_t>(Type::string)};
    appendNbtText(result, "name");
    appendNbtText(result, blockName);
    if (legacy) {
        const auto value = data ? std::get_if<std::int32_t>(data) : nullptr;
        if (data && !value) throw std::runtime_error("Legacy Bedrock block data requires an integer");
        result.push_back(static_cast<std::uint8_t>(Type::shortInteger));
        appendNbtText(result, "val");
        const auto damage = static_cast<std::uint16_t>(value ? *value : 0);
        result.push_back(static_cast<std::uint8_t>(damage));
        result.push_back(static_cast<std::uint8_t>(damage >> 8));
    } else if (version) {
        result.push_back(static_cast<std::uint8_t>(Type::integer));
        appendNbtText(result, "version");
        appendStateInteger(result, static_cast<std::uint32_t>(*version));
    }
    if (!legacy || hasStates) {
        result.push_back(static_cast<std::uint8_t>(Type::compound));
        appendNbtText(result, "states");
    }
    return result;
}

void appendRemappedState(std::vector<std::uint8_t>& result, std::u16string_view key, const BlockStateValue& value) {
    const auto name = blockStateUtf8(key);
    if (const auto text = std::get_if<std::u16string>(&value)) {
        result.push_back(static_cast<std::uint8_t>(Type::string));
        appendNbtText(result, name);
        appendNbtText(result, blockStateUtf8(*text));
    } else if (const auto integer = std::get_if<std::int32_t>(&value)) {
        result.push_back(static_cast<std::uint8_t>(Type::integer));
        appendNbtText(result, name);
        appendStateInteger(result, static_cast<std::uint32_t>(*integer));
    } else {
        result.push_back(static_cast<std::uint8_t>(Type::byte));
        appendNbtText(result, name);
        result.push_back(std::get<bool>(value));
    }
}

std::vector<std::uint8_t> encodeOrderedRemappedBlock(std::string_view name, const JavaStateMap<BlockStateValue>& states,
                                std::optional<std::int32_t> version, bool legacy) {
    auto result = remappedBlockHeader(name, version, legacy, legacy ? states.get(u"data") : nullptr, states.size() != 0);
    states.forEach([&](const auto& entry) {
        if (entry.first != u"waterlogged") appendRemappedState(result, entry.first, entry.second);
    });
    result.insert(result.end(), legacy && states.size() == 0 ? 1 : 2, 0);
    return result;
}

} // namespace

EncodedBlockRemapping encodeBedrockBlockStates(std::string_view name, const JavaStateMap<BlockStateValue>& states,
                                                std::optional<std::int32_t> version, bool legacyNbt) {
    const auto water = states.get(u"waterlogged");
    return {encodeOrderedRemappedBlock(name, states, version, legacyNbt), water && *water == BlockStateValue(true)};
}

EncodedBlockRemapping encodeVanillaBlockRemapping(const RemappedBlock& mapped,
        const std::optional<JavaStateMap<BlockStateValue>>& resolved, std::optional<std::int32_t> version, bool legacyNbt) {
    if (resolved) {
        JavaStateMap<BlockStateValue> output(resolved->size());
        output.putAll(*resolved);
        output.reserve(output.size() + mapped.states.size());
        for (const auto& name : mapped.stateOrder) output.put(name, mapped.states.at(name));
        return encodeBedrockBlockStates(mapped.name, output, version, legacyNbt);
    }
    const auto data = mapped.states.find(u"data");
    const auto* legacyData = legacyNbt && data != mapped.states.end() ? &data->second : nullptr;
    auto document = remappedBlockHeader(mapped.name, version, legacyNbt, legacyData, !mapped.states.empty());
    for (const auto& name : mapped.stateOrder) {
        if (name != u"waterlogged") appendRemappedState(document, name, mapped.states.at(name));
    }
    document.insert(document.end(), legacyNbt && mapped.states.empty() ? 1 : 2, 0);
    const auto water = mapped.states.find(u"waterlogged");
    return {std::move(document), water != mapped.states.end() && water->second == BlockStateValue(true)};
}

} // namespace fast_chunk
