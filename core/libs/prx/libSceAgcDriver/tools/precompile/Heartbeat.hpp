#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_TOOLS_PRECOMPILE_HEARTBEAT_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_TOOLS_PRECOMPILE_HEARTBEAT_HPP

#include "prx/libSceAgcDriver/Precompile/include/Store.hpp"
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace AgcDriver::Precompile {

struct HeartbeatLine {
    std::string kind;
    std::optional<ModuleIdentity> module;
    std::uint64_t peakBytes = 0;
    std::string reason;
};

HeartbeatLine ParseHeartbeatLine(std::string_view line);

class HeartbeatReader {
public:
    explicit HeartbeatReader(std::filesystem::path file);

    std::vector<HeartbeatLine> Read();

private:
    std::filesystem::path file;
    std::streamoff offset = 0;
    std::string partial;
};

class Heartbeat {
public:
    Heartbeat() = default;
    explicit Heartbeat(const std::filesystem::path& file);

    void Write(std::string_view line);

private:
    std::mutex mutex;
    std::ofstream output;
};

class MemoryWatch {
public:
    MemoryWatch(Heartbeat& heartbeat, std::string subject);
    MemoryWatch(const MemoryWatch&) = delete;
    MemoryWatch& operator=(const MemoryWatch&) = delete;

    std::uint64_t Finish();

private:
    void run(const std::stop_token& stop);
    void sample();

    Heartbeat& heartbeat;
    const std::string subject;
    const std::chrono::steady_clock::time_point started;
    const std::uint64_t processPeakAtStart;
    std::mutex mutex;
    std::condition_variable_any wake;
    std::uint64_t peak = 0;
    std::jthread sampler;
};

}

#endif
