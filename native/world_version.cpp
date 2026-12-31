#include "world_version.h"

#include "nbt.h"
#include "compression.h"

#include <algorithm>
#include <compare>
#include <fstream>
#include <ostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace fast_chunk {
namespace {

using Bytes = std::span<const std::uint8_t>;
using nbt::Tag;
using nbt::Type;

constexpr std::size_t maxLevelData = 64 * 1024 * 1024;

struct Version {
    int major;
    int minor;
    int patch;

    auto operator<=>(const Version&) const = default;
};

struct JavaVersion {
    int dataVersion;
    Version version;
};

#include "world_versions.inc"

enum class Edition { java, bedrock };

std::vector<std::uint8_t> readLevel(const std::filesystem::path& level) {
    std::ifstream input(level, std::ios::binary | std::ios::ate);
    const auto size = input.tellg();
    if (size < 0 || size > maxLevelData) {
        throw std::runtime_error("Cannot read level.dat or it exceeds the maximum supported size");
    }

    std::vector<std::uint8_t> data(static_cast<std::size_t>(size));
    input.seekg(0);
    if (!input.read(reinterpret_cast<char*>(data.data()), size)) {
        throw std::runtime_error("Cannot read level.dat");
    }
    return data;
}

const JavaVersion& nearestJavaVersion(int dataVersion) {
    const auto upper = std::ranges::upper_bound(javaVersions, dataVersion, {}, &JavaVersion::dataVersion);
    return *(upper == std::begin(javaVersions) ? upper : upper - 1);
}

std::string releaseName(const Version& version) {
    auto release = std::to_string(version.major) + "." + std::to_string(version.minor);
    if (version.patch != 0) release += "." + std::to_string(version.patch);
    return release;
}

const JavaVersion& javaVersion(Bytes input) {
    const auto raw = decodeJava(JavaCompression::gzip, input, maxLevelData);
    auto level = Tag::root(raw, std::endian::big);
    if (const auto lowercase = level.child("data", Type::compound)) {
        level = *lowercase;
    } else if (const auto uppercase = level.child("Data", Type::compound)) {
        level = *uppercase;
    }

    if (const auto version = level.child("Version", Type::compound)) {
        if (const auto id = version->child("Id", Type::integer)) return nearestJavaVersion(id->asInt());
    } else if (const auto anvil = level.child("version", Type::integer); anvil && anvil->asInt() == 19133) {
        return javaVersions[0];
    }
    throw std::runtime_error("No supported Anvil version");
}

Version bedrockVersion(Bytes input) {
    if (input.size() < 8) {
        throw std::runtime_error("Truncated Bedrock level.dat header");
    }

    const auto level = Tag::root(input.subspan(8), std::endian::little);
    auto version = level.child("lastOpenedWithVersion", Type::list);
    if (!version) {
        version = level.child("MinimumCompatibleClientVersion", Type::list);
    }
    if (!version || version->listSize(Type::integer) == 0) {
        return bedrockVersions[0];
    }

    const Version value{version->intAt(0), version->intAt(1), version->intAt(2)};
    const auto upper = std::ranges::upper_bound(bedrockVersions, value);
    return *(upper == std::begin(bedrockVersions) ? upper : upper - 1);
}

void writeVersion(std::ostream& output, Edition edition, const Version& version) {
    const auto bedrock = edition == Edition::bedrock;
    const auto type = bedrock ? "BEDROCK" : "JAVA";
    const auto label = bedrock ? "Bedrock Edition" : "Java Edition";
    output << "{\"id\":\"" << type << '_';
    if (bedrock) {
        output << 'R';
    } else {
        output << version.major << '_';
    }
    output << version.minor;
    if (version.patch != 0) {
        output << '_' << version.patch;
    }

    output << "\",\"version\":\"" << version.major << '.' << version.minor << '.' << version.patch
           << "\",\"type\":\"" << type << "\",\"label\":\"" << label << "\"}";
}

} // namespace

bool detectWorldVersion(const std::filesystem::path& level, std::ostream& output) {
    Edition edition;
    Version version;
    try {
        const auto data = readLevel(level);
        if (data.size() >= 2 && data[0] == 0x1F && data[1] == 0x8B) {
            edition = Edition::java;
            version = javaVersion(data).version;
        } else {
            edition = Edition::bedrock;
            version = bedrockVersion(data);
        }
    } catch (const std::runtime_error&) {
        return false;
    }

    output << "{\"input\":";
    writeVersion(output, edition, version);
    output << ",\"writers\":[";
    bool first = true;
    for (const auto& java : javaVersions) {
        if (!first) output << ',';
        writeVersion(output, Edition::java, java.version);
        first = false;
    }
    for (const auto& bedrock : bedrockVersions) {
        output << ',';
        writeVersion(output, Edition::bedrock, bedrock);
    }
    output << "],\"formats\":[{\"id\":\"BEDROCK\",\"label\":\"Bedrock Edition\"},"
              "{\"id\":\"JAVA\",\"label\":\"Java Edition\"}]}\n";
    return true;
}

JavaRelease nearestJavaRelease(std::int32_t dataVersion) {
    const auto& [id, version] = nearestJavaVersion(dataVersion);
    return {id, releaseName(version)};
}

bool isKnownJavaDataVersion(std::int32_t dataVersion) {
    return std::ranges::binary_search(javaVersions, dataVersion, {}, &JavaVersion::dataVersion);
}

std::optional<JavaRelease> detectJavaVersion(const std::filesystem::path& level) {
    try {
        const auto data = readLevel(level);
        if (data.size() < 2 || data[0] != 0x1F || data[1] != 0x8B) return std::nullopt;
        const auto& [id, version] = javaVersion(data);
        return JavaRelease{id, releaseName(version)};
    } catch (const std::runtime_error&) {
        return std::nullopt;
    }
}

} // namespace fast_chunk
