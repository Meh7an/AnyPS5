#include "prx/libSceAgcDriver/Precompile/include/PipelineServer.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <format>
#include <string>
#include <utility>

namespace AgcDriver::Precompile {

namespace {

std::atomic<std::uint64_t> servedHits{0};
std::atomic<std::uint64_t> servedMisses{0};
std::atomic<std::uint64_t> servedStale{0};

void Note(std::string_view outcome, const ServedRequest& request, std::string_view detail) {
    static const bool profiled = std::getenv("APS5_PROFILE_DRAW") != nullptr;
    if (!profiled) {
        return;
    }
    const ServingCounts counts = PipelineServer::Counts();
    const std::string line = std::format(
            "[precompiled] {} program 0x{:x} module {:016x}-{:016x} {}, {} words: {} "
            "(hits {}, misses {}, stale {})\n",
            outcome, request.program, request.module.low, request.module.high,
            request.variant.storePages ? "pages" : "base", request.spirvWords, detail, counts.hits,
            counts.misses, counts.stale);
    std::fputs(line.c_str(), stderr);
}

void Hit(const ServedRequest& request, std::chrono::steady_clock::time_point started) {
    servedHits.fetch_add(1, std::memory_order_relaxed);
    const std::chrono::duration<double, std::milli> spent =
            std::chrono::steady_clock::now() - started;
    Note("hit", request, std::format("created in {:.1f} ms", spent.count()));
}

VkResult Stale(const ServedRequest& request, std::string_view reason) {
    servedStale.fetch_add(1, std::memory_order_relaxed);
    Note("stale", request, reason);
    return VK_PIPELINE_COMPILE_REQUIRED;
}

void Ignore(const std::filesystem::path& directory, std::string_view reason) {
    const std::string line = std::format("[precompiled] store {} ignored: {}\n",
                                         Utf8Path(directory), reason);
    std::fputs(line.c_str(), stderr);
}

}

std::filesystem::path ServedStoreDirectory() {
#ifdef _WIN32
    const wchar_t* const value = _wgetenv(L"APS5_PRECOMPILED_STORE");
#else
    const char* const value = std::getenv("APS5_PRECOMPILED_STORE");
#endif
    return value == nullptr ? std::filesystem::path() : std::filesystem::path(value);
}

std::unique_ptr<PipelineServer> PipelineServer::Open(const std::filesystem::path& directory,
                                                     const DeviceIdentity& identity,
                                                     const PipelineBinaryDevice& device) {
    try {
        PipelineStore store = PipelineStore::Open(
                directory, MakeDeviceStamps(identity, GlobalBinaryKey(device)));
        if (store.State() != StoreState::Ready) {
            Ignore(directory, store.State() == StoreState::Absent ? "there is no store"
                                                                  : store.StaleReason());
            return nullptr;
        }
        const std::string line = std::format("[precompiled] store {}: {} modules\n",
                                             Utf8Path(directory), store.ModuleCount());
        std::fputs(line.c_str(), stderr);
        return std::unique_ptr<PipelineServer>(new PipelineServer(std::move(store), device));
    } catch (const std::exception& error) {
        Ignore(directory, error.what());
        return nullptr;
    }
}

ServingCounts PipelineServer::Counts() {
    return {servedHits.load(std::memory_order_relaxed),
            servedMisses.load(std::memory_order_relaxed),
            servedStale.load(std::memory_order_relaxed)};
}

void PipelineServer::Miss(const ServedRequest& request, std::string_view reason) {
    servedMisses.fetch_add(1, std::memory_order_relaxed);
    Note("miss", request, reason);
}

PipelineServer::PipelineServer(PipelineStore store, const PipelineBinaryDevice& device)
        : store(std::move(store)), device(device) {}

bool PipelineServer::Offers(const ModuleIdentity& module) const {
    return store.Holds(module);
}

VkResult PipelineServer::Create(const ServedRequest& request,
                                const VkComputePipelineCreateInfo& info,
                                VkPipeline* pipeline) const {
    const auto started = std::chrono::steady_clock::now();
    try {
        const std::optional<ModuleEntry> entry = store.Read(request.module);
        if (!entry) {
            Miss(request, "the module is not in the store");
            return VK_PIPELINE_COMPILE_REQUIRED;
        }
        const auto stored =
                std::ranges::find(entry->pipelines, request.variant, &StoredPipeline::variant);
        if (stored == entry->pipelines.end()) {
            Miss(request, "the variant is not in the store");
            return VK_PIPELINE_COMPILE_REQUIRED;
        }
        if (stored->pipelineKey.size != 0
            && PipelineBinaryKey(device, info) != stored->pipelineKey) {
            return Stale(request, "the pipeline key differs");
        }
        const VkResult created = CreateStoredPipeline(device, info, *stored, pipeline);
        if (created == VK_SUCCESS) {
            Hit(request, started);
            return created;
        }
        if (created == VK_ERROR_DEVICE_LOST) {
            return created;
        }
        return Stale(request,
                     std::format("the driver returned {}", static_cast<int>(created)));
    } catch (const std::exception& error) {
        return Stale(request, error.what());
    }
}

}
