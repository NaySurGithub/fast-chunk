#pragma once

#include "bundle.h"
#include "process.h"

#include <nlohmann/json.hpp>

#include <atomic>
#include <condition_variable>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>

namespace fast_chunk {

// Runs the converter as separate programs, which cancelling stops at once.
class Work {
public:
    explicit Work(Work* parent = nullptr) : parent_(parent) {}

    // Returns the exit code, or throws the error of the program.
    int run(const std::filesystem::path& program, const std::vector<std::string>& arguments,
            const std::function<void(std::string_view)>& line = {});
    void cancel();
    bool cancelled() const { return cancelled_ || (parent_ && parent_->cancelled()); }

private:
    void add(Process& process);
    void remove(Process& process);

    Work* parent_;
    std::atomic<bool> cancelled_ = false;
    std::mutex mutex_;
    std::set<Process*> processes_;
};

struct SessionHost {
    // Pass an event to the page.
    std::function<void(const std::string& session, const nlohmann::ordered_json& event)> send;
    std::function<void(std::string name, std::function<void(std::optional<std::filesystem::path>)> chosen)> chooseSaveFile;
    // The program with the Chunker engine, which is unpacked on first use.
    std::function<std::filesystem::path()> engine;
    // The program which runs converter commands, and the file with the conversion tables.
    std::filesystem::path converter;
    std::filesystem::path tables;
    // Overrides the memory limit and properties of the engine.
    std::vector<std::string> engineOptions;
};

// One connection of the interface, with its own temporary copy of a world.
class Session : public std::enable_shared_from_this<Session> {
public:
    Session(std::string id, const SessionHost& host);
    ~Session();

    void receive(const nlohmann::ordered_json& event);
    void close(int code);
    // Wait for all work to stop, then remove the temporary files. Call after close(), outside of the session's threads.
    void finish();
    const std::filesystem::path& directory() const { return directory_; }

private:
    using Json = nlohmann::ordered_json;
    using Response = std::function<Json(Json)>;
    struct Schematic {
        int height;
    };

    void launch(std::function<void()> job);
    void send(const Json& event);
    void sendMessage(const Json& message);
    void reply(const Json& request, Json output = nullptr);
    void fail(const Json& request, std::string_view error, std::string_view details = {});
    void progress(const Json& request, double percentage);
    void state(const Json& request, double percentage, std::string_view name = {});

    void onMessage(const Json& message);
    void selectWorld(const Json& request);
    bool importWorld(const Json& request, const std::filesystem::path& input, const std::filesystem::path& world);
    void generateSettings(const Json& request);
    void generatePreview(const Json& request);
    void convert(const Json& request);
    void save(const Json& request);
    void cancelTask(const Json& request);

    std::optional<Json> convertNative(const Json& request, Work& work);
    Json finishConversion(Json response, const std::string& format, Work& work);
    bool runNativeStep(const Json& request, const std::string& command, const std::filesystem::path& output,
                       const Response& finish);
    void sendToEngine(const Json& request, Response response = {});
    void startEngine();
    void onEngineLine(std::string_view line);

    std::string id_;
    SessionHost host_;
    std::filesystem::path directory_;
    std::atomic<bool> connected_ = true;
    Work work_;

    std::mutex jobsMutex_;
    std::vector<std::thread> jobs_;

    std::mutex engineMutex_;
    std::unique_ptr<Process> engine_;
    std::map<std::string, Response> responses_;

    std::mutex settingsMutex_;
    Json worldSettings_, pruning_, dimensionMappings_, blockMappings_, biomeMappings_, customDimensions_;
    std::string outputName_ = "output";
    std::optional<Schematic> schematic_;
    bool javaInput_ = false;

    std::mutex conversionMutex_;
    std::condition_variable conversionEnded_;
    Work* conversion_ = nullptr;
};

std::filesystem::path pathFromUtf8(std::string_view text);
std::string pathToUtf8(const std::filesystem::path& path);

} // namespace fast_chunk
