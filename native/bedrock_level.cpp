#include "bedrock_level.h"
#include "bedrock_block_states.h"
#include "java_bedrock_terrain.h"
#include "world_version.h"

#include "compression.h"
#include "java_text.h"
#include "nbt.h"

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <chrono>
#include <cmath>
#include <compare>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <variant>

namespace fast_chunk {
namespace {

using Bytes = std::vector<std::uint8_t>;
using nbt::Tag;
using nbt::Type;
constexpr std::size_t maxLevelBytes = 64 * 1024 * 1024;

Bytes readFile(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    const auto length = input.tellg();
    if (length < 0 || length > maxLevelBytes) throw std::runtime_error("Cannot read level data file");
    Bytes bytes(static_cast<std::size_t>(length));
    input.seekg(0);
    if (!input.read(reinterpret_cast<char*>(bytes.data()), length)) throw std::runtime_error("Truncated level data file");
    return bytes;
}

Bytes readLevelRules(const std::filesystem::path& path) {
    auto bytes = readFile(path);
    constexpr std::string_view magic = "FCNZ";
    if (bytes.size() < magic.size() || !std::equal(magic.begin(), magic.end(), bytes.begin())) return bytes;
    constexpr std::size_t headerSize = 8;
    if (bytes.size() <= headerSize) throw std::runtime_error("Truncated compressed level rules");
    std::uint32_t size = 0;
    for (std::size_t i = magic.size(); i < headerSize; ++i) size = (size << 8) | bytes[i];
    if (size == 0 || size > maxLevelBytes) throw std::runtime_error("Invalid decompressed level rules size");
    try {
        return decodeZlibExact(std::span<const std::uint8_t>(bytes).subspan(headerSize), size);
    } catch (const std::runtime_error&) {
        throw std::runtime_error("Invalid compressed level rules");
    }
}

Tag javaCompound(std::span<const std::uint8_t> data) {
    const auto root = Tag::root(data, std::endian::big);
    if (const auto payload = root.child("data", Type::compound)) return *payload;
    return root.child("Data", Type::compound).value_or(root);
}

Bytes readWorldFile(const std::filesystem::path& path) {
    if (!std::filesystem::exists(path)) return {};
    return decodeJava(JavaCompression::gzip, readFile(path), maxLevelBytes);
}

std::optional<Tag> sidecarOrLevel(const Bytes& data, Tag level, std::string_view key) {
    if (!data.empty()) {
        auto tag = javaCompound(data);
        if (tag.payload().size() > 1) return tag;
    }
    return level.child(key, Type::compound);
}

std::optional<std::string> playerFileName(Tag level) {
    const auto uuid = level.child("singleplayer_uuid", Type::intArray);
    if (!uuid || uuid->payload().size() != 20) return std::nullopt;
    constexpr std::string_view hex = "0123456789abcdef";
    std::string name;
    name.reserve(40);
    for (std::size_t word = 0; word < 4; ++word) {
        const auto value = static_cast<std::uint32_t>(uuid->intAt(word));
        for (int digit = 0; digit < 8; ++digit) {
            const auto offset = word * 8 + digit;
            if (offset == 8 || offset == 12 || offset == 16 || offset == 20) name.push_back('-');
            name.push_back(hex[(value >> (28 - digit * 4)) & 15]);
        }
    }
    name += ".dat";
    return name;
}

struct Value {
    Type type;
    Bytes bytes;
};

// Chunker's CompoundTag preserves insertion order, including for fields overwritten later.
using Compound = std::vector<std::pair<std::string, Value>>;

auto findField(Compound& fields, std::string_view name) {
    return std::ranges::find_if(fields, [name](const auto& entry) { return entry.first == name; });
}

void put(Compound& fields, std::string_view name, Value value) {
    const auto existing = findField(fields, name);
    if (existing == fields.end()) {
        fields.emplace_back(name, std::move(value));
    } else {
        existing->second = std::move(value);
    }
}

void little(Bytes& bytes, std::uint64_t value, unsigned length) {
    for (unsigned i = 0; i < length; ++i) bytes.push_back(static_cast<std::uint8_t>(value >> (i * 8)));
}

void text(Bytes& bytes, std::string_view value) {
    if (value.size() > std::numeric_limits<std::uint16_t>::max()) {
        throw std::runtime_error("Bedrock NBT string exceeds the length limit");
    }
    little(bytes, value.size(), 2);
    bytes.insert(bytes.end(), value.begin(), value.end());
}

Value integer(Type type, std::int64_t value) {
    unsigned width;
    switch (type) {
        case Type::byte: width = 1; break;
        case Type::shortInteger: width = 2; break;
        case Type::integer: width = 4; break;
        case Type::longInteger: width = 8; break;
        default: throw std::runtime_error("Unsupported integer metadata type");
    }
    Value tag{type, {}};
    little(tag.bytes, static_cast<std::uint64_t>(value), width);
    return tag;
}

Value string(std::string_view value) {
    Value tag{Type::string, {}};
    text(tag.bytes, value);
    return tag;
}

Value floating(float value) {
    Value tag{Type::floatNumber, {}};
    little(tag.bytes, std::bit_cast<std::uint32_t>(value), 4);
    return tag;
}

Value list(Type element, std::size_t count, Bytes values) {
    Bytes header{static_cast<std::uint8_t>(element)};
    little(header, count, 4);
    header.insert(header.end(), values.begin(), values.end());
    return {Type::list, std::move(header)};
}

void appendCompound(Bytes& bytes, const Compound& fields) {
    for (const auto& [name, value] : fields) {
        bytes.push_back(static_cast<std::uint8_t>(value.type));
        text(bytes, name);
        bytes.insert(bytes.end(), value.bytes.begin(), value.bytes.end());
    }
    bytes.push_back(0);
}

Bytes compoundBytes(const Compound& fields) {
    Bytes bytes;
    appendCompound(bytes, fields);
    return bytes;
}

Tag field(Tag node, std::string_view name, Type type) {
    auto entry = node.child(name, type);
    if (!entry) throw std::runtime_error("Missing field " + std::string(name));
    return *entry;
}

std::optional<Tag> lookup(Tag node, std::string_view path) {
    while (true) {
        const auto split = path.find('.');
        auto next = node.child(path.substr(0, split));
        if (!next || split == std::string_view::npos) return next;
        if (next->type() != Type::compound) return std::nullopt;
        node = *next;
        path.remove_prefix(split + 1);
    }
}

bool asciiTrue(std::string_view text) {
    constexpr std::string_view expected = "true";
    return text.size() == expected.size() && std::equal(text.begin(), text.end(), expected.begin(),
        [](char a, char b) { return a == b || a == b - ('a' - 'A'); });
}

std::optional<std::int64_t> integerFrom(Tag input, bool boolean) {
    if (input.type() == Type::string) {
        auto value = input.asString();
        if (boolean) return asciiTrue(value);
        if (value == "true") return 1;
        if (value == "false") return 0;
        if (value.starts_with('+')) value.remove_prefix(1);
        std::int64_t number;
        const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), number);
        if (error == std::errc{} && end == value.data() + value.size()) return number;
        return std::nullopt;
    }
    if (input.type() < Type::byte || input.type() > Type::longInteger) return std::nullopt;
    auto value = input.asInteger();
    return boolean ? static_cast<std::uint8_t>(value) != 0 : value;
}

std::optional<std::int64_t> modernGameRule(Tag rules, std::string_view key, bool boolean) {
    // Only the aliases with a Bedrock counterpart are needed here.
    constexpr std::array<std::pair<std::string_view, std::string_view>, 17> aliases{{
        {"commandBlockOutput", "minecraft:command_block_output"},
        {"doDaylightCycle", "minecraft:advance_time"},
        {"doEntityDrops", "minecraft:entity_drops"},
        {"doMobLoot", "minecraft:mob_drops"},
        {"doMobSpawning", "minecraft:spawn_mobs"},
        {"doTileDrops", "minecraft:block_drops"},
        {"doWeatherCycle", "minecraft:advance_weather"},
        {"keepInventory", "minecraft:keep_inventory"},
        {"maxCommandChainLength", "minecraft:max_command_sequence_length"},
        {"mobGriefing", "minecraft:mob_griefing"},
        {"naturalRegeneration", "minecraft:natural_health_regeneration"},
        {"randomTickSpeed", "minecraft:random_tick_speed"},
        {"sendCommandFeedback", "minecraft:send_command_feedback"},
        {"showDeathMessages", "minecraft:show_death_messages"},
        {"spawnRadius", "minecraft:respawn_radius"},
        {"doFireTick", "minecraft:fire_spread_radius_around_player"},
        {"doLimitedCrafting", "minecraft:limited_crafting"}
    }};
    const auto alias = std::ranges::find(aliases, key, &decltype(aliases)::value_type::first);
    if (alias != aliases.end()) {
        if (const auto value = rules.child(alias->second)) {
            if (key == "doFireTick" && value->type() == Type::integer) return value->asInt() != 0;
            if (boolean && value->type() == Type::byte) return value->asByte() == 1;
            if (!boolean && value->type() == Type::integer) return value->asInt();
        }
    }
    if (key == "doFireTick") return 1;
    const auto original = rules.child(key);
    return original ? integerFrom(*original, boolean) : std::nullopt;
}

void applyRules(Compound& output, Tag rules, Tag input, std::optional<Tag> gameRules) {
    field(rules, "rules", Type::list).forEachListEntry(Type::compound, [&](Tag rule) {
        const auto source = field(rule, "source", Type::string).asString();
        const auto target = field(rule, "target", Type::string).asString();
        const auto mode = field(rule, "mode", Type::byte).asByte();
        const auto existing = findField(output, target);
        if (existing == output.end()) return;
        constexpr std::string_view gameRulePrefix = "GameRules.";
        if (gameRules && source.starts_with(gameRulePrefix)) {
            if (const auto value = modernGameRule(*gameRules, source.substr(gameRulePrefix.size()), mode == 1)) {
                existing->second = integer(existing->second.type, *value);
            }
            return;
        }
        const auto data = lookup(input, source);
        if (!data) return;

        if (mode == 3) {
            if (data->type() == Type::string) existing->second = string(data->asString());
        } else if (auto parsed = integerFrom(*data, mode == 1)) {
            const auto targetType = existing->second.type;
            if (data->type() == Type::string && mode == 2) {
                if (targetType == Type::integer && (*parsed < INT32_MIN || *parsed > INT32_MAX)) return;
                if (targetType == Type::byte && (*parsed < INT8_MIN || *parsed > INT8_MAX)) return;
            }
            existing->second = integer(targetType, *parsed);
        }
    });
}

enum class Generator { normal, flat, voidWorld };

Generator flatGeneratorType(std::optional<Tag> layers) {
    if (!layers) return Generator::flat;
    if (layers->type() != Type::list) return Generator::voidWorld;
    constexpr std::array<std::string_view, 3> flatLayers{
        "minecraft:bedrock", "minecraft:dirt", "minecraft:grass_block"};
    bool standard = layers->listSize(Type::compound) == flatLayers.size();
    std::size_t index = 0;
    layers->forEachListEntry(Type::compound, [&](Tag layer) {
        const auto block = layer.child("block", Type::string);
        if (!block || index >= flatLayers.size() || block->asString() != flatLayers[index]) standard = false;
        ++index;
    });
    return standard ? Generator::flat : Generator::voidWorld;
}

Generator generatorType(Tag settings) {
    const auto dimensions = settings.child("dimensions", Type::compound);
    if (!dimensions) return Generator::normal;
    const auto overworld = dimensions->child("minecraft:overworld", Type::compound);
    if (!overworld) return Generator::voidWorld;

    const auto generator = overworld->child("generator", Type::compound);
    const auto name = generator ? generator->child("type", Type::string) : std::nullopt;
    if (!name || name->asString() == "minecraft:noise") return Generator::normal;
    if (name->asString() != "minecraft:flat") return Generator::voidWorld;
    return flatGeneratorType(lookup(*generator, "settings.layers"));
}

Generator legacyGeneratorType(Tag input, std::int32_t version) {
    const auto name = input.child("generatorName", Type::string);
    if (!name || (version < 1519 && name->asString() == "default")) return Generator::normal;
    // The Java reader marks these generators custom. Bedrock uses a void preset when converting formats.
    if (name->asString() != "flat") return Generator::voidWorld;

    const auto options = input.child("generatorOptions");
    if (!options) return Generator::flat;
    if (options->type() == Type::string) {
        return options->asString().empty() ? Generator::flat : Generator::voidWorld;
    }
    if (options->type() != Type::compound || version < 1519) return Generator::flat;
    return flatGeneratorType(options->child("layers"));
}

std::int32_t bedrockGameMode(std::int32_t mode, std::int32_t protocol) {
    if (mode == 3 || mode == 4 || mode == 6) return protocol >= 503 && protocol < 560 ? 6 : 2;
    return mode;
}

void applyWorldSettings(Compound& output, Tag input, Tag rules, ConversionVersions versions,
                        std::optional<Tag> settings) {
    const auto javaVersion = versions.java;
    if (auto seed = input.child("RandomSeed", Type::longInteger)) {
        put(output, "RandomSeed", integer(Type::longInteger, seed->asInteger()));
    } else if (settings) {
        if (auto seed = settings->child("seed", Type::longInteger)) {
            put(output, "RandomSeed", integer(Type::longInteger, seed->asInteger()));
        }
    }

    if (settings || javaVersion < 2566) {
        const auto generator = settings ? generatorType(*settings) : legacyGeneratorType(input, javaVersion);
        put(output, "Generator", integer(Type::integer, generator == Generator::normal ? 1 : 2));
        if (generator == Generator::voidWorld) {
            const auto name = field(rules, "voidLayers", Type::string).asString();
            output.emplace(std::next(findField(output, "Generator")), "FlatWorldLayers", string(name));
        }
        const auto bonus = settings ? settings->child("bonus_chest", Type::byte) : std::nullopt;
        put(output, "bonusChestEnabled", integer(Type::byte, bonus && bonus->asByte() == 1));
    }

    const auto spawnPosition = javaVersion >= 4554 ? lookup(input, "spawn.pos") : std::nullopt;
    if (spawnPosition) {
        put(output, "SpawnX", integer(Type::integer, spawnPosition->intAt(0)));
        const auto y = spawnPosition->intAt(1);
        put(output, "SpawnY", integer(Type::integer, y == -1 ? 32767 : y));
        put(output, "SpawnZ", integer(Type::integer, spawnPosition->intAt(2)));
    } else if (const auto spawn = input.child("SpawnY", Type::integer); spawn && spawn->asInt() == -1) {
        put(output, "SpawnY", integer(Type::integer, 32767));
    }
    if (javaVersion >= 4786) {
        if (const auto difficulty = lookup(input, "difficulty_settings.difficulty")) {
            const auto name = difficulty->asString();
            const auto value = name == "peaceful" ? 0 : name == "easy" ? 1 : name == "hard" ? 3 : 2;
            put(output, "Difficulty", integer(Type::integer, value));
        }
        if (const auto hardcore = lookup(input, "difficulty_settings.hardcore")) {
            auto field = findField(output, "IsHardcore");
            if (field != output.end()) field->second = integer(field->second.type, hardcore->asByte() != 0);
        }
    }
    if (auto gameType = input.child("GameType", Type::integer)) {
        put(output, "GameType", integer(Type::integer, bedrockGameMode(gameType->asInt(), versions.bedrockProtocol)));
    }
}

Compound copyCompound(Tag input) {
    Compound output;
    input.forEachChild([&](std::string_view name, Tag value) {
        const auto payload = value.payload();
        put(output, name, {value.type(), Bytes(payload.begin(), payload.end())});
    });
    return output;
}

bool hasEnabledPack(Tag input, std::string_view name) {
    auto packs = lookup(input, "DataPacks.Enabled");
    if (!packs || packs->type() != Type::list) return false;
    bool enabled = false;
    packs->forEachListEntry(Type::string, [&](Tag pack) { enabled |= pack.asString() == name; });
    return enabled;
}

std::int64_t worldSettingInteger(std::string_view text) {
    if (text.starts_with('+')) text.remove_prefix(1);
    std::int64_t value;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{} || end != text.data() + text.size()) throw std::runtime_error("Invalid integer world setting");
    return value;
}

bool worldSettingBoolean(std::string_view text) {
    constexpr std::string_view value = "true";
    return std::ranges::equal(text, value, {}, [](char c) {
        return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c;
    });
}

void applyPlayerPermissions(Compound& output, Tag defaults, std::int64_t value) {
    const auto level = std::clamp<std::int64_t>(value, 0, 2);
    const auto apply = [&](Compound& target) {
        put(target, "playerPermissionsLevel", integer(Type::integer, level));
        put(target, "permissionsLevel", integer(Type::integer, level == 2 ? 2 : 0));
    };
    if (const auto abilities = defaults.child("abilities", Type::compound)) {
        auto target = copyCompound(*abilities);
        apply(target);
        for (const auto name : {"attackmobs", "attackplayers", "build", "doorsandswitches", "mine", "opencontainers"}) {
            put(target, name, integer(Type::byte, level >= 1));
        }
        for (const auto name : {"op", "teleport"}) {
            put(target, name, integer(Type::byte, level == 2));
        }
        put(output, "abilities", Value{Type::compound, compoundBytes(target)});
    } else {
        apply(output);
    }
}

void applyWorldOverrides(Compound& output, Tag rules, Tag defaults, const ConversionOptions& options,
                         ConversionVersions versions, bool& cavesAndCliffs) {
    if (options.worldSettings.empty()) return;
    const auto fields = rules.child("worldSettings", Type::compound);
    if (!fields) throw std::runtime_error("Conversion profile has no world settings");

    for (const auto& [key, setting] : options.worldSettings) {
        const auto entry = fields->child(key, Type::compound);
        if (!entry && key != "GeneratorType" && key != "RandomSeed" && key != "FlatWorldVersion" &&
            key != "CavesAndCliffs" && key != "playerPermissionsLevel") {
            continue;
        }
        if (!setting) throw std::runtime_error("Invalid value for world setting " + key);
        if (key == "GeneratorType") {
            const bool normal = *setting == "NORMAL";
            const bool flat = *setting == "FLAT";
            if (!normal && !flat && *setting != "VOID" && *setting != "CUSTOM") {
                throw std::runtime_error("Invalid generator world setting");
            }
            put(output, "Generator", integer(Type::integer, normal ? 1 : 2));
            const auto layers = findField(output, "FlatWorldLayers");
            if (normal || flat) {
                if (layers != output.end()) output.erase(layers);
            } else if (layers == output.end()) {
                const auto data = field(rules, "voidLayers", Type::string).asString();
                output.emplace(std::next(findField(output, "Generator")), "FlatWorldLayers", string(data));
            }
        } else if (key == "RandomSeed") {
            put(output, key, integer(Type::longInteger, worldSettingInteger(*setting)));
        } else if (key == "FlatWorldVersion") {
            const auto value = worldSettingInteger(*setting);
            if (value < INT32_MIN || value > INT32_MAX) throw std::runtime_error("Invalid world version setting");
            put(output, "WorldVersion", integer(Type::integer, value));
        } else if (key == "CavesAndCliffs") {
            cavesAndCliffs = worldSettingBoolean(*setting);
        } else if (key == "playerPermissionsLevel") {
            const auto value = worldSettingInteger(*setting);
            if (value < INT32_MIN || value > INT32_MAX) throw std::runtime_error("Invalid permissions setting");
            applyPlayerPermissions(output, defaults, value);
        } else {
            const auto target = field(*entry, "target", Type::string).asString();
            const auto dest = findField(output, target);
            if (dest == output.end()) throw std::runtime_error("Missing field for world setting " + key);
            const auto type = dest->second.type;
            if (type == Type::string) {
                dest->second = string(*setting);
            } else if (type == Type::floatNumber) {
                char* end;
                const auto value = std::strtof(setting->c_str(), &end);
                if (end == setting->c_str() || end != setting->c_str() + setting->size() || !std::isfinite(value)) {
                    throw std::runtime_error("Invalid decimal world setting " + key);
                }
                dest->second = floating(value);
            } else if (field(*entry, "boolean", Type::byte).asByte() == 1) {
                dest->second = integer(type, worldSettingBoolean(*setting));
            } else {
                const auto value = worldSettingInteger(*setting);
                if ((type == Type::byte && (value < INT8_MIN || value > UINT8_MAX)) ||
                    (type == Type::integer && (value < INT32_MIN || value > INT32_MAX))) {
                    throw std::runtime_error("Invalid value for world setting " + key);
                }
                if (key == "SpawnY" && value == -1) {
                    dest->second = integer(type, 32767);
                } else if (key == "GameType") {
                    dest->second = integer(type, bedrockGameMode(static_cast<std::int32_t>(value), versions.bedrockProtocol));
                } else {
                    dest->second = integer(type, value);
                }
            }
        }
    }
}

void applyExperiments(Compound& output, Tag rules, Tag input, const ConversionOptions& options,
                      ConversionVersions versions, bool cavesAndCliffs) {
    const auto experiments = rules.child("experiments", Type::list);
    if (!experiments) {
        // Earlier manifests describe the two experiments handled by those converters.
        const bool legacyCaves = cavesAndCliffs && versions.bedrockProtocol >= 440 && versions.bedrockProtocol < 475;
        constexpr std::array<std::string_view, 8> newerSettings{
            "R20Support", "R21Support", "WinterDrop2024", "SummerDrop2025",
            "AutumnDrop2025", "SummerDrop2026", "AutumnDrop2026", "WinterDrop2026"
        };
        for (const auto name : newerSettings) {
            if (options.worldSettings.contains(std::string(name))) {
                throw std::runtime_error("Conversion profile has no world experiment settings");
            }
        }
        const bool legacyR21 = versions.java >= 3953 ||
            (versions.java >= 3698 && hasEnabledPack(input, "update_1_21"));
        if (!legacyCaves && !legacyR21) return;
        const auto key = legacyCaves ? "cavesExperiments" : "r21Experiments";
        const auto experiment = rules.child(key, Type::compound);
        if (!experiment) return;
        const auto before = field(rules, std::string(key) + "Before", Type::string).asString();
        output.emplace(findField(output, before), "experiments",
                       Value{Type::compound, Bytes(experiment->payload().begin(), experiment->payload().end())});
        return;
    }

    Compound flags;
    std::string_view before;
    experiments->forEachListEntry(Type::compound, [&](Tag rule) {
        const auto name = field(rule, "name", Type::string).asString();
        const auto pack = rule.child("dataPack", Type::string);
        bool enabled = (name == "CavesAndCliffs" && cavesAndCliffs) ||
            field(rule, "default", Type::byte).asByte() == 1 || (pack && hasEnabledPack(input, pack->asString()));
        if (const auto override = options.worldSettings.find(std::string(name)); override != options.worldSettings.end()) {
            if (!override->second) throw std::runtime_error("Invalid value for experiment " + std::string(name));
            enabled = worldSettingBoolean(*override->second);
        }
        if (!enabled) return;
        if (flags.empty()) before = field(rule, "before", Type::string).asString();
        field(rule, "values", Type::compound).forEachChild([&](std::string_view key, Tag value) {
            const auto payload = value.payload();
            put(flags, key, {value.type(), Bytes(payload.begin(), payload.end())});
        });
    });
    if (!flags.empty()) {
        output.emplace(findField(output, before), "experiments", Value{Type::compound, compoundBytes(flags)});
    }
}

Value convertVector(Tag player, std::string_view name, Type element, std::size_t size, float yOffset = 0) {
    std::array<float, 3> values{};
    if (const auto source = player.child(name, Type::list)) {
        if (source->listSize(element) != size) throw std::runtime_error("Invalid Java player vector");
        std::size_t i = 0;
        source->forEachListEntry(element, [&](Tag value) { values[i++] = static_cast<float>(value.asReal()); });
    }
    values[1] += yOffset;
    Bytes payload;
    for (std::size_t i = 0; i < size; ++i) little(payload, std::bit_cast<std::uint32_t>(values[i]), 4);
    return list(Type::floatNumber, size, std::move(payload));
}


struct ItemPrototype {
    Tag nbt;
    std::optional<std::size_t> countOffset;
    bool hasSlot;
};

ItemPrototype itemPrototype(Tag tag);
Bytes namedCompound(const Compound& fields);

struct ItemRemapping {
    std::string name;
    std::int16_t data;
    std::optional<Value> block;
    bool placeholder = false;
    Bytes prototypeData;
    std::optional<ItemPrototype> prototype;
};

struct ItemRemappingCache {
    std::map<std::string, std::map<std::int32_t, std::shared_ptr<const ItemRemapping>>, std::less<>> items;
    std::size_t count = 0;
};

struct CustomItemPrototypes {
    std::optional<Tag> blockExample;
    std::map<std::string, std::map<std::int32_t, std::shared_ptr<const Bytes>>, std::less<>> items;
    std::size_t count = 0;
};

using ItemDiagnostics = std::unordered_map<std::string_view, Tag>;

class ItemPropertyTable {
public:
    ItemPropertyTable() = default;

    explicit ItemPropertyTable(Tag table) : present_(true) {
        table.forEachChild([&](std::string_view key, Tag value) { entries_.emplace(key, value); });
    }

    bool present() const { return present_; }
    std::optional<Tag> find(std::string_view key, Type expected) const {
        const auto entry = entries_.find(key);
        if (entry == entries_.end()) return std::nullopt;
        if (entry->second.type() != expected) throw std::runtime_error("Invalid item property rule");
        return entry->second;
    }

private:
    bool present_ = false;
    std::unordered_map<std::string_view, Tag> entries_;
};

struct ItemTrimRules {
    ItemPropertyTable source;
    ItemPropertyTable target;
};

constexpr std::size_t numericPotionVariants = 256;

struct AdventureBlockRules {
    std::optional<Tag> table;
    mutable std::optional<ItemPropertyTable> indexed;

    const ItemPropertyTable& lookup() const {
        if (!table) throw std::runtime_error("Conversion profile has no Adventure inventory block rules");
        if (!indexed) indexed.emplace(*table);
        return *indexed;
    }
};

struct ItemPropertyRules {
    std::vector<Tag> numericPotions;
    std::unordered_map<std::string_view, ItemPropertyTable> potions;
    ItemPropertyTable horns;
    ItemPropertyTable sourcePotions;
    ItemPropertyTable sourceHorns;
    ItemTrimRules trimPatterns;
    ItemTrimRules trimMaterials;
    ItemPropertyTable effectNames;
    ItemPropertyTable effectDiagnostics;
    ItemPropertyTable stews;
    ItemPropertyTable enchantments;
    ItemPropertyTable enchantmentDiagnostics;
    ItemPropertyTable legacyItemIds;
    ItemPropertyTable explorerMaps;
    ItemPropertyTable sherdWarnings;
    AdventureBlockRules adventureBlocks;
    std::optional<Tag> lodestoneCompass;
    bool lodestoneTracking = false;
    std::optional<Tag> spawnEggs;
    mutable std::optional<ItemPropertyTable> indexedSpawnEggs;
    mutable std::optional<std::unordered_set<std::string_view>> namedSpawnEggs;
};

ItemPropertyRules readItemPropertyRules(Tag rules) {
    const auto table = [&](std::string_view key) {
        const auto data = rules.child(key, Type::compound);
        return data ? ItemPropertyTable(*data) : ItemPropertyTable{};
    };
    const auto tracking = rules.child("lodestoneTracking", Type::byte);
    ItemPropertyRules decoded{
        .horns = table("horns"),
        .sourcePotions = table("sourcePotions"),
        .sourceHorns = table("sourceHorns"),
        .trimPatterns = {table("sourceTrimPatterns"), table("trimPatterns")},
        .trimMaterials = {table("sourceTrimMaterials"), table("trimMaterials")},
        .effectNames = table("effectNames"),
        .effectDiagnostics = table("effectDiagnosticNames"),
        .stews = table("stews"),
        .enchantments = table("enchantments"),
        .enchantmentDiagnostics = table("enchantmentDiagnosticNames"),
        .legacyItemIds = table("legacyItemIds"),
        .explorerMaps = table("explorerMaps"),
        .sherdWarnings = table("sherdWarnings"),
        .adventureBlocks = {rules.child("adventureBlocks", Type::compound), {}},
        .lodestoneCompass = rules.child("lodestoneCompass", Type::compound),
        .lodestoneTracking = tracking && tracking->asByte() == 1,
        .spawnEggs = rules.child("spawnEggs", Type::compound),
        .indexedSpawnEggs = {},
        .namedSpawnEggs = {}
    };
    if (const auto numericPotions = rules.child("numericPotions", Type::list)) {
        if (numericPotions->listSize(Type::compound) != numericPotionVariants) {
            throw std::runtime_error("Invalid numeric potion table");
        }
        decoded.numericPotions.reserve(numericPotionVariants);
        numericPotions->forEachListEntry(Type::compound, [&](Tag item) { decoded.numericPotions.push_back(item); });
    }
    if (const auto potions = rules.child("potions", Type::compound)) {
        potions->forEachChild([&](std::string_view item, Tag variants) {
            decoded.potions.try_emplace(item, variants);
        });
    }
    return decoded;
}

struct JavaItemFormat {
    bool components;
    bool flatEnchantments;
    bool legacyIds;
    bool numericPotions;
    std::int32_t bedrockProtocol;
    Tag rules;
    bool convertLootTables;
    bool convertItems;
    bool customIdentifiers;
    bool preserveDiagnostics;
    ConversionDiagnosticSink reportMissing;
    std::shared_ptr<const BlockRemappings> blockRemappings;
    BlockStateRules blockStateRules;
    std::shared_ptr<ItemRemappingCache> itemRemappings;
    std::shared_ptr<CustomItemPrototypes> customItems;
    const ItemPropertyRules& propertyRules;
    const ItemDiagnostics& itemDiagnostics;
    const ConversionDiagnosticSink& inventoryWarnings;
    const DimensionRegistry& dimensions;
};

std::string resourceName(std::string_view name) {
    return name.find(':') == std::string_view::npos ? "minecraft:" + std::string(name) : std::string(name);
}

Value encodeEnchantments(Tag source, const JavaItemFormat& format) {
    const auto& mappings = format.propertyRules.enchantments;
    if (!mappings.present()) throw std::runtime_error("Conversion profile has no enchantment rules");
    // Chunker writes enchantments in enum order and replaces duplicate levels.
    std::map<int, std::pair<int, std::int64_t>> ordered;
    const auto add = [&](std::string_view id, std::int64_t level) {
        const auto qualified = id.starts_with("#") || id.find(':') != id.npos ? std::string{} : resourceName(id);
        const auto key = qualified.empty() ? id : std::string_view(qualified);
        const auto mapping = mappings.find(key, Type::compound);
        if (!mapping) {
            if (format.reportMissing) {
                const auto& names = format.propertyRules.enchantmentDiagnostics;
                if (!names.present()) throw std::runtime_error("Conversion profile has no enchantment diagnostic rules");
                const auto name = names.find(key, Type::string);
                format.reportMissing("ENCHANTMENT", name ? name->asString() :
                    id.starts_with("#") ? std::string(id.substr(1)) : javaStringToUtf8(id));
            }
            return;
        }
        const auto order = field(*mapping, "order", Type::integer).asInt();
        const auto bedrock = field(*mapping, "id", Type::integer).asInt();
        ordered.insert_or_assign(order, std::pair{bedrock, level});
    };
    if (format.components) {
        source.forEachChild([&](std::string_view id, Tag level) {
            add(id, level.type() == Type::integer ? level.asInt() : 1);
        });
    } else {
        source.forEachListEntry(Type::compound, [&](Tag enchantment) {
            const auto level = enchantment.child("lvl", Type::shortInteger);
            if (format.legacyIds) {
                if (const auto legacy = enchantment.child("id", Type::shortInteger); legacy && legacy->asInteger() != -1) {
                    add("#" + std::to_string(legacy->asInteger()), level ? level->asInteger() : 1);
                }
            } else if (const auto id = enchantment.child("id", Type::string)) {
                add(id->asString(), level ? level->asInteger() : 1);
            }
        });
    }

    Bytes payload;
    for (const auto& entry : ordered) {
        const auto& [id, level] = entry.second;
        appendCompound(payload, {{"id", integer(Type::shortInteger, id)}, {"lvl", integer(Type::shortInteger, level)}});
    }
    return list(Type::compound, ordered.size(), std::move(payload));
}


std::optional<Tag> itemPropertyVariant(const ItemPropertyTable* variants, std::string_view input,
                                       const JavaItemFormat& format, const ItemPropertyTable& sourceNames,
                                       std::string_view warningType, std::string_view fallback) {
    const auto qualified = input.find(':') == input.npos ? resourceName(input) : std::string{};
    const auto name = qualified.empty() ? input : std::string_view(qualified);
    if (variants) {
        if (const auto output = variants->find(name, Type::compound)) return output;
    }
    if (!sourceNames.present() && format.preserveDiagnostics) {
        throw std::runtime_error("Conversion profile has no source item property rules");
    }
    if (sourceNames.find(name, Type::byte)) return std::nullopt;
    if (format.inventoryWarnings) format.inventoryWarnings(warningType, javaStringToUtf8(input));
    return variants ? variants->find(fallback, Type::compound) : std::nullopt;
}

struct ItemTrim {
    std::optional<Value> encoded;
    std::string_view missingType;
    std::string_view missingValue;
};

std::unique_ptr<ItemTrim> readTrim(Tag source, const JavaItemFormat& format) {
    const auto read = [&](std::string_view key, std::string_view category, const ItemTrimRules& rules)
            -> std::pair<std::optional<Tag>, std::optional<Tag>> {
        const auto input = source.child(key, Type::string);
        if (!input) return {};
        const auto raw = input->asString();
        const auto qualified = raw.find(':') == raw.npos ? resourceName(raw) : std::string{};
        const auto name = qualified.empty() ? raw : std::string_view(qualified);
        if (const auto mapped = rules.target.find(name, Type::string)) return {input, mapped};
        if (const auto diagnostic = rules.source.find(name, Type::string)) return {diagnostic, {}};
        if (!rules.source.present() && format.preserveDiagnostics) {
            throw std::runtime_error("Conversion profile has no source trim rules");
        }
        if (format.inventoryWarnings) format.inventoryWarnings(category, javaStringToUtf8(input->asString()));
        return {};
    };

    const auto [pattern, bedrockPattern] = read("pattern", "TRIM_PATTERN", format.propertyRules.trimPatterns);
    if (!pattern) return nullptr;
    const auto [material, bedrockMaterial] = read("material", "TRIM_MATERIAL", format.propertyRules.trimMaterials);
    // The Bedrock 1.12 item resolver does not write trim properties.
    if (!material || format.bedrockProtocol == 361) return nullptr;
    if (!bedrockPattern) return std::make_unique<ItemTrim>(ItemTrim{{}, "TRIM_PATTERN", pattern->asString()});
    if (!bedrockMaterial) return std::make_unique<ItemTrim>(ItemTrim{{}, "TRIM_MATERIAL", material->asString()});
    auto data = compoundBytes({{"Material", string(bedrockMaterial->asString())},
                               {"Pattern", string(bedrockPattern->asString())}});
    return std::make_unique<ItemTrim>(ItemTrim{Value{Type::compound, std::move(data)}, {}, {}});
}

constexpr std::array<std::string_view, 16> dyeColors{
    "white", "orange", "magenta", "light_blue", "yellow", "lime", "pink", "gray",
    "light_gray", "cyan", "purple", "blue", "brown", "green", "red", "black"
};

int dyeColor(std::string_view name) {
    const auto color = std::ranges::find(dyeColors, name);
    return color == dyeColors.end() ? -1 : static_cast<int>(color - dyeColors.begin());
}

struct BannerPatterns {
    Bytes payload;
    std::size_t count = 0;
    bool recognized = false;
};

std::optional<Tag> bannerTilePatterns(Tag tile) {
    auto patterns = tile.child("patterns");
    if (!patterns || (patterns->type() == Type::longArray && patterns->longArraySize() == 0)) {
        patterns = tile.child("Patterns");
    }
    return patterns;
}

void appendBannerPatterns(BannerPatterns& result, std::optional<Tag> patterns, Tag rules, bool components) {
    if (!patterns || (patterns->type() == Type::longArray && patterns->longArraySize() == 0)) return;
    const auto identifiers = field(rules, "bannerPatterns", Type::compound);
    const auto shortNames = field(rules, "bannerShortNames", Type::compound);
    patterns->forEachListEntry(Type::compound, [&](Tag pattern) {
        const auto legacyColor = components ? std::nullopt : pattern.child("Color", Type::integer);
        const auto modernColor = legacyColor ? std::nullopt : pattern.child("color", Type::string);
        const int color = legacyColor ? legacyColor->asInt() : modernColor ? dyeColor(modernColor->asString()) : -1;
        if (color < 0 || color >= static_cast<int>(dyeColors.size())) return;
        const auto shortName = components ? std::nullopt : pattern.child("Pattern", Type::string);
        const auto name = shortName ? shortName : pattern.child("pattern", Type::string);
        if (!name) return;
        const auto mapped = (shortName ? shortNames : identifiers).child(name->asString(), Type::string);
        if (!mapped) return;
        result.recognized = true;
        if (mapped->asString().empty()) return;
        appendCompound(result.payload, {{"Color", integer(Type::integer, 15 - color)}, {"Pattern", string(mapped->asString())}});
        ++result.count;
    });
}

void addBannerDecoration(Compound& output, int base, Value patterns) {
    if (base >= 0 && base < static_cast<int>(dyeColors.size())) put(output, "Base", integer(Type::integer, 15 - base));
    put(output, "Patterns", std::move(patterns));
}

struct ItemBanner {
    int base;
    Value patterns;
};

struct ItemDisplay {
    Value value;
    std::optional<std::uint32_t> color;
};

struct ItemBook {
    Compound fields;
    std::size_t pageCount = 0;
};

std::unique_ptr<ItemBook> readItemBook(Tag book, bool writable, bool components) {
    const auto titleGroup = components ? book.child("title", Type::compound) : std::optional{book};
    const auto title = titleGroup ? titleGroup->child(components ? "raw" : "title", Type::string) : std::nullopt;
    const auto author = book.child("author", Type::string);
    auto pages = book.child("pages");
    if (pages && pages->type() == Type::longArray && pages->longArraySize() == 0) pages.reset();
    if (!title && !author && !pages) return nullptr;

    auto result = std::make_unique<ItemBook>();
    if (title) result->fields.emplace_back("title", string(javaStringToUtf8(title->asString())));
    if (author) result->fields.emplace_back("author", string(javaStringToUtf8(author->asString())));
    if (pages) {
        Bytes entries;
        const auto elementType = components ? Type::compound : Type::string;
        pages->forEachListEntry(elementType, [&](Tag page) {
            const auto raw = components ? page.child("raw") : std::optional{page};
            std::string contents;
            if (raw && (!writable || raw->type() == Type::string)) {
                contents = writable ? javaStringToUtf8(raw->asString()) : javaLegacyText(*raw);
            }
            appendCompound(entries, {{"photoname", string("")}, {"text", string(contents)}});
            ++result->pageCount;
        });
        result->fields.emplace_back("pages", list(Type::compound, result->pageCount, std::move(entries)));
    }
    return result;
}

std::unique_ptr<ItemDisplay> readItemDisplay(Tag properties, bool components) {
    std::optional<Tag> name, lore, color;
    if (components) {
        name = properties.child("minecraft:custom_name");
        lore = properties.child("minecraft:lore");
        color = properties.child("minecraft:dyed_color");
        if (color && color->type() == Type::compound) color = color->child("rgb", Type::integer);
    } else if (const auto display = properties.child("display", Type::compound)) {
        name = display->child("Name", Type::string);
        lore = display->child("Lore");
        color = display->child("color", Type::integer);
    }
    if (lore && lore->type() != Type::list) lore.reset();
    if (color && color->type() != Type::integer) color.reset();
    if (!name && !lore && !color) return nullptr;

    Compound display;
    if (name) display.emplace_back("Name", string(javaLegacyText(*name)));
    if (lore) {
        Bytes entries;
        std::size_t count = 0;
        const auto elementType = components ? lore->listElementType() : Type::string;
        lore->forEachListEntry(elementType, [&](Tag line) {
            text(entries, javaLegacyText(line));
            ++count;
        });
        display.emplace_back("Lore", list(Type::string, count, std::move(entries)));
    }
    const auto argb = color ? std::optional{0xff000000U | (static_cast<std::uint32_t>(color->asInt()) & 0x00ffffffU)}
                            : std::nullopt;
    return std::make_unique<ItemDisplay>(ItemDisplay{{Type::compound, compoundBytes(display)}, argb});
}

std::unique_ptr<ItemBanner> readItemBanner(Tag properties, const JavaItemFormat& format) {
    const auto tile = properties.child(format.components ? "minecraft:block_entity_data" : "BlockEntityTag", Type::compound);
    const auto componentBase = format.components ? properties.child("minecraft:base_color", Type::string) : std::nullopt;
    const auto componentPatterns = format.components ? properties.child("minecraft:banner_patterns") : std::nullopt;
    if (!tile && !componentBase && !componentPatterns) return nullptr;
    if (!format.rules.child("bannerItemPatterns", Type::byte)) {
        throw std::runtime_error("Regenerate the Bedrock world rules to convert banner items");
    }
    BannerPatterns patterns;
    if (tile) appendBannerPatterns(patterns, bannerTilePatterns(*tile), format.rules, false);
    const auto legacyBase = !format.components && tile ? tile->child("Base", Type::integer) : std::nullopt;
    const int base = componentBase ? dyeColor(componentBase->asString()) : legacyBase ? legacyBase->asInt() : -1;
    appendBannerPatterns(patterns, componentPatterns, format.rules, true);
    if (!tile && base < 0 && !patterns.recognized) return nullptr;
    return std::make_unique<ItemBanner>(ItemBanner{base, list(Type::compound, patterns.count, std::move(patterns.payload))});
}

template<class Accept>
void readStewEffects(Tag effects, const JavaItemFormat& format, Accept&& accept) {
    if (effects.type() == Type::longArray && effects.longArraySize() == 0) return;
    const auto& names = format.propertyRules.effectNames;
    if (!names.present()) throw std::runtime_error("Conversion profile has no source effect rules");
    effects.forEachListEntry(Type::compound, [&](Tag effect) {
        const auto id = effect.child("id", Type::string);
        if (!id) {
            if (format.preserveDiagnostics) throw std::runtime_error("Missing native effect diagnostics");
            return;
        }
        auto name = resourceName(id->asString());
        if (!names.find(name, Type::integer)) {
            if (format.inventoryWarnings) format.inventoryWarnings("EFFECT", javaStringToUtf8(id->asString()));
            return;
        }
        if (name == "minecraft:empty") return;
        const auto duration = effect.child("duration", Type::integer);
        accept(std::move(name), duration ? duration->asInt() : 160);
    });
}

std::optional<Tag> stewPrototype(Tag effects, const JavaItemFormat& format) {
    std::string firstEffect;
    std::int32_t duration = 160;
    bool multiple = false;
    readStewEffects(effects, format, [&](std::string name, std::int32_t ticks) {
        if (firstEffect.empty()) firstEffect = std::move(name);
        else if (firstEffect != name) multiple = true;
        duration = ticks;
    });
    if (multiple || firstEffect.empty()) return std::nullopt;
    const auto& stews = format.propertyRules.stews;
    if (!stews.present()) throw std::runtime_error("Conversion profile has no stew rules");
    return stews.find(firstEffect + "/" + std::to_string(duration), Type::compound);
}

std::string diagnosticStew(Tag effects, const JavaItemFormat& format) {
    const auto& diagnostics = format.propertyRules.effectDiagnostics;
    if (!diagnostics.present()) throw std::runtime_error("Conversion profile has no effect diagnostic rules");
    std::map<int, std::pair<std::string_view, std::int32_t>> ordered;
    readStewEffects(effects, format, [&](const std::string& id, std::int32_t duration) {
        const auto model = diagnostics.find(id, Type::compound);
        if (!model) throw std::runtime_error("Missing effect diagnostic name");
        const auto order = field(*model, "order", Type::integer).asInt();
        ordered.insert_or_assign(order, std::pair{field(*model, "name", Type::string).asString(), duration});
    });
    std::string result = "ChunkerStewEffect{effects={";
    bool first = true;
    for (const auto& entry : ordered) {
        if (!std::exchange(first, false)) result += ", ";
        result += entry.second.first;
        result += '=';
        result += std::to_string(entry.second.second);
    }
    result += "}}";
    return result;
}

std::optional<std::string> bedrockEntityName(const JavaItemFormat& format, std::optional<Tag> entityId,
                                             const ConversionDiagnosticSink& reportMissing = {}) {
    if (!entityId) return std::nullopt;
    auto sourceName = javaStringToUtf8(entityId->asString());
    if (sourceName.find(':') != std::string::npos && !sourceName.starts_with("minecraft:") &&
        format.customIdentifiers && field(format.rules, "customEntityNames", Type::byte).asByte() == 1) {
        return sourceName;
    }

    const auto names = field(format.rules, "entityNames", Type::compound);
    const auto qualified = resourceName(sourceName);
    auto mapped = names.child(sourceName, Type::string);
    if (!mapped && qualified != sourceName) mapped = names.child(qualified, Type::string);
    if (mapped) return std::string(mapped->asString());
    if (reportMissing) {
        const auto diagnostics = format.rules.child("entityDiagnosticNames", Type::compound);
        if (!diagnostics) throw std::runtime_error("Missing native entity type diagnostics");
        auto name = diagnostics->child(sourceName, Type::string);
        if (!name && qualified != sourceName) name = diagnostics->child(qualified, Type::string);
        reportMissing("ENTITY_TYPE", name ? name->asString() : std::string_view(sourceName));
    }
    return std::nullopt;
}

int fireworkColorDistance(std::uint32_t color, std::uint32_t candidate) {
    int total = 0;
    for (const unsigned shift : {0, 8, 16}) {
        const int difference = static_cast<int>((color >> shift) & 255) - static_cast<int>((candidate >> shift) & 255);
        total += difference * difference;
    }
    return total;
}

Value fireworkColors(std::optional<Tag> colors, Tag rules, bool defaultBlack) {
    Bytes result;
    if (colors) {
        const auto paletteTag = field(rules, "fireworkColors", Type::intArray);
        std::array<std::uint32_t, 32> palette{};
        for (std::size_t i = 0; i < palette.size(); ++i) palette[i] = static_cast<std::uint32_t>(paletteTag.intAt(i));
        const auto appendColor = [&](std::int32_t value) {
            std::size_t nearest = 0;
            int distance = std::numeric_limits<int>::max();
            for (std::size_t i = 0; i < palette.size(); ++i) {
                const int candidate = fireworkColorDistance(static_cast<std::uint32_t>(value), palette[i]);
                if (candidate < distance) {
                    nearest = i / 2;
                    distance = candidate;
                }
            }
            result.push_back(static_cast<std::uint8_t>(15 - nearest));
        };
        if (colors->type() == Type::intArray) {
            for (std::size_t i = 0; i < colors->payload().size() / 4 - 1; ++i) appendColor(colors->intAt(i));
        } else if (colors->type() == Type::list) {
            colors->forEachListEntry(Type::integer, [&](Tag color) { appendColor(color.asInt()); });
        }
    }
    if (result.empty() && defaultBlack) result.push_back(0);
    Bytes payload;
    little(payload, result.size(), 4);
    payload.insert(payload.end(), result.begin(), result.end());
    return {Type::byteArray, std::move(payload)};
}

Compound fireworkExplosion(Tag tag, const JavaItemFormat& format) {
    const bool modern = format.components;
    std::int8_t shape = 0;
    if (modern) {
        if (const auto name = tag.child("shape", Type::string)) {
            const auto mapped = field(format.rules, "fireworkShapes", Type::compound).child(name->asString(), Type::byte);
            if (mapped) shape = mapped->asByte();
        }
    } else if (const auto id = tag.child("Type", Type::byte)) {
        const auto value = id->asByte();
        if (value >= 0 && value <= 4) shape = value;
    }
    const auto trail = tag.child(modern ? "has_trail" : "Trail", Type::byte);
    const auto twinkle = tag.child(modern ? "has_twinkle" : "Flicker", Type::byte);
    return {
        {"FireworkType", integer(Type::byte, shape)},
        {"FireworkColor", fireworkColors(tag.child(modern ? "colors" : "Colors"), format.rules, true)},
        {"FireworkFade", fireworkColors(tag.child(modern ? "fade_colors" : "FadeColors"), format.rules, false)},
        {"FireworkTrail", integer(Type::byte, trail && trail->asByte() == 1)},
        {"FireworkFlicker", integer(Type::byte, twinkle && twinkle->asByte() == 1)}
    };
}

std::optional<Value> fireworkRocket(Tag tag, const JavaItemFormat& format) {
    const auto flight = tag.child(format.components ? "flight_duration" : "Flight", Type::byte);
    const int duration = flight ? flight->asByte() : 1;
    const auto explosions = tag.child(format.components ? "explosions" : "Explosions");
    Bytes payload;
    std::size_t count = 0;
    if (explosions && !(explosions->type() == Type::longArray && explosions->longArraySize() == 0)) {
        explosions->forEachListEntry(Type::compound, [&](Tag explosion) {
            appendCompound(payload, fireworkExplosion(explosion, format));
            ++count;
        });
    }
    if (duration == 0 && count == 0) return std::nullopt;
    Compound output{{"Flight", integer(Type::byte, duration)}};
    if (count != 0) output.emplace_back("Explosions", list(Type::compound, count, std::move(payload)));
    return Value{Type::compound, compoundBytes(output)};
}

using PotSherds = std::array<std::string_view, 4>;
constexpr PotSherds plainSherds{"minecraft:brick", "minecraft:brick", "minecraft:brick", "minecraft:brick"};

std::size_t applySherds(std::optional<Tag> source, PotSherds& sherds) {
    std::size_t count = 0;
    if (!source || (source->type() == Type::longArray && source->longArraySize() == 0)) return count;
    if (source->type() == Type::compound) {
        constexpr std::array sides{"back", "left", "right", "front"};
        for (const auto* side : sides) {
            const auto decoration = source->child(side, Type::compound);
            const auto id = decoration ? decoration->child("id", Type::string) : std::nullopt;
            sherds[count++] = id ? id->asString() : "minecraft:brick";
        }
    } else {
        source->forEachListEntry(Type::string, [&](Tag sherd) {
            if (count < sherds.size()) sherds[count++] = sherd.asString();
        });
    }
    return count;
}

std::optional<Tag> potTileSherds(Tag tile) {
    const auto sherds = tile.child("sherds");
    return sherds ? sherds : tile.child("shards");
}

struct Item;
struct ItemContainer;
struct ItemBlockContents {
    std::unique_ptr<Item> item;
    std::optional<std::int32_t> page;
};
using ItemBlockData = std::variant<ItemBlockContents, Compound>;

struct ItemPot {
    PotSherds sherds = plainSherds;
    std::unique_ptr<Item> contents;
    bool legacySherds = false;
};

struct LodestonePosition {
    std::uint32_t dimension;
    std::int32_t x, y, z;
    bool tracked;

    auto operator<=>(const LodestonePosition&) const = default;
};

class LodestonePositions {
public:
    std::int32_t getOrCreate(const LodestonePosition& position) {
        if (const auto found = handles_.find(position); found != handles_.end()) return found->second;
        if (handles_.size() == std::numeric_limits<std::int32_t>::max()) {
            throw std::runtime_error("Too many Bedrock lodestone positions");
        }
        const auto id = static_cast<std::int32_t>(handles_.size() + 1);
        handles_.emplace(position, id);
        return id;
    }

    void write(const BedrockRecordSink& sink) const {
        if (handles_.empty()) return;
        const auto hexId = [](std::uint32_t numeric) {
            constexpr std::string_view hex = "0123456789abcdef";
            std::string id = "0x00000000";
            for (std::size_t i = id.size(); i > 2; --i) {
                id[i - 1] = hex[numeric & 0xFu];
                numeric >>= 4;
            }
            return id;
        };
        const auto record = [&](std::string_view key, const Compound& fields) {
            sink({reinterpret_cast<const std::uint8_t*>(key.data()), key.size()}, namedCompound(fields));
        };
        for (const auto& [position, handle] : handles_) {
            const auto id = hexId(static_cast<std::uint32_t>(handle));
            Bytes coordinates;
            for (const auto coordinate : {position.x, position.y, position.z}) {
                little(coordinates, static_cast<std::uint32_t>(coordinate), 4);
            }
            record("PosTrackDB-" + id, {{"dim", integer(Type::integer, position.dimension)},
                    {"id", string(id)}, {"pos", list(Type::integer, 3, std::move(coordinates))},
                    {"status", integer(Type::byte, position.tracked ? 0 : 1)}, {"version", integer(Type::byte, 1)}});
        }
        record("PositionTrackDB-LastId",
               {{"id", string(hexId(static_cast<std::uint32_t>(handles_.size())))}, {"version", integer(Type::byte, 1)}});
    }

private:
    std::map<LodestonePosition, std::int32_t> handles_;
};

struct ItemAdventure {
    std::optional<Value> place;
    std::optional<Value> destroy;
    std::vector<std::string_view> warnings;
};

struct Item {
    std::string_view name;
    int count = 1;
    std::optional<int> damage{};
    std::optional<std::int32_t> map{};
    std::optional<int> repairCost{};
    std::optional<Value> enchantments{};
    std::unique_ptr<ItemTrim> trim{};
    std::unique_ptr<ItemAdventure> adventure{};
    std::unique_ptr<LodestonePosition> lodestone{};
    std::optional<Tag> variant{};
    std::shared_ptr<const Bytes> customPrototype{};
    std::unique_ptr<ItemBanner> banner{};
    std::unique_ptr<ItemDisplay> display{};
    std::unique_ptr<ItemBook> book{};
    std::unique_ptr<ItemPot> pot{};
    std::unique_ptr<ItemBlockData> blockData{};
    std::unique_ptr<ItemContainer> container{};
    std::unique_ptr<std::vector<Item>> bundle{};
    std::unique_ptr<Compound> fireworks{};
    std::unique_ptr<std::string> entityIdentifier{};
    std::optional<int> legacyData{};
    std::optional<std::int16_t> variantDamage{};
    std::shared_ptr<const ItemRemapping> remapping;
    bool preserveDiagnostics = false;
    bool skullBlockEntity = false;
    std::optional<Tag> missingDiagnostic{};
    std::unique_ptr<std::string> missingPropertyDiagnostic{};
};

struct ItemContainer {
    std::map<std::int8_t, Item> items;
    std::optional<std::string> name;
    std::optional<std::string> loot;
    std::optional<std::array<std::int32_t, 4>> campfireTimes;
    std::unique_ptr<Compound> processingFields;
    std::uint8_t positionalSlots = 0;
    bool brewing = false;
    bool writeTag = true;
};

constexpr std::array<std::uint8_t, 5> brewingSlots{1, 2, 3, 0, 4};

std::optional<std::string> bedrockLootTable(std::string_view name, bool randomizable);

void applyRemappedIdentifier(Compound& item, const ItemRemapping& remapping) {
    if (remapping.block) {
        put(item, "Block", *remapping.block);
    } else if (const auto block = findField(item, "Block"); block != item.end()) {
        item.erase(block);
    }
    put(item, "Name", string(remapping.name));
    put(item, "Damage", integer(Type::shortInteger, remapping.data));
}

std::shared_ptr<const ItemRemapping> prepareItemRemapping(ItemRemapping mapping, std::string_view source, Tag rules) {
    auto result = std::make_shared<ItemRemapping>(std::move(mapping));
    const auto item = field(rules, "items", Type::compound)
        .child(result->placeholder ? "minecraft:stick" : source, Type::compound);
    if (item) {
        if (item->payload().size() == 1) {
            const auto diagnostics = rules.child("itemDiagnostics", Type::compound);
            const auto variants = diagnostics ? diagnostics->child(source, Type::compound) : std::nullopt;
            const auto plain = variants ? variants->child("absent", Type::compound) : std::nullopt;
            // An identifier override can replace an unavailable base item, but not a missing spawn-egg entity.
            if (!plain || plain->child("entityType", Type::string)) return result;
        }
        auto fields = copyCompound(*item);
        applyRemappedIdentifier(fields, *result);
        result->prototypeData = namedCompound(fields);
        result->prototype = itemPrototype(Tag::root(result->prototypeData, std::endian::little));
    }
    return result;
}

std::shared_ptr<const ItemRemapping> remapInventoryBlock(std::string_view source, const RemappedBlock& target,
                                                        const JavaItemFormat& format) {
    const auto prototype = field(format.rules, "items", Type::compound).child(source, Type::compound);
    if (!prototype || !prototype->child("Name", Type::string)) {
        throw std::runtime_error("Native source prototype for a remapped inventory block is unavailable");
    }
    const auto block = prototype->child("Block", Type::compound);
    // When the writer has a direct item identifier, it never consults the preserved block identifier.
    if (!block) return {};
    const auto sources = format.rules.child("itemBlockSources", Type::compound);
    const auto canonical = sources ? sources->child(source, Type::compound) : std::nullopt;
    if (!canonical || !format.blockStateRules) {
        throw std::runtime_error("Conversion profile has no state rules for remapped inventory blocks");
    }

    const auto version = block->child("version", Type::integer);
    const auto resolved = format.blockStateRules().resolve(target, readBlockStates(*canonical));
    auto encoded = encodeVanillaBlockRemapping(target, resolved, version ? std::optional(version->asInt()) : std::nullopt,
                                              format.bedrockProtocol < modernBedrockBlockProtocol);
    const auto data = Tag::root(encoded.document, std::endian::little).payload();
    const auto names = format.rules.child("itemBlockNames", Type::compound);
    const auto alias = names ? names->child(target.name, Type::string) : std::nullopt;
    return prepareItemRemapping({alias ? std::string(alias->asString()) : target.name, 0,
                                 Value{Type::compound, Bytes(data.begin(), data.end())}}, source, format.rules);
}

template<class T>
const T* inventoryState(const BlockStates& states, const char16_t* name) {
    const auto found = states.find(name);
    return found == states.end() ? nullptr : std::get_if<T>(&found->second);
}

std::int32_t remappedInventoryDamage(const RemappedBlock& mapped, const JavaItemFormat& format) {
    // Preserved states overwrite the defaults produced by the Bedrock item resolver.
    if (const auto data = mapped.states.find(u"data"); data != mapped.states.end()) {
        const auto* value = std::get_if<std::int32_t>(&data->second);
        return value ? *value : 0;
    }

    // The pinned Bedrock item resolver accepts block-state aliases for beds and skulls.
    if (mapped.name == "minecraft:bed") {
        const auto* direction = inventoryState<std::int32_t>(mapped.states, u"direction");
        const auto* head = inventoryState<bool>(mapped.states, u"head_piece_bit");
        const auto* occupied = inventoryState<bool>(mapped.states, u"occupied_bit");
        if (direction && *direction >= 0 && *direction < 4 && head && occupied) {
            const auto color = *direction + (*head ? 8 : 0) + (*occupied ? 4 : 0);
            return color == 10 ? 9 : color; // Chunker maps both aliases to cyan.
        }
    } else if (mapped.name == "minecraft:skull" && format.bedrockProtocol < 748) {
        const auto* direction = inventoryState<std::int32_t>(mapped.states, u"facing_direction");
        const auto* noDrop = inventoryState<bool>(mapped.states, u"no_drop_bit");
        if (direction && *direction >= 0 && *direction <= 6 && noDrop && !*noDrop) return *direction;
    }

    const auto targets = format.rules.child("itemBlockTargets", Type::compound);
    const auto fallback = targets ? targets->child(mapped.name, Type::integer) : std::nullopt;
    return fallback ? fallback->asInt() : 0;
}

std::shared_ptr<const ItemRemapping> resolveItemRemapping(std::string_view name, std::int32_t data,
                                                           const JavaItemFormat& format) {
    const auto sources = format.rules.child("itemSources", Type::compound);
    const auto simple = format.rules.child("simpleItems", Type::compound);
    const auto kind = sources ? sources->child(name, Type::byte) : std::nullopt;
    auto route = kind ? kind->asByte() : (!sources && simple && simple->child(name) ? 1 : 0);
    std::string variant;
    if (format.legacyIds) {
        const auto legacy = format.rules.child("legacyItemSources", Type::compound);
        if (!legacy) throw std::runtime_error("Conversion profile has no source routes for legacy Java items");
        if (route == 3) {
            const auto routes = legacy->child(name, Type::compound);
            if (routes) {
                auto entry = routes->child(std::to_string(data), Type::byte);
                if (!entry) entry = routes->child("default", Type::byte);
                // In the pinned rules, older tables used data 0 for the same route as the default.
                if (!entry) entry = routes->child("0", Type::byte);
                if (entry) route = entry->asByte();
            }
        }
        if (data != 0) {
            variant = std::string(name) + "#" + std::to_string(data);
            if (!field(format.rules, "items", Type::compound).child(variant, Type::compound)) variant.clear();
        }
    }
    const std::string_view prototypeName = variant.empty() ? name : std::string_view(variant);
    if (route == 3) throw std::runtime_error("Native remapping for data-sensitive Java item identifiers is unavailable");
    if (auto mapped = remapJavaItem(*format.blockRemappings, name, data, route != 0)) {
        if (!sources && route == 0) throw std::runtime_error("Conversion profile has no source item routes");
        if (!sources) {
            const auto oldTargets = format.rules.child("simpleItemTargets", Type::compound);
            if (!oldTargets || !oldTargets->child(mapped->name)) {
                throw std::runtime_error("Conversion profile has no target item routes");
            }
        }
        const auto outputDamage = remappedInventoryDamage(*mapped, format);
        // A matching explicit rule gives unknown Java items a stick as their property holder.
        return prepareItemRemapping({std::move(mapped->name), static_cast<std::int16_t>(outputDamage),
                                     std::nullopt, route == 0}, prototypeName, format.rules);
    }
    if (route == 0) {
        if (auto mapped = remapJavaLegacyBlock(*format.blockRemappings, name, data)) {
            return remapInventoryBlock(prototypeName, *mapped, format);
        }
    }
    return {};
}

std::int32_t rawJavaItemData(Tag input, bool legacyIds) {
    const auto damage = input.child("Damage");
    return damage && (damage->type() == Type::shortInteger || (!legacyIds && damage->type() == Type::integer))
        ? static_cast<std::int32_t>(damage->asInteger()) : 0;
}

void applyItemRemapping(Item& item, Tag input, const JavaItemFormat& format) {
    if (!hasIdentifierRule(*format.blockRemappings, item.name)) return;
    const auto data = rawJavaItemData(input, format.legacyIds);
    auto& cache = *format.itemRemappings;
    const auto find = [&]() -> std::shared_ptr<const ItemRemapping> {
        if (const auto byName = cache.items.find(item.name); byName != cache.items.end()) {
            if (const auto cached = byName->second.find(data); cached != byName->second.end()) return cached->second;
        }
        auto resolved = resolveItemRemapping(item.name, data, format);
        // Keep memory independent of how many distinct legacy data values a world contains.
        if (cache.count >= 4096) {
            cache.items.clear();
            cache.count = 0;
        }
        cache.items[std::string(item.name)].emplace(data, resolved);
        ++cache.count;
        return resolved;
    };
    item.remapping = find();
    if (item.remapping && item.remapping->placeholder) item.name = "minecraft:stick";
}

struct ItemPrototypes {
    ItemPropertyRules properties;
    mutable LodestonePositions lodestones;
    std::unordered_map<std::string_view, ItemPrototype> encoded;
    ItemDiagnostics diagnostics;
    ConversionDiagnosticSink reportMissing;
};

Value encodeSherds(const PotSherds& sherds, const ItemPrototypes& mappings) {
    Bytes payload;
    for (const auto sherd : sherds) {
        const auto key = resourceName(sherd);
        const auto found = mappings.encoded.find(key);
        const auto name = found != mappings.encoded.end() ? found->second.nbt.child("Name", Type::string) : std::nullopt;
        if (!name && mappings.reportMissing) {
            if (const auto warning = mappings.properties.sherdWarnings.find(key, Type::string)) {
                mappings.reportMissing("ITEM", warning->asString());
            }
        }
        text(payload, name ? name->asString() : "minecraft:air");
    }
    return list(Type::string, sherds.size(), std::move(payload));
}

ItemPrototype itemPrototype(Tag tag) {
    std::optional<std::size_t> countOffset;
    if (const auto count = tag.child("Count", Type::byte)) {
        countOffset = static_cast<std::size_t>(count->payload().data() - tag.payload().data());
    }
    return {tag, countOffset, tag.child("Slot").has_value()};
}

template<class Slots>
Value positionalItems(const Slots& inventory, std::uint8_t slots, const ItemPrototypes& mappings, const MapIndices& maps);

template<class Slots>
void addCampfireItems(Compound& output, const Slots& inventory, const std::array<std::int32_t, 4>& times,
                      const ItemPrototypes& mappings, const MapIndices& maps);

void addLecternContents(Compound& output, std::int32_t page, const Item* book,
                        const ItemPrototypes& mappings, const MapIndices& maps);
void addEmbeddedItem(Compound& output, std::string_view name, const Item* item,
                     const ItemPrototypes& mappings, const MapIndices& maps);
void addSpawner(Compound& output, Tag tile, const JavaItemFormat& format,
                const ConversionDiagnosticSink& reportMissing);
void addSign(Compound& output, Tag tile, std::int32_t protocol);
void addCommandBlock(Compound& output, Tag tile);
void addBeacon(Compound& output, Tag tile, const JavaItemFormat& format, const ConversionDiagnosticSink& reportMissing);
void addFurnaceTimers(Compound& output, std::optional<Tag> tile, bool legacy);
void addBrewingTimers(Compound& output, std::optional<Tag> tile);
void addStructure(Compound& output, Tag tile, const JavaItemFormat& format);
void addJigsaw(Compound& output, Tag tile, bool priorities);
void addComparator(Compound& output, Tag tile);
void addSculkListener(Compound& output) {
    output.emplace_back("VibrationListener",
                        Value{Type::compound, compoundBytes({{"selector", {Type::compound, Bytes{0}}}})});
}

void addCrafter(Compound& output, std::optional<Tag> tile);

bool appendItemPayload(Bytes& output, const ItemPrototypes& items, const Item& source,
                       std::optional<std::uint8_t> slot, const MapIndices& maps) {
    if (source.missingDiagnostic) {
        if (items.reportMissing) {
            if (const auto entity = source.missingDiagnostic->child("entityType", Type::string)) {
                items.reportMissing("ENTITY_TYPE", entity->asString());
            }
            if (const auto item = source.missingDiagnostic->child("item", Type::string)) {
                std::string diagnostic(item->asString());
                const auto replace = [&](std::string_view key, std::string_view value) {
                    if (const auto offset = diagnostic.find(key); offset != std::string::npos) {
                        diagnostic.replace(offset, key.size(), value);
                    }
                };
                replace("{amount}", std::to_string(source.count));
                if (source.damage) replace("{damage}", std::to_string(*source.damage));
                if (source.repairCost) replace("{repair}", std::to_string(*source.repairCost));
                if (source.missingPropertyDiagnostic) {
                    if (source.lodestone) replace("{lodestone}", *source.missingPropertyDiagnostic);
                    else if (source.pot) replace("{sherds}", *source.missingPropertyDiagnostic);
                    else if (source.container && source.container->positionalSlots) {
                        replace("{slots}", *source.missingPropertyDiagnostic);
                    } else if (source.blockData || source.name == "minecraft:crafter") {
                        if (diagnostic.find("{hive}") != std::string::npos) {
                            replace("{hive}", *source.missingPropertyDiagnostic);
                        } else {
                            constexpr std::string_view key = "ChunkerItemProperty{name='block_entity'}=>";
                            if (const auto offset = diagnostic.find(key); offset != std::string::npos) {
                                const auto value = offset + key.size();
                                const auto end = diagnostic.find_first_of(",}", value);
                                diagnostic.replace(value, end - value, *source.missingPropertyDiagnostic);
                            } else {
                                const auto property = std::string(key) + *source.missingPropertyDiagnostic;
                                // In the supported warning shapes, FastUtil writes the block entity
                                // after amount and durability and before repair_cost.
                                const auto repair = diagnostic.find("ChunkerItemProperty{name='repair_cost'}");
                                if (repair != std::string::npos) diagnostic.insert(repair, property + ", ");
                                else if (const auto end = diagnostic.rfind("}}"); end != std::string::npos) {
                                    diagnostic.insert(end, ", " + property);
                                }
                            }
                        }
                    } else replace("{stew}", *source.missingPropertyDiagnostic);
                }
                items.reportMissing("ITEM", diagnostic);
            }
        }
        return false;
    }
    const bool remappedPrototype = source.remapping && source.remapping->prototype && !source.variant;
    const auto prototype = [&] {
        if (remappedPrototype) return *source.remapping->prototype;
        if (source.variant) return itemPrototype(*source.variant);
        if (source.legacyData && *source.legacyData != 0) {
            const auto mapped = items.encoded.find(std::string(source.name) + "#" + std::to_string(*source.legacyData));
            if (mapped != items.encoded.end()) return mapped->second;
        }
        const auto found = items.encoded.find(source.name);
        if (found != items.encoded.end()) return found->second;
        if (const auto alias = renamedJavaBlock(source.name); !alias.empty()) {
            if (const auto renamed = items.encoded.find(alias); renamed != items.encoded.end()) return renamed->second;
        }
        throw std::runtime_error("No Bedrock inventory mapping for " + std::string(source.name));
    }();
    if (prototype.nbt.payload().size() == 1) {
        if (source.preserveDiagnostics) {
            throw std::runtime_error("Missing native item diagnostics for " + std::string(source.name));
        }
        return false;
    }
    const auto map = source.map ? maps.find(*source.map) : maps.end();
    const bool air = source.name == "minecraft:air";
    const bool earlyTag = source.damage || source.repairCost || source.enchantments || source.display || map != maps.end();
    const bool hasTrim = source.trim && source.trim->encoded;
    if (!air && source.trim && !hasTrim && items.reportMissing) {
        items.reportMissing(source.trim->missingType, source.trim->missingValue);
    }
    const bool trackLodestone = source.lodestone && items.properties.lodestoneTracking;
    const bool writeContainer = source.container && source.container->writeTag;
    const bool hasTag = !air && (earlyTag || hasTrim || source.banner || source.book || source.pot || source.skullBlockEntity ||
                                 source.fireworks || writeContainer || source.bundle || trackLodestone ||
                                 source.blockData);
    if (!hasTag && !source.adventure && !source.entityIdentifier && !source.variantDamage && !prototype.hasSlot &&
        (!source.remapping || remappedPrototype)) {
        const auto payload = prototype.nbt.payload();
        const auto start = output.size();
        output.insert(output.end(), payload.begin(), payload.end() - 1);
        if (!air) {
            if (prototype.countOffset) {
                output[start + *prototype.countOffset] = static_cast<std::uint8_t>(source.count);
            } else {
                output.push_back(static_cast<std::uint8_t>(Type::byte));
                text(output, "Count");
                output.push_back(static_cast<std::uint8_t>(source.count));
            }
        }
        if (slot) {
            output.push_back(static_cast<std::uint8_t>(Type::byte));
            text(output, "Slot");
            output.push_back(*slot);
        }
        output.push_back(0);
        return true;
    }

    auto item = copyCompound(prototype.nbt);
    // Chunker writes the entity identifier after the early item tags.
    std::string_view entityIdentifier;
    if (const auto entity = prototype.nbt.child("ItemIdentifier", Type::string)) {
        entityIdentifier = entity->asString();
        if (const auto field = findField(item, "ItemIdentifier"); field != item.end()) item.erase(field);
    }
    if (source.entityIdentifier) entityIdentifier = *source.entityIdentifier;
    if (source.remapping && !remappedPrototype) applyRemappedIdentifier(item, *source.remapping);
    if (!source.remapping && source.variantDamage) put(item, "Damage", integer(Type::shortInteger, *source.variantDamage));
    if (!air) put(item, "Count", integer(Type::byte, source.count));
    if (source.adventure) {
        // Durability and display can create the tag before the Adventure lists are written.
        if (hasTag && (source.damage || source.display) && findField(item, "tag") == item.end()) {
            put(item, "tag", {Type::compound, {0}});
        }
        if (source.adventure->place) put(item, "CanPlaceOn", *source.adventure->place);
        if (source.adventure->destroy) put(item, "CanDestroy", *source.adventure->destroy);
        if (items.reportMissing) {
            for (const auto warning : source.adventure->warnings) items.reportMissing("BLOCK", warning);
        }
    }
    if (!entityIdentifier.empty() && !earlyTag) put(item, "ItemIdentifier", string(entityIdentifier));
    if (hasTag) {
        Compound fields;
        if (auto defaultTag = prototype.nbt.child("tag", Type::compound)) fields = copyCompound(*defaultTag);
        if (source.damage) put(fields, "Damage", integer(Type::integer, *source.damage));
        if (source.display) {
            put(fields, "display", source.display->value);
            if (source.display->color) put(fields, "customColor", integer(Type::integer, *source.display->color));
        }
        if (source.repairCost) put(fields, "RepairCost", integer(Type::integer, *source.repairCost));
        if (source.enchantments) put(fields, "ench", *source.enchantments);
        if (map != maps.end()) {
            put(fields, "map_uuid", integer(Type::longInteger, map->first));
            put(fields, "map_name_index", integer(Type::integer, map->second));
        }
        if (source.book) {
            for (const auto& [key, value] : source.book->fields) put(fields, key, value);
        }
        if (hasTrim) put(fields, "Trim", *source.trim->encoded);
        if (source.fireworks) {
            for (const auto& [key, value] : *source.fireworks) put(fields, key, value);
        }
        if (source.bundle) {
            Bytes contents;
            std::size_t count = 0;
            for (const auto& nested : *source.bundle) {
                if (nested.name != "minecraft:air" && appendItemPayload(contents, items, nested, static_cast<std::uint8_t>(count), maps)) {
                    ++count;
                }
            }
            put(fields, "storage_item_component_content", list(Type::compound, count, std::move(contents)));
        }
        if (trackLodestone) {
            put(fields, "trackingHandle", integer(Type::integer, items.lodestones.getOrCreate(*source.lodestone)));
        }
        if (writeContainer) {
            const auto& container = *source.container;
            if (container.name) put(fields, "CustomName", string(*container.name));
            if (container.campfireTimes) {
                addCampfireItems(fields, container.items, *container.campfireTimes, items, maps);
            } else if (container.positionalSlots != 0) {
                put(fields, "Items", positionalItems(container.items, container.positionalSlots, items, maps));
            } else {
                Bytes contents;
                std::size_t count = 0;
                for (const auto& [slot, nested] : container.items) {
                    const auto id = static_cast<std::uint8_t>(slot);
                    const auto outputSlot = container.brewing && id < brewingSlots.size() ? brewingSlots[id] : id;
                    if (nested.name != "minecraft:air" && appendItemPayload(contents, items, nested, outputSlot, maps)) {
                        ++count;
                    }
                }
                put(fields, "Items", list(Type::compound, count, std::move(contents)));
            }
            if (container.loot) put(fields, "LootTable", string(*container.loot));
            if (container.processingFields) {
                for (const auto& [key, value] : *container.processingFields) put(fields, key, value);
            }
        }
        if (source.banner) addBannerDecoration(fields, source.banner->base, source.banner->patterns);
        if (source.blockData) {
            if (const auto* contents = std::get_if<ItemBlockContents>(source.blockData.get())) {
                if (contents->page) {
                    addLecternContents(fields, *contents->page, contents->item.get(), items, maps);
                } else {
                    addEmbeddedItem(fields, "RecordItem", contents->item.get(), items, maps);
                }
            } else {
                for (const auto& [key, value] : std::get<Compound>(*source.blockData)) put(fields, key, value);
            }
        }
        if (source.skullBlockEntity) {
            // Chunker strips the skull block entity's rotation when writing an item.
            put(fields, "SkullType", integer(Type::byte, 0));
            put(fields, "DoingAnimation", integer(Type::byte, 0));
        }
        if (source.pot) {
            put(fields, source.pot->legacySherds ? "shards" : "sherds", encodeSherds(source.pot->sherds, items));
            if (source.pot->contents) {
                Bytes contents;
                if (appendItemPayload(contents, items, *source.pot->contents, std::nullopt, maps)) {
                    put(fields, "item", {Type::compound, std::move(contents)});
                }
            }
        }
        put(item, "tag", {Type::compound, compoundBytes(fields)});
    }
    if (!entityIdentifier.empty() && earlyTag) put(item, "ItemIdentifier", string(entityIdentifier));
    if (slot) put(item, "Slot", integer(Type::byte, *slot));
    appendCompound(output, item);
    return true;
}

template<class Slots>
Value positionalItems(const Slots& inventory, std::uint8_t slots, const ItemPrototypes& mappings, const MapIndices& maps) {
    Bytes contents;
    std::size_t count = 0;
    const Item air{"minecraft:air"};
    for (std::uint8_t slot = 0; slot < slots; ++slot) {
        const auto found = inventory.find(slot);
        const auto& item = found == inventory.end() ? air : found->second;
        if (appendItemPayload(contents, mappings, item, std::nullopt, maps)) ++count;
    }
    return list(Type::compound, count, std::move(contents));
}

template<class Slots>
void addCampfireItems(Compound& output, const Slots& inventory, const std::array<std::int32_t, 4>& times,
                      const ItemPrototypes& mappings, const MapIndices& maps) {
    const Item air{"minecraft:air"};
    for (std::uint8_t slot = 0; slot < times.size(); ++slot) {
        const auto found = inventory.find(slot);
        const auto& item = found == inventory.end() ? air : found->second;
        Bytes payload;
        if (!appendItemPayload(payload, mappings, item, std::nullopt, maps)) continue;
        const auto ordinal = std::to_string(slot + 1);
        put(output, "Item" + ordinal, {Type::compound, std::move(payload)});
        put(output, "ItemTime" + ordinal, integer(Type::integer, times[slot]));
    }
}

std::optional<Tag> explorerMapPrototype(Tag decorations, const JavaItemFormat& format) {
    const auto& prototypes = format.propertyRules.explorerMaps;
    if (!prototypes.present()) throw std::runtime_error("Conversion profile has no explorer map rules");
    if (format.components) {
        if (decorations.type() != Type::compound) return std::nullopt;
        const auto marker = decorations.child("+", Type::compound);
        const auto type = marker ? marker->child("type", Type::string) : std::nullopt;
        return type ? prototypes.find(resourceName(type->asString()), Type::compound) : std::nullopt;
    }

    if (decorations.type() != Type::list) return std::nullopt;
    std::optional<Tag> result;
    bool foundMarker = false;
    decorations.forEachListEntry(Type::compound, [&](Tag decoration) {
        if (foundMarker) return;
        const auto id = decoration.child("id", Type::string);
        if (!id || id->asString() != "+") return;
        foundMarker = true;
        const auto type = decoration.child("type", Type::byte);
        if (type) result = prototypes.find(std::to_string(type->asByte()), Type::compound);
    });
    return result;
}

Item readItem(Tag tag, const JavaItemFormat& format, unsigned depth = 0);

enum class ItemContainerType { none, plain, randomizable, shelf, bookshelf, campfire, furnace, brewing, crafter };

ItemContainerType itemContainerType(std::string_view name) {
    constexpr std::array randomizable{"minecraft:barrel", "minecraft:chest", "minecraft:dispenser",
        "minecraft:dropper", "minecraft:shulker_box", "minecraft:trapped_chest"};
    if (std::ranges::find(randomizable, name) != randomizable.end() ||
        (name.starts_with("minecraft:") && name.ends_with("_shulker_box"))) {
        return ItemContainerType::randomizable;
    }
    if (name == "minecraft:hopper" || name == "minecraft:ender_chest") return ItemContainerType::plain;
    if (name == "minecraft:furnace" || name == "minecraft:lit_furnace" ||
        name == "minecraft:blast_furnace" || name == "minecraft:smoker") return ItemContainerType::furnace;
    if (name == "minecraft:brewing_stand") return ItemContainerType::brewing;
    if (name == "minecraft:crafter") return ItemContainerType::crafter;
    if (name == "minecraft:chiseled_bookshelf") return ItemContainerType::bookshelf;
    if (name == "minecraft:campfire" || name == "minecraft:soul_campfire") return ItemContainerType::campfire;
    if (name.starts_with("minecraft:") && name.ends_with("_shelf")) return ItemContainerType::shelf;
    return ItemContainerType::none;
}

std::unique_ptr<ItemContainer> readItemContainer(Tag properties, const JavaItemFormat& format, unsigned depth,
                                                ItemContainerType type) {
    const auto tile = properties.child(format.components ? "minecraft:block_entity_data" : "BlockEntityTag", Type::compound);
    if (!tile && !format.components) return {};

    auto result = std::make_unique<ItemContainer>();
    if (type == ItemContainerType::shelf) {
        result->positionalSlots = 3;
        result->writeTag = format.bedrockProtocol >= 843;
    } else if (type == ItemContainerType::bookshelf) {
        result->positionalSlots = 6;
        result->writeTag = format.bedrockProtocol >= 560;
    } else if (type == ItemContainerType::campfire) {
        result->positionalSlots = 4;
        result->campfireTimes.emplace();
    } else if (type == ItemContainerType::furnace || type == ItemContainerType::brewing) {
        result->processingFields = std::make_unique<Compound>();
        result->brewing = type == ItemContainerType::brewing;
        if (result->brewing) addBrewingTimers(*result->processingFields, tile);
        else addFurnaceTimers(*result->processingFields, tile, format.legacyIds);
    } else if (type == ItemContainerType::crafter) {
        result->processingFields = std::make_unique<Compound>();
        addCrafter(*result->processingFields, tile);
    }
    const auto setItem = [&](std::int8_t slot, Item item) {
        if (!result->positionalSlots || (slot >= 0 && slot < result->positionalSlots)) {
            result->items.insert_or_assign(slot, std::move(item));
        }
    };
    std::optional<Tag> name;
    std::optional<Tag> loot;
    if (tile) {
        if (!result->campfireTimes) {
            name = tile->child("CustomName");
            loot = tile->child("LootTable", Type::string);
        }
        const auto cookingTimes = result->campfireTimes ? tile->child("CookingTimes", Type::intArray) : std::nullopt;
        const auto timeCount = cookingTimes ? cookingTimes->intArraySize() : 0;
        if (const auto contents = tile->child("Items", Type::list)) {
            std::uint8_t index = 0;
            contents->forEachListEntry(Type::compound, [&](Tag entry) {
                auto item = readItem(entry, format, depth + 1);
                if (result->positionalSlots && item.name == "minecraft:air") return;
                const auto slot = entry.child("Slot", Type::byte);
                const auto id = slot ? slot->asByte() : static_cast<std::int8_t>(index);
                setItem(id, std::move(item));
                if (cookingTimes && id >= 0 && id < result->positionalSlots && static_cast<std::size_t>(id) < timeCount) {
                    (*result->campfireTimes)[id] = cookingTimes->intAt(id);
                }
                ++index;
            });
        }
    }
    if (format.components) {
        if (!result->campfireTimes) {
            name = properties.child("minecraft:custom_name");
            if (const auto component = properties.child("minecraft:container_loot", Type::compound)) {
                if (const auto table = component->child("loot_table", Type::string); table && !table->asString().empty()) loot = table;
            }
        }
        if (const auto contents = properties.child("minecraft:container", Type::list)) {
            std::uint8_t index = 0;
            contents->forEachListEntry(Type::compound, [&](Tag entry) {
                if (const auto nested = entry.child("item", Type::compound)) {
                    const auto slot = entry.child("slot", Type::integer);
                    const auto id = static_cast<std::int8_t>(slot ? slot->asInt() : index);
                    setItem(id, readItem(*nested, format, depth + 1));
                    if (result->positionalSlots && (id < 0 || id >= result->positionalSlots)) return;
                    ++index;
                }
            });
        }
    }
    if (name) result->name = javaLegacyText(*name);
    if (loot && format.convertLootTables && (type == ItemContainerType::randomizable || type == ItemContainerType::crafter)) {
        result->loot = bedrockLootTable(loot->asString(), true);
    }
    return result;
}

std::shared_ptr<const Bytes> customItemPrototype(std::string_view name, std::int32_t data, const JavaItemFormat& format) {
    auto& cache = *format.customItems;
    if (const auto known = cache.items.find(name); known != cache.items.end()) {
        if (const auto variant = known->second.find(data); variant != known->second.end()) return variant->second;
    }
    const auto version = cache.blockExample ? cache.blockExample->child("version", Type::integer) : std::nullopt;
    const bool legacyNbt = format.bedrockProtocol < modernBedrockBlockProtocol;
    if (!legacyNbt && !cache.blockExample) throw std::runtime_error("Conversion profile has no block item format");

    const auto identifier = javaStringToUtf8(name);
    JavaStateMap<BlockStateValue> states(1);
    states.put(u"data", data);
    const auto encoded = encodeBedrockBlockStates(identifier, states,
                                                  version ? std::optional(version->asInt()) : std::nullopt, legacyNbt);
    const auto payload = Tag::root(encoded.document, std::endian::little).payload();
    auto prototype = std::make_shared<const Bytes>(namedCompound({
        {"Block", {Type::compound, Bytes(payload.begin(), payload.end())}},
        {"Name", string(identifier)}, {"Damage", integer(Type::shortInteger, 0)}
    }));
    if (cache.count >= 1024) {
        cache.items.clear();
        cache.count = 0;
    }
    cache.items[std::string(name)].emplace(data, prototype);
    ++cache.count;
    return prototype;
}

bool ignoresJavaItemProperty(std::string_view key, bool components) {
    // Chunker 1.22.1 reads named fields. Extra item metadata does not enter the conversion.
    constexpr std::string_view tags[]{
        "BlockEntityTag", "CanDestroy", "CanPlaceOn", "Damage", "Decorations", "Enchantments", "EntityTag",
        "Explosion", "Fireworks", "Items", "LodestoneDimension", "LodestonePos", "LodestoneTracked",
        "Potion", "RepairCost", "SkullOwner", "StoredEnchantments", "Trim",
        "author", "display", "effects", "instrument", "map", "pages", "title"
    };
    constexpr std::string_view componentKeys[]{
        "minecraft:banner_patterns", "minecraft:base_color", "minecraft:block_entity_data", "minecraft:bundle_contents",
        "minecraft:can_break", "minecraft:can_place_on", "minecraft:container", "minecraft:container_loot",
        "minecraft:custom_name", "minecraft:damage", "minecraft:dyed_color", "minecraft:enchantments",
        "minecraft:entity_data", "minecraft:firework_explosion", "minecraft:fireworks", "minecraft:instrument",
        "minecraft:lodestone_tracker", "minecraft:lore", "minecraft:map_decorations", "minecraft:map_id",
        "minecraft:note_block_sound", "minecraft:ominous_bottle_amplifier", "minecraft:pot_decorations",
        "minecraft:potion_contents", "minecraft:profile", "minecraft:repair_cost", "minecraft:stored_enchantments",
        "minecraft:suspicious_stew_effects", "minecraft:trim", "minecraft:writable_book_content", "minecraft:written_book_content"
    };
    const std::span<const std::string_view> properties = components ? std::span<const std::string_view>(componentKeys)
                                                                  : std::span<const std::string_view>(tags);
    return std::ranges::find(properties, key) == properties.end();
}

std::string diagnosticContainerSlots(const ItemContainer& container) {
    std::string slots = "[";
    for (const auto& [slot, nested] : container.items) {
        if (slots.size() > 1) slots += ',';
        slots += std::to_string(slot) + '=' + javaStringToUtf8(nested.name) + '*' + std::to_string(nested.count);
    }
    slots += ']';
    return slots;
}

bool prepareMissingItemDiagnostic(Item& item, Tag input, std::optional<Tag> properties, const JavaItemFormat& format,
                                  std::string_view overrideKey = {}) {
    if (format.itemDiagnostics.empty() || item.remapping || item.variant) return false;
    const auto key = item.legacyData && *item.legacyData != 0
        ? std::string(item.name) + "#" + std::to_string(*item.legacyData) : std::string{};
    const auto defaultKey = key.empty() ? item.name : std::string_view(key);
    auto entry = format.itemDiagnostics.find(overrideKey.empty() ? defaultKey : overrideKey);
    if (entry == format.itemDiagnostics.end() || (!format.legacyIds && rawJavaItemData(input, false) != 0)) {
        return false;
    }

    std::optional<Tag> damage;
    std::optional<Tag> repair;
    std::optional<Tag> stew;
    std::optional<Tag> unknownHorn;
    if (properties) {
        const auto damageKey = format.components ? "minecraft:damage" : "Damage";
        const auto repairKey = format.components ? "minecraft:repair_cost" : "RepairCost";
        damage = properties->child(damageKey, format.legacyIds ? Type::shortInteger : Type::integer);
        repair = properties->child(repairKey, Type::integer);

        unsigned recognized = damage.has_value() + repair.has_value() + !overrideKey.empty();
        if (item.name == "minecraft:goat_horn") {
            if (const auto horn = properties->child(format.components ? "minecraft:instrument" : "instrument")) {
                if (horn->type() == Type::string) {
                    const auto& names = format.propertyRules.sourceHorns;
                    if (!names.present()) return false;
                    auto instrument = resourceName(horn->asString());
                    if (!names.find(instrument, Type::byte)) {
                        unknownHorn = horn;
                        instrument = "minecraft:ponder_goat_horn";
                    }
                    entry = format.itemDiagnostics.find("minecraft:goat_horn/" + instrument);
                } else if (!format.components) {
                    return false;
                }
                ++recognized;
            }
        } else if (item.name == "minecraft:suspicious_stew") {
            const auto effects = properties->child(format.components ? "minecraft:suspicious_stew_effects" : "effects");
            if (effects) {
                if (effects->type() == Type::list) {
                    stew = effects;
                    entry = format.itemDiagnostics.find("minecraft:suspicious_stew/effects");
                } else if (effects->type() != Type::longArray || effects->longArraySize() != 0) {
                    return false;
                }
                ++recognized;
            }
        }

        if (item.pot) {
            if (format.components) {
                recognized += properties->child("minecraft:pot_decorations").has_value();
                recognized += properties->child("minecraft:container").has_value();
                recognized += properties->child("minecraft:block_entity_data", Type::compound).has_value();
            } else {
                ++recognized;
                entry = format.itemDiagnostics.find("minecraft:decorated_pot/block_entity");
            }
        }
        if (item.container && item.container->positionalSlots) {
            if (format.components) {
                recognized += properties->child("minecraft:container").has_value();
                recognized += properties->child("minecraft:block_entity_data", Type::compound).has_value();
            } else {
                ++recognized;
                entry = format.itemDiagnostics.find(std::string(item.name) + "/block_entity");
            }
        }
        if (item.container && item.name == "minecraft:crafter") {
            recognized += properties->child(format.components ? "minecraft:block_entity_data" : "BlockEntityTag",
                                            Type::compound).has_value();
            if (format.components) {
                recognized += properties->child("minecraft:container", Type::list).has_value();
                recognized += properties->child("minecraft:container_loot", Type::compound).has_value();
            }
        }
        unsigned propertyCount = 0;
        properties->forEachChild([&](std::string_view key, Tag) {
            if (!ignoresJavaItemProperty(key, format.components)) ++propertyCount;
        });
        if (propertyCount != recognized || entry == format.itemDiagnostics.end()) return false;
    }
    const auto shape = !properties ? "absent" : damage ? (repair ? "damage_repair" : "damage")
                                                      : (repair ? "repair" : "empty");
    item.missingDiagnostic = entry->second.child(shape, Type::compound);
    if (!item.missingDiagnostic) return false;
    if (unknownHorn && format.inventoryWarnings) format.inventoryWarnings("HORN", javaStringToUtf8(unknownHorn->asString()));
    if (stew) item.missingPropertyDiagnostic = std::make_unique<std::string>(diagnosticStew(*stew, format));
    if (item.pot) {
        std::string sherds = "[";
        for (auto sherd : item.pot->sherds) {
            if (sherds.size() > 1) sherds += ',';
            sherds += javaStringToUtf8(sherd);
        }
        sherds += ']';
        item.missingPropertyDiagnostic = std::make_unique<std::string>(std::move(sherds));
    }
    if (item.container && item.container->positionalSlots) {
        item.missingPropertyDiagnostic = std::make_unique<std::string>(diagnosticContainerSlots(*item.container));
    } else if (item.container && item.name == "minecraft:crafter") {
        // Chunker's hash can include the JVM identity of nested item types.
        item.missingPropertyDiagnostic = std::make_unique<std::string>(
            "com.hivemc.chunker.conversion.intermediate.column.blockentity.container.randomizable.CrafterBlockEntity@" +
            diagnosticContainerSlots(*item.container));
    }
    if (damage) item.damage = static_cast<int>(damage->asInteger());
    if (repair) item.repairCost = repair->asInt();
    return true;
}

bool isSpawnEgg(std::string_view name, const JavaItemFormat& format) {
    if (name == "minecraft:spawn_egg") return true;
    if (format.legacyIds || !name.starts_with("minecraft:") || !name.ends_with("_spawn_egg")) return false;
    auto& names = format.propertyRules.namedSpawnEggs;
    if (!names) {
        names.emplace();
        if (const auto sources = format.rules.child("itemSources", Type::compound)) {
            sources->forEachChild([&](std::string_view identifier, Tag) {
                if (identifier.ends_with("_spawn_egg")) names->insert(identifier);
            });
        }
    }
    return names->contains(name);
}

bool readSpawnEggOverride(Item& item, Tag input, Tag properties, Tag entity, const JavaItemFormat& format) {
    const auto raw = javaStringToUtf8(entity.asString());
    const auto name = resourceName(raw);
    const auto& rules = format.propertyRules;
    if (!rules.spawnEggs) {
        if (format.legacyIds) {
            const auto items = field(format.rules, "items", Type::compound);
            if (const auto variant = items.child("#egg/" + name, Type::compound)) {
                item.variant = variant;
                return false;
            }
        }
        throw std::runtime_error("Conversion profile has no spawn egg override rules");
    }

    if (!rules.indexedSpawnEggs) rules.indexedSpawnEggs.emplace(*rules.spawnEggs);
    const auto& variants = *rules.indexedSpawnEggs;
    const bool custom = isCustomBlockIdentifier(raw) && format.customIdentifiers;
    const auto prototype = variants.find(custom ? std::string_view("#custom") : std::string_view(name), Type::compound);
    if (!prototype) {
        if (format.inventoryWarnings) {
            format.inventoryWarnings("ENTITY_TYPE", raw);
            std::string diagnostic;
            appendJavaDiagnosticSnbt(diagnostic, input);
            format.inventoryWarnings("ITEM", diagnostic);
        }
        item.name = "minecraft:air";
        return true;
    }
    if (prototype->payload().size() == 1) {
        if (prepareMissingItemDiagnostic(item, input, properties, format, "#spawnEgg/" + name)) return true;
        throw std::runtime_error("Missing native spawn egg diagnostics for " + name);
    }
    item.variant = prototype;
    if (custom) item.entityIdentifier = std::make_unique<std::string>(raw);
    return false;
}

void readAdventureRestriction(Item& item, Tag property, bool place, const JavaItemFormat& format) {
    const auto names = format.components ? property.child("predicates") : std::optional{property};
    if (!names || (names->type() == Type::longArray && names->longArraySize() == 0)) return;

    if (!item.adventure) item.adventure = std::make_unique<ItemAdventure>();
    Bytes payload;
    std::size_t count = 0;
    names->forEachListEntry(format.components ? Type::compound : Type::string, [&](Tag entry) {
        const auto raw = format.components ? field(entry, "blocks", Type::string).asString() : entry.asString();
        const auto rule = format.propertyRules.adventureBlocks.lookup().find(raw, Type::compound);
        if (rule && rule->child("air", Type::byte)) return;

        if (format.blockRemappings) {
            if (const auto mapped = remapJavaBlock(*format.blockRemappings, raw, std::nullopt)) {
                if (mapped->name != "minecraft:air") {
                    text(payload, mapped->name);
                    ++count;
                }
                return;
            }
        }
        if (rule) {
            if (const auto name = rule->child("name", Type::string)) {
                text(payload, name->asString());
                ++count;
            } else if (const auto warning = rule->child("warning", Type::string)) {
                item.adventure->warnings.emplace_back(warning->asString());
            }
        } else if (format.customIdentifiers && isCustomBlockIdentifier(raw)) {
            text(payload, javaStringToUtf8(raw));
            ++count;
        } else if (format.inventoryWarnings) {
            format.inventoryWarnings("BLOCK", javaStringToUtf8(raw));
        }
    });

    auto& output = place ? item.adventure->place : item.adventure->destroy;
    output = list(Type::string, count, std::move(payload));
}

void prepareMissingLodestoneDiagnostic(Item& item, Tag properties, const JavaItemFormat& format,
                                      std::string_view dimension) {
    const auto entry = format.itemDiagnostics.find("minecraft:compass/lodestone");
    if (entry == format.itemDiagnostics.end()) return;

    const auto damageKey = format.components ? "minecraft:damage" : "Damage";
    const auto repairKey = format.components ? "minecraft:repair_cost" : "RepairCost";
    // Other item properties may also appear in Chunker's diagnostic. Let the
    // compatibility engine handle that warning until those formats are available.
    bool knownProperties = true;
    properties.forEachChild([&](std::string_view key, Tag property) {
        const bool position = format.components ? key == "minecraft:lodestone_tracker" :
            key == "LodestonePos" || key == "LodestoneDimension" || key == "LodestoneTracked";
        const bool wear = (key == damageKey || key == repairKey) && property.type() == Type::integer;
        if (!position && !wear && !ignoresJavaItemProperty(key, format.components)) knownProperties = false;
    });
    if (!knownProperties) return;

    const auto damage = properties.child(damageKey, Type::integer);
    const auto repair = properties.child(repairKey, Type::integer);
    const auto shape = damage ? (repair ? "damage_repair" : "damage") : (repair ? "repair" : "empty");
    item.missingDiagnostic = entry->second.child(shape, Type::compound);
    if (!item.missingDiagnostic) return;
    if (damage) item.damage = damage->asInt();
    if (repair) item.repairCost = repair->asInt();

    // Java prints the JVM object identity for the dimension. Use its stable identifier.
    const auto& location = *item.lodestone;
    auto detail = "ChunkerLodestoneData{dimension=" + std::string(dimension);
    detail += ", x=" + std::to_string(location.x) + ", y=" + std::to_string(location.y)
        + ", z=" + std::to_string(location.z) + ", tracked=" + (location.tracked ? "true}" : "false}");
    item.missingPropertyDiagnostic = std::make_unique<std::string>(std::move(detail));
}

void readLodestone(Item& item, Tag properties, const JavaItemFormat& format) {
    std::optional<Tag> dimension;
    bool tracked;
    std::array<std::int32_t, 3> position{};
    if (format.components) {
        const auto component = properties.child("minecraft:lodestone_tracker", Type::compound);
        const auto target = component ? component->child("target", Type::compound) : std::nullopt;
        if (!target) return;
        const auto coordinates = target->child("pos", Type::intArray);
        if (!coordinates) return;
        if (coordinates->intArraySize() < position.size()) {
            throw std::runtime_error("Invalid Java lodestone position");
        }
        for (std::size_t i = 0; i < position.size(); ++i) position[i] = coordinates->intAt(i);
        dimension = target->child("dimension");
        const auto flag = component->child("tracked", Type::byte);
        tracked = !flag || flag->asByte() == 1;
    } else {
        const auto coordinates = properties.child("LodestonePos", Type::compound);
        if (!coordinates) return;
        constexpr std::array<std::string_view, 3> axes{"X", "Y", "Z"};
        for (std::size_t i = 0; i < position.size(); ++i) {
            if (const auto axis = coordinates->child(axes[i], Type::integer)) position[i] = axis->asInt();
        }
        dimension = properties.child("LodestoneDimension");
        const auto flag = properties.child("LodestoneTracked", Type::byte);
        tracked = !flag || flag->asByte() == 1;
    }

    const auto& rules = format.propertyRules;
    if (!rules.lodestoneCompass) throw std::runtime_error("Conversion profile has no lodestone compass rules");
    const auto& targetDimension = format.dimensions.fromJava(dimension);
    item.lodestone = std::make_unique<LodestonePosition>(
        LodestonePosition{targetDimension.id, position[0], position[1], position[2], tracked});
    if (item.name == "minecraft:compass" && !item.remapping) {
        item.variant = rules.lodestoneCompass;
        if (item.variant->payload().size() == 1) {
            prepareMissingLodestoneDiagnostic(item, properties, format, targetDimension.identifier);
        }
    }
}

bool isSkullItem(std::string_view name, bool legacy) {
    if (legacy) return name == "minecraft:skull";
    constexpr std::string_view heads[]{"minecraft:player_head", "minecraft:skeleton_skull",
        "minecraft:wither_skeleton_skull", "minecraft:zombie_head", "minecraft:creeper_head",
        "minecraft:dragon_head", "minecraft:piglin_head"};
    return std::ranges::find(heads, name) != std::end(heads);
}

bool hasSkullItemBlockEntity(Tag properties, bool components) {
    if (properties.child(components ? "minecraft:block_entity_data" : "BlockEntityTag", Type::compound)) return true;
    if (!components) return false;
    const auto profile = properties.child("minecraft:profile", Type::compound);
    if (!profile) return false;
    if (profile->child("name", Type::string)) return true;
    if (const auto id = profile->child("id"); id && id->type() == Type::intArray && id->intArraySize() == 4) return true;
    const auto textures = profile->child("properties", Type::list);
    if (!textures || textures->listElementType() != Type::compound) return false;
    bool first = true;
    bool hasTexture = false;
    textures->forEachListEntry(Type::compound, [&](Tag texture) {
        if (std::exchange(first, false)) {
            hasTexture = texture.child("value", Type::string).has_value();
        }
    });
    return hasTexture;
}

std::string blockEntityDiagnosticHash(Tag block) {
    // BlockEntity.hashCode uses Objects.hash(x, y, z, false, null).
    std::uint32_t hash = 1;
    for (const auto key : {"x", "y", "z"}) {
        const auto coordinate = block.child(key, Type::integer);
        hash = hash * 31 + (coordinate ? static_cast<std::uint32_t>(coordinate->asInt()) : 0);
    }
    hash = (hash * 31 + 1237) * 31;
    char digits[8];
    const auto [end, error] = std::to_chars(std::begin(digits), std::end(digits), hash, 16);
    return std::string(digits, end);
}

std::string_view simpleItemBlockEntityClass(std::string_view name) {
    constexpr std::pair<std::string_view, std::string_view> classes[]{
        {"minecraft:sculk_sensor", "sculksensor.SculkSensorBlockEntity"},
        {"minecraft:calibrated_sculk_sensor", "sculksensor.CalibratedSculkSensorBlockEntity"},
        {"minecraft:sculk_catalyst", "SculkCatalystBlockEntity"},
        {"minecraft:sculk_shrieker", "SculkShriekerBlockEntity"},
        {"minecraft:daylight_detector", "DaylightDetectorBlockEntity"},
        {"minecraft:bell", "BellBlockEntity"},
        {"minecraft:conduit", "ConduitBlockEntity"},
        {"minecraft:trial_spawner", "TrialSpawnerBlockEntity"},
        {"minecraft:vault", "VaultBlockEntity"},
        {"minecraft:creaking_heart", "CreakingHeartBlockEntity"},
    };
    const auto type = std::ranges::find(classes, name, [](const auto& entry) { return entry.first; });
    return type == std::end(classes) ? std::string_view{} : type->second;
}

Item readItem(Tag tag, const JavaItemFormat& format, unsigned depth) {
    if (!format.convertItems) return {"minecraft:air"};
    if (depth > 128) throw std::runtime_error("Java item nesting limit exceeded");
    const auto id = tag.child("id");
    if (!id) throw std::runtime_error("Missing Java inventory item identifier");
    std::string_view name;
    if (format.legacyIds && id->type() == Type::shortInteger) {
        const auto& names = format.propertyRules.legacyItemIds;
        if (!names.present()) throw std::runtime_error("Conversion profile has no legacy item identifiers");
        const auto legacy = names.find(std::to_string(id->asInteger()), Type::string);
        if (!legacy) {
            if (format.inventoryWarnings) {
                std::string diagnostic;
                appendJavaDiagnosticSnbt(diagnostic, tag);
                format.inventoryWarnings("ITEM", diagnostic);
            }
            return {"minecraft:air"};
        }
        name = legacy->asString();
    } else {
        name = id->asString();
    }
    const auto amount = format.components ? tag.child("count", Type::integer) : tag.child("Count", Type::byte);
    const auto count = amount ? static_cast<int>(amount->asInteger()) : 1;
    // Chunker preserves the count until the Bedrock writer narrows it to a byte.
    Item item{name, count};
    item.preserveDiagnostics = format.preserveDiagnostics;
    if (format.blockRemappings) {
        applyItemRemapping(item, tag, format);
        name = item.name;
    }
    if (!format.legacyIds && name == "minecraft:spawn_egg" && !item.remapping) {
        if (format.inventoryWarnings) {
            format.inventoryWarnings("BLOCK", "minecraft:spawn_egg[data=" + std::to_string(rawJavaItemData(tag, false)) + "]");
        }
        return {"minecraft:air"};
    }
    if (format.legacyIds) {
        if (const auto metadata = tag.child("Damage", Type::shortInteger)) {
            item.legacyData = static_cast<int>(metadata->asInteger());
            if (name == "minecraft:filled_map") item.map = *item.legacyData;
        }
    }
    if (format.numericPotions && name == "minecraft:potion" && !item.remapping) {
        const auto damage = static_cast<std::uint16_t>(item.legacyData.value_or(0));
        const auto variant = (damage & 0x7Fu) + ((damage & 0x4000u) ? 128u : 0u);
        if (format.propertyRules.numericPotions.empty()) {
            throw std::runtime_error("Conversion profile has no numeric potion rules");
        }
        item.variant = format.propertyRules.numericPotions[variant];
    }
    if (!item.remapping && isCustomBlockIdentifier(name)) {
        const auto data = rawJavaItemData(tag, format.legacyIds);
        if (!format.customIdentifiers) {
            if (format.reportMissing) format.reportMissing("BLOCK", javaStringToUtf8(name) + "[data=" + std::to_string(data) + "]");
            return {"minecraft:air"};
        }
        item.customPrototype = customItemPrototype(name, data, format);
        item.variant = Tag::root(*item.customPrototype, std::endian::little);
    }
    const auto properties = tag.child(format.components ? "components" : "tag", Type::compound);
    const auto entityKey = format.components ? "minecraft:entity_data" : "EntityTag";
    const auto entityData = properties ? properties->child(entityKey, Type::compound) : std::nullopt;
    const auto entityId = entityData ? entityData->child("id", Type::string) : std::nullopt;
    if (entityId && !format.numericPotions) {
        if (isSpawnEgg(name, format)) {
            if (readSpawnEggOverride(item, tag, *properties, *entityId, format)) return item;
        } else if (const auto mapped = bedrockEntityName(format, entityId, format.inventoryWarnings)) {
            item.entityIdentifier = std::make_unique<std::string>(std::move(*mapped));
        }
    }
    const bool pot = name == "minecraft:decorated_pot";
    const auto container = itemContainerType(name);
    const bool positional = container == ItemContainerType::shelf || container == ItemContainerType::bookshelf ||
                            container == ItemContainerType::campfire;
    const bool crafter = container == ItemContainerType::crafter;
    if ((!properties || (!pot && !positional && !crafter)) &&
        prepareMissingItemDiagnostic(item, tag, properties, format)) return item;
    if (!properties) return item;

    const bool skull = isSkullItem(name, format.legacyIds);
    if (skull) item.skullBlockEntity = hasSkullItemBlockEntity(*properties, format.components);
    const bool lectern = name == "minecraft:lectern";
    const bool jukebox = name == "minecraft:jukebox";
    const bool spawner = name == (format.legacyIds ? "minecraft:mob_spawner" : "minecraft:spawner");
    const bool sign = name == "minecraft:sign" || (name.starts_with("minecraft:") && name.ends_with("_sign"));
    const bool hive = name == "minecraft:beehive" || name == "minecraft:bee_nest";
    const bool command = name == "minecraft:command_block" || name == "minecraft:chain_command_block" ||
                         name == "minecraft:repeating_command_block";
    const bool beacon = name == "minecraft:beacon";
    const bool structure = name == "minecraft:structure_block";
    const bool jigsaw = name == "minecraft:jigsaw";
    const bool comparator = name == "minecraft:comparator";
    const bool enchantingTable = name == "minecraft:enchanting_table";
    const bool sculkSensor = name == "minecraft:sculk_sensor" || name == "minecraft:calibrated_sculk_sensor";
    const auto simpleBlockEntity = simpleItemBlockEntityClass(name);
    const bool handledBlockData = lectern || jukebox || spawner || sign || hive || command || beacon || structure ||
                                  jigsaw || comparator || enchantingTable || !simpleBlockEntity.empty();
    const auto blockDataKey = format.components ? "minecraft:block_entity_data" : "BlockEntityTag";
    const auto block = handledBlockData ? properties->child(blockDataKey, Type::compound) : std::nullopt;
    if (block) {
        if (lectern || jukebox) {
            ItemBlockContents data;
            if (lectern) {
                const auto page = block->child("Page", Type::integer);
                data.page = page ? page->asInt() : 0;
            }
            if (const auto contents = block->child(lectern ? "Book" : "RecordItem", Type::compound)) {
                data.item = std::make_unique<Item>(readItem(*contents, format, depth + 1));
            }
            item.blockData = std::make_unique<ItemBlockData>(std::move(data));
        } else if (spawner) {
            Compound fields;
            addSpawner(fields, *block, format, format.inventoryWarnings);
            item.blockData = std::make_unique<ItemBlockData>(std::move(fields));
        } else if (sign) {
            Compound fields;
            addSign(fields, *block, format.bedrockProtocol);
            item.blockData = std::make_unique<ItemBlockData>(std::move(fields));
        } else if (command || beacon || enchantingTable) {
            Compound fields;
            const auto customName = format.legacyIds ? block->child("CustomName", Type::string) : block->child("CustomName");
            if (customName) fields.emplace_back("CustomName", string(javaLegacyText(*customName)));
            if (command) addCommandBlock(fields, *block);
            else if (beacon) addBeacon(fields, *block, format, format.inventoryWarnings);
            item.blockData = std::make_unique<ItemBlockData>(std::move(fields));
        } else if (structure || jigsaw || comparator) {
            Compound fields;
            if (structure) addStructure(fields, *block, format);
            else if (jigsaw) addJigsaw(fields, *block, format.components);
            else addComparator(fields, *block);
            item.blockData = std::make_unique<ItemBlockData>(std::move(fields));
        } else if (!simpleBlockEntity.empty()) {
            Compound fields;
            if (sculkSensor) addSculkListener(fields);
            item.blockData = std::make_unique<ItemBlockData>(std::move(fields));
            if (prepareMissingItemDiagnostic(item, tag, properties, format, name)) {
                item.missingPropertyDiagnostic = std::make_unique<std::string>(
                    "com.hivemc.chunker.conversion.intermediate.column.blockentity." +
                    std::string(simpleBlockEntity) + "@" + blockEntityDiagnosticHash(*block));
                return item;
            }
        } else if (hive) {
            item.blockData = std::make_unique<ItemBlockData>(Compound{});
            if (prepareMissingItemDiagnostic(item, tag, properties, format, std::string(name) + "/block_entity")) {
                item.missingPropertyDiagnostic = std::make_unique<std::string>(blockEntityDiagnosticHash(*block));
                return item;
            }
            if (format.bedrockProtocol < 407) {
                item.blockData.reset();
            }
        }
    }
    const bool banner = name == "minecraft:shield" || (format.legacyIds && name == "minecraft:banner") || (name.starts_with("minecraft:") && name.ends_with("_banner"));
    if (banner) item.banner = readItemBanner(*properties, format);
    if (container != ItemContainerType::none) item.container = readItemContainer(*properties, format, depth, container);
    if ((positional || crafter) && prepareMissingItemDiagnostic(item, tag, properties, format)) return item;

    if (pot) {
        const auto tile = properties->child(format.components ? "minecraft:block_entity_data" : "BlockEntityTag", Type::compound);
        if (tile || format.components) {
            item.pot = std::make_unique<ItemPot>();
            item.pot->legacySherds = format.bedrockProtocol < 588;
        }
        const auto setContents = [&](Tag nested) {
            auto contents = readItem(nested, format, depth + 1);
            if (format.bedrockProtocol >= 630 && contents.name != "minecraft:air") {
                item.pot->contents = std::make_unique<Item>(std::move(contents));
            }
        };
        if (tile) {
            const auto count = applySherds(potTileSherds(*tile), item.pot->sherds);
            if (count == 0 || count == item.pot->sherds.size()) {
                if (const auto contents = tile->child("item", Type::compound)) setContents(*contents);
            }
        }
        if (format.components) {
            const auto count = applySherds(properties->child("minecraft:pot_decorations"), item.pot->sherds);
            if (count == 0 || count == item.pot->sherds.size()) {
                if (const auto container = properties->child("minecraft:container", Type::list)) {
                    container->forEachListEntry(Type::compound, [&](Tag entry) {
                        if (const auto contents = entry.child("item", Type::compound)) setContents(*contents);
                    });
                }
            }
        }
        if (prepareMissingItemDiagnostic(item, tag, properties, format)) return item;
    }
    const bool writable = name == "minecraft:writable_book";
    const auto bookComponent = writable ? "minecraft:writable_book_content" : "minecraft:written_book_content";

    const auto damageKey = format.components ? "minecraft:damage" : "Damage";
    const auto mapKey = format.components ? "minecraft:map_id" : "map";
    const auto repairKey = format.components ? "minecraft:repair_cost" : "RepairCost";
    const auto potionKey = format.components ? "minecraft:potion_contents" : "Potion";
    const auto trimKey = format.components ? "minecraft:trim" : "Trim";
    const auto normal = format.components ? "minecraft:enchantments" : "Enchantments";
    const auto stored = format.components ? "minecraft:stored_enchantments" : "StoredEnchantments";
    const auto primary = format.components ? normal : stored;
    const auto secondary = format.components ? stored : normal;
    auto enchantments = properties->child(primary);
    if (!enchantments) enchantments = properties->child(secondary);
    if (enchantments && format.components) {
        auto levels = enchantments->child("levels", Type::compound);
        if (levels || !format.flatEnchantments) enchantments = levels;
    }
    if (enchantments) item.enchantments = encodeEnchantments(*enchantments, format);

    bool hasDisplay = false;
    bool hasLegacyBook = false;
    properties->forEachChild([&](std::string_view key, Tag value) {
        if (key == damageKey && value.type() == (format.legacyIds ? Type::shortInteger : Type::integer)) {
            item.damage = static_cast<int>(value.asInteger());
        } else if (key == mapKey && value.type() == Type::integer) {
            item.map = value.asInt();
        } else if (key == (format.components ? "minecraft:map_decorations" : "Decorations")) {
            // Chunker uses the marker to select the item variant. The saved Bedrock map has no marker payload.
            if (name == "minecraft:filled_map") item.variant = explorerMapPrototype(value, format);
        } else if (key == (format.components ? "minecraft:can_place_on" : "CanPlaceOn")) {
            readAdventureRestriction(item, value, true, format);
        } else if (key == (format.components ? "minecraft:can_break" : "CanDestroy")) {
            readAdventureRestriction(item, value, false, format);
        } else if (key == repairKey && value.type() == Type::integer) {
            item.repairCost = value.asInt();
        } else if (key == potionKey) {
            // Java before 1.9 reads this property from the top-level Damage bits.
            if (format.numericPotions) return;
            const auto potion = format.components ? value.child("potion", Type::string) : std::optional{value};
            if (potion) {
                const auto& rules = format.propertyRules;
                const auto found = rules.potions.find(name);
                const auto* types = found == rules.potions.end() ? nullptr : &found->second;
                if (auto variant = itemPropertyVariant(types, potion->asString(), format, rules.sourcePotions,
                                                       "POTION", "minecraft:water")) {
                    item.variant = variant;
                }
            }
        } else if (key == trimKey) {
            if (!format.legacyIds) item.trim = readTrim(value, format);
        } else if (key == (format.components ? "minecraft:instrument" : "instrument")) {
            if (!format.legacyIds && (!format.components || value.type() == Type::string)) {
                const auto& rules = format.propertyRules;
                const auto* horns = name == "minecraft:goat_horn" ? &rules.horns : nullptr;
                if (auto variant = itemPropertyVariant(horns, value.asString(), format, rules.sourceHorns,
                                                       "HORN", "minecraft:ponder_goat_horn")) {
                    item.variant = variant;
                }
            }
        } else if (name == "minecraft:suspicious_stew" && key == (format.components ? "minecraft:suspicious_stew_effects" : "effects")) {
            item.variant = stewPrototype(value, format);
        } else if (key == (format.components ? "minecraft:fireworks" : "Fireworks")
                   || key == (format.components ? "minecraft:firework_explosion" : "Explosion")) {
            if (value.type() != Type::compound) throw std::runtime_error("Invalid Java firework properties");
            if (!item.fireworks) item.fireworks = std::make_unique<Compound>();
            if (key == "minecraft:fireworks" || key == "Fireworks") {
                if (auto rocket = fireworkRocket(value, format)) put(*item.fireworks, "Fireworks", std::move(*rocket));
            } else {
                put(*item.fireworks, "FireworksItem", {Type::compound, compoundBytes(fireworkExplosion(value, format))});
            }
        } else if (format.components ? key == "minecraft:custom_name" || key == "minecraft:lore" || key == "minecraft:dyed_color"
                                     : key == "display") {
            hasDisplay = true;
        } else if (format.components && (key == "minecraft:writable_book_content" || key == "minecraft:written_book_content")) {
            if (key == bookComponent) {
                if (value.type() != Type::compound) throw std::runtime_error("Invalid Java book contents");
                item.book = readItemBook(value, writable, true);
            }
        } else if (!format.components && (key == "title" || key == "author" || key == "pages")) {
            hasLegacyBook = true;
        } else if (banner && (format.components
                             ? key == "minecraft:block_entity_data" || key == "minecraft:base_color" || key == "minecraft:banner_patterns"
                             : key == "BlockEntityTag")) {
            // Already merged by readItemBanner in Java's block-entity order.
        } else if (skull && (format.components
                             ? key == "minecraft:profile" || key == "minecraft:block_entity_data" || key == "minecraft:note_block_sound"
                             : key == "SkullOwner" || key == "BlockEntityTag")) {
            // The profile can generate a skull block entity. Bedrock discards the Java texture and owner.
        } else if (handledBlockData && key == blockDataKey) {
            // Already decoded using the block entity's fields.
        } else if (item.container && (format.components
                             ? key == "minecraft:block_entity_data" || key == "minecraft:container" || key == "minecraft:container_loot"
                             : key == "BlockEntityTag")) {
            // Already merged from the block entity and the container components.
        } else if (!format.legacyIds && key == (format.components ? "minecraft:bundle_contents" : "Items")) {
            if (value.type() == Type::list) {
                const bool writeBundle = format.bedrockProtocol >= modernBedrockBlockProtocol;
                if (writeBundle) item.bundle = std::make_unique<std::vector<Item>>();
                value.forEachListEntry(Type::compound, [&](Tag entry) {
                    auto contents = readItem(entry, format, depth + 1);
                    if (writeBundle && contents.name != "minecraft:air") item.bundle->push_back(std::move(contents));
                });
            }
        } else if (pot && (format.components
                          ? key == "minecraft:block_entity_data" || key == "minecraft:pot_decorations" || key == "minecraft:container"
                          : key == "BlockEntityTag")) {
            // Already merged into the pot data above.
        } else if (key == entityKey) {
            // The entity override is resolved before selecting the item prototype.
        } else if (!format.legacyIds && (format.components ? key == "minecraft:lodestone_tracker"
                   : key == "LodestonePos" || key == "LodestoneDimension" || key == "LodestoneTracked")) {
            if (key == "minecraft:lodestone_tracker" || key == "LodestonePos") readLodestone(item, *properties, format);
        } else if (format.components && key == "minecraft:ominous_bottle_amplifier") {
            if (name == "minecraft:ominous_bottle" && value.type() == Type::integer &&
                value.asInt() >= 0 && value.asInt() <= 4) {
                item.variantDamage = static_cast<std::int16_t>(value.asInt());
            }
        } else if (ignoresJavaItemProperty(key, format.components)) {
            // Chunker has no Bedrock item output for these fields.
        } else if (key != normal && key != stored) {
            throw std::runtime_error("Unsupported Java item property: " + std::string(key));
        }
    });
    if (hasDisplay) item.display = readItemDisplay(*properties, format.components);
    if (hasLegacyBook) item.book = readItemBook(*properties, writable, false);
    return item;
}

using Inventory = std::map<std::uint8_t, Item>;

Inventory readInventory(std::optional<Tag> javaItems, const JavaItemFormat& format) {
    Inventory inventory;
    if (javaItems) {
        std::uint8_t index = 0;
        javaItems->forEachListEntry(Type::compound, [&](Tag item) {
            const auto slot = item.child("Slot", Type::byte);
            const auto id = slot ? static_cast<std::uint8_t>(slot->asByte()) : index;
            ++index;
            inventory.insert_or_assign(id, readItem(item, format));
        });
    }
    return inventory;
}

Value playerInventory(const ItemPrototypes& mappings, const Inventory& inventory, const MapIndices& maps) {
    Bytes payload;
    std::size_t count = 0;
    for (const auto& [slot, entry] : inventory) {
        if (slot >= 100 || entry.name == "minecraft:air") continue;
        if (appendItemPayload(payload, mappings, entry, slot, maps)) ++count;
    }
    return list(Type::compound, count, std::move(payload));
}

Value containerInventory(Tag tile, const ItemPrototypes& mappings, const JavaItemFormat& format,
                         const MapIndices& maps, std::uint8_t limit, std::span<const std::uint8_t> remap = {}) {
    const auto items = tile.child("Items", Type::list);
    if (!format.convertItems || !items) return list(Type::compound, 0, {});
    std::array<std::optional<Tag>, 27> slots;
    std::uint8_t index = 0;
    items->forEachListEntry(Type::compound, [&](Tag item) {
        const auto slot = item.child("Slot", Type::byte);
        const auto id = slot ? static_cast<std::uint8_t>(slot->asByte()) : index;
        ++index;
        if (id >= limit) throw std::runtime_error("Invalid Java container slot");
        slots[id] = item;
    });

    Bytes payload;
    payload.reserve(std::min<int>(index, limit) * 48);
    std::size_t count = 0;
    for (std::uint8_t slot = 0; slot < limit; ++slot) {
        if (!slots[slot]) continue;
        const auto item = readItem(*slots[slot], format);
        if (item.name != "minecraft:air" && appendItemPayload(payload, mappings, item,
                remap.empty() ? slot : remap[slot], maps)) {
            ++count;
        }
    }
    return list(Type::compound, count, std::move(payload));
}

Bytes namedCompound(const Compound& fields) {
    Bytes record{static_cast<std::uint8_t>(Type::compound), 0, 0};
    appendCompound(record, fields);
    return record;
}


std::optional<Bytes> convertMap(const std::filesystem::path& file, std::int32_t id,
                                std::span<const std::uint8_t> rgba, Type dimensionType,
                                const DimensionRegistry& dimensions) {
    auto input = readFile(file);
    if (input.size() >= 2 && input[0] == 0x1F && input[1] == 0x8B) {
        input = decodeJava(JavaCompression::gzip, input, maxLevelBytes);
    }
    auto map = Tag::root(input, std::endian::big);
    if (const auto lower = map.child("data", Type::compound)) {
        map = *lower;
    } else if (const auto upper = map.child("Data", Type::compound)) {
        map = *upper;
    }
    const auto& original = dimensions.fromJava(map.child("dimension"));
    const auto* dimension = dimensions.remap(original);
    if (!dimension) return std::nullopt;

    const auto number = [map](std::string_view key, Type type, std::int64_t fallback) {
        const auto value = map.child(key, type);
        return value ? value->asInteger() : fallback;
    };
    Compound output{
        {"mapId", integer(Type::longInteger, id)},
        {"parentMapId", integer(Type::longInteger, -1)},
        {"decorations", list(Type::compound, 0, {})},
        {"scale", integer(Type::byte, 4)},
        {"dimension", integer(dimensionType, dimension->id)},
        // Chunker passes the Java height and width into its constructor in this order.
        {"width", integer(Type::shortInteger, number("height", Type::shortInteger, 128))},
        {"height", integer(Type::shortInteger, number("width", Type::shortInteger, 128))},
        {"xCenter", integer(Type::integer, number("xCenter", Type::integer, 0))},
        {"zCenter", integer(Type::integer, number("zCenter", Type::integer, 0))},
        {"unlimitedTracking", integer(Type::byte, number("unlimitedTracking", Type::byte, 0) != 0)},
        {"mapLocked", integer(Type::byte, number("locked", Type::byte, 0) != 0)}
    };
    if (auto colors = map.child("colors")) {
        const auto indices = colors->asByteArray();
        if (indices.size() > maxLevelBytes / 4) throw std::runtime_error("Java map color array is too large");
        Bytes pixels;
        pixels.reserve(4 + indices.size() * 4);
        little(pixels, indices.size() * 4, 4);
        pixels.resize(4 + indices.size() * 4);
        auto outputPixel = pixels.begin() + 4;
        for (auto index : indices) {
            outputPixel = std::copy_n(rgba.data() + static_cast<std::size_t>(index) * 4, 4, outputPixel);
        }
        output.emplace_back("colors", Value{Type::byteArray, std::move(pixels)});
    }
    return namedCompound(output);
}

MapIndices writeMaps(const std::filesystem::path& world, std::optional<Tag> palette, Type dimensionType,
                     bool namespaced, const DimensionRegistry& dimensions, const BedrockRecordSink& sink) {
    const auto directory = namespaced ? world / "data" / "minecraft" / "maps" : world / "data";
    if (!std::filesystem::is_directory(directory)) return {};

    // Write maps in LevelDB key order so large sets of maps do not repeatedly
    // overlap previously written tables. Inventory indices still follow numeric ID order.
    std::map<std::string, std::pair<std::int32_t, std::filesystem::path>> files;
    for (const auto& entry : std::filesystem::directory_iterator(directory)) {
        const auto filename = entry.path().filename().string();
        if (!entry.is_regular_file() || !filename.ends_with(".dat")) continue;
        auto name = std::string_view(filename).substr(0, filename.size() - 4);
        if (namespaced) {
            if (name.empty() || !std::ranges::all_of(name, [](char c) { return c >= '0' && c <= '9'; })) continue;
        } else {
            if (!name.starts_with("map_")) continue;
            name.remove_prefix(4);
            if (name.starts_with('+')) name.remove_prefix(1);
        }
        std::int32_t id{};
        const auto [end, error] = std::from_chars(name.data(), name.data() + name.size(), id);
        if (error != std::errc{} || end != name.data() + name.size()) continue;
        auto key = "map_" + std::to_string(id);
        if (!files.try_emplace(std::move(key), id, entry.path()).second) {
            throw std::runtime_error("Duplicate Java map ID");
        }
    }
    if (files.empty()) return {};

    if (!palette || palette->asByteArray().size() != 256 * 4) {
        throw std::runtime_error("Native world rules are missing the Java map colors");
    }
    const auto rgba = palette->asByteArray();
    std::vector<std::int32_t> ids;
    ids.reserve(files.size());
    for (const auto& [key, fileEntry] : files) {
        const auto& [id, file] = fileEntry;
        std::optional<Bytes> output;
        try {
            output = convertMap(file, id, rgba, dimensionType, dimensions);
        } catch (const std::runtime_error& error) {
            // Chunker skips map files it cannot read and indexes the others by ID.
            std::cerr << "Could not read " << file.filename().string() << ": " << error.what() << '\n';
            continue;
        }
        if (!output) continue;
        sink({reinterpret_cast<const std::uint8_t*>(key.data()), key.size()}, *output);
        ids.push_back(id);
    }
    std::ranges::sort(ids);
    MapIndices maps;
    maps.reserve(ids.size());
    for (auto id : ids) maps.emplace(id, static_cast<std::int32_t>(maps.size()));
    return maps;
}


void addChestPair(Compound& output, std::string_view state, BlockEntityPosition position) {
    const auto type = blockProperty(state, "type");
    if (type == "single") return;
    if (type != "left" && type != "right") throw std::runtime_error("Invalid Java chest type");
    constexpr std::array<std::string_view, 4> names{"north", "east", "south", "west"};
    constexpr std::array<std::pair<int, int>, 4> steps{{{0, -1}, {1, 0}, {0, 1}, {-1, 0}}};
    const auto facing = std::ranges::find(names, blockProperty(state, "facing"));
    if (facing == names.end()) throw std::runtime_error("Invalid Java chest facing");
    const auto rotated = (facing - names.begin() + (type == "left" ? 1 : 3)) % steps.size();
    const auto [dx, dz] = steps[rotated];
    output.emplace_back("pairlead", integer(Type::byte, type == "right"));
    output.emplace_back("pairx", integer(Type::integer, static_cast<std::int64_t>(position.x) + dx));
    output.emplace_back("pairz", integer(Type::integer, static_cast<std::int64_t>(position.z) + dz));
}

std::optional<std::string> bedrockLootTable(std::string_view name, bool randomizable) {
    if (name.empty() || (randomizable && name == "minecraft:chests/village/village_fisher")) return std::nullopt;

    // Java names which differ from Bedrock's loot table paths.
    constexpr std::array<std::pair<std::string_view, std::string_view>, 5> renamed{{
        {"minecraft:chests/buried_treasure", "minecraft:chests/buriedtreasure"},
        {"minecraft:chests/jungle_temple_dispenser", "minecraft:chests/dispenser_trap"},
        {"minecraft:chests/shipwreck_map", "minecraft:chests/shipwreck"},
        {"minecraft:chests/shipwreck_supply", "minecraft:chests/shipwrecksupply"},
        {"minecraft:chests/shipwreck_treasure", "minecraft:chests/shipwrecktreasure"}
    }};
    for (const auto& [java, bedrock] : renamed) {
        if (name == java) {
            name = bedrock;
            break;
        }
    }

    if (name.starts_with("minecraft:")) name.remove_prefix(10);
    std::string output = name.starts_with("loot_tables/") ? "" : "loot_tables/";
    output += name;
    if (!output.ends_with(".json")) output += ".json";
    return output;
}

std::optional<std::string> bedrockLootTable(Tag tile, bool randomizable, const JavaItemFormat& format) {
    const auto field = tile.child("LootTable", Type::string);
    return format.convertLootTables && field ? bedrockLootTable(field->asString(), randomizable) : std::nullopt;
}

std::int64_t furnaceTime(Tag tile, std::string_view key) {
    const auto value = tile.child(key);
    if (!value) return 0;
    if (value->type() != Type::shortInteger && value->type() != Type::integer) {
        throw std::runtime_error("Invalid Java furnace timer");
    }
    return value->asInteger();
}

void addBanner(Compound& output, Tag tile, std::string_view state, const JavaItemFormat& format) {
    auto block = state.substr(10, state.find('[') - 10);
    block.remove_suffix(block.ends_with("_wall_banner") ? 12 : 7);
    int base = dyeColor(block);
    if (format.legacyIds) {
        if (const auto legacy = tile.child("Base", Type::integer); legacy && legacy->asInt() >= 0 && legacy->asInt() < 16) {
            base = 15 - legacy->asInt();
        }
    }
    if (base < 0) throw std::runtime_error("Unsupported Java banner color");
    BannerPatterns patterns;
    appendBannerPatterns(patterns, bannerTilePatterns(tile), format.rules, false);
    addBannerDecoration(output, base, list(Type::compound, patterns.count, std::move(patterns.payload)));
}

void addSkull(Compound& output, Tag tile, std::string_view state, bool legacy) {
    auto block = state.substr(10, state.find('[') - 10);
    block.remove_suffix(block.ends_with("_skull") ? 6 : 5);
    if (block.ends_with("_wall")) block.remove_suffix(5);
    constexpr std::array<std::string_view, 7> shapes{"skeleton", "wither_skeleton", "zombie", "player", "creeper", "dragon", "piglin"};
    const auto shape = std::ranges::find(shapes, block);
    if (shape == shapes.end()) throw std::runtime_error("Unsupported Java skull type");
    const auto rotation = blockProperty(state, "rotation");
    int step = 0;
    if (!rotation.empty()) {
        const auto end = rotation.data() + rotation.size();
        const auto number = std::from_chars(rotation.data(), end, step);
        if (number.ec != std::errc{} || number.ptr != end || step < 0 || step > 15) {
            throw std::runtime_error("Invalid Java skull rotation");
        }
    }
    auto skullType = shape - shapes.begin();
    if (legacy) {
        if (const auto type = tile.child("SkullType", Type::byte); type && type->asByte() >= 0 && type->asByte() < 7) {
            skullType = type->asByte();
        }
        if (const auto angle = tile.child("Rot", Type::byte); angle && blockProperty(state, "facing").empty()) {
            step = static_cast<std::uint8_t>(angle->asByte()) & 15;
        }
    }
    output.emplace_back("SkullType", integer(Type::byte, skullType));
    output.emplace_back("Rotation", floating(step * 22.5f));
    output.emplace_back("DoingAnimation", integer(Type::byte, blockProperty(state, "powered") == "true"));
}

Compound signFace(std::optional<Tag> face, std::int32_t protocol) {
    std::string text;
    bool glowing = false;
    std::uint32_t color = 0xff000000;
    if (face) {
        std::size_t lines = 0;
        const auto appendLine = [&](Tag line) {
            if (lines >= 4) return;
            text += javaLegacyText(line);
            text.push_back('\n');
            ++lines;
        };
        if (const auto messages = face->child("messages", Type::list)) {
            messages->forEachListEntry(messages->listElementType(), appendLine);
        } else {
            for (const auto key : {"Text1", "Text2", "Text3", "Text4"}) {
                if (const auto line = face->child(key)) appendLine(*line);
                else {
                    text.push_back('\n');
                    ++lines;
                }
            }
        }
        text.append(4 - lines, '\n');

        const auto modernGlow = face->child("has_glowing_text", Type::byte);
        const auto lit = modernGlow ? modernGlow : face->child("GlowingText", Type::byte);
        glowing = lit && lit->asByte() == 1;
        const auto colorName = face->child(modernGlow ? "color" : "Color", Type::string);
        if (colorName) {
            constexpr std::array<std::uint32_t, 16> signColors{
                0xfff0f0f0, 0xfff9801d, 0xffc74ebd, 0xff3ab3da, 0xfffed83d, 0xff80c71f, 0xfff38baa, 0xff474f52,
                0xff9d9d97, 0xff169c9c, 0xff8932b8, 0xff3c44aa, 0xff835432, 0xff5e7c16, 0xffb02e26, 0xff000000
            };
            const int index = dyeColor(colorName->asString());
            if (index >= 0) color = signColors[index];
        }
    }
    Compound fields{{"Text", string(text)}};
    if (protocol >= 440) {
        fields.emplace_back("IgnoreLighting", integer(Type::byte, glowing));
        if (protocol <= 575) fields.emplace_back("TextIgnoreLegacyBugResolved", integer(Type::byte, 1));
    }
    fields.emplace_back("SignTextColor", integer(Type::integer, color));
    return fields;
}

int beaconEffect(Tag tile, const JavaItemFormat& format, std::string_view name, std::string_view number,
                 const ConversionDiagnosticSink& reportMissing) {
    if (!format.legacyIds && tile.child(name)) {
        const auto effect = tile.child(name, Type::string);
        const auto source = effect ? javaStringToUtf8(effect->asString()) : std::string("minecraft:empty");
        const auto key = resourceName(source);
        const auto mapped = field(format.rules, "effectNames", Type::compound).child(key, Type::integer);
        if (mapped && mapped->asInt() != 0) return mapped->asInt();
        if (reportMissing && key != "minecraft:empty") {
            const auto names = format.rules.child("effectDiagnosticNames", Type::compound);
            const auto details = names ? names->child(key, Type::compound) : std::nullopt;
            const auto diagnostic = details ? details->child("name", Type::string) : std::nullopt;
            reportMissing("EFFECT", diagnostic ? diagnostic->asString() : std::string_view(source));
        }
        return 0;
    }

    const auto id = tile.child(number, Type::integer);
    if (!id || id->asInt() == 0 || id->asInt() == -1) return 0;
    const auto numberText = std::to_string(id->asInt());
    const auto mapped = field(format.rules, "effectIds", Type::compound).child(numberText, Type::integer);
    if (mapped && mapped->asInt() != 0) return mapped->asInt();
    if (reportMissing) {
        // These are Java's numeric effects without a Bedrock ID on at least one supported target.
        constexpr std::pair<int, std::string_view> unavailable[]{
            {26, "LUCK"}, {27, "UNLUCK"}, {30, "DOLPHINS_GRACE"}, {33, "DARKNESS"}
        };
        const auto diagnostic = std::ranges::find(unavailable, id->asInt(), &std::pair<int, std::string_view>::first);
        reportMissing("EFFECT", mapped && diagnostic != std::end(unavailable) ? diagnostic->second
                                                                            : std::string_view(numberText));
    }
    return 0;
}

void addCommandBlock(Compound& output, Tag tile) {
    const auto command = tile.child("Command", Type::string);
    const auto automatic = tile.child("auto", Type::byte);
    const auto track = tile.child("TrackOutput", Type::byte);
    output.emplace_back("Command", string(command ? javaStringToUtf8(command->asString()) : std::string{}));
    output.emplace_back("auto", integer(Type::byte, automatic && automatic->asByte() == 1));
    output.emplace_back("TrackOutput", integer(Type::byte, !track || track->asByte() == 1));
}

void addBeacon(Compound& output, Tag tile, const JavaItemFormat& format, const ConversionDiagnosticSink& reportMissing) {
    output.emplace_back("primary", integer(Type::integer, beaconEffect(tile, format, "primary_effect", "Primary", reportMissing)));
    output.emplace_back("secondary", integer(Type::integer, beaconEffect(tile, format, "secondary_effect", "Secondary", reportMissing)));
}

std::optional<Value> itemCompound(const Item& item, const ItemPrototypes& mappings, const MapIndices& maps) {
    Bytes bytes;
    if (!appendItemPayload(bytes, mappings, item, std::nullopt, maps)) return std::nullopt;
    return Value{Type::compound, std::move(bytes)};
}

void addEmbeddedItem(Compound& output, std::string_view name, const Item* item,
                     const ItemPrototypes& mappings, const MapIndices& maps) {
    if (!item || item->name == "minecraft:air") return;
    if (auto encoded = itemCompound(*item, mappings, maps)) put(output, name, std::move(*encoded));
}

void addLecternContents(Compound& output, std::int32_t page, const Item* book,
                        const ItemPrototypes& mappings, const MapIndices& maps) {
    put(output, "page", integer(Type::integer, page / 2));
    if (book && book->name != "minecraft:air") {
        if (auto encoded = itemCompound(*book, mappings, maps)) {
            put(output, "hasBook", integer(Type::byte, 1));
            put(output, "book", std::move(*encoded));
            put(output, "totalPages", integer(Type::integer, book->book ? book->book->pageCount : 0));
            return;
        }
    }
    put(output, "hasBook", integer(Type::byte, 0));
}

void addBlockItem(Compound& output, std::string_view name, std::optional<Tag> tag,
                  const ItemPrototypes& mappings, const JavaItemFormat& format, const MapIndices& maps) {
    if (!tag) return;
    const auto item = readItem(*tag, format);
    addEmbeddedItem(output, name, &item, mappings, maps);
}

Inventory readPositionalInventory(std::optional<Tag> items, const JavaItemFormat& format, std::uint8_t slots) {
    Inventory inventory;
    if (items) {
        std::uint8_t index = 0;
        items->forEachListEntry(Type::compound, [&](Tag tag) {
            auto item = readItem(tag, format);
            if (item.name == "minecraft:air") return;
            const auto slot = tag.child("Slot", Type::byte);
            const auto id = slot ? static_cast<std::uint8_t>(slot->asByte()) : index;
            ++index;
            if (id < slots) inventory.insert_or_assign(id, std::move(item));
        });
    }
    return inventory;
}

void addPositionalItems(Compound& output, Tag tile, std::string_view kind, const ItemPrototypes& mappings,
                        const JavaItemFormat& format, const MapIndices& maps) {
    const bool campfire = kind == "Campfire";
    const std::uint8_t slots = campfire ? 4 : kind == "Shelf" ? 3 : 6;
    const auto inventory = readPositionalInventory(tile.child("Items", Type::list), format, slots);
    if (!campfire) {
        output.emplace_back("Items", positionalItems(inventory, slots, mappings, maps));
        return;
    }
    std::array<std::int32_t, 4> times{};
    if (const auto cookingTimes = tile.child("CookingTimes", Type::intArray)) {
        const auto count = cookingTimes->intArraySize();
        for (const auto& entry : inventory) {
            const auto slot = entry.first;
            if (slot < count) times[slot] = cookingTimes->intAt(slot);
        }
    }
    addCampfireItems(output, inventory, times, mappings, maps);
}

void addDecoratedPot(Compound& output, Tag tile, const ItemPrototypes& mappings,
                     const JavaItemFormat& format, const MapIndices& maps) {
    auto sherds = plainSherds;
    const auto count = applySherds(potTileSherds(tile), sherds);
    if (!format.convertItems) std::fill_n(sherds.begin(), count, "minecraft:air");
    output.emplace_back(format.bedrockProtocol < 588 ? "shards" : "sherds", encodeSherds(sherds, mappings));
    if (format.bedrockProtocol >= 630 && (count == 0 || count == sherds.size())) {
        addBlockItem(output, "item", tile.child("item", Type::compound), mappings, format, maps);
    }
}

std::int64_t brewingValue(Tag tile, std::string_view key, int fallback = 0) {
    const auto value = tile.child(key);
    if (!value) return fallback;
    if (value->type() != Type::byte && value->type() != Type::shortInteger && value->type() != Type::integer) {
        throw std::runtime_error("Invalid Java brewing stand counter");
    }
    return value->asInteger();
}

void addBrewingTimers(Compound& output, std::optional<Tag> tile) {
    output.emplace_back("FuelAmount", integer(Type::shortInteger, tile ? brewingValue(*tile, "Fuel") : 0));
    output.emplace_back("FuelTotal", integer(Type::shortInteger, tile ? brewingValue(*tile, "total_fuel", 20) : 20));
    output.emplace_back("CookTime", integer(Type::shortInteger, tile ? brewingValue(*tile, "BrewTime") : 0));
}

void addFurnaceTimers(Compound& output, std::optional<Tag> tile, bool legacy) {
    // The flattened reader only retains the burn timer under its newer field name.
    const auto burning = legacy ? "BurnTime" : "lit_time_remaining";
    const auto cooking = !legacy && tile && tile->child("cooking_time_spent") ? "cooking_time_spent" : "CookTime";
    const auto duration = !legacy && tile && tile->child("lit_total_time") ? "lit_total_time" : "CookTimeTotal";
    output.emplace_back("BurnTime", integer(Type::shortInteger, tile ? furnaceTime(*tile, burning) : 0));
    output.emplace_back("CookTime", integer(Type::shortInteger, tile ? furnaceTime(*tile, cooking) : 0));
    output.emplace_back("BurnDuration", integer(Type::shortInteger, tile ? furnaceTime(*tile, duration) : 0));
}

void addSpawner(Compound& output, Tag tile, const JavaItemFormat& format,
                const ConversionDiagnosticSink& reportMissing) {
    constexpr std::pair<std::string_view, int> settings[]{
        {"Delay", 20}, {"SpawnRange", 4}, {"MaxSpawnDelay", 800}, {"MinSpawnDelay", 200},
        {"SpawnCount", 4}, {"RequiredPlayerRange", 16}, {"MaxNearbyEntities", 6}
    };
    for (const auto& [key, fallback] : settings) {
        const auto value = tile.child(key, Type::shortInteger);
        output.emplace_back(key, integer(Type::shortInteger, value ? value->asInteger() : fallback));
    }

    const auto data = tile.child("SpawnData", Type::compound);
    if (!data) return;
    auto entityId = data->child("id", Type::string);
    if (!entityId && !format.legacyIds) {
        if (const auto entity = data->child("entity", Type::compound)) entityId = entity->child("id", Type::string);
    }
    if (const auto mapped = bedrockEntityName(format, entityId, reportMissing)) {
        output.emplace_back("EntityIdentifier", string(*mapped));
    }
}

void addStructure(Compound& output, Tag tile, const JavaItemFormat& format) {
    const auto readString = [&](std::string_view key) {
        const auto value = tile.child(key, Type::string);
        return value ? value->asString() : std::string_view{};
    };
    const auto flag = [&](std::string_view key, bool fallback) {
        const auto value = tile.child(key, Type::byte);
        return integer(Type::byte, value ? value->asByte() == 1 : fallback);
    };
    const auto indexOf = [](auto values, std::string_view name) {
        const auto entry = std::ranges::find(values, name);
        return entry == values.end() ? 0 : entry - values.begin();
    };
    output.emplace_back("structureName", string(javaStringToUtf8(readString("name"))));
    output.emplace_back("dataField", string(javaStringToUtf8(readString("metadata"))));
    constexpr std::array<std::pair<std::string_view, std::string_view>, 6> bounds{{
        {"posX", "xStructureOffset"}, {"posY", "yStructureOffset"}, {"posZ", "zStructureOffset"},
        {"sizeX", "xStructureSize"}, {"sizeY", "yStructureSize"}, {"sizeZ", "zStructureSize"}
    }};
    for (const auto& [source, target] : bounds) {
        const auto value = tile.child(source, Type::integer);
        output.emplace_back(target, integer(Type::integer, value ? value->asInt() : 0));
    }
    constexpr std::array<std::string_view, 4> modes{"DATA", "SAVE", "LOAD", "CORNER"};
    constexpr std::array<std::string_view, 4> rotations{"NONE", "CLOCKWISE_90", "CLOCKWISE_180", "COUNTERCLOCKWISE_90"};
    constexpr std::array<std::string_view, 3> mirrors{"NONE", "LEFT_RIGHT", "FRONT_BACK"};
    output.emplace_back("data", integer(Type::integer, indexOf(modes, readString("mode"))));
    output.emplace_back("rotation", integer(Type::byte, indexOf(rotations, readString("rotation"))));
    output.emplace_back("mirror", integer(Type::byte, indexOf(mirrors, readString("mirror"))));
    output.emplace_back("ignoreEntities", flag("ignoreEntities", !format.legacyIds));
    output.emplace_back("includePlayers", integer(Type::byte, 0));
    output.emplace_back("removeBlocks", integer(Type::byte, 0));
    const bool extended = !format.legacyIds || field(format.rules, "javaVersion", Type::integer).asInt() >= 510;
    output.emplace_back("isPowered", extended ? flag("powered", false) : integer(Type::byte, 0));
    output.emplace_back("showBoundingBox", extended ? flag("showboundingbox", true) : integer(Type::byte, 1));
    const auto integrity = extended ? tile.child("integrity", Type::floatNumber) : std::nullopt;
    const auto seed = extended ? tile.child("seed", Type::longInteger) : std::nullopt;
    output.emplace_back("integrity", floating((integrity ? static_cast<float>(integrity->asReal()) : 1.0f) * 100.0f));
    output.emplace_back("seed", integer(Type::longInteger, seed ? seed->asInteger() : 0));
    if (format.bedrockProtocol >= 388) {
        output.emplace_back("redstoneSaveMode", integer(Type::integer, 0));
    }
    if (field(format.rules, "structurePlayerId", Type::byte).asByte() == 1) {
        output.emplace_back("lastTouchedPlayerId", integer(Type::longInteger, 0));
    }
    if (format.bedrockProtocol >= 440) {
        output.emplace_back("animationMode", integer(Type::byte, 0));
        output.emplace_back("animationSeconds", floating(0.0f));
    }
}

void addJigsaw(Compound& output, Tag tile, bool priorities) {
    constexpr std::string_view empty = "minecraft:empty";
    const auto writeText = [&](std::string_view source, std::string_view target, std::string_view fallback) {
        const auto value = tile.child(source, Type::string);
        output.emplace_back(target, string(value ? javaStringToUtf8(value->asString()) : std::string(fallback)));
    };
    writeText("name", "name", empty);
    writeText("target", "target", empty);
    writeText("pool", "target_pool", empty);
    writeText("final_state", "final_state", "minecraft:air");
    const auto joint = tile.child("joint", Type::string);
    output.emplace_back("joint", string(joint && joint->asString() == "aligned" ? "aligned" : "rollable"));
    for (const auto name : {"selection_priority", "placement_priority"}) {
        const auto value = priorities ? tile.child(name, Type::integer) : std::nullopt;
        output.emplace_back(name, integer(Type::integer, value ? value->asInt() : 0));
    }
}

void addComparator(Compound& output, Tag tile) {
    const auto signal = tile.child("OutputSignal", Type::integer);
    output.emplace_back("OutputSignal", integer(Type::integer, signal ? signal->asInt() : 0));
}

void addCrafter(Compound& output, std::optional<Tag> tile) {
    unsigned mask = 0;
    if (const auto slots = tile ? tile->child("disabled_slots", Type::intArray) : std::nullopt) {
        const auto count = slots->intArraySize();
        for (std::size_t index = 0; index < count; ++index) {
            // Java masks shift distances to five bits for int operands.
            mask |= 1U << (static_cast<unsigned>(slots->intAt(index)) & 31U);
        }
    }
    const auto ticks = tile ? tile->child("crafting_ticks_remaining", Type::integer) : std::nullopt;
    output.emplace_back("disabled_slots", integer(Type::shortInteger, mask & 0xFFFF));
    output.emplace_back("crafting_ticks_remaining", integer(Type::integer, ticks ? ticks->asInt() : 0));
}

void addSign(Compound& output, Tag tile, std::int32_t protocol) {
    auto front = signFace(tile.child("front_text", Type::compound).value_or(tile), protocol);
    if (protocol >= 582) {
        const auto waxed = tile.child("is_waxed", Type::byte);
        output.emplace_back("IsWaxed", integer(Type::byte, waxed && waxed->asByte() == 1));
        output.emplace_back("FrontText", Value{Type::compound, compoundBytes(front)});
        output.emplace_back("BackText", Value{Type::compound, compoundBytes(signFace(tile.child("back_text", Type::compound), protocol))});
    } else {
        for (auto& field : front) output.push_back(std::move(field));
    }
}

Bytes convertBlockEntity(Tag tile, const ItemPrototypes& mappings, std::string_view bedrockId, std::string_view state,
                         BlockEntityPosition position, const JavaItemFormat& format, const MapIndices& maps) {
    const auto protocol = format.bedrockProtocol;
    if (protocol < 974) {
        constexpr std::pair<std::string_view, int> firstVersion[]{
            {"Beehive", 407}, {"SculkSensor", 440}, {"SculkCatalyst", 465}, {"SculkShrieker", 465},
            {"HangingSign", 560}, {"ChiseledBookshelf", 560}, {"BrushableBlock", 575}, {"DecoratedPot", 575},
            {"CalibratedSculkSensor", 582}, {"Crafter", 630}, {"TrialSpawner", 649}, {"Vault", 662},
            {"CreakingHeart", 766}, {"CopperGolemStatue", 843}, {"Shelf", 843}, {"PotentSulfurBlock", 974}
        };
        if (std::ranges::any_of(firstVersion, [&](const auto& entry) {
            return bedrockId == entry.first && protocol < entry.second;
        })) {
            if (bedrockId == "Beehive" && mappings.reportMissing) {
                mappings.reportMissing("BLOCK_ENTITY", "BeehiveBlockEntity");
            }
            return {};
        }
    }
    Compound output;
    output.emplace_back("id", string(bedrockId));
    output.emplace_back("x", integer(Type::integer, position.x));
    output.emplace_back("y", integer(Type::integer, position.y));
    output.emplace_back("z", integer(Type::integer, position.z));
    output.emplace_back("isMovable", integer(Type::byte, 0));
    if (bedrockId == "Banner") {
        // Chunker deliberately omits CustomName when writing Bedrock banners.
        addBanner(output, tile, state, format);
        return namedCompound(output);
    }
    if (bedrockId == "Sign" || bedrockId == "HangingSign") {
        addSign(output, tile, protocol);
        return namedCompound(output);
    }
    if (bedrockId == "Skull") {
        addSkull(output, tile, state, format.legacyIds);
        return namedCompound(output);
    }
    if (bedrockId == "Beehive" || bedrockId == "Bell" || bedrockId == "EndPortal"
            || bedrockId == "DaylightDetector" || bedrockId == "Conduit"
            || bedrockId == "SculkCatalyst" || bedrockId == "SculkShrieker") {
        return namedCompound(output);
    }
    if (bedrockId == "SculkSensor" || bedrockId == "CalibratedSculkSensor") {
        addSculkListener(output);
        return namedCompound(output);
    }
    if (bedrockId == "EndGateway") {
        const auto age = tile.child("Age", Type::longInteger);
        const auto exit = tile.child("exit_portal", Type::intArray);
        Bytes coordinates;
        for (std::size_t axis = 0; axis < 3; ++axis) {
            little(coordinates, static_cast<std::uint32_t>(exit ? exit->intAt(axis) : 0), 4);
        }
        output.emplace_back("Age", integer(Type::integer, age ? age->asInteger() : 0));
        output.emplace_back("ExitPortal", list(Type::integer, 3, std::move(coordinates)));
        return namedCompound(output);
    }
    if (bedrockId == "Bed") {
        auto name = state.substr(10, state.find('[') - 10);
        name.remove_suffix(4); // _bed
        auto color = dyeColor(name);
        if (format.legacyIds) {
            if (const auto legacy = tile.child("color", Type::integer); legacy && legacy->asInt() >= 0 && legacy->asInt() < 16) {
                color = legacy->asInt();
            }
        }
        if (color < 0) throw std::runtime_error("Unsupported Java bed color");
        output.emplace_back("color", integer(Type::byte, color));
        return namedCompound(output);
    }
    if (bedrockId == "Comparator") {
        addComparator(output, tile);
        return namedCompound(output);
    }
    if (bedrockId == "MobSpawner") {
        addSpawner(output, tile, format, mappings.reportMissing);
        return namedCompound(output);
    }
    if (bedrockId == "StructureBlock") {
        addStructure(output, tile, format);
        return namedCompound(output);
    }
    if (bedrockId == "Campfire" || bedrockId == "ChiseledBookshelf") {
        addPositionalItems(output, tile, bedrockId, mappings, format, maps);
        return namedCompound(output);
    }
    if (bedrockId == "Jukebox") {
        addBlockItem(output, "RecordItem", tile.child("RecordItem", Type::compound), mappings, format, maps);
        return namedCompound(output);
    }
    if (bedrockId == "Lectern") {
        const auto page = tile.child("Page", Type::integer);
        const auto source = tile.child("Book", Type::compound);
        const auto book = source ? std::optional{readItem(*source, format)} : std::nullopt;
        addLecternContents(output, page ? page->asInt() : 0, book ? &*book : nullptr, mappings, maps);
        return namedCompound(output);
    }
    if (bedrockId == "DecoratedPot") {
        addDecoratedPot(output, tile, mappings, format, maps);
        return namedCompound(output);
    }
    if (bedrockId == "BrushableBlock") {
        const auto direction = tile.child("hit_direction", Type::byte);
        output.emplace_back("type", string(state.substr(0, state.find('['))));
        output.emplace_back("brush_direction", integer(Type::byte, direction ? direction->asByte() : 6));
        output.emplace_back("brush_count", integer(Type::integer, 0));
        addBlockItem(output, "item", tile.child("item", Type::compound), mappings, format, maps);
        if (const auto loot = bedrockLootTable(tile, false, format)) output.emplace_back("LootTable", string(*loot));
        return namedCompound(output);
    }
    if (const auto name = tile.child("CustomName")) {
        output.emplace_back("CustomName", string(javaLegacyText(*name)));
    }
    if (bedrockId == "EnchantTable" || bedrockId == "TrialSpawner" || bedrockId == "Vault" ||
        bedrockId == "CreakingHeart" || bedrockId == "PotentSulfurBlock") {
        return namedCompound(output);
    }
    if (bedrockId == "JigsawBlock") {
        addJigsaw(output, tile, format.components);
        return namedCompound(output);
    }
    if (bedrockId == "CopperGolemStatue") {
        constexpr std::array<std::string_view, 4> poses{"standing", "sitting", "running", "star"};
        const auto pose = std::ranges::find(poses, blockProperty(state, "copper_golem_pose"));
        output.emplace_back("Pose", integer(Type::integer, pose == poses.end() ? 0 : pose - poses.begin()));
        return namedCompound(output);
    }
    if (bedrockId == "Shelf") {
        addPositionalItems(output, tile, bedrockId, mappings, format, maps);
        return namedCompound(output);
    }
    if (bedrockId == "CommandBlock") {
        addCommandBlock(output, tile);
        return namedCompound(output);
    }
    if (bedrockId == "Beacon") {
        addBeacon(output, tile, format, mappings.reportMissing);
        return namedCompound(output);
    }
    if (bedrockId == "BrewingStand") {
        output.emplace_back("Items", containerInventory(tile, mappings, format, maps, brewingSlots.size(), brewingSlots));
        addBrewingTimers(output, tile);
        return namedCompound(output);
    }
    const bool furnace = bedrockId == "Furnace" || bedrockId == "BlastFurnace" || bedrockId == "Smoker";
    const bool crafter = bedrockId == "Crafter";
    const bool nineSlots = crafter || bedrockId == "Dispenser" || bedrockId == "Dropper";
    const auto slots = furnace ? 3 : bedrockId == "Hopper" ? 5 : nineSlots ? 9 : 27;
    output.emplace_back("Items", containerInventory(tile, mappings, format, maps, slots));
    if (furnace) {
        addFurnaceTimers(output, tile, format.legacyIds);
    } else {
        if (bedrockId != "Hopper" && bedrockId != "EnderChest") {
            if (const auto loot = bedrockLootTable(tile, true, format)) output.emplace_back("LootTable", string(*loot));
        }
        if (crafter) addCrafter(output, tile);
        if (bedrockId == "Chest") addChestPair(output, state, position);
        if (bedrockId == "ShulkerBox") {
            constexpr std::array<std::string_view, 6> directions{"down", "up", "north", "south", "west", "east"};
            const auto facing = std::ranges::find(directions, blockProperty(state, "facing"));
            if (facing == directions.end()) throw std::runtime_error("Invalid Java shulker box facing");
            output.emplace_back("facing", integer(Type::byte, facing - directions.begin()));
        }
    }
    return namedCompound(output);
}

std::array<std::int32_t, 3> hangingTile(Tag entity) {
    std::array<double, 3> position{};
    if (auto pos = entity.child("Pos", Type::list); pos && pos->listSize(Type::doubleNumber) >= 3) {
        std::size_t index = 0;
        pos->forEachListEntry(Type::doubleNumber, [&](Tag component) {
            if (index < position.size()) position[index++] = component.asReal();
        });
    }
    constexpr std::array names{"TileX", "TileY", "TileZ"};
    std::array<std::int32_t, 3> tile{};
    const auto blockPosition = entity.child("block_pos", Type::intArray);
    for (std::size_t i = 0; i < tile.size(); ++i) {
        if (blockPosition) {
            tile[i] = blockPosition->intAt(i);
        } else if (const auto coordinate = entity.child(names[i], Type::integer)) {
            tile[i] = coordinate->asInt();
        } else {
            const auto value = std::floor(position[i]);
            if (!std::isfinite(value) || value <= INT32_MIN || value >= INT32_MAX) {
                throw std::runtime_error("Invalid Java hanging entity position");
            }
            tile[i] = static_cast<std::int32_t>(value);
        }
        if (tile[i] == INT32_MAX) throw std::runtime_error("Hanging entity tile position exceeds the supported range");
    }

    return tile;
}

EncodedFrame convertFrame(Tag entity, const ItemPrototypes& items, bool glowing, const JavaItemFormat& format, const MapIndices& maps) {
    const auto [x, y, z] = hangingTile(entity);
    auto facing = entity.child("facing", Type::byte);
    if (!facing) facing = entity.child("Facing", Type::byte);
    const auto rawFacing = facing ? facing->asByte() : 0;
    constexpr std::array legacyDirections{3, 4, 2, 5};
    const auto direction = rawFacing < 0 ? 2 : format.legacyIds ? legacyDirections[rawFacing % 4] : rawFacing % 6;
    if (glowing && format.bedrockProtocol < 440) {
        if (const auto item = entity.child("Item", Type::compound)) readItem(*item, format);
        return {x, y, z, static_cast<std::uint8_t>(direction), glowing, {}};
    }
    Compound fields{
        {"id", string(glowing ? "GlowItemFrame" : "ItemFrame")},
        {"x", integer(Type::integer, x)}, {"y", integer(Type::integer, y)}, {"z", integer(Type::integer, z)},
        {"isMovable", integer(Type::byte, 0)}
    };
    if (auto item = entity.child("Item", Type::compound)) {
        const auto source = readItem(*item, format);
        if (source.name != "minecraft:air") {
            if (auto encoded = itemCompound(source, items, maps)) fields.emplace_back("Item", std::move(*encoded));
        }
    }
    const auto rotation = entity.child("ItemRotation", Type::byte);
    const auto angle = rotation ? rotation->asByte() : 0;
    fields.emplace_back("ItemRotation", format.bedrockProtocol >= 388
        ? floating(angle * 45.0f) : integer(Type::byte, angle));
    return {x, y, z, static_cast<std::uint8_t>(direction < 0 ? 2 : direction), glowing, namedCompound(fields)};
}

void addActorId(Compound& fields, std::uint32_t actorId) {
    const auto uniqueId = std::bit_cast<std::int64_t>(0xffffffff00000000ULL | actorId);
    fields.emplace_back("UniqueID", integer(Type::longInteger, uniqueId));
}

Bytes convertCushion(Tag entity, std::uint32_t actorId) {
    const auto color = entity.child("color", Type::string);
    const auto dye = color ? dyeColor(color->asString()) : -1;
    Compound fields{
        {"identifier", string("minecraft:cushion")},
        {"Pos", convertVector(entity, "Pos", Type::doubleNumber, 3)},
        {"Motion", convertVector(entity, "Motion", Type::doubleNumber, 3)},
        {"Rotation", convertVector(entity, "Rotation", Type::floatNumber, 2)},
        {"Variant", integer(Type::integer, 15 - std::max(dye, 0))}
    };
    addActorId(fields, actorId);
    return namedCompound(fields);
}

Bytes convertPainting(Tag entity, Tag motives, std::uint32_t actorId, std::int32_t protocol,
                      std::int32_t columnX, std::int32_t columnZ, bool connectAdjacentChunks) {
    auto variant = entity.child("variant", Type::string);
    if (!variant) variant = entity.child("Motive", Type::string);
    auto name = variant ? variant->asString() : std::string_view{"minecraft:kebab"};
    auto motive = motives.child(name, Type::compound);
    if (!motive && name.find(':') == std::string_view::npos) {
        motive = motives.child("minecraft:" + std::string(name), Type::compound);
    }
    const auto type = motive ? *motive : field(motives, "minecraft:kebab", Type::compound);
    const auto width = field(type, "width", Type::integer).asInt();
    const auto height = field(type, "height", Type::integer).asInt();
    const auto motif = field(type, "name", Type::string).asString();

    auto facing = entity.child("facing", Type::byte);
    if (!facing) facing = entity.child("Facing", Type::byte);
    // Java serializes the four directions as south, west, north, east.
    auto direction = facing ? facing->asByte() % 4 : 0;
    if (direction < 0) direction = 2;

    auto tile = hangingTile(entity);

    if (height % 2 == 0) ++tile[1];
    if (width % 2 == 0 && direction == 0) ++tile[0];
    if (width % 2 == 0 && direction == 1) ++tile[2];
    const auto side = width % 2 == 0 ? 0.0 : 0.5;
    constexpr double near = 0.03125;
    constexpr double far = 0.96875;
    const std::array<std::array<double, 2>, 4> offsets{{{side, near}, {far, side}, {side, far}, {near, side}}};
    const std::array<double, 3> adjusted{tile[0] + offsets[direction][0],
        tile[1] + (height % 2 == 0 ? 0.0 : 0.5), tile[2] + offsets[direction][1]};
    Bytes xyz;
    for (auto component : adjusted) little(xyz, std::bit_cast<std::uint32_t>(static_cast<float>(component)), 4);

    Compound fields;
    fields.emplace_back("identifier", string("minecraft:painting"));
    const auto dx = static_cast<std::int64_t>(tile[0] >> 4) - columnX;
    const auto dz = static_cast<std::int64_t>(tile[2] >> 4) - columnZ;
    const bool needsNeighbour = (dx == 0 && (dz == -1 || dz == 1)) || (dz == 0 && (dx == -1 || dx == 1));
    // With block connections enabled, Chunker's Bedrock writer queues this
    // transform after the column's pending transforms have already run.
    auto position = connectAdjacentChunks && needsNeighbour ? convertVector(entity, "Pos", Type::doubleNumber, 3)
                                   : list(Type::floatNumber, 3, std::move(xyz));
    fields.emplace_back("Pos", std::move(position));
    fields.emplace_back("Motion", convertVector(entity, "Motion", Type::doubleNumber, 3));
    fields.emplace_back("Rotation", convertVector(entity, "Rotation", Type::floatNumber, 2));
    fields.emplace_back(protocol > 649 ? "Motif" : "Motive", string(motif));
    fields.emplace_back("Direction", integer(Type::byte, direction));
    if (protocol >= 503) addActorId(fields, actorId);
    return namedCompound(fields);
}

std::optional<Bytes> convertPlayer(std::optional<Tag> player, const ItemPrototypes& mappings, const JavaItemFormat& format,
                                   const DimensionRegistry& dimensions) {
    if (!player) return std::nullopt;
    auto inventory = readInventory(player->child("Inventory", Type::list), format);
    if (auto equipment = player->child("equipment", Type::compound)) {
        constexpr std::array<std::pair<std::uint8_t, std::string_view>, 5> slots{{
            {100, "feet"}, {101, "legs"}, {102, "chest"}, {103, "head"}, {150, "offhand"}
        }};
        for (const auto& [slot, name] : slots) {
            if (auto item = equipment->child(name, Type::compound)) {
                inventory.insert_or_assign(slot, readItem(*item, format));
            }
        }
    }

    // Chunker reads the local player before the level has supplied its map index.
    const MapIndices maps;
    auto mainInventory = playerInventory(mappings, inventory, maps);
    Bytes armor, offhand;
    const auto append = [&](Bytes& dest, std::uint8_t slot) {
        const auto found = inventory.find(slot);
        const Item air{"minecraft:air"};
        const auto& item = found == inventory.end() ? air : found->second;
        return appendItemPayload(dest, mappings, item, std::nullopt, maps);
    };
    std::size_t armorCount = 0;
    for (int i = 103; i >= 100; --i) {
        if (append(armor, static_cast<std::uint8_t>(i))) ++armorCount;
    }
    const auto offhandCount = append(offhand, 150) ? 1 : 0;

    auto gameMode = player->child("playerGameType", Type::integer);
    const auto mode = bedrockGameMode(gameMode ? gameMode->asInt() : 0, format.bedrockProtocol);
    Compound fields;
    fields.emplace_back("Pos", convertVector(*player, "Pos", Type::doubleNumber, 3, 1.62001f));
    fields.emplace_back("Motion", convertVector(*player, "Motion", Type::doubleNumber, 3));
    fields.emplace_back("Rotation", convertVector(*player, "Rotation", Type::floatNumber, 2));
    fields.emplace_back("Inventory", std::move(mainInventory));
    fields.emplace_back("Armor", list(Type::compound, armorCount, std::move(armor)));
    fields.emplace_back("Offhand", list(Type::compound, offhandCount, std::move(offhand)));
    fields.emplace_back("DimensionId", integer(Type::integer, dimensions.fromJava(player->child("Dimension")).id));
    fields.emplace_back("PlayerGameMode", integer(Type::integer, mode));
    const auto limit = std::numeric_limits<float>::max();
    Compound movement{
        {"Base", floating(0.1f)}, {"Current", floating(0.1f)},
        {"DefaultMax", floating(limit)}, {"DefaultMin", floating(0)},
        {"Max", floating(limit)}, {"Min", floating(0)}, {"Name", string("minecraft:movement")}
    };
    fields.emplace_back("Attributes", list(Type::compound, 1, compoundBytes(movement)));
    return namedCompound(fields);
}

} // namespace

namespace {

// The Bedrock dimension table is serialized in the order of Chunker's Java HashMap.
class DimensionNameOrder {
public:
    explicit DimensionNameOrder(std::span<const Dimension> dimensions) : dimensions_(dimensions), bins_(16) {
        nodes_.reserve(dimensions.size());
        for (const auto& dimension : dimensions) add(dimension.identifier);
    }

    template<class Visitor>
    void forEach(Visitor&& visit) const {
        for (const auto& bin : bins_) {
            for (const auto index : bin.order) visit(index);
        }
    }

private:
    static constexpr auto none = std::numeric_limits<std::size_t>::max();
    struct Node {
        std::uint32_t hash;
        std::size_t parent = none;
        std::array<std::size_t, 2> child{none, none};
        bool red = true;
    };
    struct Bin {
        std::vector<std::size_t> order;
        bool tree = false;
    };

    bool red(std::size_t node) const {
        return node != none && nodes_[node].red;
    }

    void rotate(std::size_t& root, std::size_t pivot, unsigned direction) {
        auto& lowered = nodes_[pivot];
        const auto raisedIndex = lowered.child[1 - direction];
        auto& raised = nodes_[raisedIndex];
        lowered.child[1 - direction] = raised.child[direction];
        if (raised.child[direction] != none) nodes_[raised.child[direction]].parent = pivot;
        raised.parent = lowered.parent;
        if (raised.parent == none) root = raisedIndex;
        else {
            auto& parent = nodes_[raised.parent];
            parent.child[parent.child[1] == pivot] = raisedIndex;
        }
        raised.child[direction] = pivot;
        lowered.parent = raisedIndex;
    }

    void balance(std::size_t& root, std::size_t node) {
        while (red(nodes_[node].parent)) {
            auto parent = nodes_[node].parent;
            const auto grandparent = nodes_[parent].parent;
            const unsigned side = nodes_[grandparent].child[1] == parent;
            const auto uncle = nodes_[grandparent].child[1 - side];
            if (red(uncle)) {
                nodes_[parent].red = false;
                nodes_[uncle].red = false;
                nodes_[grandparent].red = true;
                node = grandparent;
                continue;
            }
            if (nodes_[parent].child[1 - side] == node) {
                rotate(root, parent, side);
                node = parent;
                parent = nodes_[node].parent;
            }
            nodes_[parent].red = false;
            nodes_[grandparent].red = true;
            rotate(root, grandparent, 1 - side);
        }
        nodes_[root].red = false;
    }

    // Ordering within a tree uses Java's signed hash and then String comparison.
    std::size_t insertTreeNode(std::size_t& root, std::size_t index) {
        const auto hash = nodes_[index].hash;
        nodes_[index] = Node{hash};
        std::size_t parent = none;
        auto* next = &root;
        while (*next != none) {
            parent = *next;
            auto& branch = nodes_[parent];
            const bool right = hash == branch.hash
                ? dimensions_[index].identifier > dimensions_[parent].identifier
                : static_cast<std::int32_t>(hash) > static_cast<std::int32_t>(branch.hash);
            next = &branch.child[right];
        }
        *next = index;
        nodes_[index].parent = parent;
        balance(root, index);
        return parent;
    }

    static void moveRootFirst(Bin& bin, std::size_t root) {
        const auto at = std::ranges::find(bin.order, root);
        std::rotate(bin.order.begin(), at, std::next(at));
    }

    void treeify(Bin& bin) {
        bin.tree = true;
        auto root = none;
        for (const auto index : bin.order) insertTreeNode(root, index);
        moveRootFirst(bin, root);
    }

    void grow() {
        const auto oldCapacity = bins_.size();
        std::vector<Bin> enlarged(oldCapacity * 2);
        for (std::size_t index = 0; index < oldCapacity; ++index) {
            auto& low = enlarged[index];
            auto& high = enlarged[index + oldCapacity];
            for (const auto node : bins_[index].order) {
                auto& destination = (nodes_[node].hash & oldCapacity) == 0 ? low : high;
                destination.order.push_back(node);
            }
            if (!bins_[index].tree) continue;
            const bool split = !low.order.empty() && !high.order.empty();
            for (auto* bin : {&low, &high}) {
                if (bin->order.size() <= 6) continue;
                if (split) treeify(*bin);
                else bin->tree = true;
            }
        }
        bins_ = std::move(enlarged);
    }

    void add(std::string_view name) {
        std::uint32_t hash = 0;
        for (const unsigned char character : name) hash = hash * 31 + character;
        hash ^= hash >> 16;
        const auto index = nodes_.size();
        nodes_.push_back(Node{hash});
        auto& bin = bins_[hash & (bins_.size() - 1)];
        if (bin.tree) {
            auto root = bin.order.front();
            const auto parent = insertTreeNode(root, index);
            bin.order.insert(std::next(std::ranges::find(bin.order, parent)), index);
            moveRootFirst(bin, root);
        } else {
            bin.order.push_back(index);
            if (bin.order.size() > 8) {
                if (bins_.size() < 64) grow();
                else treeify(bin);
            }
        }
        if (nodes_.size() > bins_.size() * 3 / 4) grow();
    }

    std::span<const Dimension> dimensions_;
    std::vector<Node> nodes_;
    std::vector<Bin> bins_;
};

Bytes dimensionNameTable(const DimensionRegistry& registry) {
    if (std::ranges::none_of(registry.dimensions, [](const auto& dimension) { return dimension.id >= 1000; })) return {};
    Compound entries;
    DimensionNameOrder(registry.dimensions).forEach([&](std::size_t index) {
        const auto mapped = registry.targets[index];
        if (!mapped) return;
        const auto& dimension = registry.dimensions[*mapped];
        if (dimension.id >= 1000) put(entries, dimension.identifier, integer(Type::integer, dimension.id));
    });
    if (entries.empty()) return {};
    return namedCompound({{"entries", {Type::compound, compoundBytes(entries)}}});
}

BedrockLevelData convertSettings(const std::filesystem::path& javaLevel, const std::filesystem::path& manifest,
                                 bool includePlayer, std::optional<ConversionOptions> suppliedOptions = std::nullopt,
                                 ConversionDiagnosticSink reportMissing = {},
                                 const WorldSettingsOverrides* overrides = nullptr,
                                 ConversionDiagnosticSink reportConversionWarning = {}) {
    const auto data = decodeJava(JavaCompression::gzip, readFile(javaLevel), maxLevelBytes);
    const auto input = javaCompound(data);
    const auto version = lookup(input, "Version.Id");
    auto manifestData = readLevelRules(manifest);
    const auto rules = Tag::root(manifestData, std::endian::little);
    const auto versions = ConversionVersions::fromTables(
        field(rules, "javaVersion", Type::integer).asInt(),
        field(rules, "bedrockVersion", Type::integer).asInt());
    versions.validate();
    const auto anvil = input.child("version", Type::integer);
    const auto matches = version ? version->asInt() == versions.java
                                 : versions.java == 0 && anvil && anvil->asInt() == 19133;
    if (!matches) throw std::runtime_error("Java level DataVersion does not match the conversion rules");

    auto defaults = field(rules, "defaults", Type::compound);
    auto output = copyCompound(defaults);
    constexpr int firstSidecars = 4786;
    const bool namespaced = versions.java >= firstSidecars;
    const auto world = javaLevel.parent_path();
    const auto dataFolder = world / "data" / "minecraft";
    const auto gameFile = namespaced ? readWorldFile(dataFolder / "game_rules.dat") : Bytes{};
    const auto generationFile = namespaced ? readWorldFile(dataFolder / "world_gen_settings.dat") : Bytes{};
    const auto weatherFile = namespaced ? readWorldFile(dataFolder / "weather.dat") : Bytes{};
    const auto gameRules = versions.java >= 4671 ? sidecarOrLevel(gameFile, input, "game_rules") : std::nullopt;
    const auto generation = sidecarOrLevel(generationFile, input, "world_gen_settings");
    applyRules(output, rules, input, gameRules);
    applyWorldSettings(output, input, rules, versions,
                       namespaced && generation ? generation : input.child("WorldGenSettings", Type::compound));
    if (namespaced) {
        if (auto weather = sidecarOrLevel(weatherFile, input, "weather_data")) {
            if (auto rain = weather->child("rain_time", Type::integer)) {
                put(output, "rainTime", integer(Type::integer, rain->asInt()));
            }
        }
    }
    auto options = suppliedOptions ? std::move(*suppliedOptions) : ConversionOptions{};
    if (!suppliedOptions && includePlayer) {
        const auto load = [&](std::string_view file, auto member, const auto& apply) {
            if (overrides) {
                if (const auto& value = overrides->*member) {
                    apply(*value);
                    return;
                }
            }
            const auto path = world / file;
            if (!std::filesystem::exists(path)) return;
            const auto json = readFile(path);
            if (json.empty()) throw std::runtime_error("Invalid converter settings file");
            apply(std::string_view(reinterpret_cast<const char*>(json.data()), json.size()));
        };
        options.compact = overrides != nullptr;
        load("converter_settings.chunker.json", &WorldSettingsOverrides::converter,
             [&](auto json) { options = parseConversionOptions(json, false); });
        load("block_mappings.chunker.json", &WorldSettingsOverrides::blocks,
             [&](auto json) { parseBlockMappings(json, options); });
        load("dimension_mappings.chunker.json", &WorldSettingsOverrides::dimensions,
             [&](auto json) { parseDimensionMappings(json, options); });
        load("biome_mappings.chunker.json", &WorldSettingsOverrides::biomes,
             [&](auto json) { parseBiomeMappings(json, options); });
        load("world_settings.chunker.json", &WorldSettingsOverrides::world,
             [&](auto json) { parseWorldSettings(json, options); });
        load("pruning.chunker.json", &WorldSettingsOverrides::pruning,
             [&](auto json) { parsePruning(json, options); });
        load("custom_dimensions.chunker.json", &WorldSettingsOverrides::customDimensions,
             [&](auto json) { parseCustomDimensions(json, options); });
    }
    const bool experimentalHeight = versions.java >= 2724 && versions.java < 2860 && hasCavesAndCliffsDataPack(world);
    bool cavesAndCliffs = versions.java >= 2860 || experimentalHeight;
    if (experimentalHeight) put(output, "WorldVersion", integer(Type::integer, 1));
    applyWorldOverrides(output, rules, defaults, options, versions, cavesAndCliffs);
    applyExperiments(output, rules, input, options, versions, cavesAndCliffs);
    const auto generator = findField(output, "Generator");
    const auto normalGenerator = generator != output.end() && generator->second.type == Type::integer &&
        generator->second.bytes == integer(Type::integer, 1).bytes;
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    put(output, "LastPlayed", integer(Type::longInteger, std::chrono::duration_cast<std::chrono::seconds>(now).count()));

    const auto payload = compoundBytes(output);
    Bytes level;
    little(level, field(defaults, "StorageVersion", Type::integer).asInt(), 4);
    little(level, payload.size() + 3, 4);
    level.push_back(static_cast<std::uint8_t>(Type::compound));
    text(level, "");
    level.insert(level.end(), payload.begin(), payload.end());
    const auto chunkVersion = rules.child("chunkVersion", Type::byte);
    const auto blendingVersion = rules.child("blendingVersion", Type::byte);
    if ((!chunkVersion || !blendingVersion) && versions.bedrockProtocol > 671) {
        throw std::runtime_error("Missing column metadata in Bedrock world rules");
    }
    const auto metadataBytes = [&](std::string_view key) {
        auto tag = rules.child(key, Type::byteArray);
        if (!tag) return Bytes{};
        const auto bytes = tag->asByteArray();
        return Bytes(bytes.begin(), bytes.end());
    };
    auto hash = metadataBytes("chunkMetadataHash");
    auto dictionary = metadataBytes("chunkMetadataDictionary");
    if (versions.bedrockProtocol >= 2192 && (hash.size() != 8 || dictionary.empty())) {
        throw std::runtime_error("Missing or invalid Bedrock chunk metadata dictionary");
    }
    BedrockLevelData result{
        .versions = versions,
        .chunkVersion = static_cast<std::uint8_t>(chunkVersion ? chunkVersion->asByte() : 40),
        .blendingVersion = static_cast<std::uint8_t>(blendingVersion ? blendingVersion->asByte() : 5),
        .chunkMetadataHash = std::move(hash),
        .chunkMetadataDictionary = std::move(dictionary),
        .level = std::move(level),
        .cavesAndCliffs = cavesAndCliffs,
        .normalGenerator = normalGenerator,
        .options = std::move(options),
        .preserveDiagnostics = suppliedOptions.has_value(),
        .reportMissing = std::move(reportMissing),
        .reportConversionWarning = std::move(reportConversionWarning)
    };
    if (includePlayer) {
        result.dimensions = std::make_shared<DimensionRegistry>(world, namespaced, result.options);
        if (versions.bedrockProtocol > 944) result.dimensionTable = dimensionNameTable(*result.dimensions);
        if (const auto keys = rules.child("javaBlockEntityKeys", Type::compound)) {
            auto& registry = result.blockEntityRegistry.emplace();
            keys->forEachChild([&](std::string_view key, Tag) { registry.keys.emplace(key); });
            if (const auto legacy = rules.child("javaLegacyBlockEntityNames", Type::compound)) {
                legacy->forEachChild([&](std::string_view name, Tag key) { registry.legacyNames.emplace(name, key.asString()); });
            }
        }
        auto mappings = std::make_shared<ItemPrototypes>();
        mappings->properties = readItemPropertyRules(rules);
        field(rules, "items", Type::compound).forEachChild([&](std::string_view key, Tag item) {
            if (item.type() != Type::compound) throw std::runtime_error("Invalid Bedrock item prototype");
            mappings->encoded.insert_or_assign(key, itemPrototype(item));
        });
        if (const auto diagnostics = rules.child("itemDiagnostics", Type::compound)) {
            diagnostics->forEachChild([&](std::string_view key, Tag variants) {
                mappings->diagnostics.emplace(key, variants);
            });
        }
        mappings->reportMissing = result.reportMissing ? result.reportMissing : result.reportConversionWarning;
        const auto statePath = manifest.parent_path() / "block-states.nbt.zlib";
        if (result.options.blockRemappings && std::filesystem::is_regular_file(statePath)) {
            result.blockStateRules = [statePath, versions, rules = std::make_shared<std::optional<BedrockBlockStates>>()]
                () -> const BedrockBlockStates& {
                    if (!*rules) rules->emplace(statePath, versions);
                    return **rules;
                };
        }
        std::shared_ptr<CustomItemPrototypes> customItems;
        if (result.options.customIdentifiers) {
            customItems = std::make_shared<CustomItemPrototypes>();
            if (const auto stone = mappings->encoded.find("minecraft:stone"); stone != mappings->encoded.end()) {
                customItems->blockExample = stone->second.nbt.child("Block", Type::compound);
            }
        }
        const JavaItemFormat format{versions.java >= 3837, versions.java >= 4325, versions.java < 1519,
                                    versions.java < 169, versions.bedrockProtocol, rules, result.options.convertLootTables, result.options.convertItems,
                                    result.options.customIdentifiers, suppliedOptions.has_value(), result.reportMissing,
                                    result.options.blockRemappings, result.blockStateRules,
                                    result.options.blockRemappings ? std::make_shared<ItemRemappingCache>() : nullptr,
                                    std::move(customItems), mappings->properties, mappings->diagnostics,
                                    mappings->reportMissing, *result.dimensions};
        Bytes playerFile;
        if (namespaced) {
            if (const auto name = playerFileName(input)) {
                playerFile = readWorldFile(world / "players" / "data" / *name);
            }
        }
        result.player = convertPlayer(sidecarOrLevel(playerFile, input, "Player"), *mappings, format, *result.dimensions);
        if (mappings->properties.lodestoneTracking) {
            result.writeLodestones = [mappings](const BedrockRecordSink& sink) { mappings->lodestones.write(sink); };
        }
        // Keep the NBT backing storage alive so containers can use the same mappings.
        auto retained = std::make_shared<Bytes>(std::move(manifestData));
        const auto dimensionType = versions.bedrockProtocol <= 944 ? Type::byte : Type::integer;
        result.writeMaps = [retained, palette = rules.child("mapColors", Type::byteArray), dimensionType,
                            namespaced, dimensions = result.dimensions]
                (const std::filesystem::path& world, const BedrockRecordSink& sink) {
            return writeMaps(world, palette, dimensionType, namespaced, *dimensions, sink);
        };
        if (auto names = rules.child("entityDiagnosticNames", Type::compound); names && suppliedOptions) {
            result.entityDiagnosticName = [retained, names](std::string_view id) {
                const auto name = names->child(id, Type::string);
                return name ? name->asString() : std::string_view{};
            };
        }
        if (auto names = rules.child("biomeDiagnosticNames", Type::compound); names && suppliedOptions) {
            result.biomeDiagnosticName = [retained, names](std::string_view id) {
                const auto name = names->child(id, Type::string);
                return name ? name->asString() : std::string_view{};
            };
        }
        result.container = [retained, mappings, format]
                (Tag tile, std::string_view id, std::string_view state, BlockEntityPosition position, const MapIndices& maps) {
            return convertBlockEntity(tile, *mappings, id, state, position, format, maps);
        };
        result.frame = [retained, mappings, format](Tag entity, bool glowing, const MapIndices& maps) {
            return convertFrame(entity, *mappings, glowing, format, maps);
        };
        if (auto motives = rules.child("paintings", Type::compound)) {
            result.actor = [retained, motives, protocol = versions.bedrockProtocol,
                            connectAdjacentChunks = options.connectAdjacentChunks]
                    (Tag entity, std::string_view type, std::uint32_t actor, std::int32_t x, std::int32_t z) {
                if (type == "cushion") return convertCushion(entity, actor);
                return convertPainting(entity, *motives, actor, protocol, x, z, connectAdjacentChunks);
            };
        }
    }
    return result;
}

} // namespace

namespace {

std::filesystem::path customDimensionDirectory(const std::filesystem::path& root, std::string_view identifier) {
    const auto colon = identifier.find(':');
    if (colon == identifier.npos || colon == 0 || colon + 1 == identifier.size() ||
        identifier.substr(0, colon).find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_.-") != identifier.npos ||
        identifier.substr(colon + 1).find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_./-") != identifier.npos) {
        throw std::runtime_error("Invalid custom dimension identifier");
    }
    const auto nameSpace = identifier.substr(0, colon);
    const auto key = std::filesystem::path(identifier.substr(colon + 1));
    if (nameSpace == "." || nameSpace == ".." || key.is_absolute() ||
        std::ranges::any_of(key, [](const auto& part) { return part.empty() || part == "." || part == ".."; })) {
        throw std::runtime_error("Invalid custom dimension path");
    }
    return root / "dimensions" / nameSpace / key;
}

} // namespace

Dimension overworldDimension(const std::filesystem::path& world, bool namespaced) {
    return {0, "minecraft:overworld", namespaced ? world / "dimensions/minecraft/overworld" : world,
            "minecraft:plains", 24};
}

DimensionRegistry::DimensionRegistry(const std::filesystem::path& world, bool namespaced,
                                     const ConversionOptions& options)
    : fallbackOverworld_(overworldDimension(world, namespaced)), remapping_(!options.dimensionMappings.empty()) {
    dimensions.push_back(fallbackOverworld_);
    dimensions.push_back({1, "minecraft:the_nether", world / (namespaced ? "dimensions/minecraft/the_nether" : "DIM-1"),
                          "minecraft:nether_wastes", 8});
    dimensions.push_back({2, "minecraft:the_end", world / (namespaced ? "dimensions/minecraft/the_end" : "DIM1"),
                          "minecraft:the_end", 16});
    const auto add = [&](const CustomDimension& custom) {
        const auto found = find(custom.identifier);
        std::uint32_t id = 1000;
        while (std::ranges::find(dimensions, id, &Dimension::id) != dimensions.end()) ++id;
        Dimension dimension{id, custom.identifier, customDimensionDirectory(world, custom.identifier),
                            custom.fallbackBiome, custom.biomeHeight};
        if (found) dimensions[*found] = std::move(dimension);
        else dimensions.push_back(std::move(dimension));
    };
    for (const auto& custom : options.customDimensions) add(custom);
    const auto root = world / "dimensions";
    if (std::filesystem::is_directory(root)) {
        for (const auto& nameSpace : std::filesystem::directory_iterator(root)) {
            if (!nameSpace.is_directory()) continue;
            for (const auto& directory : std::filesystem::directory_iterator(nameSpace)) {
                if (!std::filesystem::is_directory(directory.path() / "region")) continue;
                auto identifier = nameSpace.path().filename().string() + ":" + directory.path().filename().string();
                if (!find(identifier)) add({std::move(identifier), "minecraft:plains", 24});
            }
        }
    }
    targets.reserve(dimensions.size());
    for (std::size_t i = 0; i < dimensions.size(); ++i) {
        if (!remapping_) targets.push_back(i);
        else {
            const auto mapped = options.dimensionMappings.find(dimensions[i].identifier);
            targets.push_back(mapped == options.dimensionMappings.end() ? std::nullopt : find(mapped->second));
        }
    }
}

std::optional<std::size_t> DimensionRegistry::find(std::string_view name) const {
    const auto found = std::ranges::find(dimensions, name, &Dimension::identifier);
    if (found == dimensions.end()) return std::nullopt;
    return found - dimensions.begin();
}

const Dimension& DimensionRegistry::fromJava(std::optional<Tag> tag) const {
    if (!tag) return fallbackOverworld_;
    if (tag->type() == Type::string) {
        auto name = std::string(tag->asString());
        for (auto& ch : name) {
            if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
        }
        if (const auto id = find(name)) return dimensions[*id];
    } else if (tag->type() == Type::integer || tag->type() == Type::byte) {
        const auto id = static_cast<std::int8_t>(tag->asInteger());
        if (id == -1 && dimensions[1].id == 1) return dimensions[1];
        if (id == 1 && dimensions[2].id == 2) return dimensions[2];
    }
    return fallbackOverworld_;
}

const Dimension* DimensionRegistry::remap(const Dimension& source) const {
    if (!remapping_) return &source;
    const auto index = find(source.identifier);
    const auto target = index ? targets[*index] : std::nullopt;
    return target ? &dimensions[*target] : nullptr;
}


void writeBedrockPortals(std::span<const BedrockPortal> portals, const BedrockRecordSink& sink) {
    if (portals.empty()) return;
    Bytes records;
    for (const auto& portal : portals) {
        appendCompound(records, {{"DimId", integer(Type::integer, portal.dimension)},
                                 {"Span", integer(Type::byte, portal.width)},
                                 {"TpX", integer(Type::integer, portal.x)},
                                 {"TpY", integer(Type::integer, portal.y)},
                                 {"TpZ", integer(Type::integer, portal.z)},
                                 {"Xa", integer(Type::byte, portal.xDirection)},
                                 {"Za", integer(Type::byte, portal.zDirection)}});
    }
    const auto entry = compoundBytes({{"PortalRecords", list(Type::compound, portals.size(), std::move(records))}});
    const auto value = namedCompound({{"data", {Type::compound, entry}}});
    constexpr std::array<std::uint8_t, 7> key{'p', 'o', 'r', 't', 'a', 'l', 's'};
    sink(key, value);
}

ConversionVersions ConversionVersions::fromTables(std::int32_t javaVersion, std::int32_t tableVersion) {
    switch (tableVersion) {
        // These releases share a protocol number but have distinct conversion tables.
        case 11400:
        case 11420: return {javaVersion, 389, tableVersion};
        case 11620: return {javaVersion, 408, tableVersion};
        // Older tables identify these targets by their dotted release packed in base 100.
        case 12060: return {javaVersion, 649};
        case 12070: return {javaVersion, 662};
        case 12080: return {javaVersion, 671};
        default: return {javaVersion, tableVersion};
    }
}

void ConversionVersions::validate() const {
    constexpr std::array supportedBedrock{361, 388, 389, 390, 407, 408, 419, 422, 428, 431, 440, 448, 465, 471, 475, 486,
                                          503, 526, 534, 544, 554, 557, 560, 568, 575, 582, 588, 594, 618, 622, 630, 649, 662, 671, 685, 712, 729, 748, 766, 776, 786, 800, 818, 819, 827, 843,
                                          859, 898, 924, 944, 974, 1001, 2168, 2192, 2223, 2259};
    if (!isKnownJavaDataVersion(java) || !std::binary_search(supportedBedrock.begin(), supportedBedrock.end(), bedrockProtocol)) {
        throw std::runtime_error("Unsupported Java-to-Bedrock conversion versions "
                                 + std::to_string(java) + " to " + std::to_string(bedrockProtocol));
    }
}

Bytes convertBedrockLevel(const std::filesystem::path& javaLevel, const std::filesystem::path& manifest) {
    return convertSettings(javaLevel, manifest, false).level;
}

BedrockLevelData convertBedrockWorldSettings(const std::filesystem::path& javaLevel,
                                             const std::filesystem::path& manifest,
                                             std::optional<ConversionOptions> options,
                                             ConversionDiagnosticSink reportMissing,
                                             const WorldSettingsOverrides* overrides,
                                             ConversionDiagnosticSink reportConversionWarning) {
    return convertSettings(javaLevel, manifest, true, std::move(options), std::move(reportMissing), overrides,
                           std::move(reportConversionWarning));
}

} // namespace fast_chunk
