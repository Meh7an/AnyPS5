#include "prx/libSceAgcDriver/Precompile/include/InventoryRecording.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Shaders/ShaderRegistry.hpp"
#include "prx/libSceAgcDriver/Precompile/include/GraphicsRecording.hpp"
#include "prx/libSceAgcDriver/Precompile/include/InventoryWriter.hpp"
#include "prx/libc/include/general/LogMacros.hpp"
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <map>
#include <mutex>
#include <optional>
#include <utility>

namespace AgcDriver::Precompile {

namespace {

std::uint64_t NowMs() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());
}

std::optional<std::filesystem::path> InventoryDirectory() {
#ifdef _WIN32
    const wchar_t* const value = _wgetenv(L"APS5_PRECOMPILE_INVENTORY");
#else
    const char* const value = std::getenv("APS5_PRECOMPILE_INVENTORY");
#endif
    if (value == nullptr || *value == 0) {
        return std::nullopt;
    }
    return std::filesystem::path(value);
}

struct Recording {
    explicit Recording(const std::filesystem::path& directory)
            : writer(directory, [](std::string_view message) {
                  APS5_LOG_ERR("[precompile-inventory] first failed write: %.*s",
                               static_cast<int>(message.size()), message.data());
              }) {}

    const std::uint64_t runStartMs = NowMs();
    InventoryWriter writer;
    std::mutex dispatchMutex;
    std::map<std::pair<const std::uint32_t*, std::uint32_t>, DriverDetail::SharedCode> dispatched;
};

std::atomic<Recording*> openedRecording{nullptr};

Recording* OpenRecording() {
    const auto directory = InventoryDirectory();
    if (!directory) {
        return nullptr;
    }
    try {
        auto* const recording = new Recording(*directory);
        openedRecording.store(recording);
        APS5_LOG_OUT("[precompile-inventory] recording into %s", Utf8Path(*directory).c_str());
        return recording;
    } catch (const std::exception& error) {
        APS5_LOG_ERR("[precompile-inventory] not recording: %s", error.what());
        return nullptr;
    }
}

Recording* CurrentRecording() {
    static Recording* const recording = OpenRecording();
    return recording;
}

std::vector<RegisterEntry> Entries(const DriverDetail::RegisterList& registers) {
    return {registers.begin(), registers.end()};
}

}

std::optional<RecordingSession> CurrentRecordingSession() {
    Recording* const recording = CurrentRecording();
    if (recording == nullptr) {
        return std::nullopt;
    }
    return RecordingSession{recording->writer, recording->runStartMs};
}

std::uint64_t RecordingClockMs() {
    return NowMs();
}

void RecordShaderRegistration(const DriverDetail::ShaderSnapshot& snapshot) {
    Recording* const recording = CurrentRecording();
    if (recording == nullptr) {
        return;
    }
    ShaderRecord record;
    record.codeAddress = snapshot.codeAddress;
    record.headerAddress = snapshot.headerAddress;
    record.runStartMs = recording->runStartMs;
    record.seenMs = NowMs();
    record.type = snapshot.type;
    record.header = snapshot.header;
    record.code = snapshot.code.Words();
    if (snapshot.registeredState != nullptr) {
        record.shaderRegisters = Entries(snapshot.registeredState->shader);
        record.contextRegisters = Entries(snapshot.registeredState->context);
        record.userConfigRegisters = Entries(snapshot.registeredState->userConfig);
    }
    recording->writer.Add(std::move(record));
}

void RecordIndirectThreadsDispatch(const DriverDetail::ShaderSnapshot& snapshot,
                                   std::uint32_t waveSize) {
    Recording* const recording = CurrentRecording();
    if (recording == nullptr) {
        return;
    }
    {
        const std::lock_guard lock(recording->dispatchMutex);
        if (!recording->dispatched
                     .try_emplace({snapshot.code.data(), waveSize}, snapshot.code)
                     .second) {
            return;
        }
    }
    recording->writer.Add(IndirectThreadsForm{CodeHash(snapshot.code.Words()),
                                              recording->runStartMs, NowMs(), waveSize});
}

void CloseInventoryRecording() {
    Recording* const recording = openedRecording.load();
    if (recording == nullptr) {
        return;
    }
    ReportGraphicsRecording();
    const auto summary = recording->writer.Close();
    APS5_LOG_OUT("[precompile-inventory] shaders: %zu written, %zu already present, %zu repeated; "
                 "indirect-thread forms: %zu written, %zu already present; %zu failed writes",
                 summary.shadersWritten, summary.shadersPresent, summary.shadersRepeated,
                 summary.formsWritten, summary.formsPresent, summary.failures);
    APS5_LOG_OUT("[precompile-inventory] graphics: %zu declarations written, %zu already present; "
                 "%zu modules written, %zu already present; %zu pipelines written, %zu already "
                 "present",
                 summary.declarationsWritten, summary.declarationsPresent, summary.modulesWritten,
                 summary.modulesPresent, summary.pipelinesWritten, summary.pipelinesPresent);
}

}
