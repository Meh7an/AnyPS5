#include "ChildProcess.hpp"
#include "Commands.hpp"
#include "TranslateOptions.hpp"
#include "Translator.hpp"
#include "prx/libSceAgcDriver/Execution/include/VulkanDevice.hpp"
#include "prx/libSceAgcDriver/Precompile/include/Identity.hpp"
#include <atomic>
#include <chrono>
#include <exception>
#include <format>
#include <fstream>
#include <iostream>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

namespace AgcDriver::Precompile {

namespace {

constexpr std::uint64_t MiB = 1ull << 20u;

TranslationStamps Stamps(const VulkanDevice& device) {
    const ShaderRecompiler::SpirvTarget target = device.ComputeTarget(32);
    if (target.registrationWordLimit != RegistrationWordLimit) {
        throw std::runtime_error(std::format("the registration word limit is {}, not {}",
                                             target.registrationWordLimit,
                                             RegistrationWordLimit));
    }
    const std::uint32_t flags =
            (target.registrationModules ? RegistrationFormFlag : 0u)
            | (target.runtimeBufferFormats ? RuntimeBufferFormatsFlag : 0u)
            | (target.runtimeImageState ? RuntimeImageStateFlag : 0u);
    const DeviceIdentity identity = device.PrecompileIdentity();
    return {TranslatorSourceVersion(), flags,           RegistrationWordLimit,
            identity.vendorId,         identity.deviceId, identity.driverVersion};
}

void RequireMatchingFlags(std::span<const ProgramWork> work, std::uint32_t flags) {
    for (const ProgramWork& program : work) {
        for (const ManifestEntry& entry : program.entries) {
            if (entry.formFlags != flags) {
                throw std::runtime_error(std::format(
                        "{} needs form flags {:#x}, the process translates with {:#x}",
                        EntryKeyName(entry.key), entry.formFlags, flags));
            }
        }
    }
}

std::optional<ShaderRecord> FindComputeRecord(const std::vector<std::filesystem::path>& inventories,
                                              std::uint64_t codeHash) {
    std::optional<ShaderRecord> found;
    for (const auto& inventory : inventories) {
        const std::filesystem::path file = ShaderRecordPath(inventory, codeHash);
        if (!std::filesystem::exists(file)) {
            continue;
        }
        ShaderRecord record = ReadShaderRecord(file);
        if (record.type == 0 && (!found || record.runStartMs < found->runStartMs)) {
            found = std::move(record);
        }
    }
    return found;
}

std::string Described(const TranslationEntry& entry) {
    const std::string name = EntryKeyName(entry.key);
    const std::string form = name.substr(name.find(' ') + 1);
    if (entry.status == TranslationStatus::Translated) {
        return std::format("{} {} words", form, entry.spirvWords);
    }
    return std::format("{} {}", form, TranslationStatusName(entry.status));
}

class Worker {
public:
    Worker(const TranslateOptions& options, const TranslationDirectory& output,
           const VulkanDevice& device, std::vector<ProgramWork> work)
            : options(options), output(output), device(device), work(std::move(work)) {}

    bool Run() {
        {
            std::vector<std::jthread> threads;
            for (std::uint32_t index = 0; index < options.threads; ++index) {
                threads.emplace_back([this] { drain(); });
            }
        }
        if (failure) {
            std::rethrow_exception(failure);
        }
        return completed == work.size();
    }

private:
    void drain() {
        try {
            while (!stop) {
                const std::size_t index = next.fetch_add(1);
                if (index >= work.size()) {
                    return;
                }
                translate(work[index]);
                if (PrivateMemoryBytes() > options.memoryLimitMiB * MiB) {
                    stop = true;
                }
            }
        } catch (...) {
            const std::lock_guard lock(mutex);
            if (!failure) {
                failure = std::current_exception();
            }
            stop = true;
        }
    }

    void translate(const ProgramWork& program) {
        const auto started = std::chrono::steady_clock::now();
        const std::filesystem::path marker =
                output.InFlightDirectory() / std::format("{:016x}", program.codeHash);
        std::ofstream(marker).close();
        std::string summary;
        for (const Translation& translation : translations(program)) {
            if (translation.result != nullptr) {
                output.WriteModule(*translation.result);
            }
            output.Write(translation.entry);
            if (!summary.empty()) {
                summary += ", ";
            }
            summary += Described(translation.entry);
            if (translation.entry.status == TranslationStatus::Failed) {
                const std::lock_guard lock(mutex);
                std::cerr << std::format("{}: {}\n", EntryKeyName(translation.entry.key),
                                         translation.entry.reason);
            }
        }
        std::filesystem::remove(marker);
        const double seconds =
                std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
        const std::lock_guard lock(mutex);
        std::cout << std::format("[{}/{}] {:016x}: {} ({:.1f} s)", ++completed, work.size(),
                                 program.codeHash, summary, seconds)
                  << std::endl;
    }

    std::vector<Translation> translations(const ProgramWork& program) const {
        std::vector<EntryKey> keys;
        for (const ManifestEntry& entry : program.entries) {
            keys.push_back(entry.key);
        }
        const auto record = FindComputeRecord(options.inventories, program.codeHash);
        if (record) {
            return TranslateProgram(*record, keys, device);
        }
        std::vector<Translation> missing;
        for (const EntryKey& key : keys) {
            missing.push_back({{key, TranslationStatus::Failed, {}, 0, 0,
                                "the inventory has no compute record"},
                               nullptr});
        }
        return missing;
    }

    const TranslateOptions& options;
    const TranslationDirectory& output;
    const VulkanDevice& device;
    const std::vector<ProgramWork> work;
    std::atomic<std::size_t> next{0};
    std::atomic<bool> stop{false};
    std::mutex mutex;
    std::size_t completed = 0;
    std::exception_ptr failure;
};

}

void RunTranslateWorker(const TranslateOptions& options) {
    const Manifest manifest = ReadManifest(options.manifest);
    const TranslationDirectory output(options.output);
    output.Create();
    std::vector<ProgramWork> work =
            RemainingWork(output, SelectWork(manifest, options.programs));
    const VulkanDevice device;
    const TranslationStamps stamps = Stamps(device);
    RequireMatchingFlags(work, stamps.formFlags);
    output.RequireStamps(stamps);
    Worker worker(options, output, device, std::move(work));
    if (!worker.Run()) {
        throw ExitRequest{RecycleExitCode};
    }
}

}
