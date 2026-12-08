#include "ChildProcess.hpp"
#include <algorithm>
#include <cstdlib>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <vector>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>
#else
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <fstream>
#include <spawn.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

namespace AgcDriver::Precompile {

#ifdef _WIN32

namespace {

constexpr UINT TerminatedExitCode = 1;

std::wstring Wide(const std::string& text) {
    return std::filesystem::path(std::u8string(text.begin(), text.end())).wstring();
}

void AppendQuoted(std::wstring& line, std::wstring_view argument) {
    if (!line.empty()) {
        line += L' ';
    }
    line += L'"';
    std::size_t backslashes = 0;
    for (const wchar_t character : argument) {
        if (character == L'\\') {
            ++backslashes;
            continue;
        }
        const bool quote = character == L'"';
        line.append(quote ? backslashes * 2 + 1 : backslashes, L'\\');
        line += character;
        backslashes = 0;
    }
    line.append(backslashes * 2, L'\\');
    line += L'"';
}

std::wstring CommandLine(const std::filesystem::path& executable,
                         std::span<const std::string> arguments) {
    std::wstring line;
    AppendQuoted(line, executable.wstring());
    for (const std::string& argument : arguments) {
        AppendQuoted(line, Wide(argument));
    }
    return line;
}

[[noreturn]] void ThrowLastError(const char* action) {
    throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), action);
}

class InheritableFile {
public:
    InheritableFile(const wchar_t* path, DWORD access, DWORD disposition) {
        SECURITY_ATTRIBUTES attributes{sizeof(attributes), nullptr, TRUE};
        handle = CreateFileW(path, access, FILE_SHARE_READ | FILE_SHARE_WRITE, &attributes,
                             disposition, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle == INVALID_HANDLE_VALUE) {
            ThrowLastError("cannot open a stream for a worker process");
        }
    }

    ~InheritableFile() { CloseHandle(handle); }
    InheritableFile(const InheritableFile&) = delete;
    InheritableFile& operator=(const InheritableFile&) = delete;

    [[nodiscard]] HANDLE Get() const { return handle; }

private:
    HANDLE handle = INVALID_HANDLE_VALUE;
};

HANDLE Native(std::intptr_t handle) {
    return reinterpret_cast<HANDLE>(handle);
}

PROCESS_MEMORY_COUNTERS_EX Counters(HANDLE process) {
    PROCESS_MEMORY_COUNTERS_EX counters{};
    if (!GetProcessMemoryInfo(process, reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters),
                              sizeof(counters))) {
        return {};
    }
    return counters;
}

}

std::filesystem::path ExecutablePath() {
    std::wstring path(MAX_PATH, L'\0');
    for (;;) {
        const DWORD length = GetModuleFileNameW(nullptr, path.data(),
                                                static_cast<DWORD>(path.size()));
        if (length == 0) {
            ThrowLastError("cannot find the executable path");
        }
        if (length < path.size()) {
            path.resize(length);
            return path;
        }
        path.resize(path.size() * 2);
    }
}

void SetProcessEnvironment(const std::string& name, const std::string& value) {
    if (_wputenv_s(Wide(name).c_str(), Wide(value).c_str()) != 0) {
        throw std::runtime_error("cannot set " + name);
    }
}

void UnsetProcessEnvironment(const std::string& name) {
    if (_wputenv_s(Wide(name).c_str(), L"") != 0) {
        throw std::runtime_error("cannot unset " + name);
    }
}

std::int64_t RunProcess(const std::filesystem::path& executable,
                        std::span<const std::string> arguments) {
    std::wstring line = CommandLine(executable, arguments);
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(executable.c_str(), line.data(), nullptr, nullptr, TRUE, 0, nullptr,
                        nullptr, &startup, &process)) {
        ThrowLastError("cannot start a translator process");
    }
    CloseHandle(process.hThread);
    DWORD code = 0;
    const bool waited = WaitForSingleObject(process.hProcess, INFINITE) == WAIT_OBJECT_0
                        && GetExitCodeProcess(process.hProcess, &code);
    CloseHandle(process.hProcess);
    if (!waited) {
        ThrowLastError("cannot wait for a translator process");
    }
    return static_cast<std::int64_t>(code);
}

ProcessGroup::ProcessGroup() {
    const HANDLE created = CreateJobObjectW(nullptr, nullptr);
    if (created == nullptr) {
        ThrowLastError("cannot create a job for worker processes");
    }
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!SetInformationJobObject(created, JobObjectExtendedLimitInformation, &limits,
                                 sizeof(limits))) {
        const DWORD error = GetLastError();
        CloseHandle(created);
        SetLastError(error);
        ThrowLastError("cannot configure the job for worker processes");
    }
    job = reinterpret_cast<std::intptr_t>(created);
}

ProcessGroup::~ProcessGroup() {
    CloseHandle(Native(job));
}

std::intptr_t ProcessGroup::NativeHandle() const {
    return job;
}

SpawnedProcess::SpawnedProcess(const std::filesystem::path& executable,
                               std::span<const std::string> arguments,
                               const SpawnOptions& options, const ProcessGroup& group) {
    std::wstring line = CommandLine(executable, arguments);
    const InheritableFile input(L"NUL", GENERIC_READ, OPEN_EXISTING);
    const InheritableFile output(options.output.c_str(), GENERIC_WRITE, CREATE_ALWAYS);
    const InheritableFile errors(options.errors.c_str(), GENERIC_WRITE, CREATE_ALWAYS);
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = input.Get();
    startup.hStdOutput = output.Get();
    startup.hStdError = errors.Get();
    PROCESS_INFORMATION started{};
    const DWORD flags = CREATE_SUSPENDED | DETACHED_PROCESS
                        | (options.lowPriority ? BELOW_NORMAL_PRIORITY_CLASS : DWORD{0});
    if (!CreateProcessW(executable.c_str(), line.data(), nullptr, nullptr, TRUE, flags, nullptr,
                        nullptr, &startup, &started)) {
        ThrowLastError("cannot start a worker process");
    }
    if (!AssignProcessToJobObject(Native(group.NativeHandle()), started.hProcess)
        || ResumeThread(started.hThread) == static_cast<DWORD>(-1)) {
        const DWORD error = GetLastError();
        TerminateProcess(started.hProcess, TerminatedExitCode);
        CloseHandle(started.hThread);
        CloseHandle(started.hProcess);
        SetLastError(error);
        ThrowLastError("cannot contain a worker process");
    }
    CloseHandle(started.hThread);
    process = reinterpret_cast<std::intptr_t>(started.hProcess);
}

SpawnedProcess::~SpawnedProcess() {
    if (!exitCode) {
        Terminate();
    }
    CloseHandle(Native(process));
}

std::optional<std::int64_t> SpawnedProcess::ExitCode() {
    DWORD code = 0;
    if (!exitCode && WaitForSingleObject(Native(process), 0) == WAIT_OBJECT_0
        && GetExitCodeProcess(Native(process), &code)) {
        exitCode = static_cast<std::int64_t>(code);
    }
    return exitCode;
}

void SpawnedProcess::Terminate() {
    TerminateProcess(Native(process), TerminatedExitCode);
}

std::uint64_t SpawnedProcess::PrivateBytes() const {
    return Counters(Native(process)).PrivateUsage;
}

std::uint64_t SpawnedProcess::PeakPrivateBytes() const {
    return Counters(Native(process)).PeakPagefileUsage;
}

std::uint64_t PrivateMemoryBytes() {
    const auto counters = Counters(GetCurrentProcess());
    if (counters.PrivateUsage == 0) {
        throw std::runtime_error("cannot read the process memory");
    }
    return counters.PrivateUsage;
}

std::uint64_t PeakPrivateMemoryBytes() {
    const auto counters = Counters(GetCurrentProcess());
    if (counters.PeakPagefileUsage == 0) {
        throw std::runtime_error("cannot read the peak process memory");
    }
    return counters.PeakPagefileUsage;
}

std::uint64_t AvailableMemoryBytes() {
    MEMORYSTATUSEX status{};
    status.dwLength = sizeof(status);
    if (!GlobalMemoryStatusEx(&status)) {
        ThrowLastError("cannot read the available memory");
    }
    return std::min<std::uint64_t>(status.ullAvailPhys, status.ullAvailPageFile);
}

#else

namespace {

constexpr int LowPriorityNice = 5;

std::vector<char*> ArgumentPointers(std::vector<std::string>& owned) {
    std::vector<char*> argv;
    for (std::string& argument : owned) {
        argv.push_back(argument.data());
    }
    argv.push_back(nullptr);
    return argv;
}

std::uint64_t KibibyteField(const std::string& file, std::string_view name) {
    std::ifstream input(file);
    for (std::string key; input >> key;) {
        if (key == name) {
            std::uint64_t kibibytes = 0;
            input >> kibibytes;
            return kibibytes * 1024u;
        }
    }
    return 0;
}

class FileActions {
public:
    FileActions() { posix_spawn_file_actions_init(&actions); }
    ~FileActions() { posix_spawn_file_actions_destroy(&actions); }
    FileActions(const FileActions&) = delete;
    FileActions& operator=(const FileActions&) = delete;

    void Open(int descriptor, const char* path, int flags) {
        posix_spawn_file_actions_addopen(&actions, descriptor, path, flags, 0644);
    }

    [[nodiscard]] const posix_spawn_file_actions_t* Get() const { return &actions; }

private:
    posix_spawn_file_actions_t actions;
};

}

std::filesystem::path ExecutablePath() {
    return std::filesystem::read_symlink("/proc/self/exe");
}

void SetProcessEnvironment(const std::string& name, const std::string& value) {
    if (setenv(name.c_str(), value.c_str(), 1) != 0) {
        throw std::runtime_error("cannot set " + name);
    }
}

void UnsetProcessEnvironment(const std::string& name) {
    if (unsetenv(name.c_str()) != 0) {
        throw std::runtime_error("cannot unset " + name);
    }
}

std::int64_t RunProcess(const std::filesystem::path& executable,
                        std::span<const std::string> arguments) {
    std::vector<std::string> owned{executable.string()};
    owned.insert(owned.end(), arguments.begin(), arguments.end());
    std::vector<char*> argv = ArgumentPointers(owned);
    pid_t child = 0;
    const int started = posix_spawn(&child, executable.c_str(), nullptr, nullptr, argv.data(),
                                    environ);
    if (started != 0) {
        throw std::system_error(started, std::generic_category(),
                                "cannot start a translator process");
    }
    int status = 0;
    while (waitpid(child, &status, 0) < 0) {
        if (errno != EINTR) {
            throw std::system_error(errno, std::generic_category(),
                                    "cannot wait for a translator process");
        }
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}

ProcessGroup::ProcessGroup() = default;

ProcessGroup::~ProcessGroup() = default;

std::intptr_t ProcessGroup::NativeHandle() const {
    return job;
}

SpawnedProcess::SpawnedProcess(const std::filesystem::path& executable,
                               std::span<const std::string> arguments,
                               const SpawnOptions& options, const ProcessGroup&) {
    std::vector<std::string> owned{executable.string()};
    owned.insert(owned.end(), arguments.begin(), arguments.end());
    std::vector<char*> argv = ArgumentPointers(owned);
    FileActions actions;
    actions.Open(STDIN_FILENO, "/dev/null", O_RDONLY);
    actions.Open(STDOUT_FILENO, options.output.c_str(), O_WRONLY | O_CREAT | O_TRUNC);
    actions.Open(STDERR_FILENO, options.errors.c_str(), O_WRONLY | O_CREAT | O_TRUNC);
    pid_t child = 0;
    const int started = posix_spawn(&child, executable.c_str(), actions.Get(), nullptr,
                                    argv.data(), environ);
    if (started != 0) {
        throw std::system_error(started, std::generic_category(),
                                "cannot start a worker process");
    }
    process = child;
    if (options.lowPriority) {
        setpriority(PRIO_PROCESS, static_cast<id_t>(child), LowPriorityNice);
    }
}

SpawnedProcess::~SpawnedProcess() {
    if (!ExitCode()) {
        Terminate();
        ExitCode();
    }
}

std::optional<std::int64_t> SpawnedProcess::ExitCode() {
    int status = 0;
    if (!exitCode && waitpid(static_cast<pid_t>(process), &status, WNOHANG) > 0) {
        exitCode = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    }
    return exitCode;
}

void SpawnedProcess::Terminate() {
    if (!exitCode) {
        kill(static_cast<pid_t>(process), SIGKILL);
    }
}

std::uint64_t SpawnedProcess::PrivateBytes() const {
    return KibibyteField("/proc/" + std::to_string(process) + "/status", "VmRSS:");
}

std::uint64_t SpawnedProcess::PeakPrivateBytes() const {
    return KibibyteField("/proc/" + std::to_string(process) + "/status", "VmHWM:");
}

std::uint64_t PrivateMemoryBytes() {
    std::ifstream statm("/proc/self/statm");
    std::uint64_t size = 0;
    std::uint64_t resident = 0;
    if (!(statm >> size >> resident)) {
        throw std::runtime_error("cannot read the process memory");
    }
    return resident * static_cast<std::uint64_t>(sysconf(_SC_PAGESIZE));
}

std::uint64_t PeakPrivateMemoryBytes() {
    rusage usage{};
    if (getrusage(RUSAGE_SELF, &usage) != 0) {
        throw std::runtime_error("cannot read the peak process memory");
    }
    return static_cast<std::uint64_t>(usage.ru_maxrss) * 1024u;
}

std::uint64_t AvailableMemoryBytes() {
    const std::uint64_t available = KibibyteField("/proc/meminfo", "MemAvailable:");
    if (available == 0) {
        throw std::runtime_error("cannot read the available memory");
    }
    return available;
}

#endif

}
