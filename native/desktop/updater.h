#pragma once

#include <atomic>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>

namespace fast_chunk {

class Process;

// Held by every running instance of the application.
class InstanceLock {
public:
    explicit InstanceLock(const std::filesystem::path& path);
    InstanceLock(const InstanceLock&) = delete;
    InstanceLock& operator=(const InstanceLock&) = delete;
    ~InstanceLock();

    // Whether no other instance is running. New ones wait until this one ends.
    bool claim();

private:
#ifdef _WIN32
    void* file_;
#else
    int file_;
#endif
};

// Keeps the application up to date: downloads a newer release in the background, and installs it once the
// application ends. A failed update never affects the installed version.
class Updater {
public:
    // Keeps its own files in the data directory. The source is the address of the releases.
    Updater(std::filesystem::path program, std::string version, const std::filesystem::path& data, std::string source);
    ~Updater();

    void start();
    // Replace the application if a newer release was downloaded. Call when no other part of it runs any more.
    void install();

private:
    void download();

    std::filesystem::path program_;
    std::string version_;
    std::filesystem::path data_;
    std::string source_;
    InstanceLock instances_;
    std::thread worker_;
    std::mutex mutex_;
    std::optional<std::filesystem::path> ready_;
    std::atomic<bool> stopping_ = false;
    Process* transfer_ = nullptr;
};

// Compares versions such as 1.10.0 and 1.9.3. Development versions are never replaced.
bool isNewerVersion(std::string_view candidate, std::string_view current);

} // namespace fast_chunk
