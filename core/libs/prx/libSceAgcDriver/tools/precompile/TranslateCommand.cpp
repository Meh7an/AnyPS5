#include "ChildProcess.hpp"
#include "Commands.hpp"
#include "TranslateOptions.hpp"
#include "prx/libSceAgcDriver/Precompile/include/Identity.hpp"
#include "prx/libSceAgcDriver/Precompile/include/Inventory.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <format>
#include <iostream>
#include <map>
#include <string>
#include <thread>

namespace AgcDriver::Precompile {

namespace {

constexpr std::string_view Usage =
        "usage: translate <output> --manifest <file> --inventory <directory>...\n"
        "                 [--program <code hash>...] [--threads <n>] [--memory-limit <MiB>]\n"
        "       translate list <output>";
constexpr std::uint64_t DefaultMemoryLimitMiB = 16384;
constexpr std::uint32_t DefaultThreadLimit = 8;
constexpr std::uint32_t CrashesBeforeFailed = 2;

void ApplyArgument(TranslateOptions& options, std::string_view flag, std::string_view value) {
    if (flag == "--manifest") {
        options.manifest = PathFromUtf8(value);
    } else if (flag == "--inventory") {
        options.inventories.push_back(PathFromUtf8(value));
    } else if (flag == "--program") {
        options.programs.insert(ParseNumber<std::uint64_t>(value, 16));
    } else if (flag == "--threads") {
        options.threads = ParseNumber<std::uint32_t>(value, 10);
    } else if (flag == "--memory-limit") {
        options.memoryLimitMiB = ParseNumber<std::uint64_t>(value, 10);
    } else {
        throw UsageError(std::string(Usage));
    }
}

TranslateOptions Parse(std::span<const std::string_view> arguments) {
    if (arguments.empty() || arguments.front().starts_with("--")) {
        throw UsageError(std::string(Usage));
    }
    TranslateOptions options;
    options.output = PathFromUtf8(arguments.front());
    std::string_view flag;
    for (const std::string_view argument : arguments.subspan(1)) {
        if (argument == "--worker") {
            options.worker = true;
            flag = {};
        } else if (argument.starts_with("--")) {
            flag = argument;
        } else {
            ApplyArgument(options, flag, argument);
        }
    }
    if (options.manifest.empty() || options.inventories.empty()) {
        throw UsageError(std::string(Usage));
    }
    if (options.threads == 0) {
        options.threads = std::clamp(std::thread::hardware_concurrency() / 2, 1u,
                                     DefaultThreadLimit);
    }
    if (options.memoryLimitMiB == 0) {
        options.memoryLimitMiB = DefaultMemoryLimitMiB;
    }
    return options;
}

std::vector<std::string> WorkerArguments(const TranslateOptions& options, std::uint32_t threads) {
    std::vector<std::string> arguments{"translate", Utf8Path(options.output), "--manifest",
                                       Utf8Path(options.manifest), "--inventory"};
    for (const auto& inventory : options.inventories) {
        arguments.push_back(Utf8Path(inventory));
    }
    if (!options.programs.empty()) {
        arguments.push_back("--program");
        for (const std::uint64_t program : options.programs) {
            arguments.push_back(std::format("{:016x}", program));
        }
    }
    arguments.insert(arguments.end(),
                     {"--threads", std::to_string(threads), "--memory-limit",
                      std::to_string(options.memoryLimitMiB), "--worker"});
    return arguments;
}

void RequireBuildableFlags(std::span<const ProgramWork> work) {
    for (const ProgramWork& program : work) {
        for (const ManifestEntry& entry : program.entries) {
            if (entry.formFlags != TranslatedFormFlags) {
                throw std::runtime_error(std::format(
                        "{} has form flags {:#x}; only the registration form with runtime "
                        "buffer formats and image state ({:#x}) can be translated",
                        EntryKeyName(entry.key), entry.formFlags, TranslatedFormFlags));
            }
        }
    }
}

void RequireInventoryRecords(std::span<const ProgramWork> work,
                             const std::vector<std::filesystem::path>& inventories) {
    for (const ProgramWork& program : work) {
        const bool recorded = std::ranges::any_of(inventories, [&](const auto& inventory) {
            return std::filesystem::exists(ShaderRecordPath(inventory, program.codeHash));
        });
        if (!recorded) {
            throw std::runtime_error(
                    std::format("no inventory records program {:016x}", program.codeHash));
        }
    }
}

void RequireSameTranslator(const TranslationDirectory& output, const std::filesystem::path& path) {
    if (!output.HasStamps()) {
        return;
    }
    const TranslationStamps stamps = output.ReadStamps();
    if (stamps.translatorVersion != TranslatorSourceVersion()
        || stamps.formFlags != TranslatedFormFlags
        || stamps.registrationWordLimit != RegistrationWordLimit) {
        throw std::runtime_error(Utf8Path(path)
                                 + " was filled by another translator; use a new folder");
    }
}

void SetGameSwitches() {
    SetProcessEnvironment("APS5_RUNTIME_BUFFER_FORMATS", "1");
    SetProcessEnvironment("APS5_RUNTIME_IMAGE_STATE", "1");
    SetProcessEnvironment("APS5_REGISTRATION_WORD_LIMIT", std::to_string(RegistrationWordLimit));
    SetProcessEnvironment("ANYPS5_NO_SHADER_CACHE", "1");
}

std::size_t EntryCount(std::span<const ProgramWork> work) {
    std::size_t count = 0;
    for (const ProgramWork& program : work) {
        count += program.entries.size();
    }
    return count;
}

std::vector<std::filesystem::path> InFlightMarkers(const TranslationDirectory& output) {
    std::vector<std::filesystem::path> markers;
    for (const auto& file : std::filesystem::directory_iterator(output.InFlightDirectory())) {
        markers.push_back(file.path());
    }
    return markers;
}

class Supervisor {
public:
    Supervisor(const TranslateOptions& options, const TranslationDirectory& output,
               std::vector<ProgramWork> work)
            : options(options), output(output), work(std::move(work)), threads(options.threads) {}

    void Run() {
        std::vector<ProgramWork> remaining = RemainingWork(output, work);
        std::cout << std::format("Translating {} entries of {} programs; {} of {} entries "
                                 "are already done\n",
                                 EntryCount(remaining), remaining.size(),
                                 EntryCount(work) - EntryCount(remaining), EntryCount(work))
                  << std::flush;
        while (!remaining.empty()) {
            for (const auto& marker : InFlightMarkers(output)) {
                std::filesystem::remove(marker);
            }
            const std::int64_t code =
                    RunProcess(ExecutablePath(), WorkerArguments(options, threads));
            if (code == 0 || code == RecycleExitCode) {
                requireProgress(remaining);
                if (code == RecycleExitCode) {
                    std::cout << "restarting the translator process to free its memory"
                              << std::endl;
                }
            } else if (code == 1) {
                throw std::runtime_error("the translator process failed");
            } else {
                recoverFromCrash(code);
            }
            remaining = RemainingWork(output, work);
        }
    }

private:
    void requireProgress(std::span<const ProgramWork> before) const {
        if (EntryCount(RemainingWork(output, work)) >= EntryCount(before)) {
            throw std::runtime_error("the translator process made no progress");
        }
    }

    void recoverFromCrash(std::int64_t code) {
        std::cerr << std::format("the translator process ended with code {:#x}\n", code);
        if (threads > 1) {
            threads = 1;
            return;
        }
        const auto markers = InFlightMarkers(output);
        if (markers.size() != 1) {
            throw std::runtime_error("the translator process crashed outside a program");
        }
        const auto program = ParseNumber<std::uint64_t>(Utf8Path(markers.front().filename()), 16);
        if (++crashes[program] >= CrashesBeforeFailed) {
            markFailed(program, std::format("the translator process ended with code {:#x}", code));
            threads = options.threads;
        }
    }

    void markFailed(std::uint64_t codeHash, const std::string& reason) const {
        for (const ProgramWork& program : RemainingWork(output, work)) {
            if (program.codeHash != codeHash) {
                continue;
            }
            for (const ManifestEntry& entry : program.entries) {
                output.Write({entry.key, TranslationStatus::Failed, {}, 0, 0, reason});
            }
        }
    }

    const TranslateOptions& options;
    const TranslationDirectory& output;
    const std::vector<ProgramWork> work;
    std::uint32_t threads;
    std::map<std::uint64_t, std::uint32_t> crashes;
};

struct Totals {
    std::array<std::size_t, 4> statuses{};
    std::set<ModuleIdentity> modules;
    std::uint64_t spirvWords = 0;
};

void Report(const TranslationDirectory& output, std::span<const ProgramWork> work) {
    Totals totals;
    for (const ProgramWork& program : work) {
        for (const ManifestEntry& entry : program.entries) {
            const TranslationEntry translated = output.Read(entry.key);
            ++totals.statuses[static_cast<std::size_t>(translated.status)];
            if (translated.status == TranslationStatus::Translated
                && totals.modules.insert(translated.module).second) {
                totals.spirvWords += translated.spirvWords;
            }
        }
    }
    std::cout << std::format("Entries: {}\n", EntryCount(work));
    for (std::size_t status = 0; status < totals.statuses.size(); ++status) {
        std::cout << std::format("  {}: {}\n",
                                 TranslationStatusName(static_cast<TranslationStatus>(status)),
                                 totals.statuses[status]);
    }
    std::cout << std::format("Distinct modules: {}, {:.1f} MiB of SPIR-V\n", totals.modules.size(),
                             static_cast<double>(totals.spirvWords * sizeof(std::uint32_t))
                                     / (1024.0 * 1024.0));
}

void Supervise(const TranslateOptions& options) {
    const Manifest manifest = ReadManifest(options.manifest);
    std::vector<ProgramWork> work = SelectWork(manifest, options.programs);
    RequireBuildableFlags(work);
    RequireInventoryRecords(work, options.inventories);
    const TranslationDirectory output(options.output);
    output.Create();
    RequireSameTranslator(output, options.output);
    SetGameSwitches();
    const auto started = std::chrono::steady_clock::now();
    Supervisor(options, output, work).Run();
    Report(output, work);
    std::cout << std::format(
            "Finished in {:.0f} s\n",
            std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count());
}

void ListEntries(const std::filesystem::path& path) {
    for (const TranslationEntry& entry : TranslationDirectory(path).ReadAll()) {
        std::cout << std::format("{} {} {:016x}:{:016x} {} words {} ms", EntryKeyName(entry.key),
                                 TranslationStatusName(entry.status), entry.module.low,
                                 entry.module.high, entry.spirvWords, entry.milliseconds);
        if (!entry.reason.empty()) {
            std::cout << ' ' << entry.reason;
        }
        std::cout << '\n';
    }
}

}

std::vector<ProgramWork> SelectWork(const Manifest& manifest,
                                    const std::set<std::uint64_t>& programs) {
    std::vector<ProgramWork> work;
    std::map<std::uint64_t, std::size_t> indices;
    for (const ManifestEntry& entry : manifest.entries) {
        if (!programs.empty() && !programs.contains(entry.key.codeHash)) {
            continue;
        }
        const auto [found, inserted] = indices.try_emplace(entry.key.codeHash, work.size());
        if (inserted) {
            work.push_back({entry.key.codeHash, {}});
        }
        work[found->second].entries.push_back(entry);
    }
    for (const std::uint64_t program : programs) {
        if (!indices.contains(program)) {
            throw std::runtime_error(
                    std::format("the manifest does not list program {:016x}", program));
        }
    }
    return work;
}

std::vector<ProgramWork> RemainingWork(const TranslationDirectory& output,
                                       std::span<const ProgramWork> work) {
    std::vector<ProgramWork> remaining;
    for (const ProgramWork& program : work) {
        ProgramWork left{program.codeHash, {}};
        for (const ManifestEntry& entry : program.entries) {
            if (!output.Holds(entry.key)) {
                left.entries.push_back(entry);
            }
        }
        if (!left.entries.empty()) {
            remaining.push_back(std::move(left));
        }
    }
    return remaining;
}

void RunTranslate(std::span<const std::string_view> arguments) {
    if (arguments.size() == 2 && arguments.front() == "list") {
        ListEntries(PathFromUtf8(arguments[1]));
        return;
    }
    const TranslateOptions options = Parse(arguments);
    if (options.worker) {
        RunTranslateWorker(options);
    } else {
        Supervise(options);
    }
}

}
