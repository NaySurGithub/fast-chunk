#include "process.h"

#include <array>
#include <atomic>
#include <mutex>
#include <stdexcept>
#include <thread>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

namespace fast_chunk {
namespace {

constexpr std::size_t maxErrorBytes = 256 * 1024;

#ifdef _WIN32
using Stream = HANDLE;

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

std::size_t readSome(Stream stream, char* output, std::size_t size) {
    DWORD count = 0;
    return ReadFile(stream, output, static_cast<DWORD>(size), &count, nullptr) ? count : 0;
}

bool writeSome(Stream stream, std::string_view& text) {
    DWORD count = 0;
    if (!WriteFile(stream, text.data(), static_cast<DWORD>(text.size()), &count, nullptr)) return false;
    text.remove_prefix(count);
    return true;
}

void closeStream(Stream& stream) {
    if (stream) CloseHandle(stream);
    stream = nullptr;
}
#else
using Stream = int;

std::size_t readSome(Stream stream, char* output, std::size_t size) {
    for (;;) {
        const auto count = ::read(stream, output, size);
        if (count >= 0) return static_cast<std::size_t>(count);
        if (errno != EINTR) return 0;
    }
}

bool writeSome(Stream stream, std::string_view& text) {
    const auto count = ::write(stream, text.data(), text.size());
    if (count < 0) return errno == EINTR;
    text.remove_prefix(static_cast<std::size_t>(count));
    return true;
}

void closeStream(Stream& stream) {
    if (stream) ::close(stream);
    stream = 0;
}
#endif

} // namespace

struct Process::State {
    Stream input{}, output{}, error{};
    std::mutex writing, ending;
    std::string errors;
    std::thread errorReader;
    bool finished = false;
#ifdef _WIN32
    HANDLE process{};
#else
    pid_t process = 0;
#endif

    int wait() {
#ifdef _WIN32
        WaitForSingleObject(process, INFINITE);
        const std::lock_guard lock(ending);
        DWORD code = 1;
        GetExitCodeProcess(process, &code);
        finished = true;
        return static_cast<int>(code);
#else
        // Keep the number reserved until no other thread can signal it.
        siginfo_t info{};
        while (waitid(P_PID, static_cast<id_t>(process), &info, WEXITED | WNOWAIT) < 0 && errno == EINTR) {}
        const std::lock_guard lock(ending);
        int status = 0;
        while (waitpid(process, &status, 0) < 0 && errno == EINTR) {}
        finished = true;
        return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
#endif
    }
};

Process::Process(const std::filesystem::path& program, const std::vector<std::string>& arguments, bool writable)
    : state_(std::make_unique<State>()) {
#ifdef _WIN32
    const auto wide = [](const std::string& text) {
        return std::filesystem::path(std::u8string(text.begin(), text.end())).wstring();
    };
    auto command = quoteArgument(program.native());
    for (const auto& argument : arguments) command += L' ' + quoteArgument(wide(argument));
    SECURITY_ATTRIBUTES inheritable{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
    HANDLE childInput{}, childOutput{}, childError{};
    const bool piped = CreatePipe(&childInput, &state_->input, &inheritable, 0) &&
        CreatePipe(&state_->output, &childOutput, &inheritable, 0) && CreatePipe(&state_->error, &childError, &inheritable, 0);
    for (const auto handle : {state_->input, state_->output, state_->error}) SetHandleInformation(handle, HANDLE_FLAG_INHERIT, 0);

    // Only hand over these three streams, since other threads may start programs at the same time.
    std::array<HANDLE, 3> handles{childInput, childOutput, childError};
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
    std::vector<std::byte> storage(size);
    STARTUPINFOEXW startup{};
    startup.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
    startup.StartupInfo.cb = sizeof(startup);
    startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    startup.StartupInfo.hStdInput = childInput;
    startup.StartupInfo.hStdOutput = childOutput;
    startup.StartupInfo.hStdError = childError;
    PROCESS_INFORMATION process{};
    const bool started = piped && InitializeProcThreadAttributeList(startup.lpAttributeList, 1, 0, &size) &&
        UpdateProcThreadAttribute(startup.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, handles.data(),
                                  sizeof(handles), nullptr, nullptr) &&
        CreateProcessW(program.c_str(), command.data(), nullptr, nullptr, TRUE,
                       CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT, nullptr, nullptr, &startup.StartupInfo, &process);
    DeleteProcThreadAttributeList(startup.lpAttributeList);
    for (const auto handle : handles) if (handle) CloseHandle(handle);
    if (!started) {
        for (auto* stream : {&state_->input, &state_->output, &state_->error}) closeStream(*stream);
        throw std::runtime_error("Cannot start " + program.filename().string());
    }
    CloseHandle(process.hThread);
    state_->process = process.hProcess;
#else
    std::array<int, 2> input{}, output{}, error{};
    if (pipe(input.data()) != 0 || pipe(output.data()) != 0 || pipe(error.data()) != 0) {
        throw std::runtime_error("Cannot create pipes for a program");
    }
    for (const auto descriptor : {input[1], output[0], error[0]}) fcntl(descriptor, F_SETFD, FD_CLOEXEC);
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, input[0], 0);
    posix_spawn_file_actions_adddup2(&actions, output[1], 1);
    posix_spawn_file_actions_adddup2(&actions, error[1], 2);
    for (const auto descriptor : {input[0], output[1], error[1]}) posix_spawn_file_actions_addclose(&actions, descriptor);
    auto name = program.string();
    auto copies = arguments;
    std::vector<char*> values{name.data()};
    for (auto& argument : copies) values.push_back(argument.data());
    values.push_back(nullptr);
    const auto result = posix_spawn(&state_->process, name.c_str(), &actions, nullptr, values.data(), environ);
    posix_spawn_file_actions_destroy(&actions);
    for (const auto descriptor : {input[0], output[1], error[1]}) ::close(descriptor);
    state_->input = input[1];
    state_->output = output[0];
    state_->error = error[0];
    if (result != 0) {
        for (auto* stream : {&state_->input, &state_->output, &state_->error}) closeStream(*stream);
        throw std::runtime_error("Cannot start " + program.filename().string());
    }
#endif
    if (!writable) closeStream(state_->input);
    state_->errorReader = std::thread([state = state_.get()] {
        std::array<char, 4096> buffer;
        while (const auto count = readSome(state->error, buffer.data(), buffer.size())) {
            if (state->errors.size() < maxErrorBytes) state->errors.append(buffer.data(), count);
        }
    });
}

Process::~Process() {
    kill();
    if (!state_->finished) state_->wait();
    if (state_->errorReader.joinable()) state_->errorReader.join();
    for (auto* stream : {&state_->input, &state_->output, &state_->error}) closeStream(*stream);
#ifdef _WIN32
    CloseHandle(state_->process);
#endif
}

void Process::write(std::string_view line) {
    const std::lock_guard lock(state_->writing);
    if (!state_->input) return;
    std::string text(line);
    text += '\n';
    for (std::string_view remaining = text; !remaining.empty();) {
        if (!writeSome(state_->input, remaining)) return;
    }
}

int Process::run(const std::function<void(std::string_view)>& line) {
    std::array<char, 64 * 1024> buffer;
    std::string pending;
    while (const auto count = readSome(state_->output, buffer.data(), buffer.size())) {
        pending.append(buffer.data(), count);
        std::size_t start = 0;
        for (auto end = pending.find('\n'); end != pending.npos; end = pending.find('\n', start)) {
            auto text = std::string_view(pending).substr(start, end - start);
            if (text.ends_with('\r')) text.remove_suffix(1);
            if (line && !text.empty()) line(text);
            start = end + 1;
        }
        pending.erase(0, start);
    }
    if (line && !pending.empty()) line(pending);
    const auto code = state_->wait();
    if (state_->errorReader.joinable()) state_->errorReader.join();
    return code;
}

std::string Process::errors() const {
    auto text = state_->errors;
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == ' ')) text.pop_back();
    return text;
}

void Process::kill() {
    const std::lock_guard lock(state_->ending);
    if (state_->finished) return;
#ifdef _WIN32
    TerminateProcess(state_->process, 1);
#else
    ::kill(state_->process, SIGKILL);
#endif
}

} // namespace fast_chunk
