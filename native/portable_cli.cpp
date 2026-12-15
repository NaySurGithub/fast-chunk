#include "portable_cli.h"

#include "bedrock_database.h"
#include "bedrock_level.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#define CLI_TEXT(value) L##value
#else
#include <unistd.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif
#define CLI_TEXT(value) value
#endif

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace fast_chunk {
namespace {

namespace fs = std::filesystem;
using Argument = std::basic_string_view<fs::path::value_type>;

struct NamedSetting {
    Argument shortName;
    Argument longName;
    std::optional<std::string> WorldSettingsOverrides::* destination;
};

constexpr std::array settingsOptions{
    NamedSetting{CLI_TEXT("-m"), CLI_TEXT("--blockMappings"), &WorldSettingsOverrides::blocks},
    NamedSetting{CLI_TEXT("-c"), CLI_TEXT("--converterSettings"), &WorldSettingsOverrides::converter},
    NamedSetting{CLI_TEXT("-d"), CLI_TEXT("--dimensionMappings"), &WorldSettingsOverrides::dimensions},
    NamedSetting{CLI_TEXT("-b"), CLI_TEXT("--biomeMappings"), &WorldSettingsOverrides::biomes},
    NamedSetting{CLI_TEXT("-s"), CLI_TEXT("--worldSettings"), &WorldSettingsOverrides::world},
    NamedSetting{CLI_TEXT("-p"), CLI_TEXT("--pruning"), &WorldSettingsOverrides::pruning},
    NamedSetting{CLI_TEXT("-r"), CLI_TEXT("--dimensionRegistry"), &WorldSettingsOverrides::customDimensions},
};

struct Conversion {
    fs::path input;
    fs::path output;
    Argument format;
    std::array<Argument, settingsOptions.size()> settings;
};

std::optional<Conversion> parseConversion(int argc, fs::path::value_type** argv) {
    Conversion conversion;
    for (int i = 1; i < argc; ++i) {
        const Argument argument(argv[i]);
        const auto equals = argument.find(CLI_TEXT('='));
        const auto option = argument.substr(0, equals);
        Argument value;
        if (equals != argument.npos) {
            value = argument.substr(equals + 1);
        } else if (i + 1 < argc) {
            value = argv[++i];
        }
        if (value.empty() || value.starts_with(CLI_TEXT("-"))) return std::nullopt;
        if ((option == CLI_TEXT("-i") || option == CLI_TEXT("--inputDirectory")) && conversion.input.empty()) {
            conversion.input = value;
        } else if ((option == CLI_TEXT("-o") || option == CLI_TEXT("--outputDirectory")) && conversion.output.empty()) {
            conversion.output = value;
        } else if ((option == CLI_TEXT("-f") || option == CLI_TEXT("--outputFormat")) && conversion.format.empty()) {
            conversion.format = value;
        } else {
            const auto setting = std::ranges::find_if(settingsOptions, [&](const auto& entry) {
                return option == entry.shortName || option == entry.longName;
            });
            if (setting == settingsOptions.end()) return std::nullopt;
            auto& destination = conversion.settings[setting - settingsOptions.begin()];
            if (!destination.empty()) return std::nullopt;
            destination = value;
        }
    }
    if (conversion.input.empty() || conversion.output.empty() || conversion.format.empty()) return std::nullopt;
    return conversion;
}

std::string settingsJson(Argument option) {
    const auto first = option.find_first_not_of(CLI_TEXT(" \t\r\n"));
    if (first != option.npos && option[first] == CLI_TEXT('{')) {
        const auto encoded = fs::path(option).u8string();
        return {reinterpret_cast<const char*>(encoded.data()), encoded.size()};
    }

    std::ifstream file(fs::path(option), std::ios::binary | std::ios::ate);
    const auto bytes = file.tellg();
    if (bytes <= 0 || bytes > 64 * 1024 * 1024) throw std::runtime_error("Cannot read the JSON settings file");
    std::string json(static_cast<std::size_t>(bytes), '\0');
    file.seekg(0);
    if (!file.read(json.data(), bytes)) throw std::runtime_error("Truncated JSON settings file");
    return json;
}

#ifdef _WIN32
fs::path executableDirectory() {
    std::wstring name(32768, L'\0');
    const auto length = GetModuleFileNameW(nullptr, name.data(), static_cast<DWORD>(name.size()));
    if (length == 0 || length == name.size()) throw std::runtime_error("Cannot locate the Fast-chunk installation");
    name.resize(length);
    return fs::path(name).parent_path();
}

std::wstring quoteArgument(std::wstring_view argument) {
    // The Windows C runtime treats backslashes before a quote as escapes.
    std::wstring quoted = L"\"";
    std::size_t backslashes = 0;
    for (const auto character : argument) {
        if (character == L'\\') {
            ++backslashes;
            continue;
        }
        quoted.append(character == L'"' ? 2 * backslashes + 1 : backslashes, L'\\');
        quoted.push_back(character);
        backslashes = 0;
    }
    quoted.append(2 * backslashes, L'\\');
    quoted.push_back(L'"');
    return quoted;
}

int runCompatibilityEngine(const fs::path& executable, int argc, wchar_t** argv) {
    auto command = quoteArgument(executable.native());
    for (int i = 1; i < argc; ++i) {
        command.push_back(L' ');
        command += quoteArgument(argv[i]);
    }
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, TRUE, 0,
                        nullptr, nullptr, &startup, &process)) {
        throw std::runtime_error("Cannot start the bundled Chunker engine");
    }
    CloseHandle(process.hThread);
    const auto result = WaitForSingleObject(process.hProcess, INFINITE);
    DWORD code;
    const auto exited = result == WAIT_OBJECT_0 && GetExitCodeProcess(process.hProcess, &code);
    CloseHandle(process.hProcess);
    if (!exited) throw std::runtime_error("Cannot get the bundled Chunker engine's exit status");
    return static_cast<int>(code);
}

#else
fs::path executableDirectory() {
#ifdef __APPLE__
    std::uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    std::string path(size, '\0');
    if (_NSGetExecutablePath(path.data(), &size) != 0) throw std::runtime_error("Cannot locate Fast-chunk");
    path.resize(std::char_traits<char>::length(path.c_str()));
    return fs::canonical(path).parent_path();
#else
    return fs::canonical("/proc/self/exe").parent_path();
#endif
}

int runCompatibilityEngine(const fs::path& executable, int argc, char** argv) {
    auto command = executable.string();
    std::vector<char*> arguments;
    arguments.reserve(argc + 1);
    arguments.push_back(command.data());
    for (int i = 1; i < argc; ++i) arguments.push_back(argv[i]);
    arguments.push_back(nullptr);
    execv(command.c_str(), arguments.data());
    throw std::runtime_error("Cannot start the bundled Chunker engine");
}
#endif

} // namespace

int runPortableCli(int argc, fs::path::value_type** argv) {
    if (argc == 2 && Argument(argv[1]) == CLI_TEXT("--version")) {
        std::cout << "Fast-chunk " << FAST_CHUNK_VERSION << '\n';
        return 0;
    }
    const auto directory = executableDirectory();
    if (const auto conversion = parseConversion(argc, argv)) {
        try {
            const auto format = fs::path(conversion->format).string();
            const auto profile = findBedrockProfile(directory / "profiles", conversion->input, format);
            if (profile) {
                const auto start = std::chrono::steady_clock::now();
                WorldSettingsOverrides overrides;
                for (std::size_t i = 0; i < conversion->settings.size(); ++i) {
                    if (!conversion->settings[i].empty()) {
                        overrides.*settingsOptions[i].destination = settingsJson(conversion->settings[i]);
                    }
                }
                writeBedrockWorld(conversion->input, *profile / "terrain.fcb", *profile / "level.nbt",
                                  conversion->output, &overrides);
                const auto milliseconds = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - start).count();
                std::cout << "100%\nConversion complete! Took " << milliseconds << "ms\n";
                return 0;
            }
        } catch (const std::runtime_error& error) {
            std::cerr << "Native conversion: " << error.what() << ". Starting the bundled Chunker engine.\n";
        }
    }
#ifdef _WIN32
    const auto executable = directory / "chunker-cli/chunker-cli.exe";
#elif defined(__APPLE__)
    const auto executable = directory / "chunker-cli.app/Contents/MacOS/chunker-cli";
#else
    const auto executable = directory / "chunker-cli/bin/chunker-cli";
#endif
    return runCompatibilityEngine(executable, argc, argv);
}

} // namespace fast_chunk
