#include "prx/libSceAgcDriver/Precompile/include/StoreWriter.hpp"
#include <atomic>
#include <chrono>
#include <format>
#include <thread>

namespace AgcDriver::Precompile {

namespace {

constexpr int HeaderReadAttempts = 100;
constexpr std::chrono::milliseconds HeaderReadPause{5};

StoreHeader ReadPublishedHeader(const std::filesystem::path& file) {
    for (int attempt = 1;; ++attempt) {
        try {
            return ReadStoreHeader(file);
        } catch (const RecordError&) {
            if (attempt == HeaderReadAttempts) {
                throw;
            }
            std::this_thread::sleep_for(HeaderReadPause);
        }
    }
}

std::filesystem::path TemporaryName(const std::filesystem::path& target) {
    static const auto started = std::chrono::steady_clock::now().time_since_epoch().count();
    static std::atomic<std::uint64_t> sequence{0};
    auto temporary = target;
    temporary += std::format(".{:x}-{:x}.tmp", started, sequence.fetch_add(1));
    return temporary;
}

}

PipelineStoreWriter::PipelineStoreWriter(std::filesystem::path store, const StoreHeader& header)
        : directory(std::move(store)), device(header.device) {
    std::filesystem::create_directories(StoreModuleDirectory(directory));
    const auto headerFile = StoreHeaderPath(directory);
    if (!std::filesystem::exists(headerFile)) {
        WriteThenRenameUnlessPresent(TemporaryName(headerFile), headerFile, Serialize(header));
    }
    const StoreHeader found = ReadPublishedHeader(headerFile);
    if (!DifferingDeviceStamps(found.device, device).empty()) {
        throw RecordError(std::format(
                "{}: the store is stale, it was written for another GPU or driver; "
                "move or delete it before compiling",
                Utf8Path(directory)));
    }
    if (found.producer != header.producer) {
        WriteThenRename(TemporaryName(headerFile), headerFile, Serialize(header));
    }
}

void PipelineStoreWriter::Write(const ModuleEntry& entry) const {
    RequireConsistent(entry);
    const auto target = StoreModulePath(directory, entry.identity);
    WriteThenRename(TemporaryName(target), target, Serialize(entry, device));
}

}
