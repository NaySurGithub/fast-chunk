#include "updater.h"

#include "process.h"
#include "session.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <fstream>
#include <iostream>
#include <random>
#include <stdexcept>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

namespace fast_chunk {
namespace {

namespace fs = std::filesystem;
#ifdef _WIN32
constexpr const char* nullDevice = "NUL";
#else
constexpr const char* nullDevice = "/dev/null";
#endif
constexpr std::string_view downloadPrefix = "update-";

std::optional<std::array<int, 3>> parseVersion(std::string_view text) {
    if (text.starts_with('v')) text.remove_prefix(1);
    std::array<int, 3> version{};
    for (std::size_t i = 0; i < version.size(); ++i) {
        const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), version[i]);
        if (error != std::errc{}) return std::nullopt;
        text.remove_prefix(static_cast<std::size_t>(end - text.data()));
        if (i + 1 < version.size()) {
            if (!text.starts_with('.')) return std::nullopt;
            text.remove_prefix(1);
        }
    }
    return text.empty() ? std::optional(version) : std::nullopt;
}

// Every supported system comes with curl, which uses its certificates and proxy settings.
fs::path systemTool(const char* name) {
#ifdef _WIN32
    std::wstring directory(MAX_PATH, L'\0');
    directory.resize(GetSystemDirectoryW(directory.data(), MAX_PATH));
    return fs::path(directory) / (std::string(name) + ".exe");
#else
    return fs::path("/usr/bin") / name;
#endif
}

// The file of a release which holds the application for this system. The installed file keeps its name, so
// the version is not part of it.
constexpr const char* assetName =
#ifdef _WIN32
    "Fast-chunk-windows-x64.exe";
#elif defined(__APPLE__) && defined(__aarch64__)
    "Fast-chunk-macos-arm64.tar.gz";
#elif defined(__APPLE__)
    "Fast-chunk-macos-x64.tar.gz";
#else
    "Fast-chunk-linux-x64";
#endif

void hide([[maybe_unused]] const fs::path& path) {
#ifdef _WIN32
    SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_HIDDEN);
#endif
}

// The program, or the bundle around it on macOS.
fs::path installation(const fs::path& program) {
#ifdef __APPLE__
    return program.parent_path().parent_path().parent_path();
#else
    return program;
#endif
}

class Sha256 {
public:
    void add(const std::uint8_t* data, std::size_t size) {
        total_ += size;
        while (size > 0) {
            const auto count = std::min(size, block_.size() - used_);
            std::copy_n(data, count, block_.begin() + static_cast<std::ptrdiff_t>(used_));
            used_ += count;
            data += count;
            size -= count;
            if (used_ == block_.size()) transform();
        }
    }

    std::string finish() {
        const auto bits = total_ * 8;
        const std::uint8_t one = 0x80, zero = 0;
        add(&one, 1);
        while (used_ != 56) add(&zero, 1);
        for (int shift = 56; shift >= 0; shift -= 8) {
            const auto byte = static_cast<std::uint8_t>(bits >> shift);
            add(&byte, 1);
        }
        constexpr std::string_view digits = "0123456789abcdef";
        std::string text;
        for (const auto word : state_) for (int shift = 28; shift >= 0; shift -= 4) text += digits[word >> shift & 15];
        return text;
    }

private:
    void transform() {
        constexpr std::array<std::uint32_t, 64> constants{
            0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
            0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
            0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
            0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
            0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
            0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
            0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
            0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
        const auto rotate = [](std::uint32_t value, int count) { return value >> count | value << (32 - count); };
        std::array<std::uint32_t, 64> words{};
        for (std::size_t i = 0; i < 16; ++i) {
            for (std::size_t j = 0; j < 4; ++j) words[i] = words[i] << 8 | block_[i * 4 + j];
        }
        for (std::size_t i = 16; i < 64; ++i) {
            const auto a = words[i - 15], b = words[i - 2];
            words[i] = words[i - 16] + words[i - 7] + (rotate(a, 7) ^ rotate(a, 18) ^ a >> 3) + (rotate(b, 17) ^ rotate(b, 19) ^ b >> 10);
        }
        auto [a, b, c, d, e, f, g, h] = state_;
        for (std::size_t i = 0; i < 64; ++i) {
            const auto first = h + (rotate(e, 6) ^ rotate(e, 11) ^ rotate(e, 25)) + ((e & f) ^ (~e & g)) + constants[i] + words[i];
            const auto second = (rotate(a, 2) ^ rotate(a, 13) ^ rotate(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
            h = g; g = f; f = e; e = d + first; d = c; c = b; b = a; a = first + second;
        }
        const std::array<std::uint32_t, 8> values{a, b, c, d, e, f, g, h};
        for (std::size_t i = 0; i < 8; ++i) state_[i] += values[i];
        used_ = 0;
    }

    std::array<std::uint32_t, 8> state_{0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    std::array<std::uint8_t, 64> block_{};
    std::size_t used_ = 0;
    std::uint64_t total_ = 0;
};

std::string checksum(const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    std::vector<char> buffer(1024 * 1024);
    Sha256 hash;
    while (file.read(buffer.data(), static_cast<std::streamsize>(buffer.size())), file.gcount() > 0) {
        hash.add(reinterpret_cast<const std::uint8_t*>(buffer.data()), static_cast<std::size_t>(file.gcount()));
    }
    return hash.finish();
}

} // namespace

#ifdef _WIN32
InstanceLock::InstanceLock(const fs::path& path)
    : file_(CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                        nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr)) {
    OVERLAPPED range{};
    if (file_ != INVALID_HANDLE_VALUE) LockFileEx(file_, 0, 0, 1, 0, &range);
}

InstanceLock::~InstanceLock() {
    if (file_ != INVALID_HANDLE_VALUE) CloseHandle(file_);
}

bool InstanceLock::claim() {
    if (file_ == INVALID_HANDLE_VALUE) return false;
    OVERLAPPED range{};
    UnlockFileEx(file_, 0, 1, 0, &range);
    return LockFileEx(file_, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &range) != 0;
}
#else
InstanceLock::InstanceLock(const fs::path& path) : file_(open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600)) {
    if (file_ >= 0) flock(file_, LOCK_SH);
}

InstanceLock::~InstanceLock() {
    if (file_ >= 0) close(file_);
}

bool InstanceLock::claim() {
    return file_ >= 0 && flock(file_, LOCK_EX | LOCK_NB) == 0;
}
#endif

bool isNewerVersion(std::string_view candidate, std::string_view current) {
    const auto a = parseVersion(candidate), b = parseVersion(current);
    return a && b && *a > *b;
}

Updater::Updater(fs::path program, std::string version, const fs::path& data, std::string source)
    : program_(std::move(program)), version_(std::move(version)), data_(data), source_(std::move(source)), instances_(data / "running.lock") {}

Updater::~Updater() {
    stopping_ = true;
    {
        const std::lock_guard lock(mutex_);
        if (transfer_) transfer_->kill();
    }
    if (worker_.joinable()) worker_.join();
}

void Updater::start() {
#ifdef _WIN32
    // The previous version could not remove its own program.
    auto old = program_;
    old += ".old";
    std::error_code error;
    fs::remove(old, error);
#endif
    if (!parseVersion(version_)) return;
    worker_ = std::thread([this] {
        try {
            download();
        } catch (const std::exception& error) {
            std::cerr << "Update: " << error.what() << '\n';
        }
    });
}

void Updater::download() {
    std::error_code error;
    // Another instance may still use a recent download.
    const auto expired = fs::file_time_type::clock::now() - std::chrono::hours(24);
    for (const auto& entry : fs::directory_iterator(data_, error)) {
        std::error_code ignored;
        if (pathToUtf8(entry.path().filename()).starts_with(downloadPrefix) && entry.last_write_time(ignored) < expired) {
            fs::remove_all(entry.path(), ignored);
        }
    }

    const auto fetch = [this](std::vector<std::string> arguments) {
        arguments.insert(arguments.begin(), {"--fail", "--silent", "--show-error", "--proto", source_.starts_with("https:") ? "=https" : "=http",
                                             "--connect-timeout", "20", "--retry", "2", "--user-agent", "fast-chunk"});
        Process curl(systemTool("curl"), arguments, false);
        {
            const std::lock_guard lock(mutex_);
            if (stopping_) throw std::runtime_error("The application is closing");
            transfer_ = &curl;
        }
        std::string output;
        const auto code = curl.run([&](std::string_view line) { output += line; output += '\n'; });
        {
            const std::lock_guard lock(mutex_);
            transfer_ = nullptr;
        }
        if (stopping_) throw std::runtime_error("The application is closing");
        if (code != 0) throw std::runtime_error(curl.errors());
        return output;
    };

    // The address of the latest release leads to the one of its version.
    const auto address = fetch({"--head", "--output", nullDevice, "--write-out", "%{redirect_url}", source_ + "/latest"});
    auto version = address.substr(address.rfind('/') + 1);
    version.erase(std::ranges::find_if(version, [](char ch) { return ch == '\r' || ch == '\n'; }), version.end());
    if (!isNewerVersion(version, version_)) return;

    // Do not download anything if the user cannot change the installation. macOS may ask for access to the
    // folder here, which is why nothing touches it before.
    const auto name = std::string(downloadPrefix) + std::to_string(std::random_device{}());
    const auto probe = installation(program_).parent_path() / ("." + name);
    if (!fs::create_directory(probe, error)) return;
    fs::remove(probe, error);
    const auto directory = data_ / name;
    fs::create_directory(directory);
    try {
        const auto url = source_ + "/download/" + version + "/" + assetName;
        const auto expected = fetch({"--location", url + ".sha256"});
        const auto file = directory / assetName;
        fetch({"--location", "--output", pathToUtf8(file), url});
        if (expected.size() < 64 || checksum(file) != expected.substr(0, 64)) throw std::runtime_error("The download is damaged");
        auto ready = file;
#ifdef __APPLE__
        Process tar("/usr/bin/tar", {"-xzf", file.string(), "-C", directory.string()}, false);
        if (tar.run({}) != 0) throw std::runtime_error(tar.errors());
        ready = directory / "Fast-chunk.app";
#endif
        if (!fs::exists(ready)) throw std::runtime_error("The release does not hold the application");
        fs::permissions(ready, fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec, fs::perm_options::add);
        const std::lock_guard lock(mutex_);
        ready_ = ready;
        std::cerr << "Update: " << version << " is ready\n";
    } catch (...) {
        fs::remove_all(directory, error);
        throw;
    }
}

void Updater::install() {
    const std::lock_guard lock(mutex_);
    if (!ready_) return;
    std::error_code ignored;
    // Other windows still read from the installed files, the last one to close installs the update.
    if (instances_.claim()) {
        const auto target = installation(program_);
        auto next = target, old = target;
        next += ".new";
        old += ".old";
        std::error_code error;
        fs::remove_all(next, error);
        fs::rename(*ready_, next, error);
        if (error) {
            // The application is on another drive.
            error.clear();
            fs::copy(*ready_, next, fs::copy_options::recursive | fs::copy_options::copy_symlinks, error);
        }
        if (!error) fs::remove_all(old, error);
        // Windows allows renaming a program which is running, but not replacing it.
        if (!error) fs::rename(target, old, error);
        if (!error) {
            fs::rename(next, target, error);
            if (error) fs::rename(old, target, ignored);
            else hide(old);
        }
        fs::remove_all(error ? next : old, ignored);
    }
    fs::remove_all(ready_->parent_path(), ignored);
    ready_.reset();
}

} // namespace fast_chunk
