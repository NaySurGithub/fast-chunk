#include "profile_pack.h"

#include "compression.h"
#include "desktop/bundle.h"
#include "nbt.h"

#include <zstd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <charconv>
#include <iostream>
#include <iterator>
#include <map>
#include <mutex>
#include <span>
#include <stdexcept>
#include <thread>
#include <unordered_map>
#include <utility>

namespace fast_chunk {
namespace {

namespace fs = std::filesystem;
using nbt::Tag;
using nbt::Type;
using Bytes = std::vector<std::uint8_t>;
using ByteView = std::span<const std::uint8_t>;

constexpr std::string_view packMagic = "FCPACK01";
constexpr std::array tables{ProfileTable::terrain, ProfileTable::level, ProfileTable::blockStates};
constexpr std::array<std::string_view, 3> tableFiles{"terrain.fcb", "level.nbt", "block-states.nbt.zlib"};
constexpr std::size_t maxTableBytes = 64 * 1024 * 1024;
constexpr std::uint32_t terrainWithDiagnosticList = 0x46434238;    // FCB8
constexpr std::uint32_t terrainWithInlineDiagnostics = 0x46434239; // FCB9

Bytes readAll(const fs::path& path) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    const auto size = file.tellg();
    if (size < 0 || size > static_cast<std::streamoff>(maxTableBytes)) throw std::runtime_error("Cannot read a conversion table");
    Bytes bytes(static_cast<std::size_t>(size));
    file.seekg(0);
    if (!file.read(reinterpret_cast<char*>(bytes.data()), size)) throw std::runtime_error("Truncated conversion table");
    return bytes;
}

std::string_view text(ByteView bytes) {
    return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

Bytes unpackFile(ProfileTable table, Bytes bytes) {
    if (table == ProfileTable::blockStates) return decodeJava(JavaCompression::zlib, bytes, maxTableBytes);
    const auto magic = text(bytes).substr(0, 4);
    if (magic != "FCBZ" && magic != "FCNZ") return bytes;
    if (bytes.size() <= 8) throw std::runtime_error("Truncated compressed conversion table");
    const auto size = std::uint32_t{bytes[4]} << 24 | std::uint32_t{bytes[5]} << 16 | std::uint32_t{bytes[6]} << 8 | bytes[7];
    if (size == 0 || size > maxTableBytes) {
        throw std::runtime_error(table == ProfileTable::level ? "Invalid size of the level rules" : "Invalid size of the block mappings");
    }
    try {
        return decodeZlibExact(ByteView(bytes).subspan(8), size);
    } catch (const std::runtime_error&) {
        throw std::runtime_error(table == ProfileTable::level ? "Invalid compressed level rules" : "Invalid compressed block mappings");
    }
}

void appendVarInt(Bytes& output, std::uint64_t value) {
    for (; value >= 128; value >>= 7) output.push_back(static_cast<std::uint8_t>(value | 128));
    output.push_back(static_cast<std::uint8_t>(value));
}

void appendBytes(Bytes& output, ByteView bytes) {
    output.insert(output.end(), bytes.begin(), bytes.end());
}

class Reader {
public:
    explicit Reader(ByteView bytes) : bytes_(bytes) {}

    ByteView take(std::size_t size) {
        if (size > bytes_.size()) throw std::runtime_error("Truncated conversion table");
        const auto result = bytes_.first(size);
        bytes_ = bytes_.subspan(size);
        return result;
    }

    std::uint64_t varInt() {
        std::uint64_t value = 0;
        for (unsigned shift = 0; shift < 64; shift += 7) {
            const auto byte = take(1).front();
            value |= static_cast<std::uint64_t>(byte & 127) << shift;
            if (!(byte & 128)) return value;
        }
        throw std::runtime_error("Invalid number in the conversion tables");
    }

    // Terrain tables are big endian.
    std::uint32_t integer(std::size_t size) {
        std::uint32_t value = 0;
        for (const auto byte : take(size)) value = value << 8 | byte;
        return value;
    }

    ByteView sized() { return take(integer(2)); }
    bool empty() const { return bytes_.empty(); }
    const std::uint8_t* position() const { return bytes_.data(); }

private:
    ByteView bytes_;
};

Bytes decompress(ByteView input) {
    const auto size = ZSTD_getFrameContentSize(input.data(), input.size());
    if (size == ZSTD_CONTENTSIZE_UNKNOWN || size == ZSTD_CONTENTSIZE_ERROR || size > maxTableBytes) {
        throw std::runtime_error("Invalid conversion table block");
    }
    Bytes output(static_cast<std::size_t>(size));
    const auto written = ZSTD_decompress(output.data(), output.size(), input.data(), input.size());
    if (ZSTD_isError(written) || written != output.size()) throw std::runtime_error("Damaged conversion table block");
    return output;
}

// A Java part is a sequence of items: the bytes of entries which are the same for every Bedrock release, or the
// number of an entry which each Bedrock part holds in its own form.
Bytes joinParts(ByteView java, ByteView bedrock) {
    Reader target(bedrock);
    std::vector<std::uint32_t> variants(static_cast<std::size_t>(target.varInt()));
    std::uint32_t known = 0;
    for (auto& variant : variants) {
        // Zero introduces the next text, other values count back from it.
        const auto distance = target.varInt();
        if (distance == 0) variant = known++;
        else if (distance <= known) variant = known - static_cast<std::uint32_t>(distance);
        else throw std::runtime_error("Invalid entry in the Bedrock conversion tables");
    }
    std::vector<std::size_t> lengths(known);
    for (auto& length : lengths) length = static_cast<std::size_t>(target.varInt());
    std::vector<ByteView> contents;
    contents.reserve(known);
    for (const auto length : lengths) contents.push_back(target.take(length));

    Reader source(java);
    Bytes output;
    const auto size = source.varInt();
    if (size <= maxTableBytes) output.reserve(static_cast<std::size_t>(size));
    std::int64_t entry = -1;
    while (!source.empty()) {
        const auto head = source.varInt();
        if (head & 1) {
            appendBytes(output, source.take(static_cast<std::size_t>(head >> 1)));
            continue;
        }
        const auto step = static_cast<std::int64_t>(head >> 2);
        entry += 1 + (head & 2 ? -step - 1 : step);
        if (entry < 0 || entry >= static_cast<std::int64_t>(variants.size())) {
            throw std::runtime_error("Invalid entry in the Java conversion tables");
        }
        appendBytes(output, contents[variants[static_cast<std::size_t>(entry)]]);
    }
    return output;
}

class FileProfile final : public ConversionProfile {
public:
    FileProfile(fs::path terrain, fs::path level) : terrain_(std::move(terrain)), level_(std::move(level)) {}

    bool has(ProfileTable table) const override { return fs::is_regular_file(path(table)); }
    Bytes read(ProfileTable table) const override { return unpackFile(table, readAll(path(table))); }

private:
    fs::path path(ProfileTable table) const {
        if (table == ProfileTable::terrain) return terrain_;
        if (table == ProfileTable::level) return level_;
        return (terrain_.empty() ? level_ : terrain_).parent_path() / tableFiles[2];
    }

    fs::path terrain_, level_;
};

} // namespace

std::shared_ptr<const ConversionProfile> profileFromFiles(fs::path terrain, fs::path level) {
    return std::make_shared<FileProfile>(std::move(terrain), std::move(level));
}

class ProfilePack::Profile final : public ConversionProfile {
public:
    Profile(std::shared_ptr<const ProfilePack> pack, const Release& java, const Release& bedrock)
        : pack_(std::move(pack)), java_(java), bedrock_(bedrock) {}

    bool has(ProfileTable) const override { return true; }

    Bytes read(ProfileTable table) const override {
        return joinParts(pack_->block(java_, table), pack_->block(bedrock_, table));
    }

private:
    std::shared_ptr<const ProfilePack> pack_;
    const Release& java_;
    const Release& bedrock_;
};

ProfilePack::ProfilePack(const fs::path& path) : path_(path) {
    // The application holds the tables behind its own program.
    const auto bundled = Bundle(path).locate("conversion-tables.bin");
    const auto base = bundled ? bundled->offset : 0;
    if (bundled) path_ = bundled->file;
    std::ifstream file(path_, std::ios::binary);
    file.seekg(static_cast<std::streamoff>(base));
    std::array<std::uint8_t, packMagic.size() + 4> start;
    if (!file.read(reinterpret_cast<char*>(start.data()), start.size()) || text(start).substr(0, packMagic.size()) != packMagic) {
        throw std::runtime_error("Invalid conversion table pack");
    }
    std::uint32_t size = 0;
    for (std::size_t i = packMagic.size(); i < start.size(); ++i) size = size << 8 | start[i];
    if (size > 1024 * 1024) throw std::runtime_error("Invalid conversion table directory");
    Bytes directory(size);
    if (!file.read(reinterpret_cast<char*>(directory.data()), size)) throw std::runtime_error("Truncated conversion table pack");
    Reader input(directory);
    std::uint64_t offset = base + start.size() + size;
    for (auto* releases : {&java_, &bedrock_}) {
        const auto count = input.varInt();
        for (std::uint64_t i = 0; i < count; ++i) {
            Release release;
            release.name = text(input.take(static_cast<std::size_t>(input.varInt())));
            for (std::size_t table = 0; table < tables.size(); ++table) {
                release.sizes[table] = static_cast<std::uint32_t>(input.varInt());
                release.offsets[table] = offset;
                offset += release.sizes[table];
            }
            releases->push_back(std::move(release));
        }
    }
}

std::shared_ptr<const ProfilePack> ProfilePack::open(const fs::path& path) {
    return std::shared_ptr<const ProfilePack>(new ProfilePack(path));
}

std::vector<std::string> ProfilePack::javaReleases() const {
    std::vector<std::string> names;
    for (const auto& release : java_) names.push_back(release.name);
    return names;
}

std::vector<std::string> ProfilePack::bedrockReleases() const {
    std::vector<std::string> names;
    for (const auto& release : bedrock_) names.push_back(release.name);
    return names;
}

std::shared_ptr<const ConversionProfile> ProfilePack::find(std::string_view java, std::string_view bedrock) const {
    const auto source = std::ranges::find(java_, java, &Release::name);
    const auto target = std::ranges::find(bedrock_, bedrock, &Release::name);
    if (source == java_.end() || target == bedrock_.end()) return nullptr;
    return std::make_shared<Profile>(shared_from_this(), *source, *target);
}

Bytes ProfilePack::block(const Release& release, ProfileTable table) const {
    const auto index = static_cast<std::size_t>(table);
    std::ifstream file(path_, std::ios::binary);
    Bytes stored(release.sizes[index]);
    file.seekg(static_cast<std::streamoff>(release.offsets[index]));
    if (!file.read(reinterpret_cast<char*>(stored.data()), static_cast<std::streamsize>(stored.size()))) {
        throw std::runtime_error("Truncated conversion table pack");
    }
    return decompress(stored);
}

// ---- Building a pack ----

namespace {

struct Row {
    std::string key;
    Bytes bytes;
};

// Splits a table so that every row depends on as few releases as possible. Joining the rows gives the table.
class RowBuilder {
public:
    void add(std::string key, ByteView bytes) { rows_.push_back({std::move(key), Bytes(bytes.begin(), bytes.end())}); }
    std::vector<Row> finish() { return std::move(rows_); }

private:
    std::vector<Row> rows_;
};

ByteView between(const std::uint8_t* start, const std::uint8_t* end) {
    return {start, static_cast<std::size_t>(end - start)};
}

std::vector<Row> terrainRows(const Bytes& table) {
    // The block diagnostics are a list of numbers which depend on the Java release, with messages which depend on
    // the Bedrock release. Attach the messages to the blocks instead.
    Reader scan(table);
    const auto header = scan.take(16);
    if (Reader(header).integer(4) != terrainWithDiagnosticList) throw std::runtime_error("Unexpected terrain table format");
    Reader fields(header.subspan(4));
    const auto java = fields.integer(4);
    fields.integer(4);
    const auto count = fields.integer(4);
    struct Block {
        ByteView name, payload;
        std::uint32_t identity;
    };
    std::vector<Block> blocks(count);
    for (auto& block : blocks) {
        const auto* start = scan.position();
        scan.sized();
        block.identity = scan.integer(4);
        block.name = between(start, scan.position());
        start = scan.position();
        const auto flags = scan.integer(1);
        scan.sized();
        if (flags & 24) {
            scan.sized();
            scan.sized();
        }
        block.payload = between(start, scan.position());
    }
    struct Biome {
        ByteView name, ids;
    };
    std::vector<Biome> biomes(scan.integer(4));
    for (auto& biome : biomes) {
        const auto* start = scan.position();
        scan.sized();
        scan.integer(4);
        biome.name = between(start, scan.position());
        biome.ids = scan.take(12);
    }
    std::vector<ByteView> stateless(scan.integer(4));
    for (auto& name : stateless) {
        const auto* start = scan.position();
        scan.sized();
        name = between(start, scan.position());
    }
    const auto* numericStart = scan.position();
    if (java < 1519) {
        for (auto remaining = scan.integer(4); remaining > 0; --remaining) {
            scan.integer(2);
            scan.sized();
        }
    }
    const auto numeric = between(numericStart, scan.position());
    std::unordered_map<std::uint32_t, ByteView> messages;
    for (auto remaining = scan.integer(4); remaining > 0; --remaining) {
        const auto identity = scan.integer(4);
        const auto* start = scan.position();
        scan.sized();
        if (!messages.emplace(identity, between(start, scan.position())).second) throw std::runtime_error("Duplicate block diagnostic");
    }
    if (!scan.empty()) throw std::runtime_error("Unexpected data after a terrain table");

    RowBuilder rows;
    const auto number = [](std::uint32_t value) {
        return std::array{static_cast<std::uint8_t>(value >> 24), static_cast<std::uint8_t>(value >> 16),
                          static_cast<std::uint8_t>(value >> 8), static_cast<std::uint8_t>(value)};
    };
    rows.add("magic", number(terrainWithInlineDiagnostics));
    rows.add("java", header.subspan(4, 4));
    rows.add("bedrock", header.subspan(8, 4));
    rows.add("count", header.subspan(12, 4));
    std::vector<bool> written(count);
    std::size_t attached = 0;
    for (const auto& block : blocks) {
        const std::string name(text(block.name));
        rows.add("n" + name, block.name);
        Bytes payload(block.payload.begin(), block.payload.end());
        const auto message = messages.find(block.identity);
        if (message == messages.end()) {
            payload.insert(payload.end(), 2, 0);
        } else {
            appendBytes(payload, message->second);
            if (block.identity < count && !written[block.identity]) {
                written[block.identity] = true;
                ++attached;
            }
        }
        rows.add("b" + name, payload);
    }
    if (attached != messages.size()) throw std::runtime_error("A block diagnostic refers to an unknown block");
    rows.add("biomes", number(static_cast<std::uint32_t>(biomes.size())));
    for (const auto& biome : biomes) {
        const std::string name(text(biome.name));
        rows.add("B" + name, biome.name);
        rows.add("i" + name, biome.ids);
    }
    rows.add("stateless", number(static_cast<std::uint32_t>(stateless.size())));
    for (const auto name : stateless) rows.add("s" + std::string(text(name)), name);
    rows.add("numeric", numeric);
    return rows.finish();
}

std::vector<Row> nbtRows(const Bytes& table) {
    // The order of these entries varies between Bedrock releases, so they are kept whole.
    constexpr std::array<std::string_view, 2> unordered{"itemBlockTargets", "simpleItemTargets"};
    RowBuilder rows;
    const auto root = Tag::root(table, std::endian::little);
    rows.add("root", between(table.data(), root.payload().data()));
    const auto split = [&](const auto& self, Tag parent, const std::string& path, int depth) -> void {
        const auto* start = parent.payload().data();
        parent.forEachChild([&](std::string_view name, Tag child) {
            const auto key = path + "/" + std::string(name);
            const auto* value = child.payload().data();
            const auto* end = value + child.payload().size();
            if (child.type() == Type::compound && depth < 1 && std::ranges::find(unordered, name) == unordered.end()) {
                rows.add(key, between(start, value));
                self(self, child, key, depth + 1);
            } else {
                rows.add(key, between(start, end));
            }
            start = end;
        });
        rows.add(path + "/", between(start, start + 1));
    };
    split(split, root, "", 0);
    return rows.finish();
}

void appendTag(Bytes& output, Type type, std::string_view name, ByteView payload) {
    output.push_back(static_cast<std::uint8_t>(type));
    output.push_back(static_cast<std::uint8_t>(name.size()));
    output.push_back(static_cast<std::uint8_t>(name.size() >> 8));
    output.insert(output.end(), name.begin(), name.end());
    appendBytes(output, payload);
}

// The generator numbers rule groups in the order of a Java identity hash map, which changes between runs. Give the
// same rules the same form, so that they only depend on the Bedrock release.
Bytes normalizeStateRules(Bytes table) {
    const auto root = Tag::root(table, std::endian::little);
    std::vector<Tag> groups;
    root.child("groups", Type::list)->forEachListEntry(Type::compound, [&](Tag group) { groups.push_back(group); });
    std::vector<std::optional<std::uint32_t>> numbers(groups.size());
    std::vector<std::size_t> order;
    const auto renumber = [&](Tag index) {
        const auto old = static_cast<std::size_t>(index.asInt());
        auto& number = numbers.at(old);
        if (!number) {
            number = static_cast<std::uint32_t>(order.size());
            order.push_back(old);
        }
        // The table is owned by this function, the views only add const.
        auto* bytes = table.data() + (index.payload().data() - table.data());
        for (int i = 0; i < 4; ++i) bytes[i] = static_cast<std::uint8_t>(*number >> (i * 8));
    };
    const auto rules = [&](Bytes& output, Tag parent) {
        for (const auto side : {"read", "write"}) {
            std::map<std::string, Tag> entries;
            parent.child(side, Type::compound)->forEachChild([&](std::string_view name, Tag entry) {
                entries.emplace(name, entry);
            });
            Bytes compound;
            for (auto& [name, entry] : entries) {
                entry.child("rules", Type::list)->forEachListEntry(Type::compound, [&](Tag rule) {
                    if (const auto group = rule.child("group", Type::integer)) renumber(*group);
                });
                appendTag(compound, Type::compound, name, entry.payload());
            }
            compound.push_back(0);
            appendTag(output, Type::compound, side, compound);
        }
        if (const auto extra = parent.child("extra", Type::integer)) {
            renumber(*extra);
            appendTag(output, Type::integer, "extra", extra->payload());
        }
    };

    Bytes output{static_cast<std::uint8_t>(Type::compound), 0, 0};
    for (const auto name : {"javaVersion", "bedrockVersion"}) {
        appendTag(output, Type::integer, name, root.child(name, Type::integer)->payload());
    }
    rules(output, root);
    if (const auto legacy = root.child("legacyTerrain", Type::compound)) {
        Bytes compound;
        rules(compound, *legacy);
        compound.push_back(0);
        appendTag(output, Type::compound, "legacyTerrain", compound);
    }
    if (order.size() != groups.size()) throw std::runtime_error("Unused Bedrock block state rule group");
    Bytes list{static_cast<std::uint8_t>(Type::compound)};
    for (int i = 0; i < 4; ++i) list.push_back(static_cast<std::uint8_t>(order.size() >> (i * 8)));
    for (const auto group : order) appendBytes(list, groups[group].payload());
    appendTag(output, Type::list, "groups", list);
    appendTag(output, Type::list, "source", root.child("source", Type::list)->payload());
    output.push_back(0);
    return output;
}

std::vector<Row> tableRows(ProfileTable table, Bytes bytes) {
    if (table == ProfileTable::terrain) return terrainRows(bytes);
    if (table == ProfileTable::level) return nbtRows(bytes);
    return nbtRows(normalizeStateRules(std::move(bytes)));
}

Bytes joinRows(const std::vector<Row>& rows) {
    Bytes output;
    for (const auto& row : rows) appendBytes(output, row.bytes);
    return output;
}

// Orders the keys of all tables so that each table remains a subsequence.
std::vector<std::string> mergeKeys(const std::vector<std::vector<Row>>& variants) {
    std::unordered_map<std::string, std::vector<std::string>> next;
    std::unordered_map<std::string, unsigned> incoming;
    std::vector<std::string> discovered;
    std::unordered_map<std::string, std::vector<std::string>> edges;
    for (const auto& rows : variants) {
        const std::string* previous = nullptr;
        for (const auto& row : rows) {
            if (incoming.try_emplace(row.key, 0).second) discovered.push_back(row.key);
            if (previous) {
                auto& targets = edges[*previous];
                if (std::ranges::find(targets, row.key) == targets.end()) {
                    targets.push_back(row.key);
                    ++incoming[row.key];
                }
            }
            previous = &row.key;
        }
    }
    std::vector<std::string> ready, order;
    for (const auto& key : discovered) if (incoming[key] == 0) ready.push_back(key);
    while (!ready.empty()) {
        auto key = std::move(ready.back());
        ready.pop_back();
        for (const auto& target : edges[key]) if (--incoming[target] == 0) ready.push_back(target);
        order.push_back(std::move(key));
    }
    if (order.size() != discovered.size()) throw std::runtime_error("Conversion tables order the same entries differently");
    return order;
}

class ContentPool {
public:
    std::uint32_t add(ByteView bytes) {
        const auto [entry, added] = numbers_.try_emplace(std::string(text(bytes)), static_cast<std::uint32_t>(contents_.size()));
        if (added) contents_.push_back(&entry->first);
        return entry->second;
    }

    ByteView operator[](std::uint32_t number) const {
        const auto& content = *contents_[number];
        return {reinterpret_cast<const std::uint8_t*>(content.data()), content.size()};
    }

    std::size_t size() const { return contents_.size(); }

private:
    std::unordered_map<std::string, std::uint32_t> numbers_;
    std::vector<const std::string*> contents_;
};

struct VariantHash {
    std::size_t operator()(const std::vector<std::uint32_t>& values) const {
        std::uint64_t hash = 14695981039346656037ULL;
        for (const auto value : values) hash = (hash ^ value) * 1099511628211ULL ^ hash >> 29;
        return static_cast<std::size_t>(hash);
    }
};

template <typename Function>
void inParallel(std::size_t count, const Function& function) {
    std::atomic<std::size_t> next = 0;
    std::exception_ptr error;
    std::mutex mutex;
    std::vector<std::thread> threads;
    for (unsigned i = 0; i < std::min<std::size_t>(count, std::max(1U, std::thread::hardware_concurrency())); ++i) {
        threads.emplace_back([&] {
            try {
                for (auto item = next++; item < count; item = next++) function(item);
            } catch (...) {
                const std::lock_guard lock(mutex);
                if (!error) error = std::current_exception();
                next = count;
            }
        });
    }
    for (auto& thread : threads) thread.join();
    if (error) std::rethrow_exception(error);
}

Bytes compress(const Bytes& input, int level) {
    Bytes output(ZSTD_compressBound(input.size()));
    const auto size = ZSTD_compress(output.data(), output.size(), input.data(), input.size(), level);
    if (ZSTD_isError(size)) throw std::runtime_error("Cannot compress the conversion tables");
    output.resize(size);
    return output;
}

std::vector<int> releaseNumbers(std::string_view name) {
    std::vector<int> numbers;
    while (!name.empty()) {
        const auto part = name.substr(0, name.find('.'));
        int number = 0;
        std::from_chars(part.data(), part.data() + part.size(), number);
        numbers.push_back(number);
        name.remove_prefix(std::min(part.size() + 1, name.size()));
    }
    return numbers;
}

struct Matrix {
    std::vector<std::string> java, bedrock;

    explicit Matrix(const fs::path& directory) {
        constexpr std::string_view middle = "-bedrock-";
        std::size_t pairs = 0;
        for (const auto& entry : fs::directory_iterator(directory)) {
            const auto name = entry.path().filename().string();
            const auto split = name.find(middle);
            if (!name.starts_with("java-") || split == name.npos) continue;
            java.push_back(name.substr(5, split - 5));
            bedrock.push_back(name.substr(split + middle.size()));
            ++pairs;
        }
        for (auto* names : {&java, &bedrock}) {
            std::ranges::sort(*names, {}, releaseNumbers);
            names->erase(std::unique(names->begin(), names->end()), names->end());
        }
        if (pairs == 0 || pairs != java.size() * bedrock.size()) throw std::runtime_error("The conversion table matrix is incomplete");
    }
};

Bytes generatedTable(const fs::path& directory, const std::string& java, const std::string& bedrock, ProfileTable table) {
    const auto path = directory / ("java-" + java + "-bedrock-" + bedrock) / tableFiles[static_cast<std::size_t>(table)];
    return unpackFile(table, readAll(path));
}

} // namespace

void packProfiles(const fs::path& directory, const fs::path& output, bool fast) {
    const Matrix matrix(directory);
    std::vector<std::array<Bytes, 3>> java(matrix.java.size()), bedrock(matrix.bedrock.size());
    for (const auto table : tables) {
        const auto index = static_cast<std::size_t>(table);
        ContentPool pool;
        std::unordered_map<std::vector<std::uint32_t>, std::uint32_t, VariantHash> classes;
        std::vector<const std::vector<std::uint32_t>*> entries;
        const auto absent = pool.add({});
        for (std::size_t source = 0; source < matrix.java.size(); ++source) {
            std::vector<std::vector<Row>> variants(matrix.bedrock.size());
            inParallel(variants.size(), [&](std::size_t target) {
                variants[target] = tableRows(table, generatedTable(directory, matrix.java[source], matrix.bedrock[target], table));
            });
            const auto keys = mergeKeys(variants);
            std::unordered_map<std::string_view, std::size_t> positions;
            for (std::size_t i = 0; i < keys.size(); ++i) positions.emplace(keys[i], i);
            std::vector<std::vector<std::uint32_t>> rows(keys.size(), std::vector<std::uint32_t>(variants.size(), absent));
            std::size_t largest = 0;
            for (std::size_t target = 0; target < variants.size(); ++target) {
                std::size_t size = 0;
                for (const auto& row : variants[target]) {
                    auto& entry = rows[positions.at(row.key)][target];
                    if (entry != absent) throw std::runtime_error("Duplicate conversion table entry " + row.key);
                    entry = pool.add(row.bytes);
                    size += row.bytes.size();
                }
                largest = std::max(largest, size);
            }
            Bytes part;
            appendVarInt(part, largest);
            Bytes shared;
            const auto flush = [&] {
                if (shared.empty()) return;
                appendVarInt(part, shared.size() << 1 | 1);
                appendBytes(part, shared);
                shared.clear();
            };
            std::int64_t previous = -1;
            for (auto& row : rows) {
                if (std::ranges::all_of(row, [&](auto content) { return content == row.front(); })) {
                    appendBytes(shared, pool[row.front()]);
                    continue;
                }
                flush();
                const auto [entry, added] = classes.try_emplace(std::move(row), static_cast<std::uint32_t>(classes.size()));
                if (added) entries.push_back(&entry->first);
                const auto step = static_cast<std::int64_t>(entry->second) - previous - 1;
                appendVarInt(part, step >= 0 ? static_cast<std::uint64_t>(step) << 2 : static_cast<std::uint64_t>(-step - 1) << 2 | 2);
                previous = entry->second;
            }
            flush();
            java[source][index] = std::move(part);
        }
        inParallel(matrix.bedrock.size(), [&](std::size_t target) {
            auto& part = bedrock[target][index];
            appendVarInt(part, entries.size());
            std::unordered_map<std::uint32_t, std::uint32_t> numbers;
            std::vector<std::uint32_t> contents;
            for (const auto* entry : entries) {
                const auto content = (*entry)[target];
                const auto [number, added] = numbers.try_emplace(content, static_cast<std::uint32_t>(contents.size()));
                appendVarInt(part, added ? 0 : contents.size() - number->second);
                if (added) contents.push_back(content);
            }
            for (const auto content : contents) appendVarInt(part, pool[content].size());
            for (const auto content : contents) appendBytes(part, pool[content]);
        });
        std::cout << tableFiles[index] << ": " << entries.size() << " entries depend on the Bedrock release\n" << std::flush;
    }
    const auto pack = [fast](std::vector<std::array<Bytes, 3>>& parts) {
        inParallel(parts.size() * tables.size(), [&](std::size_t item) {
            auto& part = parts[item / tables.size()][item % tables.size()];
            part = compress(part, fast ? 1 : ZSTD_maxCLevel());
        });
    };
    pack(java);
    pack(bedrock);

    Bytes header;
    const auto describe = [&](const std::vector<std::string>& names, const std::vector<std::array<Bytes, 3>>& parts) {
        appendVarInt(header, names.size());
        for (std::size_t i = 0; i < names.size(); ++i) {
            appendVarInt(header, names[i].size());
            header.insert(header.end(), names[i].begin(), names[i].end());
            for (const auto& part : parts[i]) appendVarInt(header, part.size());
        }
    };
    describe(matrix.java, java);
    describe(matrix.bedrock, bedrock);
    std::ofstream file(output, std::ios::binary | std::ios::trunc);
    const auto write = [&](ByteView bytes) {
        file.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    };
    file << packMagic;
    write(std::array{static_cast<std::uint8_t>(header.size() >> 24), static_cast<std::uint8_t>(header.size() >> 16),
                     static_cast<std::uint8_t>(header.size() >> 8), static_cast<std::uint8_t>(header.size())});
    write(header);
    for (const auto* parts : {&java, &bedrock}) {
        for (const auto& release : *parts) {
            for (const auto& part : release) write(part);
        }
    }
    file.close();
    if (!file) throw std::runtime_error("Cannot write the conversion table pack");
}

void verifyProfiles(const fs::path& directory, const fs::path& packPath) {
    const Matrix matrix(directory);
    const auto pack = ProfilePack::open(packPath);
    if (pack->javaReleases() != matrix.java || pack->bedrockReleases() != matrix.bedrock) {
        throw std::runtime_error("The conversion table pack misses a release");
    }
    inParallel(matrix.java.size() * matrix.bedrock.size(), [&](std::size_t item) {
        const auto& java = matrix.java[item / matrix.bedrock.size()];
        const auto& bedrock = matrix.bedrock[item % matrix.bedrock.size()];
        const auto profile = pack->find(java, bedrock);
        for (const auto table : tables) {
            if (profile->read(table) != joinRows(tableRows(table, generatedTable(directory, java, bedrock, table)))) {
                throw std::runtime_error("The conversion table pack differs for Java " + java + " to Bedrock " + bedrock);
            }
        }
    });
    std::cout << "All " << matrix.java.size() * matrix.bedrock.size() << " release pairs match the generated tables\n";
}

} // namespace fast_chunk
