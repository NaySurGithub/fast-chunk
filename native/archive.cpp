#include "anvil.h"
#include "bedrock_database.h"
#include "bedrock_level.h"
#include "java_bedrock_terrain.h"
#include "java_text.h"
#include "world_preview.h"
#include "world_version.h"
#include "desktop/bundle.h"
#ifdef FAST_CHUNK_DESKTOP
#include "desktop/desktop.h"
#endif
#include "portable_cli.h"
#include "profile_pack.h"
#include "schematic.h"
#include "tar.h"

#include <miniz.h>

#include <charconv>
#include <cstdio>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

namespace {

namespace fs = std::filesystem;
using File = std::unique_ptr<std::FILE, decltype(&std::fclose)>;

File openFile(const fs::path& path, bool write) {
#ifdef _WIN32
    File file(_wfopen(path.c_str(), write ? L"wb" : L"rb"), &std::fclose);
#else
    File file(std::fopen(path.c_str(), write ? "wb" : "rb"), &std::fclose);
#endif
    if (!file) {
        const auto name = path.u8string();
        throw std::runtime_error("Cannot open " + std::string(reinterpret_cast<const char*>(name.data()), name.size()));
    }
    return file;
}

void finishFile(File& file) {
    if (std::fclose(file.release()) != 0) {
        throw std::runtime_error("Failed to finish writing file");
    }
}

class Zip {
public:
    Zip() = default;
    Zip(const Zip&) = delete;
    Zip& operator=(const Zip&) = delete;

    ~Zip() {
        mz_zip_end(&archive);
    }

    mz_zip_archive archive{};

    void check(mz_bool ok, const char* operation) {
        if (!ok) {
            throw std::runtime_error(std::string(operation) + ": "
                                     + mz_zip_get_error_string(mz_zip_get_last_error(&archive)));
        }
    }
};

std::string entryName(mz_zip_archive& archive, mz_uint index) {
    const auto length = mz_zip_reader_get_filename(&archive, index, nullptr, 0);
    if (length == 0) {
        throw std::runtime_error("Cannot read ZIP entry name");
    }

    std::string name(length, '\0');
    mz_zip_reader_get_filename(&archive, index, name.data(), length);
    name.pop_back();
    return name;
}

// Archive names always use forward slashes. Accept harmless "./" prefixes
// while rejecting components that could escape the empty destination directory.
std::optional<std::string> normalEntry(std::string_view name) {
    if (name.empty() || name.front() == '/' || name.find_first_of("\\:") != name.npos
        || name.find('\0') != name.npos) {
        return std::nullopt;
    }

    std::string result;
    result.reserve(name.size());
    while (!name.empty()) {
        const auto separator = name.find('/');
        const auto component = name.substr(0, separator);
        if (component == "..") return std::nullopt;
        if (!component.empty() && component != ".") {
#ifdef _WIN32
            if (component.back() == '.' || component.back() == ' ') return std::nullopt;
#endif
            if (!result.empty()) result += '/';
            result += component;
        }
        if (separator == name.npos) break;
        name.remove_prefix(separator + 1);
    }
    return result.empty() ? std::nullopt : std::optional(std::move(result));
}

bool isLevelDat(const std::string& name) {
    const auto start = name.find_last_of('/') + 1;
    return name.compare(start, name.npos, "level.dat") == 0;
}

void extractEntry(Zip& zip, mz_uint index, const fs::path& target) {
    if (mz_zip_reader_is_file_a_directory(&zip.archive, index)) {
        fs::create_directories(target);
        return;
    }

    fs::create_directories(target.parent_path());
#ifdef _WIN32
    // A drive path with the verbatim prefix sends names to NTFS as ordinary file paths,
    // including names that Win32 otherwise interprets as device names.
    const auto absolute = fs::absolute(target).native();
    const auto verbatim = absolute.rfind(L"\\\\", 0) == 0
        ? L"\\\\?\\UNC\\" + absolute.substr(2)
        : L"\\\\?\\" + absolute;
    auto file = openFile(fs::path(verbatim), true);
#else
    auto file = openFile(target, true);
#endif
    zip.check(mz_zip_reader_extract_to_cfile(&zip.archive, index, file.get(), 0), "Cannot extract ZIP entry");
    finishFile(file);
}

int extractWorld(const fs::path& input, const fs::path& output) {
    if (!fs::is_directory(fs::symlink_status(output)) || !fs::is_empty(output)) {
        throw std::runtime_error("The extraction destination must be an empty directory");
    }

    auto file = openFile(input, false);
    Zip zip;
    zip.check(mz_zip_reader_init_cfile(&zip.archive, file.get(), 0,
                                     MZ_ZIP_FLAG_DO_NOT_SORT_CENTRAL_DIRECTORY), "Cannot open ZIP");

    const auto count = mz_zip_reader_get_num_files(&zip.archive);
    std::string prefix;
    bool foundWorld = false;
    for (mz_uint index = 0; index < count; ++index) {
        const auto name = normalEntry(entryName(zip.archive, index));
        if (name && isLevelDat(*name) && !mz_zip_reader_is_file_a_directory(&zip.archive, index)) {
            prefix = name->substr(0, name->find_last_of('/') + 1);
            foundWorld = true;
            break;
        }
    }
    if (!foundWorld) {
        return 2;
    }

    unsigned int lastProgress = 0;
    for (mz_uint index = 0; index < count; ++index) {
        const auto name = normalEntry(entryName(zip.archive, index));
        if (name && name->size() > prefix.size() && name->starts_with(prefix)) {
            const auto relative = reinterpret_cast<const char8_t*>(name->c_str() + prefix.size());
            extractEntry(zip, index, output / fs::path(relative));
        }

        const auto progress = static_cast<unsigned int>((static_cast<std::uint64_t>(index) + 1) * 100 / count);
        if (progress != lastProgress) {
            std::cout << progress << std::endl;
            lastProgress = progress;
        }
    }
    return 0;
}

void packWorld(const fs::path& input, const fs::path& output) {
    auto outputFile = openFile(output, true);
    Zip zip;
    // The writer switches to ZIP64 automatically as the archive grows.
    zip.check(mz_zip_writer_init_cfile(&zip.archive, outputFile.get(), 0), "Cannot create ZIP");

    for (const auto& entry : fs::recursive_directory_iterator(input)) {
        const auto name = entry.path().lexically_relative(input).generic_u8string();
        const auto status = entry.symlink_status();
        if (fs::is_directory(status)) {
            const auto directory = name + u8'/';
            zip.check(mz_zip_writer_add_mem(&zip.archive, reinterpret_cast<const char*>(directory.c_str()), nullptr, 0, 0),
                      "Cannot archive directory");
        } else if (fs::is_regular_file(status)) {
            auto file = openFile(entry.path(), false);
            zip.check(mz_zip_writer_add_cfile(&zip.archive, reinterpret_cast<const char*>(name.c_str()),
                                             file.get(), entry.file_size(),
                                             nullptr, nullptr, 0, MZ_BEST_SPEED, nullptr, 0, nullptr, 0),
                      "Cannot archive file");
        }
    }

    zip.check(mz_zip_writer_finalize_archive(&zip.archive), "Cannot finalize ZIP");
    zip.check(mz_zip_writer_end(&zip.archive), "Cannot close ZIP");
    finishFile(outputFile);
}

std::int32_t chunkCoordinate(const fs::path& argument) {
    const auto text = argument.string();
    std::int32_t coordinate;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), coordinate);
    if (error != std::errc{} || end != text.data() + text.size()) {
        throw std::runtime_error("Expected a signed chunk coordinate");
    }
    return coordinate;
}

int readChunk(const fs::path& region, std::int32_t x, std::int32_t z) {
    const auto nbt = fast_chunk::AnvilRegion(region).readChunk(x, z);
    if (!nbt) return 2;
#ifdef _WIN32
    _setmode(_fileno(stdout), _O_BINARY);
#endif
    std::cout.write(reinterpret_cast<const char*>(nbt->data()), static_cast<std::streamsize>(nbt->size()));
    if (!std::cout) throw std::runtime_error("Cannot write chunk NBT");
    return 0;
}

} // namespace

bool fast_chunk::hasCavesAndCliffsDataPack(const fs::path& world) {
    const auto path = world / "datapacks";
    if (!fs::is_directory(path)) return false;
    for (const auto& pack : fs::directory_iterator(path)) {
        if (pack.path().extension() != ".zip") continue;
        try {
            auto file = openFile(pack.path(), false);
            Zip zip;
            zip.check(mz_zip_reader_init_cfile(&zip.archive, file.get(), 0, 0), "Cannot open datapack ZIP");
            const auto entry = mz_zip_reader_locate_file(&zip.archive, "data/minecraft/dimension_type/overworld.json",
                                                         nullptr, MZ_ZIP_FLAG_CASE_SENSITIVE);
            if (entry < 0 && mz_zip_get_last_error(&zip.archive) == MZ_ZIP_FILE_NOT_FOUND) continue;
            mz_zip_archive_file_stat stat;
            zip.check(entry >= 0 && mz_zip_reader_file_stat(&zip.archive, entry, &stat), "Cannot read datapack entry");
            if (stat.m_uncomp_size > 64 * 1024 * 1024) throw std::length_error("Dimension definition exceeds the native limit");
            std::string json(static_cast<std::size_t>(stat.m_uncomp_size), '\0');
            zip.check(mz_zip_reader_extract_to_mem(&zip.archive, entry, json.data(), json.size(), 0),
                      "Cannot read dimension definition");
            if (isCavesAndCliffsDimension(json)) return true;
        } catch (const std::runtime_error&) {
            // Chunker stops looking if an earlier pack could not be read.
            return false;
        }
    }
    return false;
}


#ifdef _WIN32
int wmain(int argc, wchar_t** argv) {
#else
int main(int argc, char** argv) {
#endif
    try {
#ifdef FAST_CHUNK_DESKTOP
        if (fast_chunk::isDesktopLaunch(argc, argv)) return fast_chunk::runDesktop(argc, argv);
#endif
        if (argc == 1 || fs::path(argv[1]).native().starts_with(fs::path("-").native()) ||
            fs::path(argv[1]) == "messenger") {
            return fast_chunk::runPortableCli(argc, argv);
        }
        if (argc == 3 && fs::path(argv[1]) == "detect") {
            return fast_chunk::detectWorldVersion(argv[2], std::cout) ? 0 : 2;
        }
        if ((argc == 4 || (argc == 5 && fs::path(argv[4]) == "fast")) && fs::path(argv[1]) == "pack-profiles") {
            fast_chunk::packProfiles(argv[2], argv[3], argc == 5);
            fast_chunk::verifyProfiles(argv[2], argv[3]);
            return 0;
        }
        if (argc == 5 && fs::path(argv[1]) == "bundle") {
            fast_chunk::writeBundle(argv[2], argv[3], argv[4]);
            return 0;
        }
        if (argc == 4 && fs::path(argv[1]) == "preview") {
            fast_chunk::writeWorldPreview(argv[2], argv[3], std::cout);
            return 0;
        }
        if (argc == 4 && fs::path(argv[1]) == "settings") {
            fast_chunk::writeWorldSettings(argv[2], argv[3]);
            return 0;
        }
        if (argc == 4 && fs::path(argv[1]) == "schematic") {
            const auto height = fast_chunk::writeSchematicWorld(argv[2], argv[3]);
            std::cout << "{\"height\":" << height << "}\n";
            return 0;
        }
        if (argc == 4 && fs::path(argv[1]) == "java-bedrock-level") {
            const auto level = fast_chunk::convertBedrockLevel(argv[2], fast_chunk::profileFromFiles({}, argv[3]));
#ifdef _WIN32
            _setmode(_fileno(stdout), _O_BINARY);
#endif
            std::cout.write(reinterpret_cast<const char*>(level.data()), static_cast<std::streamsize>(level.size()));
            if (!std::cout.flush()) throw std::runtime_error("Cannot write Bedrock level.dat");
            return 0;
        }
        if (argc == 6 && fs::path(argv[1]) == "java-bedrock-world") {
            fast_chunk::writeBedrockWorld(argv[2], fast_chunk::profileFromFiles(argv[3], argv[4]), argv[5]);
            return 0;
        }
        if (argc == 7 && fs::path(argv[1]) == "java-bedrock-profile") {
            return fast_chunk::writeDesktopBedrockWorld(argv[2], argv[3], fs::path(argv[4]).string(),
                argv[5], fs::path(argv[6]).string(), std::cout) ? 0 : 2;
        }
        if (argc == 5 && fs::path(argv[1]) == "java-bedrock-terrain-db") {
            fast_chunk::writeBedrockTerrainDatabase(argv[2], fast_chunk::profileFromFiles(argv[3], {}), argv[4]);
            return 0;
        }
        if (argc == 5 && fs::path(argv[1]) == "anvil-chunk") {
            return readChunk(argv[2], chunkCoordinate(argv[3]), chunkCoordinate(argv[4]));
        }
        if (argc == 4) {
            const fs::path command(argv[1]);
            if (command == "java-bedrock-terrain") {
#ifdef _WIN32
                _setmode(_fileno(stdout), _O_BINARY);
#endif
                fast_chunk::writeBedrockTerrain(argv[2], fast_chunk::profileFromFiles(argv[3], {}), std::cout);
                if (!std::cout.flush()) throw std::runtime_error("Cannot finish writing Bedrock terrain");
                return 0;
            }
            if (command == "extract") {
                return extractWorld(argv[2], argv[3]);
            }
            if (command == "import") {
                switch (fast_chunk::detectArchive(argv[2])) {
                    case fast_chunk::ArchiveKind::zip: return extractWorld(argv[2], argv[3]);
                    case fast_chunk::ArchiveKind::tar: return fast_chunk::extractTarWorld(argv[2], argv[3], std::cout) ? 0 : 2;
                    case fast_chunk::ArchiveKind::unknown: throw std::runtime_error("Provided file is not a supported archive.");
                }
            }
            if (command == "pack") {
                packWorld(argv[2], argv[3]);
                return 0;
            }
        }
        std::cerr << "Usage: fast-chunk-native <extract|import|pack> <input> <output> or detect <level.dat>\n"
                     "       fast-chunk-native pack-profiles <generated tables> <output> [fast]\n"
                     "       fast-chunk-native <preview|settings> <Java world> <output>\n"
                     "       fast-chunk-native schematic <file.schem|file.schematic> <Java world>\n"
                     "       fast-chunk-native anvil-chunk <region.mca> <x> <z>\n"
                     "       fast-chunk-native java-bedrock-terrain <region.mca|world> <terrain-mappings>\n"
                     "       fast-chunk-native java-bedrock-terrain-db <region.mca|world> <terrain-mappings> <db>\n"
                     "       fast-chunk-native java-bedrock-level <Java level.dat> <level-rules>\n"
                     "       fast-chunk-native java-bedrock-world <Java world> <terrain-mappings> <level-rules> <output>\n";
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
    }
    return 1;
}
