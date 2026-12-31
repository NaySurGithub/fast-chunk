#include "bedrock_database.h"

#include "java_bedrock_terrain.h"
#include "bedrock_level.h"
#include "java_text.h"
#include "world_version.h"

#include <leveldb/db.h>
#include <leveldb/filter_policy.h>
#include <leveldb/write_batch.h>

#include <filesystem>
#include <set>
#include <fstream>
#include <iostream>
#include <string_view>
#include <memory>
#include <stdexcept>
#include <string>

namespace fast_chunk {
namespace {

void check(leveldb::Status status) {
    if (!status.ok()) throw std::runtime_error("Bedrock database: " + status.ToString());
}

leveldb::Slice slice(std::span<const std::uint8_t> bytes) {
    return {bytes.empty() ? "" : reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

template<class WriteRecords>
void writeDatabase(const std::filesystem::path& output, WriteRecords writeRecords,
                   bool compact = false, std::ostream* progress = nullptr) {
    // Reserve a new directory so an existing world can never be overwritten.
    if (!std::filesystem::create_directory(output)) {
        throw std::runtime_error("Bedrock database output already exists");
    }

    try {
        leveldb::Options options;
        const std::unique_ptr<const leveldb::FilterPolicy> filter(leveldb::NewBloomFilterPolicy(10));
        options.filter_policy = filter.get();
        options.create_if_missing = true;
        options.error_if_exists = true;
        options.compression = leveldb::kZlibRawCompression;
        options.write_buffer_size = 8 * 1024 * 1024;
        options.block_size = 64 * 1024;

        leveldb::DB* handle = nullptr;
        const auto path = output.u8string();
        check(leveldb::DB::Open(options, std::string(path.begin(), path.end()), &handle));
        const std::unique_ptr<leveldb::DB> database(handle);

        leveldb::WriteBatch batch;
        bool pending = false;
        const auto flush = [&] {
            if (!pending) return;
            check(database->Write(leveldb::WriteOptions{}, &batch));
            batch.Clear();
            pending = false;
        };
        const BedrockRecordSink put = [&](auto key, auto payload) {
            batch.Put(slice(key), slice(payload));
            pending = true;
            if (batch.ApproximateSize() >= 512 * 1024) flush();
        };
        std::string existing;
        const BedrockRecordSink merge = [&](auto key, auto payload) {
            // Prior columns may still be in the write batch. Check the persisted
            // value so the merge needs only one record's worth of extra memory.
            flush();
            leveldb::ReadOptions read;
            read.fill_cache = false;
            const auto status = database->Get(read, slice(key), &existing);
            if (status.IsNotFound()) {
                put(key, payload);
                return;
            }
            check(status);
            if (leveldb::Slice(existing) != slice(payload)) {
                throw std::runtime_error("Remapped Java dimensions contain overlapping columns with different Bedrock records");
            }
        };
        writeRecords(put, merge);
        flush();
        if (compact) {
            if (progress) *progress << "Compacting output" << std::endl;
            database->CompactRange(nullptr, nullptr);
        } else {
            // Falcon LevelDB flushes the memtable before compacting the requested range.
            // World keys are nonempty, so this persists the tail without recompressing existing tables.
            const leveldb::Slice beforeWorldKeys("");
            database->CompactRange(nullptr, &beforeWorldKeys);
        }
        auto records = std::unique_ptr<leveldb::Iterator>(database->NewIterator(leveldb::ReadOptions{}));
        records->SeekToFirst();
        check(records->status());
    } catch (...) {
        // Only this invocation's fresh output directory may be removed.
        std::error_code ignored;
        std::filesystem::remove_all(output, ignored);
        throw;
    }
}

void writeWorld(const std::filesystem::path& input, const std::shared_ptr<const ConversionProfile>& profile,
                const std::filesystem::path& output, const BedrockLevelData& settings, std::ostream* progress = nullptr) {
    if (!std::filesystem::create_directory(output)) {
        throw std::runtime_error("Bedrock world output already exists");
    }

    try {
        writeDatabase(output / "db", [&](const BedrockRecordSink& sink, const BedrockRecordSink& merge) {
            const auto maps = settings.options.convertMaps ? settings.writeMaps(input, sink) : MapIndices{};
            streamBedrockWorldTerrain(profile, sink, merge, settings, maps);
            if (settings.writeLodestones) settings.writeLodestones(sink);
            if (!settings.chunkMetadataDictionary.empty()) {
                constexpr std::string_view key = "LevelChunkMetaDataDictionary";
                sink({reinterpret_cast<const std::uint8_t*>(key.data()), key.size()}, settings.chunkMetadataDictionary);
            }
            if (!settings.dimensionTable.empty()) {
                constexpr std::string_view key = "DimensionNameIdTable";
                sink({reinterpret_cast<const std::uint8_t*>(key.data()), key.size()}, settings.dimensionTable);
            }
            if (settings.player) {
                constexpr std::string_view key = "~local_player";
                sink({reinterpret_cast<const std::uint8_t*>(key.data()), key.size()}, *settings.player);
            }
        }, settings.options.compact, progress);
        std::ofstream level(output / "level.dat", std::ios::binary);
        level.write(reinterpret_cast<const char*>(settings.level.data()),
                    static_cast<std::streamsize>(settings.level.size()));
        level.close();
        if (!level) throw std::runtime_error("Cannot write Bedrock level.dat");
    } catch (...) {
        std::error_code ignored;
        std::filesystem::remove_all(output, ignored);
        throw;
    }
}

} // namespace

std::shared_ptr<const ConversionProfile> findBedrockProfile(const std::filesystem::path& profiles,
    const std::filesystem::path& input, std::string_view format) {
    if (format.starts_with("BEDROCK_1_")) format.remove_prefix(10);
    else if (format.starts_with("BEDROCK_R")) format.remove_prefix(9);
    else return nullptr;
    if (format.empty() || format.find_first_not_of("0123456789_") != format.npos ||
        !std::filesystem::is_directory(input)) return nullptr;
    std::string target = "1.";
    for (const auto digit : format) target.push_back(digit == '_' ? '.' : digit);
    if (format.find('_') == format.npos) target += ".0";
    const auto source = detectJavaVersion(input / "level.dat");
    if (!source) return nullptr;
    // The packaged programs hold a single file, while tests use freshly generated tables.
    if (std::filesystem::is_regular_file(profiles)) return ProfilePack::open(profiles)->find(source->name, target);
    const auto directory = profiles / ("java-" + source->name + "-bedrock-" + target);
    const auto profile = profileFromFiles(directory / "terrain.fcb", directory / "level.nbt");
    return profile->has(ProfileTable::terrain) && profile->has(ProfileTable::level) ? profile : nullptr;
}

void writeBedrockTerrainDatabase(const std::filesystem::path& input, const std::shared_ptr<const ConversionProfile>& profile,
                                 const std::filesystem::path& output) {
    writeDatabase(output, [&](const BedrockRecordSink& sink, const BedrockRecordSink&) {
        streamBedrockTerrain(input, profile, sink);
    });
}

void writeBedrockWorld(const std::filesystem::path& input, const std::shared_ptr<const ConversionProfile>& profile,
                       const std::filesystem::path& output,
                       const WorldSettingsOverrides* overrides) {
    std::set<std::pair<std::string, std::string>> missing;
    const auto reportWarning = [&](std::string_view type, std::string_view value) {
        if (!missing.emplace(type, value).second) return;
        std::string category(type);
        for (auto& ch : category) {
            if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
            else if (ch == '_') ch = ' ';
        }
        std::cerr << "Missing " << category << " mapping for " << value << '\n';
    };
    const auto settings = convertBedrockWorldSettings(input / "level.dat", profile, std::nullopt, {}, overrides, reportWarning);
    writeWorld(input, profile, output, settings);
}

bool writeDesktopBedrockWorld(const std::filesystem::path& profiles, const std::filesystem::path& input,
    std::string_view format, const std::filesystem::path& output, std::string_view options, std::ostream& report) {
    const auto profile = findBedrockProfile(profiles, input, format);
    if (!profile) return false;

    std::set<std::pair<std::string, std::string>> missing;
    const auto settings = convertBedrockWorldSettings(input / "level.dat", profile,
        parseConversionOptions(options), [&](std::string_view type, std::string_view value) {
            missing.emplace(type, value);
        });
    writeWorld(input, profile, output, settings, &report);

    const auto quote = [&report](std::string_view value) {
        constexpr std::string_view hex = "0123456789abcdef";
        report << '"';
        for (const unsigned char byte : value) {
            if (byte == '"' || byte == '\\') report << '\\' << static_cast<char>(byte);
            else if (byte < 0x20) report << "\\u00" << hex[byte >> 4] << hex[byte & 15];
            else report << static_cast<char>(byte);
        }
        report << '"';
    };
    report << "{\"missingIdentifiers\":[";
    bool first = true;
    for (const auto& [type, value] : missing) {
        if (!first) report << ',';
        first = false;
        std::string name = type;
        for (auto& ch : name) {
            if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
        }
        report << "{\"type\":";
        quote(type);
        report << ",\"identifier\":";
        quote(name + ": " + value);
        report << ",\"value\":";
        quote(value);
        report << '}';
    }
    report << "]}\n";
    return true;
}

} // namespace fast_chunk
