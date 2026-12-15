#include "java_text.h"

#include "bedrock_level.h"
#include "java_state_map.h"

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <ranges>
#include <stdexcept>
#include <utility>
#include <vector>

namespace fast_chunk {

std::string_view renamedJavaBlock(std::string_view name) {
    // Older names still accepted by Chunker's Java reader.
    constexpr std::pair<std::string_view, std::string_view> aliases[]{
        {"minecraft:grass_path", "minecraft:dirt_path"},
        {"minecraft:grass", "minecraft:short_grass"},
        {"minecraft:sign", "minecraft:oak_sign"},
        {"minecraft:wall_sign", "minecraft:oak_wall_sign"},
        {"minecraft:chain", "minecraft:iron_chain"},
    };
    const auto alias = std::ranges::find(aliases, name, [](const auto& entry) { return entry.first; });
    return alias == std::end(aliases) ? std::string_view{} : alias->second;
}

namespace {

using nbt::Tag;
using nbt::Type;

std::u16string decodeJavaString(std::string_view input, bool allowSupplementary = false) {
    std::u16string result;
    result.reserve(input.size());
    const auto continuation = [&] {
        if (input.empty() || (static_cast<unsigned char>(input.front()) & 0xC0) != 0x80) {
            throw std::runtime_error("Invalid modified UTF-8 in Java text");
        }
        const auto value = static_cast<unsigned char>(input.front()) & 0x3F;
        input.remove_prefix(1);
        return value;
    };
    while (!input.empty()) {
        const auto first = static_cast<unsigned char>(input.front());
        input.remove_prefix(1);
        if (first < 0x80) {
            result.push_back(first);
        } else if ((first & 0xE0) == 0xC0) {
            result.push_back(static_cast<char16_t>(((first & 0x1F) << 6) | continuation()));
        } else if ((first & 0xF0) == 0xE0) {
            const auto middle = continuation();
            result.push_back(static_cast<char16_t>(((first & 0x0F) << 12) | (middle << 6) | continuation()));
        } else if (allowSupplementary && first >= 0xF0 && first <= 0xF4) {
            const auto upper = continuation();
            const auto middle = continuation();
            const auto code = ((first & 7) << 18) | (upper << 12) | (middle << 6) | continuation();
            if (code < 0x10000 || code > 0x10FFFF) throw std::runtime_error("Invalid UTF-8");
            result.push_back(static_cast<char16_t>(0xD800 + ((code - 0x10000) >> 10)));
            result.push_back(static_cast<char16_t>(0xDC00 + ((code - 0x10000) & 0x3FF)));
        } else {
            throw std::runtime_error("Invalid modified UTF-8 in Java text");
        }
    }
    return result;
}

std::string utf8(std::u16string_view units) {
    std::string result;
    result.reserve(units.size());
    for (std::size_t i = 0; i < units.size(); ++i) {
        std::uint32_t code = units[i];
        if (code >= 0xD800 && code <= 0xDFFF) {
            if (code <= 0xDBFF && i + 1 < units.size() && units[i + 1] >= 0xDC00 && units[i + 1] <= 0xDFFF) {
                code = 0x10000 + ((code - 0xD800) << 10) + (units[++i] - 0xDC00);
            } else {
                code = '?'; // Java's UTF-8 encoder replaces unpaired surrogate units.
            }
        }
        if (code < 0x80) {
            result.push_back(static_cast<char>(code));
            continue;
        }
        if (code < 0x800) {
            result.push_back(static_cast<char>(0xC0 | (code >> 6)));
        } else {
            if (code >= 0x10000) {
                result.push_back(static_cast<char>(0xF0 | (code >> 18)));
                result.push_back(static_cast<char>(0x80 | ((code >> 12) & 0x3F)));
            } else {
                result.push_back(static_cast<char>(0xE0 | (code >> 12)));
            }
            result.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
        }
        result.push_back(static_cast<char>(0x80 | (code & 0x3F)));
    }
    return result;
}

bool asciiEqual(std::u16string_view value, std::u16string_view lowerCase) {
    return std::ranges::equal(value, lowerCase, {}, [](char16_t c) {
        return c >= u'A' && c <= u'Z' ? c + (u'a' - u'A') : c;
    });
}

struct JsonValue {
    enum class Kind { null, scalar, array, object };
    Kind kind = Kind::null;
    std::u16string value;
    std::vector<JsonValue> elements;
    std::vector<std::pair<std::u16string, JsonValue>> fields;
    bool quoted = false;

    const JsonValue* field(std::u16string_view name) const {
        // Gson uses the last occurrence of a duplicate field.
        for (auto entry = fields.rbegin(); entry != fields.rend(); ++entry) {
            if (entry->first == name) return &entry->second;
        }
        return nullptr;
    }

    std::u16string_view asScalar() const {
        if (kind == Kind::scalar) return value;
        if (kind == Kind::array && elements.size() == 1) return elements.front().asScalar();
        throw std::runtime_error("Invalid scalar in Java text style");
    }
};

struct JsonSyntaxError {};

class JsonReader {
public:
    explicit JsonReader(std::u16string_view input) : input_(input) {}

    JsonValue parse() {
        take(u'\uFEFF');
        skipTrivia();
        if (input_.starts_with(u")]}'\n")) input_.remove_prefix(5);
        auto result = value(0);
        skipTrivia();
        if (!input_.empty()) throw JsonSyntaxError{};
        return result;
    }

private:
    std::u16string_view input_;

    static bool space(char16_t c) {
        return c == u' ' || c == u'\r' || c == u'\n' || c == u'\t';
    }

    void skipTrivia() {
        while (!input_.empty()) {
            if (space(input_.front())) {
                input_.remove_prefix(1);
            } else if (input_.starts_with(u"//") || input_.starts_with(u"#")) {
                const auto end = input_.find_first_of(u"\r\n");
                input_.remove_prefix(std::min(end, input_.size()));
            } else if (input_.starts_with(u"/*")) {
                const auto end = input_.find(u"*/", 2);
                if (end == input_.npos) throw JsonSyntaxError{};
                input_.remove_prefix(end + 2);
            } else {
                break;
            }
        }
    }

    bool take(char16_t c) {
        if (!input_.starts_with(c)) return false;
        input_.remove_prefix(1);
        return true;
    }

    char16_t next() {
        if (input_.empty()) throw JsonSyntaxError{};
        const auto c = input_.front();
        input_.remove_prefix(1);
        return c;
    }

    static unsigned hex(char16_t c) {
        if (c >= u'0' && c <= u'9') return c - u'0';
        if (c >= u'a' && c <= u'f') return c - u'a' + 10;
        if (c >= u'A' && c <= u'F') return c - u'A' + 10;
        throw JsonSyntaxError{};
    }

    char16_t escape() {
        switch (const auto c = next()) {
            case u'u': {
                unsigned code = 0;
                for (int i = 0; i < 4; ++i) code = (code << 4) | hex(next());
                return static_cast<char16_t>(code);
            }
            case u'b': return u'\b';
            case u'f': return u'\f';
            case u'n': return u'\n';
            case u'r': return u'\r';
            case u't': return u'\t';
            case u'\\':
            case u'\'':
            case u'"':
            case u'/':
            case u'\n': return c;
            default: throw JsonSyntaxError{};
        }
    }

    std::u16string token() {
        if (take(u'"')) return quoted(u'"');
        if (take(u'\'')) return quoted(u'\'');
        const auto end = input_.find_first_of(u"{}[]:,;=#/\\ \r\n\t\f");
        const auto size = std::min(end, input_.size());
        if (size == 0) throw JsonSyntaxError{};
        std::u16string result(input_.substr(0, size));
        input_.remove_prefix(size);
        return result;
    }

    std::u16string quoted(char16_t quote) {
        std::u16string result;
        for (auto c = next(); c != quote; c = next()) {
            result.push_back(c == u'\\' ? escape() : c);
        }
        return result;
    }

    JsonValue value(unsigned depth) {
        if (depth > 256) throw JsonSyntaxError{};
        skipTrivia();
        if (take(u'{')) return object(depth);
        if (take(u'[')) return array(depth);
        const bool quotedValue = input_.starts_with(u'"') || input_.starts_with(u'\'');
        auto result = token();
        if (!quotedValue) {
            if (asciiEqual(result, u"null")) return {};
            if (asciiEqual(result, u"true")) result = u"true";
            if (asciiEqual(result, u"false")) result = u"false";
        }
        // Gson renders numbers using their source spelling. Text and numbers can
        // therefore share a scalar representation once escapes have been decoded.
        return {JsonValue::Kind::scalar, std::move(result), {}, {}, quotedValue};
    }

    JsonValue object(unsigned depth) {
        JsonValue result;
        result.kind = JsonValue::Kind::object;
        skipTrivia();
        if (take(u'}')) return result;
        do {
            skipTrivia();
            auto name = token();
            skipTrivia();
            if (take(u'=')) {
                take(u'>');
            } else if (!take(u':')) {
                throw JsonSyntaxError{};
            }
            result.fields.emplace_back(std::move(name), value(depth + 1));
            skipTrivia();
            if (take(u'}')) return result;
        } while (take(u',') || take(u';'));
        throw JsonSyntaxError{};
    }

    JsonValue array(unsigned depth) {
        JsonValue result;
        result.kind = JsonValue::Kind::array;
        skipTrivia();
        if (take(u']')) return result;
        do {
            skipTrivia();
            if (input_.starts_with(u',') || input_.starts_with(u';') || input_.starts_with(u']')) {
                result.elements.emplace_back(); // Gson reads missing elements as null.
            } else {
                result.elements.push_back(value(depth + 1));
            }
            skipTrivia();
            if (take(u']')) return result;
        } while (take(u',') || take(u';'));
        throw JsonSyntaxError{};
    }
};

void appendFormat(std::u16string& output, char16_t code) {
    output.push_back(u'\u00A7');
    output.push_back(code);
}

void appendColor(std::u16string& output, std::u16string_view color) {
    constexpr std::array<std::u16string_view, 22> colors{
        u"black", u"dark_blue", u"dark_green", u"dark_aqua", u"dark_red", u"dark_purple",
        u"gold", u"gray", u"dark_gray", u"blue", u"green", u"aqua", u"red", u"light_purple", u"yellow", u"white",
        u"obfuscated", u"bold", u"strikethrough", u"underline", u"italic", u"reset"
    };
    const auto entry = std::ranges::find(colors, color);
    if (entry != colors.end()) appendFormat(output, u"0123456789abcdefklmnor"[entry - colors.begin()]);
}

struct TextStyle {
    std::string_view nbtName;
    std::u16string_view jsonName;
    char16_t code;
};

constexpr std::array<TextStyle, 3> styles{{
    {"bold", u"bold", u'l'}, {"italic", u"italic", u'o'}, {"obfuscated", u"obfuscated", u'k'}
}};

void appendJson(std::u16string& output, const JsonValue& value) {
    switch (value.kind) {
        case JsonValue::Kind::scalar:
            output += value.value;
            break;
        case JsonValue::Kind::array:
            for (const auto& element : value.elements) appendJson(output, element);
            break;
        case JsonValue::Kind::object:
            if (const auto color = value.field(u"color")) appendColor(output, color->asScalar());
            for (const auto& style : styles) {
                if (const auto flag = value.field(style.jsonName); flag && asciiEqual(flag->asScalar(), u"true")) {
                    appendFormat(output, style.code);
                }
            }
            for (const auto key : {u"text", u"translate", u"extra"}) {
                if (const auto child = value.field(key)) appendJson(output, *child);
            }
            break;
        case JsonValue::Kind::null:
            break;
    }
}

void appendComponent(std::u16string& output, Tag component) {
    switch (component.type()) {
        case Type::string: {
            auto text = decodeJavaString(component.asString());
            try {
                appendJson(output, JsonReader(text).parse());
            } catch (const JsonSyntaxError&) {
                output += text;
            }
            break;
        }
        case Type::compound:
            if (const auto wrapped = component.child("")) {
                appendComponent(output, *wrapped);
                break;
            }
            if (const auto color = component.child("color", Type::string)) {
                appendColor(output, decodeJavaString(color->asString()));
            }
            for (const auto& style : styles) {
                const auto flag = component.child(style.nbtName, Type::byte);
                if (flag && flag->asByte() == 1) appendFormat(output, style.code);
            }
            for (const auto key : {"text", "translate"}) {
                if (const auto text = component.child(key, Type::string)) output += decodeJavaString(text->asString());
            }
            if (const auto extra = component.child("extra")) appendComponent(output, *extra);
            break;
        case Type::list:
            component.forEachListEntry(component.listElementType(),
                                       [&](Tag child) { appendComponent(output, child); });
            break;
        default:
            throw std::runtime_error("Unsupported Java text component type");
    }
}

template<class Read>
void appendSnbtNumbers(std::string& output, std::string_view prefix, std::size_t count, char suffix, Read read) {
    output += prefix;
    for (std::size_t i = 0; i < count; ++i) {
        if (i != 0) output += ',';
        output += std::to_string(read(i));
        if (suffix != 0) output += suffix;
    }
    output += ']';
}

} // namespace

std::string javaLegacyText(nbt::Tag component) {
    std::u16string output;
    appendComponent(output, component);
    return utf8(output);
}

std::string javaStringToUtf8(std::string_view value) {
    return utf8(decodeJavaString(value));
}

void appendJavaDiagnosticSnbt(std::string& output, Tag tag) {
    switch (tag.type()) {
        case Type::compound: {
            output += '{';
            bool first = true;
            tag.forEachChild([&](std::string_view key, Tag value) {
                if (!std::exchange(first, false)) output += ',';
                const auto name = javaStringToUtf8(key);
                const bool quote = name.find('"') != name.npos;
                if (quote) output += '"';
                for (const auto letter : name) {
                    if (letter == '"') output += '\\';
                    output += letter;
                }
                if (quote) output += '"';
                output += ':';
                appendJavaDiagnosticSnbt(output, value);
            });
            output += '}';
            break;
        }
        case Type::string: {
            constexpr std::string_view hex = "0123456789ABCDEF";
            output += '"';
            for (const unsigned char letter : javaStringToUtf8(tag.asString())) {
                if (letter <= 0x1F || letter == 0x7F) {
                    output += "\\u00";
                    output += hex[letter >> 4];
                    output += hex[letter & 15];
                } else {
                    if (letter == '"') output += '\\';
                    output += static_cast<char>(letter);
                }
            }
            output += '"';
            break;
        }
        case Type::integer: output += std::to_string(tag.asInt()); break;
        case Type::byte: output += std::to_string(tag.asByte()) + 'b'; break;
        case Type::shortInteger: output += std::to_string(tag.asInteger()) + 's'; break;
        case Type::longInteger: output += std::to_string(tag.asInteger()) + 'l'; break;
        case Type::byteArray: {
            const auto bytes = tag.asByteArray();
            appendSnbtNumbers(output, "[B;", bytes.size(), 'b', [&](std::size_t i) { return static_cast<std::int8_t>(bytes[i]); });
            break;
        }
        case Type::intArray:
            appendSnbtNumbers(output, "[I;", tag.intArraySize(), 0, [&](std::size_t i) { return tag.intAt(i); });
            break;
        case Type::longArray:
            appendSnbtNumbers(output, "[L;", tag.longArraySize(), 'l', [&](std::size_t i) {
                return std::bit_cast<std::int64_t>(tag.longBitsAt(i));
            });
            break;
        case Type::list: {
            output += '[';
            bool first = true;
            tag.forEachListEntry(tag.listElementType(), [&](Tag entry) {
                if (!std::exchange(first, false)) output += ',';
                appendJavaDiagnosticSnbt(output, entry);
            });
            output += ']';
            break;
        }
        default: throw std::runtime_error("Cannot reproduce a Java NBT mapping diagnostic");
    }
}

bool isCavesAndCliffsDimension(std::string_view json) {
    try {
        const auto text = decodeJavaString(json, true);
        const auto root = JsonReader(text).parse();
        if (root.kind != JsonValue::Kind::object) throw std::runtime_error("Invalid dimension definition");
        const auto height = root.field(u"min_y");
        if (!height) return false;
        const auto value = utf8(height->asScalar());
        int minimum;
        const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), minimum);
        if (error != std::errc{} || end != value.data() + value.size()) {
            throw std::runtime_error("Invalid dimension minimum height");
        }
        return minimum == -64;
    } catch (const JsonSyntaxError&) {
        throw std::runtime_error("Invalid dimension definition");
    }
}

namespace {

void applyMappings(const JsonValue& value, IdentifierMappings& mappings, std::string_view error) {
    mappings.clear();
    if (value.kind == JsonValue::Kind::null) return;
    if (value.kind != JsonValue::Kind::object) throw std::runtime_error(std::string(error));
    for (const auto& [source, target] : value.fields) {
        mappings.insert_or_assign(utf8(source), target.kind == JsonValue::Kind::null ? "" : utf8(target.asScalar()));
    }
}

std::int32_t settingInteger(const JsonValue* value) {
    if (!value || value->kind == JsonValue::Kind::null) return 0;
    const auto text = utf8(value->asScalar());
    std::int32_t result;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), result);
    if (error != std::errc{} || end != text.data() + text.size()) {
        throw std::runtime_error("Invalid integer in world conversion settings");
    }
    return result;
}

void applyCustomDimensions(const JsonValue& value, ConversionOptions& options) {
    if (value.kind == JsonValue::Kind::null) return;
    if (value.kind != JsonValue::Kind::object) throw std::runtime_error("Invalid custom dimension definitions");
    const auto definitions = value.field(u"dimensions");
    if (!definitions || definitions->kind == JsonValue::Kind::null) return;
    if (definitions->kind != JsonValue::Kind::array) throw std::runtime_error("Invalid custom dimension list");
    options.customDimensions.clear();
    for (const auto& dimension : definitions->elements) {
        const auto identifier = dimension.field(u"identifier");
        if (!identifier) throw std::runtime_error("Missing custom dimension identifier");
        const auto fallback = dimension.field(u"fallbackBiome");
        auto biome = !fallback || fallback->kind == JsonValue::Kind::null
            ? "minecraft:plains" : utf8(fallback->asScalar());
        for (auto& ch : biome) {
            if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
        }
        if (biome.find(':') == biome.npos) biome.insert(0, "minecraft:");
        options.customDimensions.push_back({utf8(identifier->asScalar()), std::move(biome),
            static_cast<std::size_t>(std::clamp(settingInteger(dimension.field(u"biomeHeight")), 0, 64))});
    }
}

const JsonValue& blockField(const JsonValue& value, std::u16string_view key) {
    const auto entry = value.field(key);
    if (!entry || value.kind != JsonValue::Kind::object) throw std::runtime_error("Missing block mapping field");
    return *entry;
}

BlockStateValue blockState(const JsonValue& value) {
    if (value.kind != JsonValue::Kind::scalar) throw std::runtime_error("Invalid block state value");
    if (value.quoted) return value.value;
    if (value.value == u"true") return true;
    if (value.value == u"false") return false;
    return settingInteger(&value);
}

template <typename Parse>
auto stateVector(const JsonValue& value, const Parse& parse) {
    std::vector<decltype(parse(value))> result;
    if (value.kind == JsonValue::Kind::array) {
        result.reserve(value.elements.size());
        for (const auto& element : value.elements) result.push_back(parse(element));
    } else {
        result.push_back(parse(value));
    }
    return result;
}

BlockStates blockStates(const JsonValue* value) {
    BlockStates states;
    if (!value) return states;
    if (value->kind != JsonValue::Kind::object) throw std::runtime_error("Invalid block states");
    for (const auto& [key, state] : value->fields) states.insert_or_assign(key, blockState(state));
    return states;
}

struct StateTypeRule {
    std::vector<BlockStateValue> input;
    std::vector<BlockStateValue> output;
};

using StateType = std::vector<StateTypeRule>;

struct StateTransfer {
    std::vector<std::u16string> input;
    std::vector<std::u16string> output;
    std::shared_ptr<const StateType> type;
};

using StateList = std::vector<StateTransfer>;

struct BlockRule {
    std::string target;
    BlockStates match;
    BlockStates replacements;
    std::shared_ptr<const StateList> transfer;
    bool keepStates = false;
};

constexpr std::string_view customIdentifier = "$custom_block";

bool customIdentifierName(std::string_view input) {
    return input.find(':') != input.npos && !input.starts_with("minecraft:");
}

} // namespace

class BlockRemappings {
public:
    using Rules = std::vector<BlockRule>;
    using Lookup = std::map<std::string, Rules, std::less<>>;

    static const Rules* find(const Lookup& keys, std::string_view name) {
        auto found = keys.find(name);
        if (found == keys.end() && customIdentifierName(name)) found = keys.find(customIdentifier);
        return found == keys.end() ? nullptr : &found->second;
    }

    Lookup blocks;
    Lookup items;

};

namespace {

void applyBlockMappings(const JsonValue& root, ConversionOptions& options) {
    if (root.kind == JsonValue::Kind::null) return;
    if (root.kind != JsonValue::Kind::object) throw std::runtime_error("Invalid block mappings");
    const auto identifiers = root.field(u"identifiers");
    const auto items = root.field(u"items");
    if (!identifiers && !items) return;
    if ((identifiers && identifiers->kind != JsonValue::Kind::array) ||
        (items && items->kind != JsonValue::Kind::array)) throw std::runtime_error("Invalid identifier mapping list");
    if ((!identifiers || identifiers->elements.empty()) && (!items || items->elements.empty())) return;

    std::map<std::u16string, std::shared_ptr<const StateType>> types;
    if (const auto list = root.field(u"types")) {
        if (list->kind != JsonValue::Kind::object) throw std::runtime_error("Invalid block state types");
        for (const auto& [name, type] : list->fields) {
            if (type.kind != JsonValue::Kind::array) throw std::runtime_error("Invalid block state type");
            auto entries = std::make_shared<StateType>();
            for (const auto& rule : type.elements) {
                entries->push_back({stateVector(blockField(rule, u"input"), blockState),
                                    stateVector(blockField(rule, u"output"), blockState)});
            }
            types.insert_or_assign(name, std::move(entries));
        }
    }

    std::map<std::u16string, std::shared_ptr<const StateList>> lists;
    if (const auto definitions = root.field(u"state_lists")) {
        if (definitions->kind != JsonValue::Kind::object) throw std::runtime_error("Invalid block state lists");
        for (const auto& [name, list] : definitions->fields) {
            if (list.kind != JsonValue::Kind::array) throw std::runtime_error("Invalid block state list");
            auto transfers = std::make_shared<StateList>();
            const auto asName = [](const JsonValue& value) { return std::u16string(value.asScalar()); };
            for (const auto& rule : list.elements) {
                StateTransfer transfer{stateVector(blockField(rule, u"old_state"), asName),
                                       stateVector(blockField(rule, u"new_state"), asName)};
                if (const auto key = rule.field(u"type"); key && !key->asScalar().empty()) {
                    const auto type = types.find(std::u16string(key->asScalar()));
                    if (type == types.end()) throw std::runtime_error("Unknown block state type");
                    transfer.type = type->second;
                }
                transfers->push_back(std::move(transfer));
            }
            lists.insert_or_assign(name, std::move(transfers));
        }
    }

    const auto load = [&](const JsonValue* list, BlockRemappings::Lookup& table) {
        if (!list) return;
        for (const auto& rule : list->elements) {
            const auto source = utf8(blockField(rule, u"old_identifier").asScalar());
            const auto target = rule.field(u"new_identifier");
            BlockRule mapping{target ? utf8(target->asScalar()) : source,
                              blockStates(rule.field(u"old_state_values")),
                              blockStates(rule.field(u"new_state_values"))};
            if (const auto states = rule.field(u"state_list"); states && !states->asScalar().empty()) {
                const auto name = states->asScalar();
                if (name == u"*") {
                    mapping.keepStates = true;
                } else {
                    const auto transfer = lists.find(std::u16string(name));
                    if (transfer == lists.end()) throw std::runtime_error("Unknown block state list");
                    mapping.transfer = transfer->second;
                }
            }
            table[source].push_back(std::move(mapping));
        }
        for (auto& [name, rules] : table) {
            const auto keys = [](const BlockRule& rule) { return rule.match | std::views::keys; };
            std::ranges::stable_sort(rules, [&](const BlockRule& left, const BlockRule& right) {
                if (left.match.size() != right.match.size()) return left.match.size() > right.match.size();
                return std::ranges::lexicographical_compare(keys(right), keys(left));
            });
        }
    };
    auto mappings = std::make_shared<BlockRemappings>();
    load(identifiers, mappings->blocks);
    load(items, mappings->items);
    options.blockRemappings = std::move(mappings);
}

void transferBlockStates(const StateList& transfers, const JavaStateMap<BlockStateValue>& source,
                         JavaStateMap<BlockStateValue>& target) {
    for (const auto& transfer : transfers) {
        std::vector<BlockStateValue> values;
        values.reserve(transfer.input.size());
        for (const auto& name : transfer.input) {
            if (name.empty()) {
                values.emplace_back(std::u16string{});
            } else if (const auto state = source.get(name)) {
                values.push_back(*state);
            } else {
                break;
            }
        }
        if (values.size() != transfer.input.size()) continue;
        const auto* output = &values;
        if (transfer.type) {
            const auto match = std::ranges::find(*transfer.type, values, &StateTypeRule::input);
            if (match == transfer.type->end()) continue;
            output = &match->output;
        }
        for (std::size_t i = 0; i < transfer.output.size(); ++i) {
            if (transfer.output[i].empty()) continue;
            if (i >= output->size()) throw std::runtime_error("Incomplete block state transfer");
            target.put(transfer.output[i], (*output)[i], false);
        }
    }
}

void applyWorldSettings(const JsonValue& settings, ConversionOptions& options) {
    if (settings.kind == JsonValue::Kind::null) return;
    if (settings.kind != JsonValue::Kind::object) throw std::runtime_error("Invalid world settings");
    for (const auto& [name, value] : settings.fields) {
        options.worldSettings.insert_or_assign(utf8(name), value.kind == JsonValue::Kind::scalar
            ? std::optional(utf8(value.value)) : std::nullopt);
    }
}

void applyPruning(const JsonValue& pruning, ConversionOptions& options) {
    if (pruning.kind == JsonValue::Kind::null) return;
    if (pruning.kind != JsonValue::Kind::object) throw std::runtime_error("Invalid pruning settings");
    const auto configs = pruning.field(u"configs");
    if (!configs || configs->kind == JsonValue::Kind::null) return;
    if (configs->kind != JsonValue::Kind::object) throw std::runtime_error("Invalid dimension pruning");
    for (const auto& [source, config] : configs->fields) {
        auto& dimension = options.pruning[utf8(source)];
        dimension = {};
        if (config.kind == JsonValue::Kind::null) continue;
        if (config.kind != JsonValue::Kind::object) throw std::runtime_error("Invalid dimension pruning");
        if (const auto include = config.field(u"include"); include && include->kind != JsonValue::Kind::null) {
            dimension.include = asciiEqual(include->asScalar(), u"true");
        }
        const auto regions = config.field(u"regions");
        if (!regions || regions->kind == JsonValue::Kind::null) continue;
        if (regions->kind != JsonValue::Kind::array) throw std::runtime_error("Invalid pruning regions");
        dimension.regions.reserve(regions->elements.size());
        for (const auto& region : regions->elements) {
            if (region.kind != JsonValue::Kind::object) throw std::runtime_error("Invalid pruning region");
            dimension.regions.push_back({settingInteger(region.field(u"minChunkX")), settingInteger(region.field(u"minChunkZ")),
                                         settingInteger(region.field(u"maxChunkX")), settingInteger(region.field(u"maxChunkZ"))});
        }
    }
}

} // namespace

void parseDimensionMappings(std::string_view json, ConversionOptions& options) {
    try {
        applyMappings(JsonReader(decodeJavaString(json, true)).parse(), options.dimensionMappings, "Invalid dimension mappings");
    } catch (const JsonSyntaxError&) {
        throw std::runtime_error("Invalid dimension mappings");
    }
}

void parseBiomeMappings(std::string_view json, ConversionOptions& options) {
    try {
        applyMappings(JsonReader(decodeJavaString(json, true)).parse(), options.biomeRemappings, "Invalid biome mappings");
    } catch (const JsonSyntaxError&) {
        throw std::runtime_error("Invalid biome mappings");
    }
}

void parsePruning(std::string_view json, ConversionOptions& options) {
    try {
        applyPruning(JsonReader(decodeJavaString(json, true)).parse(), options);
    } catch (const JsonSyntaxError&) {
        throw std::runtime_error("Invalid pruning settings");
    }
}

void parseBlockMappings(std::string_view json, ConversionOptions& options) {
    try {
        applyBlockMappings(JsonReader(decodeJavaString(json, true)).parse(), options);
    } catch (const JsonSyntaxError&) {
        throw std::runtime_error("Invalid block mappings");
    }
}

namespace {

std::optional<RemappedBlock> remapIdentifier(const BlockRemappings::Rules* rules, std::string_view input,
                                             const JavaStateMap<BlockStateValue>& source) {
    if (!rules) return std::nullopt;
    for (const auto& rule : *rules) {
        if (!std::ranges::all_of(rule.match, [&](const auto& entry) {
            const auto state = source.get(entry.first);
            return state && *state == entry.second;
        })) continue;

        JavaStateMap<BlockStateValue> preserved;
        if (rule.keepStates) preserved.putAll(source);
        if (rule.transfer) transferBlockStates(*rule.transfer, source, preserved);
        preserved.reserve(preserved.size() + rule.replacements.size());
        for (const auto& [key, state] : rule.replacements) preserved.put(key, state);
        source.forEach([&](const auto& entry) {
            if (entry.first.starts_with(u"meta:") || entry.first.starts_with(u"virtual:")) {
                preserved.put(entry.first, entry.second, false);
            }
        });
        RemappedBlock result{rule.target == customIdentifier ? std::string(input) : rule.target, {}, {}};
        result.stateOrder.reserve(preserved.size());
        preserved.forEach([&](const auto& entry) {
            result.states.insert(entry);
            result.stateOrder.push_back(entry.first);
        });
        return result;
    }
    return std::nullopt;
}

} // namespace

JavaStateMap<BlockStateValue> readJavaBlockStates(std::optional<nbt::Tag> properties) {
    std::size_t count = 0;
    if (properties) properties->forEachChild([&](std::string_view, nbt::Tag) { ++count; });
    JavaStateMap<BlockStateValue> source(count);
    if (properties) properties->forEachChild([&](std::string_view key, nbt::Tag value) {
        auto name = decodeJavaString(key);
        switch (value.type()) {
            case nbt::Type::string: source.put(std::move(name), decodeJavaString(value.asString())); break;
            case nbt::Type::integer: source.put(std::move(name), value.asInt()); break;
            case nbt::Type::byte: source.put(std::move(name), value.asByte() == 1); break;
            default: throw std::runtime_error("Invalid Java block state type");
        }
    });
    return source;
}

std::optional<RemappedBlock> remapJavaBlock(const BlockRemappings& mappings, std::string_view input,
                                           std::optional<nbt::Tag> properties) {
    const auto rules = BlockRemappings::find(mappings.blocks, input);
    if (!rules) return std::nullopt;
    return remapIdentifier(rules, input, readJavaBlockStates(properties));
}

bool hasIdentifierRule(const BlockRemappings& mappings, std::string_view input) {
    return BlockRemappings::find(mappings.items, input) || BlockRemappings::find(mappings.blocks, input);
}

std::optional<RemappedBlock> remapJavaItem(const BlockRemappings& mappings, std::string_view input,
                                           std::int32_t data, bool allowBlockRule) {
    JavaStateMap<BlockStateValue> states(1);
    states.put(u"data", data);
    if (auto item = remapIdentifier(BlockRemappings::find(mappings.items, input), input, states)) return item;
    if (!allowBlockRule) return std::nullopt;
    return remapIdentifier(BlockRemappings::find(mappings.blocks, input), input, states);
}

std::optional<RemappedBlock> remapJavaLegacyBlock(const BlockRemappings& mappings, std::string_view input,
                                               std::int32_t data) {
    const auto rules = BlockRemappings::find(mappings.blocks, input);
    if (!rules) return std::nullopt;
    JavaStateMap<BlockStateValue> states(1);
    states.put(u"data", data);
    return remapIdentifier(rules, input, states);
}

std::string blockStateUtf8(std::u16string_view text) {
    return utf8(text);
}

std::u16string blockStateUtf16(std::string_view text) {
    return decodeJavaString(text, true);
}

void parseWorldSettings(std::string_view json, ConversionOptions& options) {
    try {
        applyWorldSettings(JsonReader(decodeJavaString(json, true)).parse(), options);
    } catch (const JsonSyntaxError&) {
        throw std::runtime_error("Invalid world settings");
    }
}

void parseCustomDimensions(std::string_view json, ConversionOptions& options) {
    try {
        applyCustomDimensions(JsonReader(decodeJavaString(json, true)).parse(), options);
    } catch (const JsonSyntaxError&) {
        throw std::runtime_error("Invalid custom dimensions");
    }
}

ConversionOptions parseConversionOptions(std::string_view json, bool desktop) {
    try {
        const auto text = decodeJavaString(json, true);
        const auto root = JsonReader(text).parse();
        if (root.kind != JsonValue::Kind::object) throw std::runtime_error("Invalid converter settings");
        const auto enabled = [&](std::u16string_view name, bool fallback) {
            const auto value = root.field(name);
            return value ? asciiEqual(value->asScalar(), u"true") : fallback;
        };
        ConversionOptions options{
            .convertMaps = enabled(u"mapConversion", true),
            .convertLootTables = enabled(u"lootTableConversion", true),
            .convertItems = enabled(u"itemConversion", true),
            .connectAdjacentChunks = enabled(u"blockConnections", true),
            .customIdentifiers = enabled(u"customIdentifiers", true),
            .discardEmptyChunks = enabled(u"discardEmptyChunks", false),
            .compact = enabled(u"enableCompact", !desktop)
        };
        if (!desktop) return options;
        if (const auto blocks = root.field(u"blockMappings")) applyBlockMappings(*blocks, options);
        if (const auto mappings = root.field(u"dimensionMappings")) {
            applyMappings(*mappings, options.dimensionMappings, "Invalid dimension mappings");
        }
        if (const auto mappings = root.field(u"biomeMappings")) {
            applyMappings(*mappings, options.biomeRemappings, "Invalid biome mappings");
        }
        if (const auto dimensions = root.field(u"customDimensions")) applyCustomDimensions(*dimensions, options);
        if (const auto pruning = root.field(u"pruning")) applyPruning(*pruning, options);
        if (const auto settings = root.field(u"worldSettings")) applyWorldSettings(*settings, options);
        return options;
    } catch (const JsonSyntaxError&) {
        throw std::runtime_error("Invalid converter settings");
    }
}

} // namespace fast_chunk
