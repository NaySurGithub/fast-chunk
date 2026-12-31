#pragma once

#include <filesystem>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace fast_chunk {

struct Resource {
    int status = 404;
    std::string type = "text/html";
    std::vector<std::uint8_t> body;
};

struct WindowEvents {
    // Runs before the scripts of the page.
    std::string script;
    std::function<void(std::string_view)> message;
    // The page loads app://ui/, static:// and session:// addresses through this function, from any thread.
    std::function<Resource(std::string_view url)> resource;
    // Called once at the end. The process may end right after it.
    std::function<void()> closed;
};

// The window which shows the interface with the web engine of the system. Create and run it on the main thread.
class Window {
public:
    static std::unique_ptr<Window> create(WindowEvents events);
    virtual ~Window() = default;

    // Show the window and handle its events until the application ends, which on macOS also ends the process.
    virtual void run() = 0;
    // Pass a JSON value to the page. May be called from any thread.
    virtual void send(std::string json) = 0;
    // Ask where to save a file. May be called from any thread, and calls back on the main thread.
    virtual void chooseSaveFile(std::string name, std::function<void(std::optional<std::filesystem::path>)> chosen) = 0;
};

void showError(std::string_view message);

} // namespace fast_chunk
