#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_TOOLS_PRECOMPILE_CHILDPROCESS_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_TOOLS_PRECOMPILE_CHILDPROCESS_HPP

#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>

namespace AgcDriver::Precompile {

struct SpawnOptions {
    std::filesystem::path output;
    std::filesystem::path errors;
    bool lowPriority = false;
};

class ProcessGroup {
public:
    ProcessGroup();
    ~ProcessGroup();
    ProcessGroup(const ProcessGroup&) = delete;
    ProcessGroup& operator=(const ProcessGroup&) = delete;

    [[nodiscard]] std::intptr_t NativeHandle() const;

private:
    std::intptr_t job = 0;
};

class SpawnedProcess {
public:
    SpawnedProcess(const std::filesystem::path& executable,
                   std::span<const std::string> arguments, const SpawnOptions& options,
                   const ProcessGroup& group);
    ~SpawnedProcess();
    SpawnedProcess(const SpawnedProcess&) = delete;
    SpawnedProcess& operator=(const SpawnedProcess&) = delete;

    [[nodiscard]] std::optional<std::int64_t> ExitCode();
    void Terminate();
    [[nodiscard]] std::uint64_t PrivateBytes() const;
    [[nodiscard]] std::uint64_t PeakPrivateBytes() const;

private:
    std::intptr_t process = 0;
    std::optional<std::int64_t> exitCode;
};

std::filesystem::path ExecutablePath();
void SetProcessEnvironment(const std::string& name, const std::string& value);
void UnsetProcessEnvironment(const std::string& name);
std::int64_t RunProcess(const std::filesystem::path& executable,
                        std::span<const std::string> arguments);
std::uint64_t PrivateMemoryBytes();
std::uint64_t PeakPrivateMemoryBytes();
std::uint64_t AvailableMemoryBytes();

}

#endif
