#include "world_preview.h"

#include "compression.h"
#include "java_text.h"
#include "nbt.h"
#include "world_version.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <fstream>
#include <iterator>
#include <limits>
#include <locale>
#include <map>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <variant>
#include <vector>

namespace fast_chunk {
namespace {

namespace fs = std::filesystem;
using nbt::Tag;
using nbt::Type;
using Bytes = std::vector<std::uint8_t>;

constexpr std::int32_t java116 = 2566;
constexpr std::int32_t java117 = 2724;
constexpr std::int32_t java1219 = 4554;
constexpr std::int32_t java12111 = 4671;
constexpr std::int32_t java261 = 4786;

enum class Category { world_settings, game_rules, restrictions, weather, misc };
constexpr std::array<std::string_view, 5> categoryNames{"World Settings", "Game Rules", "Restrictions", "Weather", "Misc"};

enum class FieldType { boolean, int8, int32, int64, float32, float64, text, generator };
constexpr std::array<std::string_view, 8> typeNames{
    "Boolean", "Byte", "Int32", "Int64", "Single", "Double", "String",
    "com.hivemc.chunker.conversion.intermediate.level.ChunkerGeneratorType"};

struct Setting {
    std::string_view name, javaTag;
    bool bedrock;
    Category category;
    FieldType type;
    std::string_view fallback;
};

#include "level_settings.inc"

using Value = std::variant<std::string, std::int64_t, double>;

std::optional<Value> valueOf(std::optional<Tag> tag) {
    if (!tag) return std::nullopt;
    switch (tag->type()) {
        case Type::string: return javaStringToUtf8(tag->asString());
        case Type::byte:
        case Type::shortInteger:
        case Type::integer:
        case Type::longInteger: return tag->asInteger();
        case Type::floatNumber:
        case Type::doubleNumber: return tag->asReal();
        default: return std::nullopt;
    }
}

Tag levelCompound(const Bytes& document) {
    const auto root = Tag::root(document, std::endian::big);
    for (const auto name : {"data", "Data"}) {
        if (const auto child = root.child(name); child && child->type() == Type::compound) return *child;
    }
    return root;
}

Bytes readDocument(const fs::path& path) {
    constexpr std::size_t limit = 64 * 1024 * 1024;
    std::ifstream file(path, std::ios::binary);
    const Bytes stored{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
    return decodeJava(JavaCompression::gzip, stored, limit);
}

std::optional<Tag> compound(std::optional<Tag> parent, std::string_view name) {
    const auto child = parent ? parent->child(name) : std::nullopt;
    return child && child->type() == Type::compound ? child : std::nullopt;
}

// The level.dat of any supported release, read by the names used before Java 1.21.9.
class LevelSettings {
public:
    explicit LevelSettings(const fs::path& world) : level_(readDocument(world / "level.dat")), root_(levelCompound(level_)) {
        const auto release = detectJavaVersion(world / "level.dat");
        if (!release) throw std::runtime_error("Expected a Java world");
        version_ = release->dataVersion;
        const auto data = world / "data" / "minecraft";
        if (version_ >= java12111) readGameRules(data / "game_rules.dat");
        if (version_ >= java1219) {
            readSpawn();
            readBorder(world / "dimensions/minecraft/overworld/data/minecraft/world_border.dat");
        }
        generation_ = compound(root_, "WorldGenSettings");
        if (version_ >= java261) readSeparateFiles(data);
    }

    std::optional<Value> read(std::string_view name) const {
        if (const auto found = renamed_.find(name); found != renamed_.end()) return found->second;
        auto parent = std::optional(root_);
        for (auto dot = name.find('.'); dot != name.npos; dot = name.find('.')) {
            if (hasNewGameRules_ && name.starts_with("GameRules.")) return std::nullopt;
            parent = compound(parent, name.substr(0, dot));
            name.remove_prefix(dot + 1);
        }
        return parent ? valueOf(parent->child(name)) : std::nullopt;
    }

    std::optional<Value> seed() const {
        const auto number = [](std::optional<Tag> tag) -> std::optional<Value> {
            if (!tag || tag->type() != Type::longInteger) return std::nullopt;
            return std::to_string(tag->asInteger());
        };
        if (const auto value = number(root_.child("RandomSeed"))) return value;
        return generation_ ? number(generation_->child("seed")) : std::nullopt;
    }

    // Values which newer releases keep next to the world generator.
    std::optional<bool> generationFlag(std::string_view name) const {
        if (!usesGenerationSettings()) return std::nullopt;
        if (!generation_) return std::nullopt;
        const auto value = valueOf(generation_->child(name));
        const auto* number = value ? std::get_if<std::int64_t>(&*value) : nullptr;
        return number && *number == 1;
    }

    // Entities moved out of the chunks in Java 1.17.
    bool hasEntityFiles() const { return version_ >= java117; }

    std::string structuresFlag() const { return version_ >= java261 ? "generate_structures" : "generate_features"; }

    std::string generator() const {
        if (!usesGenerationSettings()) return legacyGenerator();
        const auto dimensions = compound(generation_, "dimensions");
        if (!dimensions) return "NORMAL";
        const auto overworld = compound(dimensions, "minecraft:overworld");
        if (!overworld) return "CUSTOM";
        const auto generator = compound(overworld, "generator");
        const auto type = generator ? valueOf(generator->child("type")) : std::nullopt;
        const auto* name = type ? std::get_if<std::string>(&*type) : nullptr;
        if (!name || *name == "minecraft:noise") return "NORMAL";
        if (*name != "minecraft:flat") return "CUSTOM";
        const auto settings = compound(generator, "settings");
        return settings ? layers(settings->child("layers")) : "FLAT";
    }

private:
    bool usesGenerationSettings() const {
        const auto options = root_.child("generatorOptions");
        return version_ >= java116 && !(options && options->type() == Type::string);
    }

    std::string legacyGenerator() const {
        const auto value = valueOf(root_.child("generatorName"));
        const auto* name = value ? std::get_if<std::string>(&*value) : nullptr;
        constexpr std::int32_t java113 = 1519;
        if (!name) return "NORMAL";
        // Java 1.13 to 1.15 generate other terrain than the later releases.
        if (*name == "default") return version_ < java113 ? "NORMAL" : "CUSTOM";
        if (*name != "flat") return "CUSTOM";
        const auto options = root_.child("generatorOptions");
        if (!options) return "FLAT";
        if (options->type() == Type::string) {
            const auto text = options->asString();
            if (text.empty()) return "FLAT";
            return text.starts_with("3;minecraft:air;127;") ? "VOID" : "CUSTOM";
        }
        return version_ >= java113 && options->type() == Type::compound ? layers(options->child("layers")) : "FLAT";
    }

    static std::string layers(std::optional<Tag> list) {
        if (!list) return "FLAT";
        if (list->type() != Type::list) return "VOID";
        std::vector<std::string> blocks;
        if (list->listElementType() == Type::compound) {
            list->forEachListEntry(Type::compound, [&](Tag layer) {
                const auto value = valueOf(layer.child("block"));
                const auto* name = value ? std::get_if<std::string>(&*value) : nullptr;
                blocks.push_back(name ? *name : "minecraft:air");
            });
        }
        if (std::ranges::all_of(blocks, [](const auto& block) { return block == "minecraft:air"; })) return "VOID";
        const std::vector<std::string> standard{"minecraft:bedrock", "minecraft:dirt", "minecraft:grass_block"};
        return blocks == standard ? "FLAT" : "CUSTOM";
    }

    // Newer releases move parts of level.dat to their own files.
    std::optional<Tag> separate(const fs::path& file, std::string_view name) {
        if (version_ >= java261 && fs::is_regular_file(file)) {
            documents_.push_back(readDocument(file));
            const auto tag = levelCompound(documents_.back());
            if (tag.payload().size() > 1) return tag;
        }
        return compound(root_, name);
    }

    void rename(std::optional<Tag> parent, std::string_view from, std::string to) {
        if (auto value = parent ? valueOf(parent->child(from)) : std::nullopt) renamed_.insert_or_assign(std::move(to), std::move(*value));
    }

    void readGameRules(const fs::path& file) {
        const auto rules = separate(file, "game_rules");
        if (!rules) return;
        hasNewGameRules_ = true;
        constexpr std::pair<std::string_view, std::string_view> names[]{
            {"announceAdvancements", "show_advancement_messages"}, {"commandBlockOutput", "command_block_output"},
            {"doDaylightCycle", "advance_time"}, {"doEntityDrops", "entity_drops"},
            {"doLimitedCrafting", "limited_crafting"}, {"doMobLoot", "mob_drops"}, {"doMobSpawning", "spawn_mobs"},
            {"doTileDrops", "block_drops"}, {"doWeatherCycle", "advance_weather"}, {"keepInventory", "keep_inventory"},
            {"logAdminCommands", "log_admin_commands"}, {"mobGriefing", "mob_griefing"},
            {"naturalRegeneration", "natural_health_regeneration"}, {"reducedDebugInfo", "reduced_debug_info"},
            {"sendCommandFeedback", "send_command_feedback"}, {"showDeathMessages", "show_death_messages"},
            {"spectatorsGenerateChunks", "spectators_generate_chunks"}, {"disableElytraMovementCheck", "elytra_movement_check"},
            {"maxEntityCramming", "max_entity_cramming"}, {"maxCommandChainLength", "max_command_sequence_length"},
            {"randomTickSpeed", "random_tick_speed"}, {"spawnRadius", "respawn_radius"},
        };
        for (const auto& [old, current] : names) {
            const auto value = rules->child("minecraft:" + std::string(current));
            if (!value) continue;
            const auto key = "GameRules." + std::string(old);
            if (value->type() == Type::byte) {
                const bool enabled = value->asByte() == 1;
                renamed_[key] = std::int64_t{old == "disableElytraMovementCheck" ? !enabled : enabled};
            } else if (value->type() == Type::integer) {
                renamed_[key] = std::int64_t{value->asInt()};
            }
        }
        const auto fire = rules->child("minecraft:fire_spread_radius_around_player");
        renamed_["GameRules.doFireTick"] = std::int64_t{!fire || fire->type() != Type::integer || fire->asInt() != 0};
    }

    void readSpawn() {
        const auto spawn = compound(root_, "spawn");
        const auto position = spawn ? spawn->child("pos") : std::nullopt;
        if (!position || position->type() != Type::intArray || position->intArraySize() != 3) return;
        constexpr std::array names{"SpawnX", "SpawnY", "SpawnZ"};
        for (std::size_t axis = 0; axis < 3; ++axis) renamed_[names[axis]] = std::int64_t{position->intAt(axis)};
    }

    void readBorder(const fs::path& file) {
        const auto border = separate(file, "world_border");
        constexpr std::pair<std::string_view, const char*> names[]{
            {"center_x", "BorderCenterX"}, {"center_z", "BorderCenterZ"}, {"size", "BorderSize"},
            {"lerp_time", "BorderSizeLerpTime"}, {"lerp_target", "BorderSizeLerpTarget"}, {"safe_zone", "BorderSafeZone"},
            {"damage_per_block", "BorderDamagePerBlock"}, {"warning_blocks", "BorderWarningBlocks"},
            {"warning_time", "BorderWarningTime"},
        };
        for (const auto& [current, old] : names) rename(border, current, old);
    }

    void readSeparateFiles(const fs::path& data) {
        if (const auto settings = separate(data / "world_gen_settings.dat", "world_gen_settings")) generation_ = settings;
        const auto weather = separate(data / "weather.dat", "weather_data");
        rename(weather, "clear_weather_time", "clearWeatherTime");
        rename(weather, "rain_time", "rainTime");
        rename(weather, "thunder_time", "thunderTime");
        rename(weather, "raining", "raining");
        rename(weather, "thundering", "thundering");
        rename(compound(separate(data / "world_clocks.dat", "world_clocks"), "minecraft:overworld"), "total_ticks", "DayTime");
        const auto difficulty = compound(root_, "difficulty_settings");
        rename(difficulty, "locked", "DifficultyLocked");
        rename(difficulty, "hardcore", "hardcore");
        if (const auto value = difficulty ? valueOf(difficulty->child("difficulty")) : std::nullopt) {
            if (const auto* name = std::get_if<std::string>(&*value)) {
                renamed_["Difficulty"] = std::int64_t{*name == "peaceful" ? 0 : *name == "easy" ? 1 : *name == "hard" ? 3 : 2};
            }
        }
    }

    Bytes level_;
    // Tags refer to these documents, whose contents stay in place when the list grows.
    std::vector<Bytes> documents_;
    Tag root_;
    std::int32_t version_ = 0;
    std::optional<Tag> generation_;
    std::map<std::string, Value, std::less<>> renamed_;
    bool hasNewGameRules_ = false;
};

void writeText(std::ostream& output, std::string_view text) {
    constexpr std::string_view hex = "0123456789abcdef";
    output << '"';
    for (const unsigned char ch : text) {
        if (ch == '"' || ch == '\\') output << '\\' << static_cast<char>(ch);
        else if (ch < 0x20) output << "\\u00" << hex[ch >> 4] << hex[ch & 15];
        else output << static_cast<char>(ch);
    }
    output << '"';
}

template <typename Number>
std::string shortest(Number value) {
    std::array<char, 64> buffer;
    const auto result = std::to_chars(buffer.data(), buffer.data() + buffer.size(), value);
    return {buffer.data(), result.ptr};
}

template <typename Number>
std::optional<Number> parse(std::string_view text) {
    if (text.starts_with('+')) text.remove_prefix(1);
    if (text.empty()) return std::nullopt;
    Number value;
    if constexpr (std::is_floating_point_v<Number>) {
        // Some supported compilers cannot read decimals with from_chars yet.
        std::istringstream input{std::string(text)};
        input.imbue(std::locale::classic());
        input >> std::noskipws >> value;
        return input && input.peek() == std::istringstream::traits_type::eof() ? std::optional(value) : std::nullopt;
    } else {
        const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
        return error == std::errc{} && end == text.data() + text.size() ? std::optional(value) : std::nullopt;
    }
}

template <typename Integer>
Integer narrow(double value) {
    if (std::isnan(value)) return 0;
    if (value >= static_cast<double>(std::numeric_limits<Integer>::max())) return std::numeric_limits<Integer>::max();
    if (value <= static_cast<double>(std::numeric_limits<Integer>::min())) return std::numeric_limits<Integer>::min();
    return static_cast<Integer>(value);
}

// Convert a stored value to the type of its setting, as JSON. Values which do not fit leave the default.
std::optional<std::string> toJson(const Value& value, FieldType type) {
    const auto* text = std::get_if<std::string>(&value);
    const auto* real = std::get_if<double>(&value);
    const auto integer = [&](auto width) -> std::optional<std::string> {
        using Integer = decltype(width);
        if (real) return std::to_string(sizeof(Integer) == 1 ? static_cast<Integer>(narrow<std::int32_t>(*real)) : narrow<Integer>(*real));
        if (!text) return std::to_string(static_cast<Integer>(std::get<std::int64_t>(value)));
        if (sizeof(Integer) == 4 && (*text == "true" || *text == "false")) return *text == "true" ? "1" : "0";
        const auto parsed = parse<Integer>(*text);
        return parsed ? std::optional(std::to_string(*parsed)) : std::nullopt;
    };
    switch (type) {
        case FieldType::boolean:
            if (text) {
                constexpr std::string_view yes = "true";
                return std::ranges::equal(*text, yes, {}, [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c; })
                    ? "true" : "false";
            }
            return static_cast<std::int8_t>(real ? narrow<std::int32_t>(*real) : std::get<std::int64_t>(value)) != 0 ? "true" : "false";
        case FieldType::int8: return integer(std::int8_t{});
        case FieldType::int32: return integer(std::int32_t{});
        case FieldType::int64: return integer(std::int64_t{});
        case FieldType::float32:
        case FieldType::float64: {
            const auto number = text ? parse<double>(*text) : real ? *real : static_cast<double>(std::get<std::int64_t>(value));
            if (!number || !std::isfinite(*number)) return std::nullopt;
            return type == FieldType::float32 ? shortest(static_cast<float>(*number)) : shortest(*number);
        }
        case FieldType::text:
        case FieldType::generator: {
            std::ostringstream output;
            writeText(output, text ? *text : real ? shortest(*real) : std::to_string(std::get<std::int64_t>(value)));
            return output.str();
        }
    }
    return std::nullopt;
}

} // namespace

void writeWorldSettings(const fs::path& world, const fs::path& output) {
    const LevelSettings level(world);
    std::array<std::vector<std::string>, categoryNames.size()> categories;
    for (const auto& setting : settingsTable) {
        std::optional<Value> value;
        if (setting.name == "GeneratorType") value = level.generator();
        else if (setting.name == "RandomSeed") value = level.seed();
        else if (!setting.javaTag.empty()) value = level.read(setting.javaTag);
        if (setting.name == "bonusChestEnabled") {
            if (const auto enabled = level.generationFlag("bonus_chest")) value = std::int64_t{*enabled};
        }
        if (setting.name == "MapFeatures" && !value) {
            if (const auto enabled = level.generationFlag(level.structuresFlag())) value = std::int64_t{*enabled};
        }
        auto json = value ? toJson(*value, setting.type) : std::nullopt;
        if (!json) {
            const bool quoted = setting.type == FieldType::text || setting.type == FieldType::generator;
            json = quoted ? "\"" + std::string(setting.fallback) + "\"" : std::string(setting.fallback);
        }
        categories[static_cast<std::size_t>(setting.category)].push_back(
            "{\"name\":\"" + std::string(setting.name) + "\",\"bedrock\":" + (setting.bedrock ? "true" : "false") +
            ",\"java\":" + (setting.javaTag.empty() ? "false" : "true") + ",\"type\":\"" +
            std::string(typeNames[static_cast<std::size_t>(setting.type)]) + "\",\"value\":" + *json + "}");
    }

    fs::create_directories(output);
    std::ofstream file(output / "data.json", std::ios::binary | std::ios::trunc);
    file << "{\"maps\":[],\"dimensions\":{";
    const char* separator = "";
    for (const auto& dimension : worldDimensions(world)) {
        file << separator;
        separator = ",";
        writeText(file, dimension.identifier);
        file << ":[";
        const char* comma = "";
        for (const auto [x, z] : regionFiles(dimension, level.hasEntityFiles())) {
            file << comma << '[' << x << ',' << z << ']';
            comma = ",";
        }
        file << ']';
    }
    file << "},\"settings\":{";
    separator = "";
    for (std::size_t i = 0; i < categories.size(); ++i) {
        if (categories[i].empty()) continue;
        file << separator << '"' << categoryNames[i] << "\":[";
        separator = "";
        for (const auto& setting : categories[i]) {
            file << separator << setting;
            separator = ",";
        }
        file << ']';
        separator = ",";
    }
    file << "}}";
    file.close();
    if (!file) throw std::runtime_error("Cannot write the world settings");
}

} // namespace fast_chunk
