#pragma once

#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace fast_chunk {

// A child program with UTF-8 text on its standard streams.
class Process {
public:
    Process(const std::filesystem::path& program, const std::vector<std::string>& arguments, bool writable);
    ~Process();
    Process(const Process&) = delete;
    Process& operator=(const Process&) = delete;

    // Write one line to the program.
    void write(std::string_view line);
    // Call for every line the program prints, until it closes its output. Returns the exit code.
    int run(const std::function<void(std::string_view)>& line);
    // What the program wrote to its error stream. Only valid after run().
    std::string errors() const;
    // May be called from any thread.
    void kill();

private:
    struct State;
    std::unique_ptr<State> state_;
};

} // namespace fast_chunk
