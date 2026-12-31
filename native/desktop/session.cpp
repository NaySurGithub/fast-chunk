#include "session.h"

#include <algorithm>
#include <array>
#include <fstream>
#include <iostream>
#include <regex>
#include <stdexcept>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <sys/sysctl.h>
#endif

namespace fast_chunk {
namespace {

namespace fs = std::filesystem;
using Json = nlohmann::ordered_json;

constexpr std::string_view openError = "Failed to open selected file, please ensure you don't have it open anywhere else.";

struct Cancelled : std::runtime_error {
    Cancelled() : std::runtime_error("The process was cancelled") {}
};

// The memory the engine may use in megabytes, leaving enough for the system.
std::uint64_t engineMemory() {
    constexpr std::uint64_t megabyte = 1024 * 1024, least = 512;
    const auto limit = [=](std::uint64_t memory, std::uint64_t reserved) {
        return std::max(std::min(memory > reserved ? memory - reserved : 0, memory * 3 / 4), least);
    };
#ifdef _WIN32
    MEMORYSTATUSEX status{};
    status.dwLength = sizeof(status);
    GlobalMemoryStatusEx(&status);
    return limit(status.ullAvailPhys / megabyte, 1024);
#elif defined(__APPLE__)
    // The free memory of macOS does not count its file cache.
    std::uint64_t total = 0;
    std::size_t size = sizeof(total);
    sysctlbyname("hw.memsize", &total, &size, nullptr, 0);
    return limit(total / megabyte, 4096);
#else
    std::ifstream file("/proc/meminfo");
    std::string name;
    for (std::uint64_t kilobytes; file >> name >> kilobytes; file.ignore(256, '\n')) {
        if (name == "MemAvailable:") return limit(kilobytes / 1024, 1024);
    }
    return least;
#endif
}

std::string base64(const std::vector<char>& bytes) {
    constexpr std::string_view digits = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string output;
    output.reserve((bytes.size() + 2) / 3 * 4);
    for (std::size_t i = 0; i < bytes.size(); i += 3) {
        std::uint32_t group = 0;
        for (std::size_t j = 0; j < 3; ++j) group = group << 8 | (i + j < bytes.size() ? static_cast<unsigned char>(bytes[i + j]) : 0);
        for (std::size_t j = 0; j < 4; ++j) output += i + j <= bytes.size() ? digits[group >> (18 - 6 * j) & 63] : '=';
    }
    return output;
}

std::vector<char> readBytes(const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) throw std::runtime_error("Cannot read " + pathToUtf8(path.filename()));
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

std::string lowerExtension(const fs::path& path) {
    auto extension = pathToUtf8(path.extension());
    for (auto& ch : extension) if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
    return extension;
}

bool optionEnabled(const Json& request, const char* name) {
    return !request.contains(name) || request[name] != false;
}

// Characters which file names support everywhere.
std::string outputFileName(const std::string& name) {
    std::string output;
    for (std::size_t i = 0; i < name.size(); ++i) {
        const auto ch = static_cast<unsigned char>(name[i]);
        const bool plain = ch < 128 && (std::isalnum(ch) || ch == '_' || ch == '-' || ch == '@');
        if (plain && ch != '_') output += name[i];
        else if (output.empty() || output.back() != '_') output += '_';
    }
    return output.empty() || output.size() >= 128 ? "output" : output;
}

} // namespace

fs::path pathFromUtf8(std::string_view text) {
    return std::u8string(text.begin(), text.end());
}

std::string pathToUtf8(const fs::path& path) {
    const auto text = path.u8string();
    return {text.begin(), text.end()};
}

int Work::run(const fs::path& program, const std::vector<std::string>& arguments, const std::function<void(std::string_view)>& line) {
    if (cancelled()) throw Cancelled();
    Process process(program, arguments, false);
    add(process);
    int code;
    try {
        code = process.run(line);
    } catch (...) {
        remove(process);
        throw;
    }
    remove(process);
    if (cancelled()) throw Cancelled();
    if (code != 0 && code != 2) {
        const auto error = process.errors();
        throw std::runtime_error(error.empty() ? "The converter stopped with code " + std::to_string(code) : error);
    }
    return code;
}

void Work::add(Process& process) {
    if (parent_) parent_->add(process);
    const std::lock_guard lock(mutex_);
    processes_.insert(&process);
    if (cancelled_) process.kill();
}

void Work::remove(Process& process) {
    {
        const std::lock_guard lock(mutex_);
        processes_.erase(&process);
    }
    if (parent_) parent_->remove(process);
}

void Work::cancel() {
    const std::lock_guard lock(mutex_);
    cancelled_ = true;
    for (auto* process : processes_) process->kill();
}

Session::Session(std::string id, const SessionHost& host) : id_(std::move(id)), host_(host) {
    // The page chooses this name, so it must not lead anywhere else.
    static const std::regex pattern("[0-9a-fA-F-]{36}");
    if (!std::regex_match(id_, pattern)) throw std::runtime_error("Invalid session");
    directory_ = fs::temp_directory_path() / "fast-chunk-desktop" / id_;
    fs::create_directories(directory_);
}

Session::~Session() {
    close(1);
    finish();
}

void Session::launch(std::function<void()> job) {
    const std::lock_guard lock(jobsMutex_);
    if (!connected_) return;
    jobs_.emplace_back([job = std::move(job)] {
        try {
            job();
        } catch (const std::exception& error) {
            std::cerr << "Session: " << error.what() << '\n';
        }
    });
}

void Session::send(const Json& event) {
    host_.send(id_, event);
}

void Session::sendMessage(const Json& message) {
    // Error texts may come from files in any encoding.
    if (connected_) send({{"type", "message"}, {"data", message.dump(-1, ' ', false, Json::error_handler_t::replace)}});
}

void Session::reply(const Json& request, Json output) {
    Json message{{"requestId", request["requestId"]}, {"type", "response"}};
    if (!output.is_null()) message["output"] = std::move(output);
    sendMessage(message);
}

void Session::fail(const Json& request, std::string_view error, std::string_view details) {
    Json message{{"requestId", request["requestId"]}, {"type", "error"}, {"error", error}};
    if (!details.empty()) message["stackTrace"] = std::string(details) + "\n";
    sendMessage(message);
}

void Session::progress(const Json& request, double percentage) {
    sendMessage({{"requestId", request["requestId"]}, {"type", "progress"}, {"percentage", percentage}, {"continue", true}});
}

void Session::state(const Json& request, double percentage, std::string_view name) {
    Json message{{"requestId", request["requestId"]}, {"type", "progress_state"}, {"percentage", percentage},
                 {"animated", true}, {"continue", true}};
    if (!name.empty()) message["name"] = name;
    sendMessage(message);
}

void Session::receive(const Json& event) {
    if (!connected_) return;
    if (event.value("type", "") == "close") {
        close(event.contains("code") && event["code"].is_number_integer() ? event["code"].get<int>() : 1000);
    } else if (event.value("type", "") == "message") {
        onMessage(Json::parse(event["data"].get<std::string>()));
    }
}

void Session::close(int code) {
    if (!connected_.exchange(false)) return;
    send({{"type", "close"}, {"code", code}});
    work_.cancel();
    const std::lock_guard lock(engineMutex_);
    if (engine_) engine_->kill();
}

void Session::finish() {
    std::vector<std::thread> jobs;
    {
        const std::lock_guard lock(jobsMutex_);
        jobs = std::move(jobs_);
    }
    for (auto& job : jobs) job.join();
    std::error_code ignored;
    fs::remove_all(directory_, ignored);
}

void Session::onMessage(const Json& message) {
    const auto type = message.value("type", ""), method = message.value("method", "");
    const auto self = shared_from_this();
    if (type == "flow") {
        const auto start = [&](void (Session::*job)(const Json&)) { launch([self, job, message] { (self.get()->*job)(message); }); };
        if (method == "cancel") start(&Session::cancelTask);
        else if (method == "save") save(message);
        else if (method == "select_world") start(&Session::selectWorld);
        else if (method == "generate_settings") start(&Session::generateSettings);
        else if (method == "generate_preview") start(&Session::generatePreview);
        else if (method == "convert") start(&Session::convert);
        else if (method == "get_biomes") {
            sendToEngine({{"type", "biomes"}, {"requestId", message["requestId"]},
                          {"inputPath", pathToUtf8(directory_ / "input")}, {"outputType", message["outputType"]}});
        }
        return;
    }

    const std::lock_guard lock(settingsMutex_);
    const auto field = [&](const char* name) { return message.contains(name) ? message[name] : Json(); };
    if (method == "set_world_settings") worldSettings_ = field("settings");
    else if (method == "set_pruning_settings") pruning_ = field("settings");
    else if (method == "set_dimension_registry") customDimensions_ = field("dimensions");
    else if (method == "set_output_name") outputName_ = field("name").is_string() ? field("name").get<std::string>() : "output";
    else if (method == "set_block_mappings") blockMappings_ = field("mappings");
    else if (method == "set_dimension_mappings") dimensionMappings_ = field("dimensions");
    else if (method == "set_biome_mappings") biomeMappings_ = field("biomes");
    else return;
    reply(message);
}

bool Session::importWorld(const Json& request, const fs::path& input, const fs::path& world) {
    std::error_code error;
    if (fs::is_directory(input, error)) {
        try {
            std::size_t total = 0, copied = 0;
            for (const auto& entry : fs::recursive_directory_iterator(input)) total += entry.is_regular_file();
            double shown = 0;
            for (const auto& entry : fs::recursive_directory_iterator(input)) {
                if (work_.cancelled()) return false;
                const auto target = world / entry.path().lexically_relative(input);
                if (entry.is_directory()) {
                    fs::create_directories(target);
                } else if (entry.is_regular_file()) {
                    fs::create_directories(target.parent_path());
                    fs::copy_file(entry.path(), target);
                    const auto percentage = static_cast<double>(++copied) / static_cast<double>(total);
                    if (percentage - shown > 0.01) progress(request, shown = percentage);
                }
            }
            return true;
        } catch (const std::exception& e) {
            fail(request, "Failed to open selected folder, please ensure you don't have it open anywhere else.", e.what());
            return false;
        }
    }
    if (!fs::is_regular_file(input, error)) {
        fail(request, "Failed to find input world.");
        return false;
    }

    const auto extension = lowerExtension(input);
    if (extension == ".schem" || extension == ".schematic") {
        // The build becomes an ordinary Java world, so every later step handles it like any other input.
        state(request, 0.999);
        try {
            std::string output;
            work_.run(host_.converter, {"schematic", pathToUtf8(input), pathToUtf8(world)}, [&](auto line) { output = line; });
            const std::lock_guard lock(settingsMutex_);
            schematic_ = Schematic{Json::parse(output)["height"].get<int>()};
            return true;
        } catch (const Cancelled&) {
            return false;
        } catch (const std::exception& e) {
            fail(request, "Could not read " + pathToUtf8(input.filename()) + ": " + e.what(), e.what());
            return false;
        }
    }

    try {
        double shown = 0;
        const auto code = work_.run(host_.converter, {"import", pathToUtf8(input), pathToUtf8(world)}, [&](std::string_view line) {
            const auto percentage = std::stod(std::string(line)) / 100;
            if (percentage - shown > 0.01) progress(request, shown = percentage);
        });
        if (code == 0) return true;
        fail(request, "Provided file does not contain a Minecraft world.");
    } catch (const Cancelled&) {
    } catch (const std::exception& e) {
        constexpr std::string_view unsupported = "Provided file is not a supported archive.";
        if (std::string_view(e.what()) == unsupported) fail(request, unsupported);
        else fail(request, openError, e.what());
    }
    return false;
}

void Session::selectWorld(const Json& request) {
    const auto world = directory_ / "input";
    {
        const std::lock_guard lock(settingsMutex_);
        schematic_.reset();
        javaInput_ = false;
    }
    std::error_code ignored;
    fs::remove_all(world, ignored);
    fs::create_directories(world);
    if (!importWorld(request, pathFromUtf8(request["path"].get<std::string>()), world)) return;
    state(request, 0.999);

    // Worlds may bring their own settings for the conversion.
    Json preloaded = Json::object();
    constexpr std::string_view suffix = ".chunker.json";
    for (const auto& entry : fs::directory_iterator(world)) {
        const auto name = pathToUtf8(entry.path().filename());
        if (!entry.is_regular_file() || !name.ends_with(suffix)) continue;
        try {
            preloaded[name.substr(0, name.size() - suffix.size())] = Json::parse(readBytes(entry.path()));
        } catch (const std::exception& e) {
            fail(request, "Failed to parse " + name + " as preloaded data.", e.what());
            return;
        }
    }
    const auto response = [this, preloaded](const Json& version) {
        const std::lock_guard lock(settingsMutex_);
        return Json{{"version", version}, {"preloaded_settings", preloaded}, {"schematic", schematic_.has_value()}, {"session", id_}};
    };
    try {
        std::string output;
        if (work_.run(host_.converter, {"detect", pathToUtf8(world / "level.dat")}, [&](auto line) { output = line; }) == 0) {
            const auto version = Json::parse(output);
            {
                const std::lock_guard lock(settingsMutex_);
                javaInput_ = version["input"]["id"].get<std::string>().starts_with("JAVA");
            }
            reply(request, response(version));
            return;
        }
    } catch (const Cancelled&) {
        return;
    } catch (const std::exception& e) {
        std::cerr << "Native format detection failed: " << e.what() << '\n';
    }

    // The engine reads settings which the converter cannot decode.
    sendToEngine({{"type", "detect_version"}, {"requestId", request["requestId"]}, {"anonymousId", id_}, {"inputPath", pathToUtf8(world)}},
                 [response](Json message) {
                     message["output"] = response(message["output"]);
                     return message;
                 });
}

// Run a step for a Java world without the engine. Returns false if the engine has to do it.
bool Session::runNativeStep(const Json& request, const std::string& command, const fs::path& output, const Response& finish) {
    {
        const std::lock_guard lock(settingsMutex_);
        if (!javaInput_) return false;
    }
    try {
        work_.run(host_.converter, {command, pathToUtf8(directory_ / "input"), pathToUtf8(output)}, [&](std::string_view line) {
            progress(request, std::stod(std::string(line)) / 100);
        });
        sendMessage(finish({{"type", "response"}, {"requestId", request["requestId"]}, {"output", Json::object()}}));
        return true;
    } catch (const Cancelled&) {
        return true;
    } catch (const std::exception& e) {
        std::cerr << "The engine will read this world: " << e.what() << '\n';
        return false;
    }
}

void Session::generateSettings(const Json& request) {
    const auto output = directory_ / "settings";
    fs::remove_all(output);
    fs::create_directories(output);
    const auto finish = [output](Json response) {
        response["output"].update(Json::parse(readBytes(output / "data.json")));
        auto& maps = response["output"]["maps"];
        std::sort(maps.begin(), maps.end(), [](const Json& a, const Json& b) { return a["id"].get<std::int64_t>() < b["id"].get<std::int64_t>(); });
        Json dimensions = Json::array();
        for (const auto& [name, regions] : response["output"]["dimensions"].items()) dimensions.push_back(name);
        response["output"]["dimensions"] = std::move(dimensions);
        return response;
    };
    if (runNativeStep(request, "settings", output, finish)) return;
    sendToEngine({{"type", "settings"}, {"requestId", request["requestId"]}, {"anonymousId", id_},
                  {"inputPath", pathToUtf8(directory_ / "input")}, {"outputPath", pathToUtf8(output)}}, finish);
}

void Session::generatePreview(const Json& request) {
    const auto output = directory_ / "preview";
    fs::remove_all(output);
    fs::create_directories(output);
    const auto finish = [output](Json response) {
        response["output"] = base64(readBytes(output / "map.bin"));
        return response;
    };
    if (runNativeStep(request, "preview", output, finish)) return;
    sendToEngine({{"type", "preview"}, {"requestId", request["requestId"]}, {"anonymousId", id_},
                  {"inputPath", pathToUtf8(directory_ / "input")}, {"outputPath", pathToUtf8(output)}}, finish);
}

std::optional<Json> Session::convertNative(const Json& request, Work& work) {
    static const std::regex bedrock("BEDROCK_(?:R|1_)\\d+(?:_\\d+)*");
    const auto format = request["outputType"].get<std::string>();
    if (!std::regex_match(format, bedrock) || request["copyNbt"] == true) return std::nullopt;
    const auto optional = [&](const char* name) { return request.contains(name) ? request[name] : Json(); };
    Json settings{{"mapConversion", !request["skipMaps"].get<bool>()},
                  {"lootTableConversion", !request["skipLootTables"].get<bool>()},
                  {"itemConversion", !request["skipItemConversion"].get<bool>()},
                  {"blockConnections", !request["skipBlockConnections"].get<bool>()},
                  {"customIdentifiers", request["customIdentifiers"]},
                  {"discardEmptyChunks", request["discardEmptyChunks"]},
                  {"enableCompact", request["enableCompact"]}};
    constexpr std::array<std::pair<const char*, const char*>, 6> names{{
        {"dimensionMappings", "inputToOutputDimension"}, {"biomeMappings", "biomeMappings"}, {"pruning", "pruningList"},
        {"customDimensions", "customDimensions"}, {"worldSettings", "nbtSettings"}, {"blockMappings", "mappings"}}};
    for (const auto& [native, name] : names) if (auto value = optional(name); !value.is_null()) settings[native] = std::move(value);

    const auto staging = directory_ / "output-native";
    fs::remove_all(staging);
    fs::create_directories(staging);
    std::string report;
    try {
        const auto code = work.run(host_.converter, {"java-bedrock-profile", pathToUtf8(host_.tables),
            request["inputPath"].get<std::string>(), format, pathToUtf8(staging / "world"), settings.dump()}, [&](std::string_view line) {
                if (line == "Compacting output") state(request, 0.999, line);
                else report = line;
            });
        if (code == 2) return std::nullopt;
        auto output = Json::parse(report);
        if (!output["missingIdentifiers"].is_array()) throw std::runtime_error("Invalid native conversion report");
        fs::rename(staging / "world", pathFromUtf8(request["outputPath"].get<std::string>()));
        fs::remove_all(staging);
        return output;
    } catch (...) {
        std::error_code ignored;
        fs::remove_all(staging, ignored);
        throw;
    }
}

Json Session::finishConversion(Json response, const std::string& format, Work& work) {
    state(response, 0.999, "Zipping output");
    std::string name;
    {
        const std::lock_guard lock(settingsMutex_);
        name = outputFileName(outputName_) + (format.starts_with("BEDROCK") ? ".mcworld" : ".zip");
    }
    try {
        // A cancelled or failed archive never gets its final name.
        const auto temporary = directory_ / (name + ".tmp");
        work.run(host_.converter, {"pack", pathToUtf8(directory_ / "output"), pathToUtf8(temporary)});
        fs::rename(temporary, directory_ / name);
        response["output"]["download"] = "session://" + id_ + "/" + name;
        return response;
    } catch (const Cancelled&) {
        throw;
    } catch (const std::exception& e) {
        return {{"requestId", response["requestId"]}, {"type", "error"}, {"error", "Failed to create output ZIP."},
                {"stackTrace", std::string(e.what()) + "\n"}};
    }
}

void Session::convert(const Json& request) {
    const auto format = request["outputType"].get<std::string>();
    const auto world = directory_ / "input", output = directory_ / "output";
    Work work(&work_);
    {
        const std::lock_guard lock(conversionMutex_);
        if (conversion_) return fail(request, "A conversion is already running.");
        conversion_ = &work;
    }
    const auto release = [&] {
        const std::lock_guard lock(conversionMutex_);
        conversion_ = nullptr;
        conversionEnded_.notify_all();
    };

    Json settings;
    bool copyNbt, javaInput;
    {
        const std::lock_guard lock(settingsMutex_);
        static const std::regex version("(?:JAVA_1_|BEDROCK_(?:R|1_))(\\d+).*");
        std::smatch match;
        if (schematic_ && schematic_->height > 256 && std::regex_match(format, match, version) && std::stoi(match[1]) < 18) {
            fail(request, "This build is " + std::to_string(schematic_->height) +
                          " blocks high. Choose version 1.18 or newer to fit it.");
            release();
            return;
        }
        copyNbt = !schematic_ && request.contains("editing") && request["editing"] == true;
        javaInput = javaInput_;
        settings = {{"type", "convert"}, {"requestId", request["requestId"]}, {"anonymousId", id_},
                    {"inputPath", pathToUtf8(world)}, {"outputPath", pathToUtf8(output)}, {"outputType", format},
                    {"copyNbt", copyNbt}, {"skipMaps", !optionEnabled(request, "mapConversion")},
                    {"skipLootTables", !optionEnabled(request, "lootTableConversion")},
                    {"skipItemConversion", !optionEnabled(request, "itemConversion")},
                    {"skipBlockConnections", !optionEnabled(request, "blockConnections")},
                    {"customIdentifiers", optionEnabled(request, "customIdentifiers")},
                    {"enableCompact", optionEnabled(request, "enableCompact")},
                    {"discardEmptyChunks", request.value("discardEmptyChunks", false)},
                    {"preventYBiomeBlending", request.value("preventYBiomeBlending", false)}};
        for (const auto& [name, value] : {std::pair{"customDimensions", &customDimensions_}, {"inputToOutputDimension", &dimensionMappings_},
                                          {"biomeMappings", &biomeMappings_}, {"mappings", &blockMappings_},
                                          {"nbtSettings", &worldSettings_}, {"pruningList", &pruning_}}) {
            if (!value->is_null()) settings[name] = *value;
        }
    }
    const auto cancelled = [&] {
        sendMessage({{"requestId", request["requestId"]}, {"type", "error"}, {"cancelled", true},
                     {"error", "The process was cancelled"}});
    };
    std::error_code ignored;
    try {
        fs::remove_all(output);
        if (javaInput) {
            state(request, 0, "Converting world");
            std::optional<Json> report;
            try {
                report = convertNative(settings, work);
            } catch (const Cancelled&) {
                throw;
            } catch (const std::exception& e) {
                std::cerr << "The engine will convert this world: " << e.what() << '\n';
            }
            if (report) {
                sendMessage(finishConversion({{"type", "response"}, {"requestId", request["requestId"]}, {"output", *report}}, format, work));
                release();
                return;
            }
        }
        if (work.cancelled()) throw Cancelled();
        fs::remove_all(output);
        fs::create_directories(output);
        if (copyNbt) {
            // Copy the files which the engine does not write itself.
            for (const auto& entry : fs::recursive_directory_iterator(world)) {
                if (work.cancelled()) throw Cancelled();
                const auto relative = entry.path().lexically_relative(world);
                std::vector<std::string> parts;
                for (const auto& part : relative) parts.push_back(pathToUtf8(part));
                const auto has = [&](std::string_view name) { return std::ranges::find(parts, name) != parts.end(); };
                static const std::regex map("idcounts\\.dat|last_id\\.dat|map_.*\\.dat|\\d+\\.dat");
                if (!entry.is_regular_file() || has("region") || has("entities") ||
                    (((has("data") && parts.size() == 2) || (has("maps") && parts.size() == 4)) && std::regex_match(parts.back(), map)) ||
                    (parts.size() == 1 && (parts[0] == "level.dat" || parts[0] == "session.lock"))) continue;
                fs::create_directories((output / relative).parent_path());
                fs::copy_file(entry.path(), output / relative);
            }
        }
    } catch (const Cancelled&) {
        fs::remove_all(output, ignored);
        cancelled();
        release();
        return;
    } catch (const std::exception& e) {
        fail(request, "Failed to prepare the conversion.", e.what());
        release();
        return;
    }
    release();
    sendToEngine(settings, [this, format](Json response) { return finishConversion(std::move(response), format, work_); });
}

void Session::save(const Json& request) {
    const auto url = request["url"].get<std::string>();
    const auto name = url.substr(url.rfind('/') + 1);
    const auto self = shared_from_this();
    host_.chooseSaveFile(name, [self, request, name](std::optional<fs::path> target) {
        if (!target) return self->fail(request, "Saving was cancelled.");
        self->launch([self, request, name, target = *target] {
            const auto source = self->directory_ / pathFromUtf8(name);
            // Replace an existing file only once the copy is complete.
            auto temporary = target;
            temporary += ".part";
            std::error_code ignored;
            try {
                const auto total = fs::file_size(source);
                std::ifstream input(source, std::ios::binary);
                std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
                std::vector<char> buffer(1024 * 1024);
                std::uintmax_t copied = 0;
                double shown = 0;
                while (copied < total) {
                    if (self->work_.cancelled()) throw Cancelled();
                    input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
                    if (input.gcount() == 0 || !output.write(buffer.data(), input.gcount())) throw std::runtime_error("Cannot write the file");
                    copied += static_cast<std::uintmax_t>(input.gcount());
                    const auto percentage = static_cast<double>(copied) / static_cast<double>(total);
                    if (percentage - shown > 0.01) self->progress(request, shown = percentage);
                }
                output.close();
                if (!output) throw std::runtime_error("Cannot write the file");
                fs::rename(temporary, target);
                self->reply(request);
            } catch (const std::exception& e) {
                fs::remove(temporary, ignored);
                self->fail(request, "Failed to save file.", e.what());
            }
        });
    });
}

void Session::cancelTask(const Json& request) {
    {
        std::unique_lock lock(conversionMutex_);
        if (conversion_) {
            conversion_->cancel();
            conversionEnded_.wait(lock, [&] { return conversion_ == nullptr; });
        }
    }
    {
        const std::lock_guard lock(engineMutex_);
        if (!engine_) return reply(request, true);
    }
    sendToEngine({{"type", "kill"}, {"requestId", request["requestId"]}, {"anonymousId", id_}});
}

void Session::startEngine() {
    std::vector<std::string> arguments = host_.engineOptions;
    if (std::ranges::none_of(arguments, [](const auto& option) { return option.starts_with("-Xm"); })) {
        arguments.push_back("-Xmx" + std::to_string(engineMemory()) + "M");
    }
    arguments.push_back("messenger");
    engine_ = std::make_unique<Process>(host_.engine(), arguments, true);
    const auto self = shared_from_this();
    launch([self, engine = engine_.get()] {
        const auto code = engine->run([&](std::string_view line) { self->onEngineLine(line); });
        if (const auto errors = engine->errors(); !errors.empty()) std::cerr << errors << '\n';
        self->close(code);
    });
}

void Session::sendToEngine(const Json& request, Response response) {
    if (!connected_) return;
    const std::lock_guard lock(engineMutex_);
    try {
        if (!engine_) startEngine();
    } catch (const std::exception& e) {
        fail(request, e.what());
        return;
    }
    if (response) responses_[request["requestId"].get<std::string>()] = std::move(response);
    engine_->write(request.dump(-1, ' ', false, Json::error_handler_t::replace));
}

void Session::onEngineLine(std::string_view line) {
    try {
        auto message = Json::parse(line);
        const auto type = message["type"].get<std::string>();
        if (type == "progress" || type == "progress_state") {
            message["continue"] = true;
        } else {
            Response response;
            {
                const std::lock_guard lock(engineMutex_);
                if (auto found = responses_.extract(message["requestId"].get<std::string>())) response = std::move(found.mapped());
            }
            if (type == "response" && response) {
                try {
                    message = response(std::move(message));
                } catch (const Cancelled&) {
                    return;
                }
            }
        }
        sendMessage(message);
    } catch (const std::exception& e) {
        std::cerr << "Failed to process output of the engine: " << e.what() << '\n';
    }
}

} // namespace fast_chunk
