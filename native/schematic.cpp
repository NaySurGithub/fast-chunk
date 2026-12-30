#include "schematic.h"

#include "nbt.h"
#include "world_version.h"

#include <zlib.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <fstream>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace fast_chunk {
namespace {

namespace fs = std::filesystem;
using nbt::Tag;
using nbt::Type;
using Bytes = std::vector<std::uint8_t>;
using ByteView = std::span<const std::uint8_t>;

constexpr std::size_t bufferSize = 256 * 1024;
constexpr std::size_t blocksPerSection = 4096;
constexpr std::size_t maxMetadataBytes = 1024 * 1024 * 1024;
constexpr std::string_view air = "minecraft:air";
constexpr std::int32_t maxHeight = 384;
constexpr std::int64_t worldSeed = 1234; // Chunker gives new worlds this seed.
constexpr std::int32_t lowestY = -64;

constexpr std::int32_t java1122 = 1343;
constexpr std::int32_t java113 = 1519;
constexpr std::int32_t java115 = 2225;
constexpr std::int32_t java116 = 2566;
constexpr std::int32_t java118 = 2860;
constexpr std::int32_t java1219 = 4554;
constexpr std::int32_t java261 = 4786;

// ---- Reading ----

// Streams a file, inflating it when it is GZIP data.
class Input {
public:
    explicit Input(const fs::path& path) : file_(path, std::ios::binary), stored_(bufferSize), buffer_(bufferSize) {
        if (!file_) throw std::runtime_error("Cannot open the schematic file");
        fillStored();
        gzip_ = stream_.avail_in >= 2 && stored_[0] == 0x1F && stored_[1] == 0x8B;
        if (gzip_ && inflateInit2(&stream_, 15 + 16) != Z_OK) throw std::runtime_error("Cannot start GZIP decompression");
    }

    Input(const Input&) = delete;
    Input& operator=(const Input&) = delete;

    ~Input() {
        if (gzip_) inflateEnd(&stream_);
    }

    // Returns up to size bytes, which stay valid until the next call.
    ByteView read(std::size_t size) {
        if (position_ == available_) fill();
        const auto count = std::min(size, available_ - position_);
        const auto result = ByteView(buffer_).subspan(position_, count);
        position_ += count;
        return result;
    }

private:
    void fillStored() {
        file_.read(reinterpret_cast<char*>(stored_.data()), static_cast<std::streamsize>(stored_.size()));
        stream_.next_in = stored_.data();
        stream_.avail_in = static_cast<uInt>(file_.gcount());
    }

    void fill() {
        position_ = 0;
        available_ = 0;
        if (!gzip_) {
            if (stream_.avail_in == 0) fillStored();
            available_ = stream_.avail_in;
            std::copy_n(stream_.next_in, available_, buffer_.data());
            stream_.avail_in = 0;
        }
        while (gzip_ && available_ == 0) {
            if (stream_.avail_in == 0) fillStored();
            if (stream_.avail_in == 0) break;
            stream_.next_out = buffer_.data();
            stream_.avail_out = static_cast<uInt>(buffer_.size());
            const auto status = inflate(&stream_, Z_NO_FLUSH);
            available_ = buffer_.size() - stream_.avail_out;
            if (status == Z_STREAM_END) {
                // GZIP files may hold several members one after another.
                if (inflateReset(&stream_) != Z_OK) throw std::runtime_error("Cannot continue GZIP decompression");
            } else if (status != Z_OK) {
                throw std::runtime_error("The schematic holds damaged GZIP data");
            }
        }
        if (available_ == 0) throw std::runtime_error("The schematic file is truncated");
    }

    std::ifstream file_;
    Bytes stored_;
    Bytes buffer_;
    z_stream stream_{};
    std::size_t position_ = 0;
    std::size_t available_ = 0;
    bool gzip_ = false;
};

// Receives the bytes of one array in order, and an empty view at its end.
using ArraySink = std::function<void(ByteView)>;
using ArrayVisitor = std::function<ArraySink(std::string_view name, std::size_t size)>;

// Walks the tags of a schematic while streaming the byte arrays which describe every block. Those arrays can
// expand to gigabytes, so they never enter memory whole.
class DocumentReader {
public:
    DocumentReader(const fs::path& path, ArrayVisitor visitor, Bytes* metadata)
        : input_(path), visitor_(std::move(visitor)), metadata_(metadata) {}

    void read() {
        if (type() != Type::compound) throw std::runtime_error("Expected an NBT compound root");
        string();
        compound("", 0);
    }

private:
    void take(std::size_t size, const ArraySink& sink) {
        while (size > 0) {
            const auto bytes = input_.read(size);
            size -= bytes.size();
            if (sink) sink(bytes);
        }
    }

    void copy(std::size_t size, std::uint8_t* output = nullptr) {
        take(size, [&](ByteView bytes) {
            if (output) output = std::ranges::copy(bytes, output).out;
            keep(bytes);
        });
    }

    void keep(ByteView bytes) {
        if (!metadata_) return;
        if (bytes.size() > maxMetadataBytes - metadata_->size()) {
            throw std::runtime_error("The schematic holds too much block entity data");
        }
        metadata_->insert(metadata_->end(), bytes.begin(), bytes.end());
    }

    template <std::size_t Size>
    std::uint32_t integer() {
        std::array<std::uint8_t, Size> bytes;
        copy(Size, bytes.data());
        std::uint32_t value = 0;
        for (const auto byte : bytes) value = value << 8 | byte;
        return value;
    }

    Type type() {
        const auto value = integer<1>();
        if (value > static_cast<std::uint32_t>(Type::longArray)) throw std::runtime_error("Unknown NBT tag type");
        return static_cast<Type>(value);
    }

    std::string string() {
        std::string value(integer<2>(), '\0');
        copy(value.size(), reinterpret_cast<std::uint8_t*>(value.data()));
        return value;
    }

    static std::size_t checkedLength(std::uint32_t value) {
        if (value > static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max())) {
            throw std::runtime_error("Negative NBT array or list length");
        }
        return value;
    }

    void compound(std::optional<std::string_view> prefix, unsigned depth) {
        for (auto child = type(); child != Type::end; child = type()) {
            const auto name = string();
            if (prefix && child == Type::byteArray) {
                std::array<std::uint8_t, 4> encoded;
                std::uint32_t size = 0;
                take(4, [&, offset = std::size_t{0}](ByteView bytes) mutable {
                    for (const auto byte : bytes) encoded[offset++] = byte;
                });
                for (const auto byte : encoded) size = size << 8 | byte;
                keep(std::array<std::uint8_t, 4>{});
                const auto length = checkedLength(size);
                const auto sink = visitor_(std::string(*prefix) + name, length);
                take(length, sink);
                if (sink) sink({});
            } else if (prefix && prefix->empty() && child == Type::compound && name == "Schematic") {
                compound("", depth + 1);
            } else if (prefix && prefix->empty() && child == Type::compound && (name == "Blocks" || name == "Biomes")) {
                compound(name + "/", depth + 1);
            } else {
                payload(child, depth + 1);
            }
        }
    }

    void payload(Type kind, unsigned depth) {
        if (depth > 512) throw std::runtime_error("NBT nesting limit exceeded");
        if (const auto width = nbt::fixedWidth(kind); width != 0) {
            copy(width);
            return;
        }
        switch (kind) {
            case Type::string: string(); return;
            case Type::byteArray: copy(checkedLength(integer<4>())); return;
            case Type::intArray: copy(checkedLength(integer<4>()) * 4); return;
            case Type::longArray: copy(checkedLength(integer<4>()) * 8); return;
            case Type::compound: compound(std::nullopt, depth); return;
            case Type::list: {
                const auto item = type();
                const auto length = checkedLength(integer<4>());
                if (item == Type::end) return;
                if (const auto width = nbt::fixedWidth(item); width != 0) {
                    copy(length * width);
                } else {
                    for (std::size_t i = 0; i < length; ++i) payload(item, depth + 1);
                }
                return;
            }
            default: throw std::runtime_error("Invalid NBT tag payload");
        }
    }

    Input input_;
    ArrayVisitor visitor_;
    Bytes* metadata_;
};

// ---- Block storage ----

using SectionValues = std::array<std::uint32_t, blocksPerSection>;

// Holds one number per block in packed 16x16x16 sections, so open space and uniform material cost almost nothing.
// Zero stands for air, and also fills the part of a section outside of the build.
// Values arrive in schematic order: X, then Z, then Y. A section uses the same order as Anvil sections.
class SectionedVolume {
public:
    SectionedVolume(std::int32_t width, std::int32_t height, std::int32_t length)
        : width_(width), height_(height), length_(length), sectionsX_((width + 15) >> 4), sectionsZ_((length + 15) >> 4),
          sections_(sectionsX_ * sectionsZ_ * ((height + 15) >> 4)), row_(width),
          remaining_(static_cast<std::uint64_t>(width) * height * length) {}

    bool full() const { return remaining_ == 0; }
    std::int32_t layers() const { return height_; }

    void append(std::uint32_t value) {
        row_[column_] = value;
        --remaining_;
        if (++column_ < row_.size()) return;
        storeRow();
        column_ = 0;
        if (++z_ == length_) {
            z_ = 0;
            ++y_;
        }
    }

    // Returns false when the whole section holds zeros, and leaves the output untouched.
    bool read(std::int32_t sectionX, std::int32_t sectionY, std::int32_t sectionZ, SectionValues& output) const {
        const auto& section = sections_[index(sectionX, sectionY, sectionZ)];
        if (!section) return false;
        for (std::size_t i = 0; i < blocksPerSection; ++i) output[i] = section->get(i);
        return true;
    }

    std::uint32_t at(std::int32_t x, std::int32_t y, std::int32_t z) const {
        const auto& section = sections_[index(x >> 4, y >> 4, z >> 4)];
        return section ? section->get((y & 15) << 8 | (z & 15) << 4 | (x & 15)) : 0;
    }

private:
    // A palette with 1, 2, 4 or 8 bits per block, or plain values once a section holds more than 256 of them.
    class Section {
    public:
        std::uint32_t get(std::size_t position) const {
            return packed_.empty() ? palette_[position] : palette_[entry(position)];
        }

        void set(std::size_t position, std::uint32_t value) {
            if (!packed_.empty()) {
                const auto found = std::ranges::find(palette_, value);
                const auto next = static_cast<std::size_t>(found - palette_.begin());
                if (found == palette_.end()) {
                    if (palette_.size() == std::size_t{1} << bits_) grow();
                    if (!packed_.empty()) palette_.push_back(value);
                }
                if (!packed_.empty()) {
                    const auto bit = position * bits_;
                    auto& byte = packed_[bit >> 3];
                    byte = static_cast<std::uint8_t>((byte & ~(mask() << (bit & 7))) | next << (bit & 7));
                    return;
                }
            }
            palette_[position] = value;
        }

    private:
        std::size_t mask() const { return (std::size_t{1} << bits_) - 1; }

        std::size_t entry(std::size_t position) const {
            const auto bit = position * bits_;
            return packed_[bit >> 3] >> (bit & 7) & mask();
        }

        void grow() {
            if (bits_ == 8) {
                std::vector<std::uint32_t> values(blocksPerSection);
                for (std::size_t i = 0; i < blocksPerSection; ++i) values[i] = get(i);
                palette_ = std::move(values);
                packed_ = {};
                return;
            }
            Bytes wider(packed_.size() * 2);
            for (std::size_t i = 0; i < blocksPerSection; ++i) {
                const auto bit = i * bits_ * 2;
                wider[bit >> 3] |= static_cast<std::uint8_t>(entry(i) << (bit & 7));
            }
            bits_ *= 2;
            packed_ = std::move(wider);
        }

        std::vector<std::uint32_t> palette_{0};
        Bytes packed_ = Bytes(blocksPerSection / 8);
        unsigned bits_ = 1;
    };

    std::size_t index(std::int32_t x, std::int32_t y, std::int32_t z) const {
        return (static_cast<std::size_t>(y) * sectionsZ_ + z) * sectionsX_ + x;
    }

    void storeRow() {
        const auto start = static_cast<std::size_t>((y_ & 15) << 8 | (z_ & 15) << 4);
        auto section = sections_.begin() + static_cast<std::ptrdiff_t>(index(0, y_ >> 4, z_ >> 4));
        for (std::int32_t x = 0; x < width_; x += 16, ++section) {
            const auto values = std::span(row_).subspan(x, std::min(16, width_ - x));
            if (!*section) {
                if (std::ranges::all_of(values, [](auto value) { return value == 0; })) continue;
                *section = std::make_unique<Section>();
            }
            for (std::size_t i = 0; i < values.size(); ++i) (*section)->set(start + i, values[i]);
        }
    }

    std::int32_t width_, height_, length_;
    std::size_t sectionsX_, sectionsZ_;
    std::vector<std::unique_ptr<Section>> sections_;
    std::vector<std::uint32_t> row_;
    std::size_t column_ = 0;
    std::int32_t y_ = 0, z_ = 0;
    std::uint64_t remaining_;
};

// A volume whose values are positions in a list of names.
struct NamedVolume {
    std::vector<std::string> names;
    SectionedVolume values;
};

// ---- Writing ----

template <typename Integer>
void append(Bytes& output, Integer value) {
    for (int shift = (sizeof(Integer) - 1) * 8; shift >= 0; shift -= 8) {
        output.push_back(static_cast<std::uint8_t>(static_cast<std::uint64_t>(value) >> shift));
    }
}

void appendString(Bytes& output, std::string_view value) {
    if (value.size() > std::numeric_limits<std::uint16_t>::max()) throw std::runtime_error("A schematic name is too long");
    append(output, static_cast<std::uint16_t>(value.size()));
    output.insert(output.end(), value.begin(), value.end());
}

void header(Bytes& output, Type type, std::string_view name) {
    output.push_back(static_cast<std::uint8_t>(type));
    appendString(output, name);
}

void putByte(Bytes& output, std::string_view name, std::int8_t value) {
    header(output, Type::byte, name);
    append(output, value);
}

void putInt(Bytes& output, std::string_view name, std::int32_t value) {
    header(output, Type::integer, name);
    append(output, value);
}

void putString(Bytes& output, std::string_view name, std::string_view value) {
    header(output, Type::string, name);
    appendString(output, value);
}

void putBytes(Bytes& output, std::string_view name, ByteView value) {
    header(output, Type::byteArray, name);
    append(output, static_cast<std::uint32_t>(value.size()));
    output.insert(output.end(), value.begin(), value.end());
}

void putInts(Bytes& output, std::string_view name, std::span<const std::int32_t> values) {
    header(output, Type::intArray, name);
    append(output, static_cast<std::uint32_t>(values.size()));
    for (const auto value : values) append(output, value);
}

void putTag(Bytes& output, std::string_view name, Tag value) {
    header(output, value.type(), name);
    const auto payload = value.payload();
    output.insert(output.end(), payload.begin(), payload.end());
}

void beginList(Bytes& output, std::string_view name, Type type, std::size_t size) {
    header(output, Type::list, name);
    output.push_back(static_cast<std::uint8_t>(type));
    append(output, static_cast<std::uint32_t>(size));
}

void beginCompound(Bytes& output, std::string_view name) {
    header(output, Type::compound, name);
}

void endCompound(Bytes& output) {
    output.push_back(0);
}

// Pack palette positions into longs in the layout used since Java 1.16, which later readers recognize by length.
template <typename Get>
void putPacked(Bytes& output, std::string_view name, std::size_t count, std::size_t keys, unsigned minimumBits, Get get) {
    const auto bits = std::max<unsigned>(minimumBits, static_cast<unsigned>(std::bit_width(keys - 1)));
    const auto perWord = 64 / bits;
    header(output, Type::longArray, name);
    append(output, static_cast<std::uint32_t>((count + perWord - 1) / perWord));
    for (std::size_t i = 0; i < count;) {
        std::uint64_t word = 0;
        for (unsigned cell = 0; cell < perWord && i < count; ++cell, ++i) {
            word |= static_cast<std::uint64_t>(get(i)) << (cell * bits);
        }
        append(output, word);
    }
}

Bytes compress(ByteView input, bool gzip) {
    z_stream stream{};
    if (deflateInit2(&stream, Z_BEST_SPEED, Z_DEFLATED, gzip ? 15 + 16 : 15, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
        throw std::runtime_error("Cannot start compression");
    }
    Bytes output(deflateBound(&stream, static_cast<uLong>(input.size())));
    stream.next_in = const_cast<Bytef*>(input.data());
    stream.avail_in = static_cast<uInt>(input.size());
    stream.next_out = output.data();
    stream.avail_out = static_cast<uInt>(output.size());
    const auto status = deflate(&stream, Z_FINISH);
    output.resize(stream.total_out);
    deflateEnd(&stream);
    if (status != Z_STREAM_END) throw std::runtime_error("Cannot compress world data");
    return output;
}

void writeFile(std::ofstream& file, ByteView bytes) {
    if (!file.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()))) {
        throw std::runtime_error("Cannot write the unpacked schematic, the disk may be full");
    }
}

class RegionWriter {
public:
    explicit RegionWriter(const fs::path& path)
        : directory_(path.parent_path()), file_(path, std::ios::binary | std::ios::trunc) {
        writeFile(file_, Bytes(2 * sectorSize));
    }

    void write(std::int32_t x, std::int32_t z, ByteView chunk) {
        constexpr std::uint8_t zlib = 2;
        constexpr std::uint8_t external = 0x80;
        constexpr std::size_t maxSectors = 255;
        auto data = compress(chunk, false);
        auto kind = zlib;
        if (data.size() + 5 > maxSectors * sectorSize) {
            // Region files point to a separate file for chunks over a megabyte.
            std::ofstream file(directory_ / ("c." + std::to_string(x) + "." + std::to_string(z) + ".mcc"), std::ios::binary);
            writeFile(file, data);
            file.close();
            if (!file) throw std::runtime_error("Cannot finish an unpacked schematic chunk");
            data.clear();
            kind |= external;
        }
        const auto sectors = (data.size() + 5 + sectorSize - 1) / sectorSize;
        Bytes record;
        record.reserve(sectors * sectorSize);
        append(record, static_cast<std::uint32_t>(data.size() + 1));
        record.push_back(kind);
        record.insert(record.end(), data.begin(), data.end());
        record.resize(sectors * sectorSize);
        writeFile(file_, record);

        Bytes location;
        append(location, static_cast<std::uint32_t>(next_ << 8 | sectors));
        std::ranges::copy(location, locations_.begin() + ((x & 31) + (z & 31) * 32) * 4);
        next_ += sectors;
    }

    void finish() {
        file_.seekp(0);
        writeFile(file_, locations_);
        file_.close();
        if (!file_) throw std::runtime_error("Cannot finish an unpacked schematic region");
    }

private:
    static constexpr std::size_t sectorSize = 4096;
    fs::path directory_;
    std::ofstream file_;
    std::array<std::uint8_t, sectorSize> locations_{};
    std::size_t next_ = 2;
};

// ---- Names used by older releases ----

using Alias = std::pair<std::string_view, std::string_view>;

// Files saved before Java 1.11 use these names for block entities and entities.
constexpr Alias oldBlockEntities[]{
    {"Airportal", "end_portal"}, {"Banner", "banner"}, {"Beacon", "beacon"}, {"Bed", "bed"},
    {"Cauldron", "brewing_stand"}, {"Chest", "chest"}, {"Comparator", "comparator"}, {"Control", "command_block"},
    {"DLDetector", "daylight_detector"}, {"Dropper", "dropper"}, {"EnchantTable", "enchanting_table"},
    {"EndGateway", "end_gateway"}, {"EnderChest", "ender_chest"}, {"FlowerPot", "flower_pot"},
    {"Furnace", "furnace"}, {"Hopper", "hopper"}, {"MobSpawner", "mob_spawner"}, {"Music", "noteblock"},
    {"Piston", "piston"}, {"RecordPlayer", "jukebox"}, {"Shulker", "shulker_box"}, {"Sign", "sign"},
    {"Skull", "skull"}, {"Structure", "structure_block"}, {"Trap", "dispenser"}, {"TrappedChest", "chest"},
};

constexpr Alias oldEntities[]{
    {"AreaEffectCloud", "area_effect_cloud"}, {"ArmorStand", "armor_stand"}, {"Arrow", "arrow"}, {"Bat", "bat"},
    {"Blaze", "blaze"}, {"Boat", "boat"}, {"CaveSpider", "cave_spider"}, {"Chicken", "chicken"}, {"Cow", "cow"},
    {"Creeper", "creeper"}, {"Donkey", "donkey"}, {"DragonFireball", "dragon_fireball"},
    {"ElderGuardian", "elder_guardian"}, {"EnderCrystal", "ender_crystal"}, {"EnderDragon", "ender_dragon"},
    {"Enderman", "enderman"}, {"Endermite", "endermite"}, {"EntityHorse", "horse"}, {"EyeOfEnderSignal", "eye_of_ender_signal"},
    {"FallingSand", "falling_block"}, {"Fireball", "fireball"}, {"FireworksRocketEntity", "fireworks_rocket"},
    {"Ghast", "ghast"}, {"Giant", "giant"}, {"Guardian", "guardian"}, {"Husk", "husk"}, {"Item", "item"},
    {"ItemFrame", "item_frame"}, {"LavaSlime", "magma_cube"}, {"LeashKnot", "leash_knot"},
    {"MinecartChest", "chest_minecart"}, {"MinecartCommandBlock", "commandblock_minecart"},
    {"MinecartFurnace", "furnace_minecart"}, {"MinecartHopper", "hopper_minecart"}, {"MinecartRideable", "minecart"},
    {"MinecartSpawner", "spawner_minecart"}, {"MinecartTNT", "tnt_minecart"}, {"Mule", "mule"},
    {"MushroomCow", "mooshroom"}, {"Ozelot", "ocelot"}, {"Painting", "painting"}, {"Pig", "pig"},
    {"PigZombie", "zombie_pigman"}, {"PolarBear", "polar_bear"}, {"PrimedTnt", "tnt"}, {"Rabbit", "rabbit"},
    {"Sheep", "sheep"}, {"Shulker", "shulker"}, {"ShulkerBullet", "shulker_bullet"}, {"Silverfish", "silverfish"},
    {"Skeleton", "skeleton"}, {"SkeletonHorse", "skeleton_horse"}, {"Slime", "slime"},
    {"SmallFireball", "small_fireball"}, {"SnowMan", "snowman"}, {"Snowball", "snowball"},
    {"SpectralArrow", "spectral_arrow"}, {"Spider", "spider"}, {"Squid", "squid"}, {"Stray", "stray"},
    {"ThrownEgg", "egg"}, {"ThrownEnderpearl", "ender_pearl"}, {"ThrownExpBottle", "xp_bottle"},
    {"ThrownPotion", "potion"}, {"Villager", "villager"}, {"VillagerGolem", "villager_golem"}, {"Witch", "witch"},
    {"WitherBoss", "wither"}, {"WitherSkeleton", "wither_skeleton"}, {"WitherSkull", "wither_skull"},
    {"Wolf", "wolf"}, {"XPOrb", "xp_orb"}, {"Zombie", "zombie"}, {"ZombieHorse", "zombie_horse"},
    {"ZombieVillager", "zombie_villager"},
};

// Worlds from before Java 1.18 store biomes by number.
constexpr std::pair<std::string_view, std::int32_t> biomeNumbers[]{
    {"ocean", 0}, {"plains", 1}, {"desert", 2}, {"mountains", 3}, {"forest", 4}, {"taiga", 5}, {"swamp", 6},
    {"river", 7}, {"nether", 8}, {"nether_wastes", 8}, {"the_end", 9}, {"frozen_ocean", 10}, {"frozen_river", 11},
    {"snowy_tundra", 12}, {"snowy_mountains", 13}, {"mushroom_fields", 14}, {"mushroom_field_shore", 15},
    {"beach", 16}, {"desert_hills", 17}, {"wooded_hills", 18}, {"taiga_hills", 19}, {"mountain_edge", 20},
    {"jungle", 21}, {"jungle_hills", 22}, {"jungle_edge", 23}, {"deep_ocean", 24}, {"stone_shore", 25},
    {"snowy_beach", 26}, {"birch_forest", 27}, {"birch_forest_hills", 28}, {"dark_forest", 29}, {"snowy_taiga", 30},
    {"snowy_taiga_hills", 31}, {"giant_tree_taiga", 32}, {"giant_tree_taiga_hills", 33}, {"wooded_mountains", 34},
    {"savanna", 35}, {"savanna_plateau", 36}, {"badlands", 37}, {"wooded_badlands_plateau", 38},
    {"badlands_plateau", 39}, {"small_end_islands", 40}, {"end_midlands", 41}, {"end_highlands", 42},
    {"end_barrens", 43}, {"warm_ocean", 44}, {"lukewarm_ocean", 45}, {"cold_ocean", 46}, {"deep_warm_ocean", 47},
    {"deep_lukewarm_ocean", 48}, {"deep_cold_ocean", 49}, {"deep_frozen_ocean", 50}, {"the_void", 127},
    {"sunflower_plains", 129}, {"desert_lakes", 130}, {"gravelly_mountains", 131}, {"flower_forest", 132},
    {"taiga_mountains", 133}, {"swamp_hills", 134}, {"ice_spikes", 140}, {"modified_jungle", 149},
    {"modified_jungle_edge", 151}, {"tall_birch_forest", 155}, {"tall_birch_hills", 156}, {"dark_forest_hills", 157},
    {"snowy_taiga_mountains", 158}, {"giant_spruce_taiga", 160}, {"giant_spruce_taiga_hills", 161},
    {"modified_gravelly_mountains", 162}, {"shattered_savanna", 163}, {"shattered_savanna_plateau", 164},
    {"eroded_badlands", 165}, {"modified_wooded_badlands_plateau", 166}, {"modified_badlands_plateau", 167},
    {"bamboo_jungle", 168}, {"bamboo_jungle_hills", 169}, {"soul_sand_valley", 170}, {"crimson_forest", 171},
    {"warped_forest", 172}, {"basalt_deltas", 173}, {"dripstone_caves", 174}, {"lush_caves", 175},
};

std::string qualified(std::string_view name) {
    if (name.empty()) throw std::runtime_error("Empty schematic identifier");
    return name.find(':') == name.npos ? "minecraft:" + std::string(name) : std::string(name);
}

template <std::size_t Size>
std::string modernName(const Alias (&aliases)[Size], std::string_view name) {
    const auto found = std::ranges::find(aliases, name, &Alias::first);
    return found == std::end(aliases) ? std::string(name) : qualified(found->second);
}

std::int32_t biomeNumber(std::string_view name) {
    if (name.starts_with("minecraft:")) name.remove_prefix(10);
    const auto found = std::ranges::find(biomeNumbers, name, [](const auto& entry) { return entry.first; });
    return found == std::end(biomeNumbers) ? 1 : found->second;
}

// ---- Conversion ----

using ChunkPosition = std::pair<std::int32_t, std::int32_t>; // Z before X, as in region files.

struct EncodedList {
    std::size_t size = 0;
    Bytes compounds;
};

class SchematicWorld {
public:
    explicit SchematicWorld(const fs::path& path) {
        std::map<std::string, std::size_t, std::less<>> arrays;
        DocumentReader(path, [&](std::string_view name, std::size_t size) {
            arrays.insert_or_assign(std::string(name), size);
            return ArraySink{};
        }, &metadata_).read();
        auto root = Tag::root(metadata_, std::endian::big);
        if (const auto nested = root.child("Schematic", Type::compound)) root = *nested;

        // MCEdit files hold numeric block IDs. Either extension may be used, so look at the content.
        legacy_ = arrays.contains("Blocks");
        const auto layout = legacy_ ? 0 : integer(root, "Version", 0);
        if (!legacy_ && layout != 2 && layout != 3) {
            throw std::runtime_error("Expected an MCEdit schematic or a Sponge schematic in format version 2 or 3");
        }
        const auto materials = root.child("Materials");
        if (legacy_ && materials && materials->type() == Type::string && materials->asString() == "Pocket") {
            throw std::runtime_error("MCEdit schematics made from Pocket Edition worlds are not supported");
        }
        const auto dataVersion = legacy_ ? java1122 : integer(root, "DataVersion", 0);
        if (!legacy_ && dataVersion < java113) {
            throw std::runtime_error("Expected a schematic with Minecraft Java 1.13 or newer block states");
        }
        release_ = nearestJavaRelease(static_cast<std::int32_t>(dataVersion));

        const auto width = dimension(root, "Width");
        const auto height = dimension(root, "Height");
        const auto length = dimension(root, "Length");
        if (width <= 0 || height <= 0 || length <= 0 || width > 65535 || length > 65535 || height > maxHeight ||
            width * length > std::numeric_limits<std::int32_t>::max() / height) {
            throw std::runtime_error("Schematic dimensions exceed the supported world size");
        }
        width_ = static_cast<std::int32_t>(width);
        height_ = static_cast<std::int32_t>(height);
        length_ = static_cast<std::int32_t>(length);
        if (height_ > classicWorldHeight && release_.dataVersion < java118) {
            throw std::runtime_error("The build is " + std::to_string(height_) + " blocks high, but Minecraft " +
                                     release_.name + " worlds only fit " + std::to_string(classicWorldHeight));
        }
        // A standalone world anchors the build at the origin, the stored offset only matters when pasting.
        bottomY_ = height_ > classicWorldHeight ? lowestY : 0;

        const auto metadata = root.child("Metadata");
        const auto title = metadata && metadata->type() == Type::compound ? metadata->child("Name") : std::nullopt;
        if (title && title->type() == Type::string && !title->asString().empty()) {
            name_ = title->asString();
        } else {
            const auto stem = path.stem().u8string();
            name_.assign(stem.begin(), stem.end());
        }

        readVolumes(path, root, layout == 3, arrays);
        readBlockEntities(root, layout == 3);
        readEntities(root, layout == 3);
        metadata_ = {};
    }

    std::int32_t height() const { return height_; }

    void write(const fs::path& world) const {
        const auto directory = (release_.dataVersion >= java261 ? world / "dimensions/minecraft/overworld" : world) / "region";
        fs::create_directories(directory);
        writeLevel(world / "level.dat");

        std::map<ChunkPosition, std::vector<ChunkPosition>> strays;
        for (const auto& [chunk, list] : entities_) {
            const auto [z, x] = chunk;
            if (!inside(x, z)) strays[{z >> 5, x >> 5}].push_back(chunk);
        }
        for (std::int32_t z = 0; z <= (length_ - 1) >> 9; ++z) {
            for (std::int32_t x = 0; x <= (width_ - 1) >> 9; ++x) strays.try_emplace({z, x});
        }
        for (const auto& [region, outside] : strays) {
            const auto [regionZ, regionX] = region;
            RegionWriter output(directory / ("r." + std::to_string(regionX) + "." + std::to_string(regionZ) + ".mca"));
            for (std::int32_t z = regionZ * 32; z < regionZ * 32 + 32; ++z) {
                for (std::int32_t x = regionX * 32; x < regionX * 32 + 32; ++x) {
                    if (inside(x, z)) output.write(x, z, chunk(x, z));
                }
            }
            for (const auto& [z, x] : outside) output.write(x, z, chunk(x, z));
            output.finish();
        }
    }

private:
    static std::int64_t integer(Tag parent, std::string_view name, std::int64_t fallback) {
        const auto value = parent.child(name);
        return value ? value->asInteger() : fallback;
    }

    static std::int64_t dimension(Tag root, std::string_view name) {
        const auto value = root.child(name);
        if (!value) return 0;
        // Sizes are unsigned shorts, but some editors store them as integers.
        return value->type() == Type::shortInteger ? static_cast<std::uint16_t>(value->asInteger()) : value->asInteger();
    }

    bool inside(std::int32_t chunkX, std::int32_t chunkZ) const {
        return chunkX >= 0 && chunkZ >= 0 && chunkX <= (width_ - 1) >> 4 && chunkZ <= (length_ - 1) >> 4;
    }

    void readVolumes(const fs::path& path, Tag root, bool nested,
                     const std::map<std::string, std::size_t, std::less<>>& arrays) {
        const auto count = static_cast<std::size_t>(width_) * height_ * length_;
        const auto area = static_cast<std::size_t>(width_) * length_;
        const auto size = [&](std::string_view name) {
            const auto found = arrays.find(name);
            return found == arrays.end() ? std::optional<std::size_t>{} : found->second;
        };
        std::map<std::string, ArraySink, std::less<>> sinks;
        if (legacy_) {
            if (*size("Blocks") < count || size("Data").value_or(count) < count) {
                throw std::runtime_error("Missing or truncated schematic block data");
            }
            for (auto* volume : {&ids_, &data_, &highIds_}) volume->emplace(width_, height_, length_);
            const auto store = [](SectionedVolume& volume, std::uint32_t value) {
                if (!volume.full()) volume.append(value);
            };
            sinks["Blocks"] = [this, store](ByteView bytes) { for (const auto id : bytes) store(*ids_, id); };
            sinks["Data"] = [this, store](ByteView bytes) { for (const auto value : bytes) store(*data_, value & 15); };
            // The upper four bits of two block IDs are packed into each extra byte.
            sinks["AddBlocks"] = [this, store](ByteView bytes) {
                for (const auto pair : bytes) {
                    store(*highIds_, pair & 15);
                    store(*highIds_, pair >> 4);
                }
            };
            if (size("Biomes") == area) {
                biomes_.emplace(NamedVolume{{}, {width_, 1, length_}});
                sinks["Biomes"] = [this](ByteView bytes) { for (const auto id : bytes) biomes_->values.append(id); };
            }
        } else {
            const auto open = [&](std::string_view container, std::string_view palette, std::string_view array,
                                  std::int32_t layers, bool required, std::optional<NamedVolume>& volume) {
                const auto parent = nested ? root.child(container) : std::optional(root);
                const auto name = nested ? std::string(container) + "/Data" : std::string(array);
                const auto stored = size(name);
                if (!parent || (!stored && !required)) return;
                const auto entries = parent->child(nested ? "Palette" : palette);
                if (!stored || !entries || entries->type() != Type::compound || *stored < area * layers) {
                    throw std::runtime_error("Missing or truncated schematic palette data");
                }
                sinks[name] = readPalette(*entries, layers, required ? std::vector{std::string(air)} : std::vector<std::string>{}, volume);
            };
            open("Blocks", "Palette", "BlockData", height_, true, blocks_);
            open("Biomes", "BiomePalette", "BiomeData", nested ? height_ : 1, false, biomes_);
        }
        DocumentReader(path, [&](std::string_view name, std::size_t) {
            const auto found = sinks.find(name);
            if (found == sinks.end()) return ArraySink{};
            auto sink = std::move(found->second);
            sinks.erase(found);
            return sink;
        }, nullptr).read();
    }

    // Unpacks the variable-length palette positions of a Sponge schematic.
    ArraySink readPalette(Tag palette, std::int32_t layers, std::vector<std::string> names, std::optional<NamedVolume>& output) {
        std::unordered_map<std::uint32_t, std::uint32_t> positions;
        palette.forEachChild([&](std::string_view text, Tag index) {
            auto name = qualified(text);
            const bool known = !names.empty() && names.front() == name;
            const auto position = known ? 0 : static_cast<std::uint32_t>(names.size());
            if (index.type() != Type::integer || index.asInt() < 0 ||
                !positions.try_emplace(index.asInt(), position).second) {
                throw std::runtime_error("Invalid or duplicate schematic palette index");
            }
            if (!known) names.push_back(std::move(name));
        });
        output.emplace(NamedVolume{std::move(names), {width_, layers, length_}});
        return [&volume = output->values, positions = std::move(positions), previous = std::uint32_t{0}, position = std::uint32_t{0},
                value = std::uint32_t{0}, shift = 0U, first = true](ByteView bytes) mutable {
            if (bytes.empty() && (shift != 0 || !volume.full())) {
                throw std::runtime_error("Truncated schematic palette data");
            }
            for (const auto byte : bytes) {
                if (shift == 28 && byte > 7) throw std::runtime_error("Schematic palette index exceeds an integer");
                value |= static_cast<std::uint32_t>(byte & 127) << shift;
                if (byte & 128) {
                    shift += 7;
                    continue;
                }
                if (first || value != previous) {
                    const auto found = positions.find(value);
                    if (found == positions.end()) throw std::runtime_error("Unknown schematic palette index");
                    position = found->second;
                    previous = value;
                    first = false;
                }
                if (volume.full()) throw std::runtime_error("Trailing schematic palette data");
                volume.append(position);
                value = 0;
                shift = 0;
            }
        };
    }

    static std::optional<Tag> compounds(std::optional<Tag> parent, std::string_view name) {
        const auto list = parent ? parent->child(name) : std::nullopt;
        // Editors write empty lists with any element type.
        return list && list->type() == Type::list && list->listElementType() == Type::compound ? list : std::nullopt;
    }

    static std::optional<std::string_view> text(Tag parent, std::string_view name) {
        const auto value = parent.child(name);
        return value && value->type() == Type::string ? std::optional(value->asString()) : std::nullopt;
    }

    static void copyFields(Bytes& output, std::optional<Tag> source, std::initializer_list<std::string_view> except) {
        if (!source || source->type() != Type::compound) return;
        source->forEachChild([&](std::string_view name, Tag value) {
            if (std::ranges::find(except, name) == except.end()) putTag(output, name, value);
        });
    }

    void readBlockEntities(Tag root, bool nested) {
        const auto list = compounds(nested ? root.child("Blocks") : std::optional(root),
                                    legacy_ ? "TileEntities" : "BlockEntities");
        if (!list) return;
        list->forEachListEntry(Type::compound, [&](Tag entry) {
            const auto id = text(entry, legacy_ ? "id" : "Id");
            if (!id) return;
            std::array<std::int32_t, 3> position;
            const auto packed = legacy_ ? std::nullopt : entry.child("Pos", Type::intArray);
            for (std::size_t axis = 0; axis < 3; ++axis) {
                constexpr std::string_view names[]{"x", "y", "z"};
                position[axis] = legacy_ ? static_cast<std::int32_t>(integer(entry, names[axis], -1))
                                         : packed ? packed->intAt(axis) : -1;
            }
            const auto [x, y, z] = position;
            // Cropped files may keep the data of blocks which are no longer part of the build.
            if (x < 0 || y < 0 || z < 0 || x >= width_ || y >= height_ || z >= length_) return;

            auto& target = blockEntities_[{z >> 4, x >> 4}];
            auto& output = target.compounds;
            ++target.size;
            putString(output, "id", legacy_ ? modernName(oldBlockEntities, *id) : qualified(*id));
            putInt(output, "x", x);
            putInt(output, "y", y + bottomY_);
            putInt(output, "z", z);
            if (legacy_) {
                const auto spawn = entry.child("SpawnData");
                const bool detailed = spawn && spawn->type() == Type::compound;
                auto creature = detailed ? text(*spawn, "id") : std::nullopt;
                if (!creature) creature = text(entry, "EntityId");
                if (creature) {
                    copyFields(output, entry, {"id", "x", "y", "z", "SpawnData"});
                    beginCompound(output, "SpawnData");
                    if (detailed) copyFields(output, spawn, {"id"});
                    putString(output, "id", modernName(oldEntities, *creature));
                    endCompound(output);
                } else {
                    copyFields(output, entry, {"id", "x", "y", "z"});
                }
            } else {
                copyFields(output, nested ? entry.child("Data") : std::optional(entry), {"id", "Id", "Pos", "x", "y", "z"});
            }
            endCompound(output);
        });
    }

    void readEntities(Tag root, bool nested) {
        const auto list = compounds(root, "Entities");
        if (!list) return;
        std::array<std::int32_t, 3> origin{};
        if (legacy_) {
            constexpr std::string_view names[]{"WEOriginX", "WEOriginY", "WEOriginZ"};
            for (std::size_t axis = 0; axis < 3; ++axis) origin[axis] = static_cast<std::int32_t>(integer(root, names[axis], 0));
        } else if (const auto offset = root.child("Offset"); offset && offset->type() == Type::intArray && offset->intArraySize() == 3) {
            for (std::size_t axis = 0; axis < 3; ++axis) origin[axis] = offset->intAt(axis);
        }
        list->forEachListEntry(Type::compound, [&](Tag entry) {
            const auto id = text(entry, legacy_ ? "id" : "Id");
            const auto stored = entry.child("Pos");
            if (!id || !stored || stored->type() != Type::list || stored->listElementType() != Type::doubleNumber ||
                stored->listSize(Type::doubleNumber) != 3) return;
            std::array<double, 3> position{};
            stored->forEachListEntry(Type::doubleNumber, [&, axis = std::size_t{0}](Tag value) mutable {
                position[axis++] = value.asReal();
            });
            const bool absolute = !within(position, {}) && within(position, origin);
            if (absolute) {
                for (std::size_t axis = 0; axis < 3; ++axis) position[axis] -= origin[axis];
            }
            if (!std::ranges::all_of(position, [](double value) { return std::abs(value) < 30'000'000; })) return;

            const auto data = nested ? entry.child("Data") : std::optional(entry);
            const auto chunkX = static_cast<std::int32_t>(std::floor(position[0])) >> 4;
            const auto chunkZ = static_cast<std::int32_t>(std::floor(position[2])) >> 4;
            auto& target = entities_[{chunkZ, chunkX}];
            auto& output = target.compounds;
            ++target.size;
            putString(output, "id", legacy_ ? modernName(oldEntities, *id) : qualified(*id));
            copyFields(output, data, {"id", "Id", "Pos", "block_pos", "TileX", "TileY", "TileZ"});
            placeAttachment(output, data, position, absolute ? origin : std::array<std::int32_t, 3>{});
            position[1] += bottomY_;
            beginList(output, "Pos", Type::doubleNumber, 3);
            for (const auto value : position) append(output, std::bit_cast<std::uint64_t>(value));
            endCompound(output);
        });
    }

    // WorldEdit saves entities at their original world position, while other editors make it relative.
    bool within(const std::array<double, 3>& position, const std::array<std::int32_t, 3>& origin) const {
        const std::array size{width_, height_, length_};
        for (std::size_t axis = 0; axis < 3; ++axis) {
            const auto relative = position[axis] - origin[axis];
            if (!(relative >= -1 && relative <= size[axis] + 1)) return false;
        }
        return true;
    }

    // The block a painting or an item frame occupies may still refer to the original world.
    void placeAttachment(Bytes& output, std::optional<Tag> data, const std::array<double, 3>& position,
                         const std::array<std::int32_t, 3>& origin) const {
        if (!data || data->type() != Type::compound) return;
        constexpr std::string_view names[]{"TileX", "TileY", "TileZ"};
        const auto packed = data->child("block_pos");
        const bool attached = packed && packed->type() == Type::intArray && packed->intArraySize() == 3;
        std::array<std::int32_t, 3> blocks{};
        for (std::size_t axis = 0; axis < 3; ++axis) {
            const auto tile = data->child(names[axis]);
            const bool separate = tile && tile->type() == Type::integer;
            if (!attached && !separate) return;
            const auto block = static_cast<double>(attached ? packed->intAt(axis) : tile->asInt()) - origin[axis];
            blocks[axis] = static_cast<std::int32_t>(std::abs(block + 0.5 - position[axis]) <= 2 ? block : std::floor(position[axis]));
        }
        blocks[1] += bottomY_;
        if (attached) putInts(output, "block_pos", blocks);
        for (std::size_t axis = 0; !attached && axis < 3; ++axis) putInt(output, names[axis], blocks[axis]);
    }

    std::uint32_t biomeAt(std::int32_t x, std::int32_t y, std::int32_t z) const {
        const auto layer = legacy_ || !tallBiomes() ? 0 : std::clamp(y - bottomY_, 0, height_ - 1);
        return biomes_->values.at(std::clamp(x, 0, width_ - 1), layer, std::clamp(z, 0, length_ - 1));
    }

    bool tallBiomes() const { return biomes_ && biomes_->values.layers() > 1; }

    void putColumnBiomes(Bytes& output, std::int32_t chunkX, std::int32_t chunkZ) const {
        std::vector<std::int32_t> numbers;
        const auto add = [&](std::int32_t x, std::int32_t y, std::int32_t z) {
            const auto value = biomeAt(chunkX * 16 + x, y, chunkZ * 16 + z);
            numbers.push_back(legacy_ ? static_cast<std::int32_t>(value) : biomeNumber(biomes_->names[value]));
        };
        if (tallBiomes() && release_.dataVersion >= java115) {
            for (int y = 0; y < classicWorldHeight; y += 4) {
                for (int z = 0; z < 16; z += 4) {
                    for (int x = 0; x < 16; x += 4) add(x, y, z);
                }
            }
        } else {
            for (int z = 0; z < 16; ++z) {
                for (int x = 0; x < 16; ++x) add(x, 0, z);
            }
        }
        if (legacy_) putBytes(output, "Biomes", Bytes(numbers.begin(), numbers.end()));
        else putInts(output, "Biomes", numbers);
    }

    void putSectionBiomes(Bytes& output, std::int32_t chunkX, std::int32_t sectionY, std::int32_t chunkZ) const {
        std::vector<std::uint32_t> palette;
        std::array<std::size_t, 64> cells;
        for (int i = 0; i < 64; ++i) {
            const auto biome = biomeAt(chunkX * 16 + (i & 3) * 4, sectionY * 16 + (i >> 4) * 4, chunkZ * 16 + (i >> 2 & 3) * 4);
            const auto found = std::ranges::find(palette, biome);
            cells[i] = static_cast<std::size_t>(found - palette.begin());
            if (found == palette.end()) palette.push_back(biome);
        }
        beginCompound(output, "biomes");
        beginList(output, "palette", Type::string, palette.size());
        for (const auto biome : palette) appendString(output, biomes_->names[biome]);
        if (palette.size() > 1) putPacked(output, "data", cells.size(), palette.size(), 1, [&](std::size_t i) { return cells[i]; });
        endCompound(output);
    }

    static void putBlockState(Bytes& output, std::string_view state) {
        const auto start = state.find('[');
        putString(output, "Name", state.substr(0, start));
        if (start != state.npos) {
            if (!state.ends_with(']')) throw std::runtime_error("Invalid schematic block state: " + std::string(state));
            beginCompound(output, "Properties");
            auto properties = state.substr(start + 1, state.size() - start - 2);
            while (!properties.empty()) {
                const auto property = properties.substr(0, properties.find(','));
                const auto equals = property.find('=');
                if (equals == property.npos || equals == 0 || equals + 1 == property.size()) {
                    throw std::runtime_error("Invalid schematic block state: " + std::string(state));
                }
                putString(output, property.substr(0, equals), property.substr(equals + 1));
                properties.remove_prefix(std::min(property.size() + 1, properties.size()));
            }
            endCompound(output);
        }
        endCompound(output);
    }

    // Returns false for a section of air.
    bool putNamedBlocks(Bytes& output, std::int32_t x, std::int32_t y, std::int32_t z) const {
        SectionValues values;
        if (!blocks_ || !blocks_->values.read(x, y, z, values)) return false;
        std::vector<std::uint32_t> palette;
        std::unordered_map<std::uint32_t, std::uint16_t> positions;
        std::array<std::uint16_t, blocksPerSection> cells;
        auto previous = values.front() + 1;
        for (std::size_t i = 0; i < blocksPerSection; ++i) {
            if (values[i] == previous) {
                cells[i] = cells[i - 1];
                continue;
            }
            previous = values[i];
            const auto [position, added] = positions.try_emplace(previous, static_cast<std::uint16_t>(palette.size()));
            if (added) palette.push_back(previous);
            cells[i] = position->second;
        }
        const bool modern = release_.dataVersion >= java118;
        if (modern) beginCompound(output, "block_states");
        beginList(output, modern ? "palette" : "Palette", Type::compound, palette.size());
        for (const auto entry : palette) putBlockState(output, blocks_->names[entry]);
        if (palette.size() > 1 || !modern) {
            putPacked(output, modern ? "data" : "BlockStates", blocksPerSection, palette.size(), 4,
                      [&](std::size_t i) { return cells[i]; });
        }
        if (modern) endCompound(output);
        return true;
    }

    bool putNumericBlocks(Bytes& output, std::int32_t x, std::int32_t y, std::int32_t z) const {
        SectionValues ids{}, data{}, high{};
        const bool low = ids_->read(x, y, z, ids);
        const bool extended = highIds_->read(x, y, z, high);
        if (!low && !extended) return false;
        data_->read(x, y, z, data);
        const auto nibbles = [](const SectionValues& values) {
            Bytes packed(blocksPerSection / 2);
            for (std::size_t i = 0; i < blocksPerSection; ++i) packed[i / 2] |= static_cast<std::uint8_t>(values[i] << (i % 2 * 4));
            return packed;
        };
        putBytes(output, "Blocks", Bytes(ids.begin(), ids.end()));
        putBytes(output, "Data", nibbles(data));
        if (extended) putBytes(output, "Add", nibbles(high));
        return true;
    }

    Bytes chunk(std::int32_t x, std::int32_t z) const {
        const bool modern = release_.dataVersion >= java118;
        const bool present = inside(x, z);
        const bool sectionBiomes = modern && biomes_;
        EncodedList sections;
        const auto addSection = [&](std::int32_t y, const auto& writeBlocks) {
            Bytes section;
            putByte(section, "Y", static_cast<std::int8_t>(y));
            const bool filled = writeBlocks(section);
            if (!filled && !sectionBiomes) return;
            if (sectionBiomes) putSectionBiomes(section, x, y, z);
            endCompound(section);
            sections.compounds.insert(sections.compounds.end(), section.begin(), section.end());
            ++sections.size;
        };
        if (sectionBiomes) {
            // Biomes belong to a position in the list, so it has to start at the bottom of the world.
            for (auto y = lowestY >> 4; y < bottomY_ >> 4; ++y) addSection(y, [](Bytes&) { return false; });
        }
        for (std::int32_t y = 0; y <= (height_ - 1) >> 4; ++y) {
            addSection((bottomY_ >> 4) + y, [&](Bytes& output) {
                return present && (legacy_ ? putNumericBlocks(output, x, y, z) : putNamedBlocks(output, x, y, z));
            });
        }

        Bytes output;
        output.reserve(sections.compounds.size() + 1024);
        beginCompound(output, "");
        putInt(output, "DataVersion", release_.dataVersion);
        if (!modern) beginCompound(output, "Level");
        putInt(output, "xPos", x);
        putInt(output, "zPos", z);
        if (legacy_) putByte(output, "TerrainPopulated", 1);
        else putString(output, "Status", release_.dataVersion < 1901 ? "postprocessed" : modern ? "minecraft:full" : "full");
        if (biomes_ && !modern) putColumnBiomes(output, x, z);
        const auto putList = [&](std::string_view name, const EncodedList& list) {
            beginList(output, name, Type::compound, list.size);
            output.insert(output.end(), list.compounds.begin(), list.compounds.end());
        };
        const auto find = [&](const auto& lists) {
            const auto found = lists.find({z, x});
            return found == lists.end() ? EncodedList{} : found->second;
        };
        putList(modern ? "sections" : "Sections", sections);
        putList(modern ? "block_entities" : "TileEntities", find(blockEntities_));
        // Every reader also accepts entities next to the terrain, as in worlds from before Java 1.17.
        putList("Entities", find(entities_));
        if (!modern) endCompound(output);
        endCompound(output);
        return output;
    }

    void putVoidLayers(Bytes& output) const {
        putString(output, "biome", "minecraft:plains");
        beginList(output, "layers", Type::compound, 1);
        putString(output, "block", air);
        putInt(output, "height", 1);
        endCompound(output);
    }

    void writeLevel(const fs::path& path) const {
        const auto version = release_.dataVersion;
        const std::array spawn{width_ / 2, bottomY_ + height_, length_ / 2};
        Bytes output;
        beginCompound(output, "");
        beginCompound(output, "Data");
        putInt(output, "version", 19133);
        putInt(output, "DataVersion", version);
        beginCompound(output, "Version");
        putInt(output, "Id", version);
        putString(output, "Name", release_.name);
        putByte(output, "Snapshot", 0);
        endCompound(output);
        putString(output, "LevelName", name_);
        putInt(output, "GameType", 1);
        putByte(output, "initialized", 1);
        constexpr std::string_view names[]{"SpawnX", "SpawnY", "SpawnZ"};
        for (std::size_t axis = 0; axis < 3; ++axis) putInt(output, names[axis], spawn[axis]);
        if (version >= java1219) {
            beginCompound(output, "spawn");
            putString(output, "dimension", "minecraft:overworld");
            putInts(output, "pos", spawn);
            endCompound(output);
        }
        if (version < java116) {
            header(output, Type::longInteger, "RandomSeed");
            append(output, worldSeed);
            putString(output, "generatorName", "flat");
            putInt(output, "generatorVersion", 0);
            if (version < java113) {
                putString(output, "generatorOptions", "3;minecraft:air;127;decoration");
            } else {
                beginCompound(output, "generatorOptions");
                putVoidLayers(output);
                endCompound(output);
            }
        } else {
            beginCompound(output, version >= java261 ? "world_gen_settings" : "WorldGenSettings");
            header(output, Type::longInteger, "seed");
            append(output, worldSeed);
            beginCompound(output, "dimensions");
            beginCompound(output, "minecraft:overworld");
            putString(output, "type", "minecraft:overworld");
            beginCompound(output, "generator");
            putString(output, "type", "minecraft:flat");
            beginCompound(output, "settings");
            putVoidLayers(output);
            for (int depth = 0; depth < 5; ++depth) endCompound(output);
        }
        endCompound(output);
        endCompound(output);

        std::ofstream file(path, std::ios::binary | std::ios::trunc);
        writeFile(file, compress(output, true));
        file.close();
        if (!file) throw std::runtime_error("Cannot finish the unpacked schematic settings");
    }

    Bytes metadata_;
    bool legacy_ = false;
    JavaRelease release_;
    std::string name_;
    std::int32_t width_ = 0, height_ = 0, length_ = 0, bottomY_ = 0;
    std::optional<NamedVolume> blocks_, biomes_;
    std::optional<SectionedVolume> ids_, data_, highIds_;
    std::map<ChunkPosition, EncodedList> blockEntities_, entities_;
};

} // namespace

bool isSchematic(const fs::path& input) {
    auto extension = input.extension().u8string();
    for (auto& ch : extension) {
        if (ch >= u8'A' && ch <= u8'Z') ch += u8'a' - u8'A';
    }
    std::error_code error;
    return (extension == u8".schem" || extension == u8".schematic") && !fs::is_directory(input, error);
}

std::int32_t writeSchematicWorld(const fs::path& schematic, const fs::path& world) {
    const SchematicWorld source(schematic);
    source.write(world);
    return source.height();
}

} // namespace fast_chunk
