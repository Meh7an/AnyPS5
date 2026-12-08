#include "ChildProcess.hpp"
#include "Commands.hpp"
#include "CompilePlan.hpp"
#include "CompileState.hpp"
#include "CompileWorker.hpp"
#include "Supervisor.hpp"
#include "prx/libSceAgcDriver/Execution/include/VulkanDevice.hpp"
#include "prx/libSceAgcDriver/Precompile/include/Manifest.hpp"
#include "prx/libSceAgcDriver/Precompile/include/StoreWriter.hpp"
#include <algorithm>
#include <array>
#include <format>
#include <iostream>
#include <limits>
#include <set>
#include <string>
#include <thread>

namespace AgcDriver::Precompile {

namespace {

constexpr std::string_view Usage =
        "usage: compile --manifest <file> --translated <folder> --store <folder>\n"
        "               [--program <code hash>...] [--workers <n>] [--reserve <MiB>]\n"
        "               [--timeout <seconds>] [--silence <seconds>] [--normal-priority]\n"
        "               [--retry-banned] [--pipeline-cache] [--dry-run]";
constexpr std::uint32_t DefaultWorkerLimit = 8;
constexpr std::string_view WorkDirectoryName = "compile";

struct CompileOptions {
    std::filesystem::path manifest;
    std::filesystem::path translated;
    std::filesystem::path store;
    std::set<std::uint64_t> programs;
    SupervisorOptions supervisor;
    bool pipelineCacheOnly = false;
    bool dryRun = false;
};

bool ApplySwitch(CompileOptions& options, std::string_view argument) {
    if (argument == "--normal-priority") {
        options.supervisor.lowPriority = false;
    } else if (argument == "--retry-banned") {
        options.supervisor.retryBanned = true;
    } else if (argument == "--pipeline-cache") {
        options.pipelineCacheOnly = true;
    } else if (argument == "--dry-run") {
        options.dryRun = true;
    } else {
        return false;
    }
    return true;
}

void ApplyArgument(CompileOptions& options, std::string_view flag, std::string_view value) {
    if (flag == "--manifest") {
        options.manifest = PathFromUtf8(value);
    } else if (flag == "--translated") {
        options.translated = PathFromUtf8(value);
    } else if (flag == "--store") {
        options.store = PathFromUtf8(value);
    } else if (flag == "--program") {
        options.programs.insert(ParseNumber<std::uint64_t>(value, 16));
    } else if (flag == "--workers") {
        options.supervisor.workers = ParseNumber<std::uint32_t>(value, 10);
    } else if (flag == "--reserve") {
        options.supervisor.reserveBytes = ParseNumber<std::uint64_t>(value, 10) << 20u;
    } else if (flag == "--timeout") {
        options.supervisor.pipelineTimeout =
                std::chrono::seconds(ParseNumber<std::uint32_t>(value, 10));
    } else if (flag == "--silence") {
        options.supervisor.silenceTimeout =
                std::chrono::seconds(ParseNumber<std::uint32_t>(value, 10));
    } else {
        throw UsageError(std::string(Usage));
    }
}

CompileOptions Parse(std::span<const std::string_view> arguments) {
    CompileOptions options;
    options.supervisor.workers =
            std::clamp(std::thread::hardware_concurrency() / 2, 1u, DefaultWorkerLimit);
    std::string_view flag;
    bool valueMissing = false;
    for (const std::string_view argument : arguments) {
        if (ApplySwitch(options, argument)) {
            flag = {};
        } else if (argument.starts_with("--")) {
            valueMissing = true;
            flag = argument;
        } else {
            valueMissing = false;
            ApplyArgument(options, flag, argument);
        }
    }
    if (valueMissing || options.manifest.empty() || options.translated.empty()
        || options.store.empty() || options.supervisor.workers == 0) {
        throw UsageError(std::string(Usage));
    }
    return options;
}

StoreHeader WorkerStoreHeader(const TranslationStamps& translation) {
    const VulkanDevice device(nullptr, VulkanDevice::PipelineBinaries{true});
    const DeviceStamps stamps = WorkerDeviceStamps(device);
    RequireTranslationFor(translation, stamps);
    return {stamps,
            {translation.translatorVersion, translation.formFlags,
             device.BinaryDevice().configuration}};
}

double GiB(std::uint64_t bytes) {
    return static_cast<double>(bytes) / static_cast<double>(1ull << 30u);
}

double Hours(std::uint64_t milliseconds) {
    return static_cast<double>(milliseconds) / 3'600'000.0;
}

void DescribeSizes(const std::vector<CompileJob>& jobs) {
    constexpr std::array<std::uint32_t, 5> Bounds{100'000, 500'000, 1'100'000, 2'500'000,
                                                  std::numeric_limits<std::uint32_t>::max()};
    std::cout << "By size: modules, words and expected hours, for tiers 0-1 and tier 2\n";
    std::uint32_t lower = 0;
    for (const std::uint32_t upper : Bounds) {
        std::array<std::size_t, 2> modules{};
        std::array<std::uint64_t, 2> words{};
        std::array<std::uint64_t, 2> milliseconds{};
        for (const CompileJob& job : jobs) {
            if (job.spirvWords < lower || job.spirvWords >= upper) {
                continue;
            }
            const std::size_t group = job.tier == Tier::Unseen ? 1 : 0;
            ++modules[group];
            words[group] += job.spirvWords;
            milliseconds[group] += job.expectedMilliseconds;
        }
        std::cout << std::format("  from {} words: {} / {} modules, {} / {} words, "
                                 "{:.1f} / {:.1f} h\n",
                                 lower, modules[0], modules[1], words[0], words[1],
                                 Hours(milliseconds[0]), Hours(milliseconds[1]));
        lower = upper;
    }
}

void DescribeLargest(std::vector<CompileJob> jobs) {
    constexpr std::size_t Shown = 8;
    std::ranges::stable_sort(jobs, std::ranges::greater{}, &CompileJob::spirvWords);
    std::cout << "Largest modules:\n";
    for (std::size_t index = 0; index < std::min(Shown, jobs.size()); ++index) {
        const CompileJob& job = jobs[index];
        std::cout << std::format("  {} {} words, tier {}, {:.0f} s {}\n",
                                 ModuleIdentityName(job.module), job.spirvWords,
                                 static_cast<std::uint32_t>(job.tier),
                                 static_cast<double>(job.expectedMilliseconds) / 1000.0,
                                 job.timeRecorded ? "recorded" : "estimated");
    }
}

void DescribePlan(const CompileOptions& options, const std::vector<CompileJob>& jobs,
                  const StoreHeader& header) {
    const PipelineStore store = PipelineStore::Open(options.store, header.device);
    if (store.State() == StoreState::Stale) {
        std::cout << "the store is stale: " << store.StaleReason() << '\n';
    }
    const CompileState state(CompileStatePath(options.supervisor.work), header.device);
    std::array<std::size_t, 3> tiers{};
    std::uint64_t words = 0;
    std::uint32_t largest = 0;
    std::uint64_t recorded = 0;
    std::uint64_t estimated = 0;
    std::size_t solo = 0;
    std::size_t stored = 0;
    std::size_t noted = 0;
    for (const CompileJob& job : jobs) {
        ++tiers[static_cast<std::size_t>(job.tier)];
        words += job.spirvWords;
        largest = std::max(largest, job.spirvWords);
        (job.timeRecorded ? recorded : estimated) += job.expectedMilliseconds;
        solo += job.estimatedPeakBytes >= options.supervisor.soloPeakBytes ? 1 : 0;
        stored += store.Holds(job.module) ? 1 : 0;
        noted += state.Find(job.module) != nullptr ? 1 : 0;
    }
    std::cout << std::format("Modules: {} (tier 0: {}, tier 1: {}, tier 2: {})\n", jobs.size(),
                             tiers[0], tiers[1], tiers[2])
              << std::format("Already stored: {}; with a record of an earlier run: {}\n", stored,
                             noted)
              << std::format("SPIR-V words: {} in all, {} in the largest module\n", words,
                             largest)
              << std::format("Expected time in one worker: {:.1f} h recorded in game, "
                             "{:.1f} h estimated from size\n",
                             Hours(recorded), Hours(estimated))
              << std::format("Modules compiled alone for their size: {}; largest estimated "
                             "peak: {:.1f} GiB\n",
                             solo, GiB(EstimatedPeakBytes(largest)))
              << std::format("Workers: up to {}, keeping {:.1f} GiB free ({:.1f} GiB available "
                             "now)\n",
                             options.supervisor.workers, GiB(options.supervisor.reserveBytes),
                             GiB(AvailableMemoryBytes()));
    DescribeSizes(jobs);
    DescribeLargest(jobs);
}

std::vector<std::string> WorkerArguments(const CompileOptions& options, const BatchFiles& files) {
    std::vector<std::string> arguments{"worker",
                                       "--slice",
                                       Utf8Path(files.slice),
                                       "--translated",
                                       Utf8Path(options.translated),
                                       "--store",
                                       Utf8Path(options.store),
                                       "--heartbeat",
                                       Utf8Path(files.heartbeat)};
    if (options.pipelineCacheOnly) {
        arguments.emplace_back("--pipeline-cache");
    }
    return arguments;
}

void DescribeReport(const SupervisorReport& report) {
    std::cout << std::format("Modules: {}\n  stored before: {}\n  written: {}\n  skipped: {}\n"
                             "  banned: {}\n  unfinished: {}\n",
                             report.modules, report.alreadyStored, report.written,
                             report.skipped, report.banned, report.unfinished)
              << std::format("Strikes: {}; workers started: {}, at most {} at once\n",
                             report.strikes, report.workersStarted, report.mostWorkers)
              << std::format("Peak private memory: {:.2f} GiB in one worker, {:.2f} GiB in all; "
                             "least available memory {:.2f} GiB\n",
                             GiB(report.largestWorkerBytes), GiB(report.largestPoolBytes),
                             GiB(report.leastAvailableBytes))
              << std::format("Finished in {:.1f} s\n",
                             static_cast<double>(report.elapsed.count()) / 1000.0);
}

}

void RunCompile(std::span<const std::string_view> arguments) {
    CompileOptions options = Parse(arguments);
    PrepareWorkerEnvironment();
    const Manifest manifest = ReadManifest(options.manifest);
    const TranslationDirectory translated(options.translated);
    const TranslationStamps translation = translated.ReadStamps();
    const std::vector<TranslationEntry> entries = translated.ReadAll();
    std::vector<CompileJob> jobs = PlanJobs(manifest, entries, options.programs);
    const StoreHeader header = WorkerStoreHeader(translation);
    options.supervisor.store = options.store;
    options.supervisor.work = options.store / WorkDirectoryName;
    if (options.dryRun) {
        DescribePlan(options, jobs, header);
        return;
    }
    const PipelineStoreWriter writer(options.store, header);
    options.supervisor.executable = ExecutablePath();
    options.supervisor.arguments = [&options](const BatchFiles& files) {
        return WorkerArguments(options, files);
    };
    const SupervisorReport report =
            CompileModules(std::move(jobs), header.device, options.supervisor, std::cout);
    DescribeReport(report);
    if (report.banned != 0 || report.unfinished != 0) {
        throw ExitRequest{1};
    }
}

}
