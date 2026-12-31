#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace fast_chunk {

// The program which is running.
std::filesystem::path executablePath();

// Files stored behind the end of a program, so that the application is a single file. Programs without them,
// such as the one inside a macOS bundle, use the files in a directory instead.
class Bundle {
public:
    explicit Bundle(const std::filesystem::path& program);

    struct Location {
        std::filesystem::path file;
        std::uint64_t offset;
        std::uint64_t size;
    };
    std::optional<Location> locate(std::string_view name) const;
    std::optional<std::vector<std::uint8_t>> read(std::string_view name) const;

private:
    struct Entry {
        std::string name;
        std::uint64_t offset;
        std::uint64_t size;
    };
    std::filesystem::path program_;
    std::filesystem::path directory_;
    std::vector<Entry> entries_;
};

// Build-time: append every file in a directory to a copy of a program.
void writeBundle(const std::filesystem::path& program, const std::filesystem::path& directory,
                 const std::filesystem::path& output);

} // namespace fast_chunk
