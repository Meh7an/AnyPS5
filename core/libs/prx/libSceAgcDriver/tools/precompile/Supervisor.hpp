#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_TOOLS_PRECOMPILE_SUPERVISOR_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_TOOLS_PRECOMPILE_SUPERVISOR_HPP

#include "ChildProcess.hpp"
#include "CompilePlan.hpp"
#include "prx/libSceAgcDriver/Precompile/include/Store.hpp"
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <iosfwd>
#include <string>
#include <vector>

namespace AgcDriver::Precompile {

struct BatchFiles {
    std::filesystem::path slice;
    std::filesystem::path heartbeat;
    std::filesystem::path output;
    std::filesystem::path errors;
};

struct SupervisorOptions {
    std::filesystem::path store;
    std::filesystem::path work;
    std::filesystem::path executable;
    std::function<std::vector<std::string>(const BatchFiles&)> arguments;
    std::function<std::uint64_t()> availableMemory = AvailableMemoryBytes;
    std::uint32_t workers = 8;
    std::uint64_t reserveBytes = 8ull << 30u;
    std::chrono::milliseconds pipelineTimeout = std::chrono::minutes(30);
    std::chrono::milliseconds silenceTimeout = std::chrono::minutes(2);
    std::chrono::milliseconds exitTimeout = std::chrono::minutes(1);
    std::chrono::milliseconds setupPause = std::chrono::seconds(30);
    std::chrono::milliseconds batchWork = std::chrono::minutes(1);
    std::chrono::milliseconds pollPause{100};
    std::chrono::milliseconds progressPause = std::chrono::minutes(1);
    std::size_t batchModules = 64;
    std::uint64_t soloPeakBytes = 2ull << 30u;
    bool lowPriority = true;
    bool retryBanned = false;
};

struct SupervisorReport {
    std::size_t modules = 0;
    std::size_t alreadyStored = 0;
    std::size_t written = 0;
    std::size_t skipped = 0;
    std::size_t banned = 0;
    std::size_t unfinished = 0;
    std::size_t strikes = 0;
    std::size_t workersStarted = 0;
    std::size_t mostWorkers = 0;
    std::uint64_t largestWorkerBytes = 0;
    std::uint64_t largestPoolBytes = 0;
    std::uint64_t leastAvailableBytes = 0;
    std::chrono::milliseconds elapsed{};
};

std::filesystem::path CompileStatePath(const std::filesystem::path& work);
SupervisorReport CompileModules(std::vector<CompileJob> jobs, const DeviceStamps& device,
                                const SupervisorOptions& options, std::ostream& log);

}

#endif
