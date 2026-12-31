#include "desktop.h"

#include "bundle.h"
#include "session.h"
#include "updater.h"
#include "window.h"

#include <algorithm>
#include <array>
#include <fstream>
#include <iostream>
#include <optional>
#include <random>
#include <sstream>
#include <thread>

#ifndef _WIN32
#include <csignal>
#include <sys/utsname.h>
#endif

namespace fast_chunk {
namespace {

namespace fs = std::filesystem;
using Json = nlohmann::ordered_json;

constexpr std::string_view bridge =
#include "desktop_bridge.inc"
;

#ifdef _WIN32
constexpr std::string_view engineName = "chunker-engine.exe";
#else
constexpr std::string_view engineName = "chunker-engine";
#endif

std::string contentType(std::string_view name) {
    constexpr std::array<std::pair<std::string_view, std::string_view>, 11> types{{
        {".html", "text/html"}, {".js", "text/javascript"}, {".css", "text/css"}, {".json", "text/json"},
        {".png", "image/png"}, {".svg", "image/svg+xml"}, {".woff2", "font/woff2"}, {".woff", "font/woff"},
        {".ttf", "font/ttf"}, {".mcworld", "application/octet-stream"}, {".zip", "application/zip"}}};
    const auto found = std::ranges::find_if(types, [&](const auto& type) { return name.ends_with(type.first); });
    return found == types.end() ? "application/octet-stream" : std::string(found->second);
}

std::string decodeUrl(std::string_view url) {
    std::string text;
    for (std::size_t i = 0; i < url.size(); ++i) {
        const auto digit = [&](std::size_t at) -> int {
            const auto ch = at < url.size() ? url[at] : ' ';
            return ch >= '0' && ch <= '9' ? ch - '0' : ch >= 'a' && ch <= 'f' ? ch - 'a' + 10 : ch >= 'A' && ch <= 'F' ? ch - 'A' + 10 : -1;
        };
        if (url[i] == '%' && digit(i + 1) >= 0 && digit(i + 2) >= 0) {
            text += static_cast<char>(digit(i + 1) * 16 + digit(i + 2));
            i += 2;
        } else {
            text += url[i];
        }
    }
    return text;
}

std::string platformName() {
#ifdef _WIN32
    return "win32-x64";
#else
    utsname system{};
    uname(&system);
    std::string name(system.sysname);
    std::ranges::transform(name, name.begin(), [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    return name + "-" + system.machine + "-" + system.release;
#endif
}

fs::path cacheDirectory() {
#ifdef _WIN32
    const auto* base = _wgetenv(L"LOCALAPPDATA");
    return (base ? fs::path(base) : fs::temp_directory_path()) / "Fast-chunk";
#else
    if (const auto* base = std::getenv("XDG_CACHE_HOME"); base && *base) return fs::path(base) / "fast-chunk";
    const auto* home = std::getenv("HOME");
    return (home ? fs::path(home) / ".cache" : fs::temp_directory_path()) / "fast-chunk";
#endif
}

// Stands in for the window in tests: messages of the page arrive on the standard input, one per line.
class ConsoleWindow final : public Window {
public:
    explicit ConsoleWindow(WindowEvents events) : events_(std::move(events)) {}

    void run() override {
        for (std::string line; std::getline(std::cin, line);) {
            const auto message = Json::parse(line);
            const auto type = message["type"].get<std::string>();
            if (type == "load") {
                const auto resource = events_.resource(message["url"].get<std::string>());
                send(Json{{"type", "loaded"}, {"status", resource.status}, {"mime", resource.type}, {"size", resource.body.size()}}.dump());
            } else if (type == "saveTo") {
                target_ = message["path"].is_null() ? std::nullopt : std::optional(pathFromUtf8(message["path"].get<std::string>()));
            } else {
                events_.message(line);
            }
        }
        events_.closed();
    }

    void send(std::string json) override {
        const std::lock_guard lock(mutex_);
        std::cout << json << '\n' << std::flush;
    }

    void chooseSaveFile(std::string, std::function<void(std::optional<fs::path>)> chosen) override { chosen(target_); }

private:
    WindowEvents events_;
    std::mutex mutex_;
    std::optional<fs::path> target_;
};

class Application {
public:
    Application(int argc, fs::path::value_type** argv, bool headless) : program_(executablePath()), bundle_(program_) {
        host_.converter = program_;
        const auto tables = bundle_.locate("conversion-tables.bin");
        host_.tables = tables ? tables->file : program_.parent_path() / "conversion-tables.bin";
        host_.engine = [this] { return engine(); };
        host_.send = [this](const std::string& session, const Json& event) {
            window_->send(Json{{"session", session}, {"event", event}}.dump(-1, ' ', false, Json::error_handler_t::replace));
        };
        host_.chooseSaveFile = [this](std::string name, auto chosen) { window_->chooseSaveFile(std::move(name), std::move(chosen)); };
        updateSource_ = headless ? "" : "https://github.com/NaySurGithub/fast-chunk/releases";
        for (int i = 1; i < argc; ++i) {
            // Tests offer their own releases.
            if (headless && i + 1 < argc && pathToUtf8(argv[i]) == "--updates") updateSource_ = pathToUtf8(argv[++i]);
            else addEngineOptions(pathToUtf8(argv[i]));
        }
        WindowEvents events{script(), [this](std::string_view text) { onMessage(text); }, [this](std::string_view url) { return load(url); },
                            [this] { finish(); }};
        if (headless) window_ = std::make_unique<ConsoleWindow>(std::move(events));
        else window_ = Window::create(std::move(events));
    }

    int run() {
        const auto data = cacheDirectory();
        std::error_code error;
        fs::create_directories(data, error);
        updater_.emplace(program_, FAST_CHUNK_VERSION, data, updateSource_);
        if (!updateSource_.empty()) updater_->start();
        window_->run();
        return 0;
    }

private:
    // The window is closed.
    void finish() {
        std::map<std::string, std::shared_ptr<Session>> sessions;
        {
            const std::lock_guard lock(mutex_);
            sessions = std::move(sessions_);
        }
        for (const auto& [id, session] : sessions) session->close(1);
        for (const auto& [id, session] : sessions) session->finish();
        for (auto& cleaner : cleaners_) cleaner.join();
        cleaners_.clear();
        updater_->install();
        updater_.reset();
    }

    void addEngineOptions(std::string argument) {
        constexpr std::string_view additional = "--java-options";
        if (argument.starts_with(additional)) argument.erase(0, additional.size() + (argument.size() > additional.size() ? 1 : 0));
        std::istringstream options(argument);
        for (std::string option; options >> option;) {
            if (option.starts_with("-Xm") || option.starts_with("-D")) host_.engineOptions.push_back(option);
        }
    }

    std::string script() const {
        std::string source(bridge);
        const Json info{{"version", FAST_CHUNK_VERSION}, {"gitVersion", FAST_CHUNK_COMMIT}, {"platform", platformName()}};
#ifdef __linux__
        const Json picksFolders = true;
#else
        const Json picksFolders = false;
#endif
        for (const auto& [placeholder, value] : {std::pair<std::string_view, const Json&>{"FAST_CHUNK_VERSION_INFO", info},
                                                 {"FAST_CHUNK_PICKS_FOLDERS", picksFolders}}) {
            source.replace(source.find(placeholder), placeholder.size(), value.dump());
        }
        return source;
    }

    void onMessage(std::string_view text) {
        const auto message = Json::parse(text, nullptr, false);
        if (!message.is_object() || !message.contains("session")) return;
        const auto id = message["session"].get<std::string>();
        try {
            if (message.value("type", "") == "connect") {
                // The page starts again after a reload, its earlier session ends by itself.
                removeClosedSessions();
                auto session = std::make_shared<Session>(id, host_);
                {
                    const std::lock_guard lock(mutex_);
                    sessions_[id] = session;
                }
                host_.send(id, {{"type", "open"}});
                return;
            }
            std::shared_ptr<Session> session = find(id);
            if (!session) return;
            session->receive(message["event"]);
            if (message["event"].value("type", "") == "close") {
                // Removing a large world takes time, during which the window stays usable.
                const std::lock_guard lock(mutex_);
                sessions_.erase(id);
                cleaners_.emplace_back([session = std::move(session)] { session->finish(); });
            }
        } catch (const std::exception& error) {
            std::cerr << "Failed to process a message: " << error.what() << '\n';
            if (message.value("type", "") == "connect") host_.send(id, {{"type", "close"}, {"code", -100}});
        }
    }

    void removeClosedSessions() {
        const std::lock_guard lock(mutex_);
        for (const auto& [id, session] : sessions_) {
            session->close(1000);
            cleaners_.emplace_back([session = session] { session->finish(); });
        }
        sessions_.clear();
    }

    std::shared_ptr<Session> find(const std::string& id) {
        const std::lock_guard lock(mutex_);
        const auto found = sessions_.find(id);
        return found == sessions_.end() ? nullptr : found->second;
    }

    Resource load(std::string_view url) {
        url = url.substr(0, url.find_first_of("?#"));
        const auto split = url.find("://");
        if (split == url.npos) return {};
        const auto scheme = url.substr(0, split);
        const auto address = decodeUrl(url.substr(split + 3));
        const auto slash = address.find('/');
        const auto domain = address.substr(0, slash);
        const auto path = slash == address.npos ? std::string() : address.substr(slash + 1);
        try {
            if (scheme == "app") return page(path.empty() ? "index.html" : path);
            if (scheme == "static" && domain == "blocks") {
                // Turn FORMAT_VERSION into format/version.json.
                const auto separator = path.find('_');
                if (separator == path.npos) return {};
                auto format = path.substr(0, separator);
                std::ranges::transform(format, format.begin(), [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
                return page("data/" + format + "/" + path.substr(separator + 1) + ".json");
            }
            if (scheme == "session") return sessionFile(domain, path);
        } catch (const std::exception& error) {
            std::cerr << "Failed to load " << url << ": " << error.what() << '\n';
        }
        return {};
    }

    Resource page(const std::string& name) const {
        auto body = bundle_.read("ui/" + name);
        if (!body) return {};
        if (name == "index.html") {
            // The preview images and block lists have their own addresses.
            std::string html(body->begin(), body->end());
            for (const std::string_view rule : {"default-src 'self'", "img-src 'self'"}) {
                if (const auto position = html.find(rule); position != html.npos) html.insert(position + rule.size(), " session: static:");
            }
            body->assign(html.begin(), html.end());
        }
        return {200, contentType(name), std::move(*body)};
    }

    Resource sessionFile(const std::string& id, const std::string& name) {
        const auto session = find(id);
        if (!session) return {401, "text/html", {}};
        const auto relative = pathFromUtf8(name).lexically_normal();
        if (relative.is_absolute() || relative.has_root_name() || relative.empty() || *relative.begin() == "..") return {400, "text/html", {}};
        std::ifstream file(session->directory() / relative, std::ios::binary);
        std::error_code error;
        if (!file || !fs::is_regular_file(session->directory() / relative, error)) return {};
        return {200, contentType(name), {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()}};
    }

    // Programs can only start from their own file, so the engine is unpacked once for each version.
    fs::path engine() {
        const auto location = bundle_.locate(engineName);
        if (!location) throw std::runtime_error("The conversion engine is missing");
        if (location->file != program_) return location->file;
        const auto directory = cacheDirectory() / "engine";
        const auto target = directory / (FAST_CHUNK_VERSION "-" FAST_CHUNK_COMMIT "-" + std::string(engineName));
        std::error_code error;
        if (fs::file_size(target, error) == location->size && !error) return target;
        const auto bytes = bundle_.read(engineName);
        fs::create_directories(directory);
        // Only one version is needed. A running one stays until the next time.
        for (const auto& entry : fs::directory_iterator(directory)) fs::remove(entry.path(), error);
        auto temporary = target;
        temporary += "." + std::to_string(std::random_device{}());
        std::ofstream file(temporary, std::ios::binary | std::ios::trunc);
        file.write(reinterpret_cast<const char*>(bytes->data()), static_cast<std::streamsize>(bytes->size()));
        file.close();
        if (!file) throw std::runtime_error("Cannot unpack the conversion engine");
        fs::permissions(temporary, fs::perms::owner_all);
        fs::rename(temporary, target);
        return target;
    }

    fs::path program_;
    Bundle bundle_;
    SessionHost host_;
    std::unique_ptr<Window> window_;
    std::string updateSource_;
    std::optional<Updater> updater_;
    std::mutex mutex_;
    std::map<std::string, std::shared_ptr<Session>> sessions_;
    // Wait for these before the application ends.
    std::vector<std::thread> cleaners_;
};

} // namespace

bool isHeadless(int argc, fs::path::value_type** argv) {
    return argc > 1 && pathToUtf8(argv[1]) == "headless";
}

bool isDesktopLaunch(int argc, fs::path::value_type** argv) {
    if (isHeadless(argc, argv)) return true;
    for (int i = 1; i < argc; ++i) {
        const auto argument = pathToUtf8(argv[i]);
        // macOS may add its own options, such as -psn_0_1234.
        if (!argument.starts_with("-Xm") && !argument.starts_with("--java-options") && !argument.starts_with("-psn") &&
            !argument.starts_with("-NS") && !argument.starts_with("-Apple") && !(i > 1 && pathToUtf8(argv[i - 1]) == "--java-options")) return false;
    }
    return true;
}

int runDesktop(int argc, fs::path::value_type** argv) {
    const bool headless = isHeadless(argc, argv);
#ifndef _WIN32
    // The engine may end while it is being written to.
    std::signal(SIGPIPE, SIG_IGN);
#endif
    try {
        return Application(argc, argv, headless).run();
    } catch (const std::exception& error) {
        if (headless) std::cerr << error.what() << '\n';
        else showError(error.what());
        return 1;
    }
}

} // namespace fast_chunk
