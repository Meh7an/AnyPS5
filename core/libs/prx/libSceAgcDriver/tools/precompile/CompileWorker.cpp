#include "CompileWorker.hpp"
#include "ChildProcess.hpp"
#include "PipelineSpecialization.hpp"
#include "TranslateOptions.hpp"
#include "prx/libSceAgcDriver/Execution/include/VulkanDevice.hpp"
#include "prx/libSceAgcDriver/Precompile/include/PipelineBinaries.hpp"
#include "prx/libSceAgcDriver/Precompile/include/StoreWriter.hpp"
#include <cstdlib>
#include <algorithm>
#include <chrono>
#include <format>
#include <iostream>
#include <memory>
#include <stdexcept>

namespace AgcDriver::Precompile {

namespace {

class DeviceLost final : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

std::string_view VariantName(const PipelineVariant& variant) {
    return variant.storePages ? "pages" : "base";
}

std::string_view KindName(StoredKind kind) {
    return kind == StoredKind::Binaries ? "binaries" : "cache";
}

std::string OneLine(std::string_view text) {
    std::string line(text);
    std::ranges::replace(line, '\r', ' ');
    std::ranges::replace(line, '\n', ' ');
    return line;
}

double MillisecondsSince(std::chrono::steady_clock::time_point start) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
            .count();
}

std::uint64_t DataBytes(const StoredPipeline& pipeline) {
    std::uint64_t bytes = 0;
    for (const StoredBlock& block : pipeline.blocks) {
        bytes += block.data.size();
    }
    return bytes;
}

std::vector<PipelineVariant> ModuleVariants(const ShaderRecompiler::RecompileResult& shader) {
    const bool pushConstants = !shader.pushConstants.empty();
    std::vector<PipelineVariant> variants{{pushConstants, false}};
    if (VulkanDevice::DeclaresStorePages(shader)) {
        variants.push_back({pushConstants, true});
    }
    return variants;
}

template<typename TCapture>
void Capture(VulkanDevice& device, const ShaderRecompiler::RecompileResult& shader,
             StoredPipeline& stored, TCapture capture) {
    const PipelineBinaryDevice binaries = device.BinaryDevice();
    VkResult status = VK_SUCCESS;
    try {
        device.BuildComputePipeline(
                shader, stored.variant.pushConstants, stored.variant.storePages,
                [&](const VkComputePipelineCreateInfo& info, VkPipeline* pipeline) {
                    status = capture(binaries, info, pipeline, stored);
                    return status;
                });
    } catch (const std::exception& error) {
        if (status == VK_ERROR_DEVICE_LOST) {
            throw DeviceLost(error.what());
        }
        throw;
    }
}

StoredPipeline CompileVariant(VulkanDevice& device, const ShaderRecompiler::RecompileResult& shader,
                              const PipelineVariant& variant, bool pipelineCacheOnly) {
    StoredPipeline stored;
    stored.variant = variant;
    stored.spirvWords = static_cast<std::uint32_t>(shader.spirv.size());
    const auto started = std::chrono::steady_clock::now();
    if (device.BinaryDevice().pipelineBinaries && !pipelineCacheOnly) {
        Capture(device, shader, stored, CaptureBinaries);
    }
    if (stored.blocks.empty()) {
        Capture(device, shader, stored, CaptureCache);
    }
    stored.buildMilliseconds = static_cast<std::uint32_t>(MillisecondsSince(started));
    return stored;
}

ModuleEntry CompileModule(const WorkerSlice& slice, const ModuleIdentity& identity,
                          const ShaderRecompiler::RecompileResult& shader,
                          bool pipelineCacheOnly, Heartbeat& heartbeat) {
    const std::string name = ModuleIdentityName(identity);
    ModuleEntry entry{identity, {}};
    const bool baseOnly = std::getenv("APS5_PRECOMPILE_BASE_ONLY") != nullptr;
    for (const PipelineVariant& variant : ModuleVariants(shader)) {
        if (baseOnly && variant.storePages) {
            continue;
        }
        const std::string subject =
                std::format("module={} variant={}", name, VariantName(variant));
        heartbeat.Write(std::format("start {} words={} private={}", subject,
                                    shader.spirv.size(), PrivateMemoryBytes()));
        MemoryWatch memory(heartbeat, subject);
        StoredPipeline stored = CompileVariant(slice.device, shader, variant, pipelineCacheOnly);
        stored.peakMemoryBytes = memory.Finish();
        const std::string line =
                std::format("pipeline {} kind={} ms={} peak={} bytes={}", subject,
                            KindName(stored.kind), stored.buildMilliseconds,
                            stored.peakMemoryBytes, DataBytes(stored));
        heartbeat.Write(line);
        std::cout << line << std::endl;
        entry.pipelines.push_back(std::move(stored));
    }
    return entry;
}

void Report(Heartbeat& heartbeat, const std::string& line) {
    heartbeat.Write(line);
    std::cout << line << std::endl;
}

bool LoadVariant(VulkanDevice& device, const ShaderRecompiler::RecompileResult& shader,
                 const StoredPipeline& stored, const std::string& subject, Heartbeat& heartbeat) {
    const PipelineBinaryDevice binaries = device.BinaryDevice();
    bool keyDiffers = false;
    VkResult status = VK_SUCCESS;
    double milliseconds = 0;
    try {
        device.BuildComputePipeline(
                shader, stored.variant.pushConstants, stored.variant.storePages,
                [&](const VkComputePipelineCreateInfo& info, VkPipeline* pipeline) {
                    if (stored.pipelineKey.size != 0
                        && PipelineBinaryKey(binaries, info) != stored.pipelineKey) {
                        keyDiffers = true;
                        return VK_PIPELINE_COMPILE_REQUIRED;
                    }
                    const auto started = std::chrono::steady_clock::now();
                    status = CreateStoredPipeline(binaries, info, stored, pipeline);
                    milliseconds = MillisecondsSince(started);
                    return status;
                });
    } catch (const std::exception& error) {
        const std::string reason = keyDiffers ? "the pipeline key differs"
                                              : OneLine(error.what());
        Report(heartbeat, std::format("missed {} reason={}", subject, reason));
        return false;
    }
    Report(heartbeat, std::format("loaded {} kind={} ms={:.1f}", subject, KindName(stored.kind),
                                  milliseconds));
    return true;
}

constexpr std::string_view SkipReason = "the atomic lock table address differs per process";

bool VerifyModule(const WorkerSlice& slice, const PipelineStore& store,
                  const ModuleIdentity& identity, const ShaderRecompiler::RecompileResult& shader,
                  Heartbeat& heartbeat) {
    const std::string name = ModuleIdentityName(identity);
    const auto started = std::chrono::steady_clock::now();
    const auto entry = store.Read(identity);
    if (!entry) {
        Report(heartbeat, std::format("missed module={} reason=not in the store", name));
        return false;
    }
    Report(heartbeat, std::format("read module={} ms={:.1f}", name, MillisecondsSince(started)));
    bool complete = true;
    for (const PipelineVariant& variant : ModuleVariants(shader)) {
        const auto stored = std::ranges::find(entry->pipelines, variant, &StoredPipeline::variant);
        const std::string subject =
                std::format("module={} variant={}", name, VariantName(variant));
        if (stored == entry->pipelines.end()) {
            Report(heartbeat, std::format("missed {} reason=not in the store", subject));
            complete = false;
            continue;
        }
        complete &= LoadVariant(slice.device, shader, *stored, subject, heartbeat);
    }
    return complete;
}

}

DeviceStamps WorkerDeviceStamps(const VulkanDevice& device) {
    return MakeDeviceStamps(device.PrecompileIdentity(), GlobalBinaryKey(device.BinaryDevice()));
}

void RequireTranslationFor(const TranslationStamps& translation, const DeviceStamps& device) {
    if (translation.formFlags != TranslatedFormFlags || translation.vendorId != device.vendorId
        || translation.deviceId != device.deviceId
        || translation.driverVersion != device.driverVersion) {
        throw std::runtime_error(
                "the modules were translated for other switches, another GPU or another driver");
    }
}

bool BakesProcessAddress(const ShaderRecompiler::RecompileResult& shader) {
    return std::ranges::any_of(shader.specialization, [](const auto& constant) {
        return ShaderRecompiler::PipelineSpecialization::IsAtomicLockTable(constant.id);
    });
}

void PrepareWorkerEnvironment() {
    SetProcessEnvironment("ANYPS5_NO_SHADER_CACHE", "1");
    UnsetProcessEnvironment("APS5_PROFILE_DRAW");
}

CompileOutcome CompileSlice(const WorkerSlice& slice, bool pipelineCacheOnly,
                            Heartbeat& heartbeat) {
    const TranslationStamps translation = slice.translated.ReadStamps();
    const DeviceStamps device = WorkerDeviceStamps(slice.device);
    RequireTranslationFor(translation, device);
    const std::uint64_t configuration = slice.device.BinaryDevice().configuration;
    const PipelineStoreWriter writer(
            slice.store,
            {device, {translation.translatorVersion, translation.formFlags, configuration}});
    heartbeat.Write(std::format("worker modules={} configuration={:#x}", slice.modules.size(),
                                configuration));
    CompileOutcome outcome;
    for (const ModuleIdentity& identity : slice.modules) {
        const std::string name = ModuleIdentityName(identity);
        try {
            const auto shader = slice.translated.ReadModule(identity);
            if (BakesProcessAddress(*shader)) {
                Report(heartbeat, std::format("skipped module={} reason={}", name, SkipReason));
                ++outcome.skipped;
                continue;
            }
            const ModuleEntry entry =
                    CompileModule(slice, identity, *shader, pipelineCacheOnly, heartbeat);
            writer.Write(entry);
            Report(heartbeat,
                   std::format("written module={} pipelines={}", name, entry.pipelines.size()));
            ++outcome.written;
        } catch (const DeviceLost& error) {
            Report(heartbeat,
                   std::format("failed module={} reason={}", name, OneLine(error.what())));
            throw;
        } catch (const std::exception& error) {
            Report(heartbeat,
                   std::format("failed module={} reason={}", name, OneLine(error.what())));
            ++outcome.failed;
        }
    }
    Report(heartbeat, std::format("finished written={} skipped={} failed={}", outcome.written,
                                  outcome.skipped, outcome.failed));
    return outcome;
}

VerifyOutcome VerifySlice(const WorkerSlice& slice, Heartbeat& heartbeat) {
    const PipelineStore store = PipelineStore::Open(slice.store, WorkerDeviceStamps(slice.device));
    if (store.State() != StoreState::Ready) {
        throw std::runtime_error(Utf8Path(slice.store) + " cannot be used: "
                                 + (store.State() == StoreState::Absent ? "there is no store"
                                                                        : store.StaleReason()));
    }
    VerifyOutcome outcome;
    for (const ModuleIdentity& identity : slice.modules) {
        const auto shader = slice.translated.ReadModule(identity);
        if (BakesProcessAddress(*shader)) {
            Report(heartbeat, std::format("skipped module={} reason={}",
                                          ModuleIdentityName(identity), SkipReason));
            ++outcome.skipped;
        } else if (VerifyModule(slice, store, identity, *shader, heartbeat)) {
            ++outcome.loaded;
        } else {
            ++outcome.missed;
        }
    }
    Report(heartbeat, std::format("finished loaded={} skipped={} missed={}", outcome.loaded,
                                  outcome.skipped, outcome.missed));
    return outcome;
}

}
