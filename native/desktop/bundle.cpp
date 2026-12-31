#include "bundle.h"

#include <algorithm>
#include <array>
#include <fstream>
#include <stdexcept>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

namespace fast_chunk {
namespace {

namespace fs = std::filesystem;
constexpr std::string_view bundleMagic = "FCBUNDL1";
constexpr std::size_t trailerSize = 16 + bundleMagic.size();

std::uint64_t littleInteger(const std::uint8_t* bytes, std::size_t size) {
    std::uint64_t value = 0;
    for (std::size_t i = 0; i < size; ++i) value |= std::uint64_t{bytes[i]} << (i * 8);
    return value;
}

void append(std::vector<std::uint8_t>& output, std::uint64_t value, std::size_t size) {
    for (std::size_t i = 0; i < size; ++i) output.push_back(static_cast<std::uint8_t>(value >> (i * 8)));
}

std::vector<std::uint8_t> readRange(const fs::path& path, std::uint64_t offset, std::uint64_t size) {
    std::ifstream file(path, std::ios::binary);
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size));
    file.seekg(static_cast<std::streamoff>(offset));
    if (!file.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(size))) {
        throw std::runtime_error("Cannot read the files of the application");
    }
    return bytes;
}

} // namespace

fs::path executablePath() {
#ifdef _WIN32
    std::wstring name(32768, L'\0');
    const auto length = GetModuleFileNameW(nullptr, name.data(), static_cast<DWORD>(name.size()));
    if (length == 0 || length == name.size()) throw std::runtime_error("Cannot locate Fast-chunk");
    name.resize(length);
    return name;
#elif defined(__APPLE__)
    std::uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    std::string path(size, '\0');
    if (_NSGetExecutablePath(path.data(), &size) != 0) throw std::runtime_error("Cannot locate Fast-chunk");
    path.resize(std::char_traits<char>::length(path.c_str()));
    return fs::canonical(path);
#else
    return fs::canonical("/proc/self/exe");
#endif
}

Bundle::Bundle(const fs::path& program) : program_(program) {
#ifdef __APPLE__
    directory_ = program.parent_path().parent_path() / "Resources";
#else
    directory_ = program.parent_path() / "resources";
#endif
    std::error_code error;
    const auto size = fs::file_size(program, error);
    if (error || size < trailerSize) return;
    const auto trailer = readRange(program, size - trailerSize, trailerSize);
    if (!std::equal(bundleMagic.begin(), bundleMagic.end(), trailer.begin() + 16)) return;
    const auto start = littleInteger(trailer.data(), 8);
    const auto indexSize = littleInteger(trailer.data() + 8, 8);
    if (start > size || indexSize > size - trailerSize - start) throw std::runtime_error("The application file is damaged");
    const auto index = readRange(program, size - trailerSize - indexSize, indexSize);
    for (std::size_t position = 0; position < index.size();) {
        const auto take = [&](std::size_t count) {
            if (count > index.size() - position) throw std::runtime_error("The application file is damaged");
            position += count;
            return index.data() + position - count;
        };
        const auto length = static_cast<std::size_t>(littleInteger(take(2), 2));
        const auto* name = take(length);
        const auto offset = littleInteger(take(8), 8);
        const auto length64 = littleInteger(take(8), 8);
        entries_.push_back({{name, name + length}, start + offset, length64});
    }
}

std::optional<Bundle::Location> Bundle::locate(std::string_view name) const {
    const auto entry = std::ranges::find(entries_, name, &Entry::name);
    if (entry != entries_.end()) return Location{program_, entry->offset, entry->size};
    if (!entries_.empty() || name.find("..") != name.npos) return std::nullopt;
    const auto path = directory_ / fs::path(std::u8string(name.begin(), name.end()));
    std::error_code error;
    if (!fs::is_regular_file(path, error)) return std::nullopt;
    return Location{path, 0, fs::file_size(path)};
}

std::optional<std::vector<std::uint8_t>> Bundle::read(std::string_view name) const {
    const auto location = locate(name);
    return location ? std::optional(readRange(location->file, location->offset, location->size)) : std::nullopt;
}

void writeBundle(const fs::path& program, const fs::path& directory, const fs::path& output) {
    fs::copy_file(program, output, fs::copy_options::overwrite_existing);
    std::ofstream file(output, std::ios::binary | std::ios::app);
    const auto start = fs::file_size(output);
    std::uint64_t offset = 0;
    std::vector<std::uint8_t> index;
    std::vector<fs::path> files;
    for (const auto& entry : fs::recursive_directory_iterator(directory)) {
        if (entry.is_regular_file()) files.push_back(entry.path());
    }
    std::ranges::sort(files);
    for (const auto& path : files) {
        const auto name = path.lexically_relative(directory).generic_u8string();
        const auto bytes = readRange(path, 0, fs::file_size(path));
        append(index, name.size(), 2);
        index.insert(index.end(), name.begin(), name.end());
        append(index, offset, 8);
        append(index, bytes.size(), 8);
        file.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        offset += bytes.size();
    }
    const auto indexSize = index.size();
    append(index, start, 8);
    append(index, indexSize, 8);
    index.insert(index.end(), bundleMagic.begin(), bundleMagic.end());
    file.write(reinterpret_cast<const char*>(index.data()), static_cast<std::streamsize>(index.size()));
    file.close();
    if (!file) throw std::runtime_error("Cannot write the application file");
}

} // namespace fast_chunk
