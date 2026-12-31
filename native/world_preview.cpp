#include "world_preview.h"

#include "anvil.h"
#include "bedrock_level.h"
#include "java_chunk.h"
#include "world_version.h"

#include <miniz.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bitset>
#include <charconv>
#include <fstream>
#include <limits>
#include <map>
#include <mutex>
#include <ostream>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace fast_chunk {
namespace {

namespace fs = std::filesystem;
using nbt::Tag;
using nbt::Type;

struct NamedColor {
    std::string_view name;
    std::uint32_t rgb;
};

struct NumericColor {
    std::uint16_t id;
    std::uint8_t first, last;
    std::uint32_t rgb;
};

#include "preview_colors.inc"

constexpr std::size_t blocksPerSection = 4096;
constexpr int regionPixels = 512;

std::uint32_t colorOf(std::string_view name) {
    constexpr std::string_view prefix = "minecraft:";
    if (name.starts_with(prefix)) name.remove_prefix(prefix.size());
    const auto found = std::ranges::lower_bound(namedColors, name, {}, &NamedColor::name);
    return found != std::end(namedColors) && found->name == name ? found->rgb : 0;
}

const std::vector<std::uint32_t>& numericPalette() {
    static const auto palette = [] {
        std::vector<std::uint32_t> colors(65536);
        for (const auto& color : numericColors) {
            for (unsigned data = color.first; data <= color.last; ++data) colors[color.id << 4 | data] = color.rgb;
        }
        return colors;
    }();
    return palette;
}

std::uint32_t paletteColor(Tag state) {
    if (state.type() == Type::string) return colorOf(state.asString());
    if (state.type() != Type::compound) return 0;
    // Lists with mixed entries wrap the plain ones in a compound with an empty name.
    if (const auto wrapped = state.child(""); wrapped && wrapped->type() == Type::string) return colorOf(wrapped->asString());
    auto name = state.child("id");
    if (!name) name = state.child("Name");
    return name && name->type() == Type::string ? colorOf(name->asString()) : 0;
}

using SectionColors = std::array<std::uint32_t, blocksPerSection>;

// Returns false for sections without any color.
bool readSection(Tag section, SectionColors& output) {
    const auto states = section.child("block_states", Type::compound);
    const auto palette = states ? states->child("palette", Type::list) : section.child("Palette", Type::list);
    if (!palette) {
        const auto blocks = section.child("Blocks", Type::byteArray);
        if (!blocks) return false;
        const auto nibbles = [&](std::string_view name) {
            const auto tag = section.child(name, Type::byteArray);
            return tag ? tag->asByteArray() : std::span<const std::uint8_t>{};
        };
        const auto ids = blocks->asByteArray(), data = nibbles("Data"), extra = nibbles("Add");
        if (ids.size() != blocksPerSection || (!data.empty() && data.size() != blocksPerSection / 2) ||
            (!extra.empty() && extra.size() != blocksPerSection / 2)) {
            throw std::runtime_error("Invalid numeric Java block array length");
        }
        const auto nibble = [](std::span<const std::uint8_t> bytes, std::size_t i) -> unsigned {
            return bytes.empty() ? 0 : bytes[i / 2] >> (i % 2 * 4) & 15;
        };
        const auto& colors = numericPalette();
        for (std::size_t i = 0; i < blocksPerSection; ++i) {
            output[i] = colors[nibble(extra, i) << 12 | ids[i] << 4 | nibble(data, i)];
        }
        return true;
    }

    std::vector<std::uint32_t> colors;
    const auto element = palette->listElementType();
    if (element == Type::end) return false;
    palette->forEachListEntry(element, [&](Tag state) { colors.push_back(paletteColor(state)); });
    if (std::ranges::all_of(colors, [](auto color) { return color == 0; })) return false;
    const auto packed = states ? states->child("data", Type::longArray) : section.child("BlockStates", Type::longArray);
    if (colors.size() == 1 || !packed) {
        output.fill(colors.front());
        return true;
    }
    const PackedPalette indices(*packed, blocksPerSection, colors.size(), 4, true);
    for (std::size_t i = 0; i < blocksPerSection; ++i) {
        const auto index = indices.index(i);
        output[i] = index < colors.size() ? colors[index] : 0;
    }
    return true;
}

struct Region {
    std::size_t dimension;
    std::int32_t x, z;
    fs::path path;
    std::bitset<1024> chunks;
};

class RegionImage {
public:
    // Colors every column with its highest visible block. Returns false for an empty chunk.
    bool draw(int chunkX, int chunkZ, const ColumnTags& column) {
        if (!column.sections || column.sections->type() != Type::list ||
            column.sections->listElementType() != Type::compound) return false;
        std::map<int, Tag, std::greater<>> sections;
        column.sections->forEachListEntry(Type::compound, [&](Tag section) {
            const auto height = section.child("Y");
            if (height && (height->type() == Type::byte || height->type() == Type::integer)) {
                sections.insert_or_assign(static_cast<std::int8_t>(height->asInteger()), section);
            }
        });
        std::bitset<256> done;
        SectionColors colors;
        for (const auto& [height, section] : sections) {
            if (done.all()) break;
            if (!readSection(section, colors)) continue;
            for (std::size_t i = 0; i < 256; ++i) {
                if (done[i]) continue;
                for (int y = 15; y >= 0; --y) {
                    const auto rgb = colors[static_cast<std::size_t>(y) << 8 | i];
                    if (rgb == 0) continue;
                    auto* pixel = &pixels_[((chunkZ * 16 + (i >> 4)) * regionPixels + chunkX * 16 + (i & 15)) * 4];
                    pixel[0] = static_cast<std::uint8_t>(rgb >> 16);
                    pixel[1] = static_cast<std::uint8_t>(rgb >> 8);
                    pixel[2] = static_cast<std::uint8_t>(rgb);
                    pixel[3] = 255;
                    done.set(i);
                    break;
                }
            }
        }
        return done.any();
    }

    void write(const fs::path& path) const {
        std::size_t size = 0;
        constexpr mz_uint fast = 1;
        const auto image = std::unique_ptr<void, decltype(&mz_free)>(
            tdefl_write_image_to_png_file_in_memory_ex(pixels_.data(), regionPixels, regionPixels, 4, &size, fast, MZ_FALSE), mz_free);
        std::ofstream file(path, std::ios::binary | std::ios::trunc);
        if (!image || !file.write(static_cast<const char*>(image.get()), static_cast<std::streamsize>(size)).flush()) {
            throw std::runtime_error("Cannot write a world preview image");
        }
    }

private:
    std::vector<std::uint8_t> pixels_ = std::vector<std::uint8_t>(regionPixels * regionPixels * 4);
};

// Returns the coordinates of a file named r.<x>.<z>.mca.
std::optional<std::pair<std::int32_t, std::int32_t>> regionCoordinates(const std::string& name) {
    if (!name.starts_with("r.") || !name.ends_with(".mca")) return std::nullopt;
    const auto parts = std::string_view(name).substr(2, name.size() - 6);
    const auto dot = parts.find('.');
    if (dot == parts.npos) return std::nullopt;
    std::int32_t x, z;
    const auto parse = [](std::string_view part, std::int32_t& value) {
        const auto [end, error] = std::from_chars(part.data(), part.data() + part.size(), value);
        return error == std::errc{} && end == part.data() + part.size();
    };
    if (!parse(parts.substr(0, dot), x) || !parse(parts.substr(dot + 1), z)) return std::nullopt;
    return std::pair{x, z};
}

void little(std::ostream& output, std::uint32_t value, unsigned bytes = 4) {
    for (unsigned i = 0; i < bytes; ++i) output.put(static_cast<char>(value >> (i * 8)));
}

} // namespace

std::vector<Dimension> worldDimensions(const fs::path& world) {
    constexpr std::int32_t firstNamespaced = 4786;
    const auto release = detectJavaVersion(world / "level.dat");
    if (!release) throw std::runtime_error("Expected a Java world");
    auto dimensions = DimensionRegistry(world, release->dataVersion >= firstNamespaced, {}).dimensions;
    std::erase_if(dimensions, [](const Dimension& dimension) { return !fs::exists(dimension.directory); });
    return dimensions;
}

std::vector<std::pair<std::int32_t, std::int32_t>> regionFiles(const Dimension& dimension, bool entities) {
    std::set<std::pair<std::int32_t, std::int32_t>> regions;
    for (const auto* folder : {"region", "entities"}) {
        const auto directory = dimension.directory / folder;
        if ((!entities && std::string_view(folder) == "entities") || !fs::is_directory(directory)) continue;
        for (const auto& entry : fs::directory_iterator(directory)) {
            if (!entry.is_regular_file() || entry.file_size() < 4096) continue;
            if (const auto position = regionCoordinates(entry.path().filename().string())) regions.insert(*position);
        }
    }
    return {regions.begin(), regions.end()};
}

void writeWorldPreview(const fs::path& world, const fs::path& output, std::ostream& progress) {
    const auto dimensions = worldDimensions(world);
    std::vector<Region> regions;
    for (std::size_t i = 0; i < dimensions.size(); ++i) {
        for (const auto [x, z] : regionFiles(dimensions[i], false)) {
            const auto name = "r." + std::to_string(x) + "." + std::to_string(z) + ".mca";
            regions.push_back({i, x, z, dimensions[i].directory / "region" / name, {}});
        }
    }
    fs::create_directories(output);

    std::atomic<std::size_t> next = 0;
    std::mutex mutex;
    std::exception_ptr failure;
    std::size_t finished = 0;
    const auto work = [&] {
        try {
            for (auto i = next++; i < regions.size(); i = next++) {
                auto& region = regions[i];
                RegionImage image;
                std::optional<AnvilRegion> file;
                try {
                    file.emplace(region.path);
                } catch (const std::runtime_error&) {
                    // Chunker logs unreadable regions and continues.
                }
                for (int chunk = 0; file && chunk < 1024; ++chunk) {
                    const auto x = chunk & 31, z = chunk >> 5;
                    try {
                        const auto bytes = file->readChunk(region.x * 32 + x, region.z * 32 + z);
                        if (!bytes) continue;
                        const ColumnTags column(Tag::root(*bytes, std::endian::big));
                        if (isGenerated(column) && image.draw(x, z, column)) region.chunks.set(static_cast<std::size_t>(chunk));
                    } catch (const std::runtime_error&) {
                        // A damaged chunk leaves a gap in the map.
                    }
                }
                auto name = dimensions[region.dimension].identifier;
                std::ranges::replace(name, ':', '_');
                std::ranges::replace(name, '/', '_');
                if (region.chunks.any()) image.write(output / (name + "." + std::to_string(region.x) + "." + std::to_string(region.z) + ".png"));
                const std::lock_guard lock(mutex);
                progress << ++finished * 100 / regions.size() << '\n' << std::flush;
            }
        } catch (...) {
            const std::lock_guard lock(mutex);
            if (!failure) failure = std::current_exception();
            next = regions.size();
        }
    };
    std::vector<std::thread> threads;
    const auto count = std::min<std::size_t>({regions.size(), std::max(1U, std::thread::hardware_concurrency()), 8});
    for (std::size_t i = 1; i < count; ++i) threads.emplace_back(work);
    work();
    for (auto& thread : threads) thread.join();
    if (failure) std::rethrow_exception(failure);

    std::ofstream map(output / "map.bin", std::ios::binary | std::ios::trunc);
    little(map, static_cast<std::uint32_t>(dimensions.size()));
    for (std::size_t i = 0; i < dimensions.size(); ++i) {
        const auto& identifier = dimensions[i].identifier;
        little(map, static_cast<std::uint32_t>(identifier.size()), 2);
        map << identifier;
        constexpr auto lowest = std::numeric_limits<std::int32_t>::min(), highest = std::numeric_limits<std::int32_t>::max();
        std::int32_t minX = highest, minZ = highest, maxX = lowest, maxZ = lowest;
        std::uint32_t drawn = 0;
        for (const auto& region : regions) {
            if (region.dimension != i || region.chunks.none()) continue;
            ++drawn;
            for (int chunk = 0; chunk < 1024; ++chunk) {
                if (!region.chunks[static_cast<std::size_t>(chunk)]) continue;
                const auto x = region.x * 32 + (chunk & 31), z = region.z * 32 + (chunk >> 5);
                minX = std::min(minX, x);
                minZ = std::min(minZ, z);
                maxX = std::max(maxX, x);
                maxZ = std::max(maxZ, z);
            }
        }
        for (const auto value : {minX, minZ, maxX, maxZ}) little(map, static_cast<std::uint32_t>(value));
        little(map, drawn);
        for (const auto& region : regions) {
            if (region.dimension != i || region.chunks.none()) continue;
            little(map, static_cast<std::uint32_t>(region.x));
            little(map, static_cast<std::uint32_t>(region.z));
            // The app counts along X last, while region files count along X first.
            const auto chunkIndex = [](std::size_t bit) { return (bit & 31) << 5 | bit >> 5; };
            for (std::size_t byte = 0; byte < 128; ++byte) {
                std::uint8_t bits = 0;
                for (std::size_t bit = 0; bit < 8; ++bit) bits |= static_cast<std::uint8_t>(region.chunks[chunkIndex(byte * 8 + bit)] << bit);
                map.put(static_cast<char>(bits));
            }
        }
    }
    map.close();
    if (!map) throw std::runtime_error("Cannot write the world preview");
}

} // namespace fast_chunk
