#include "Supervisor.hpp"
#include "CompileState.hpp"
#include "Heartbeat.hpp"
#include "ModuleSlice.hpp"
#include "prx/libSceAgcDriver/Precompile/include/RecordCodec.hpp"
#include <algorithm>
#include <deque>
#include <format>
#include <limits>
#include <memory>
#include <optional>
#include <ostream>
#include <set>
#include <span>
#include <stdexcept>
#include <system_error>
#include <thread>

namespace AgcDriver::Precompile {

namespace {

using Clock = std::chrono::steady_clock;

constexpr std::uint32_t SetupFailureLimit = 5;
constexpr std::string_view StateName = "state.aps5state";
constexpr std::string_view RunDirectoryName = "runs";

double GiB(std::uint64_t bytes) {
    return static_cast<double>(bytes) / static_cast<double>(1ull << 30u);
}

std::string Duration(std::chrono::milliseconds time) {
    const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(time).count();
    return std::format("{}:{:02}:{:02}", seconds / 3600, seconds / 60 % 60, seconds % 60);
}

std::uint64_t EstimatedPeak(std::span<const CompileJob> batch) {
    std::uint64_t peak = 0;
    for (const CompileJob& job : batch) {
        peak = std::max(peak, job.estimatedPeakBytes);
    }
    return peak;
}

struct Worker {
    Worker(std::vector<CompileJob> batch, BatchFiles files, bool solo,
           const SupervisorOptions& options, const ProcessGroup& group)
            : batch(std::move(batch)), files(std::move(files)), solo(solo),
              process(options.executable, options.arguments(this->files),
                      {this->files.output, this->files.errors, options.lowPriority}, group),
              heartbeat(this->files.heartbeat) {}

    std::vector<CompileJob> batch;
    BatchFiles files;
    bool solo;
    SpawnedProcess process;
    HeartbeatReader heartbeat;
    std::set<ModuleIdentity> accounted;
    std::optional<ModuleIdentity> inFlight;
    std::uint64_t modulePeak = 0;
    Clock::time_point lastSign = Clock::now();
    std::optional<Clock::time_point> pipelineStart;
    std::optional<Clock::time_point> finishedAt;
    std::optional<Clock::time_point> terminatedAt;
    std::string timeout;
    bool ready = false;
    bool struck = false;
};

class CompilePool {
public:
    CompilePool(const DeviceStamps& device, const SupervisorOptions& options, std::ostream& log)
            : device(device), options(options), log(log),
              state(CompileStatePath(options.work), device),
              run(options.work / RunDirectoryName
                  / std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::system_clock::now().time_since_epoch())
                                           .count())) {}

    SupervisorReport Run(std::vector<CompileJob> jobs) {
        const auto started = Clock::now();
        report.leastAvailableBytes = std::numeric_limits<std::uint64_t>::max();
        if (options.retryBanned) {
            state.ForgiveBanned();
        }
        classify(std::move(jobs));
        log << std::format("{} modules: {} stored, {} skipped, {} banned, {} to compile, "
                           "{} to retry\n",
                           report.modules, report.alreadyStored, report.skipped, report.banned,
                           queue.size(), retries.size())
            << std::flush;
        std::filesystem::create_directories(run);
        auto nextProgress = started + options.progressPause;
        while (!queue.empty() || !retries.empty() || !workers.empty()) {
            observeWorkers();
            startWorkers();
            measure();
            if (Clock::now() >= nextProgress) {
                nextProgress += options.progressPause;
                writeProgress(Clock::now() - started);
            }
            if (!setupError.empty() && workers.empty()) {
                throw std::runtime_error(setupError);
            }
            if (!workers.empty() || !queue.empty() || !retries.empty()) {
                std::this_thread::sleep_for(options.pollPause);
            }
        }
        std::error_code ignored;
        std::filesystem::remove(run, ignored);
        report.unfinished = report.modules - report.alreadyStored - report.written
                            - report.skipped - report.banned;
        report.elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now()
                                                                               - started);
        return report;
    }

private:
    void classify(std::vector<CompileJob> jobs) {
        const PipelineStore store = PipelineStore::Open(options.store, device);
        if (store.State() == StoreState::Stale) {
            throw std::runtime_error("the store cannot be used: " + store.StaleReason());
        }
        report.modules = jobs.size();
        for (CompileJob& job : jobs) {
            if (store.Holds(job.module)) {
                state.Clear(job.module);
                ++report.alreadyStored;
                continue;
            }
            const ModuleRecord* record = state.Find(job.module);
            if (record == nullptr) {
                queue.push_back(job);
            } else if (record->outcome == ModuleOutcome::Skipped) {
                ++report.skipped;
            } else if (IsBanned(*record)) {
                ++report.banned;
            } else {
                job.estimatedPeakBytes = std::max(job.estimatedPeakBytes, record->peakBytes);
                retries.push_back(job);
            }
        }
    }

    [[nodiscard]] bool alone(const CompileJob& job) const {
        return job.estimatedPeakBytes >= options.soloPeakBytes
               || std::chrono::milliseconds(job.expectedMilliseconds) >= options.batchWork;
    }

    [[nodiscard]] std::vector<CompileJob> peekBatch() const {
        std::vector<CompileJob> batch{queue.front()};
        if (alone(batch.front())) {
            return batch;
        }
        std::chrono::milliseconds work(batch.front().expectedMilliseconds);
        for (std::size_t index = 1;
             index < queue.size() && batch.size() < options.batchModules; ++index) {
            const CompileJob& next = queue[index];
            work += std::chrono::milliseconds(next.expectedMilliseconds);
            if (alone(next) || work > options.batchWork) {
                break;
            }
            batch.push_back(next);
        }
        return batch;
    }

    [[nodiscard]] bool fits(std::span<const CompileJob> batch) const {
        std::uint64_t pledged = 0;
        for (const auto& worker : workers) {
            const std::uint64_t estimate = EstimatedPeak(worker->batch);
            const std::uint64_t used = worker->process.PrivateBytes();
            pledged += estimate > used ? estimate - used : 0;
        }
        return options.availableMemory()
               >= options.reserveBytes + pledged + EstimatedPeak(batch);
    }

    void startWorkers() {
        waitingBytes = 0;
        if (!setupError.empty() || Clock::now() < nextSetupTry) {
            return;
        }
        const bool soloRunning =
                std::ranges::any_of(workers, [](const auto& worker) { return worker->solo; });
        while (!soloRunning && workers.size() < options.workers) {
            const bool retry = queue.empty();
            if (retry && (retries.empty() || !workers.empty())) {
                return;
            }
            std::vector<CompileJob> batch =
                    retry ? std::vector<CompileJob>{retries.front()} : peekBatch();
            waitingBytes = fits(batch) ? 0 : EstimatedPeak(batch);
            if (waitingBytes != 0) {
                return;
            }
            std::deque<CompileJob>& source = retry ? retries : queue;
            source.erase(source.begin(),
                         source.begin() + static_cast<std::ptrdiff_t>(batch.size()));
            start(std::move(batch), retry);
            if (retry) {
                return;
            }
        }
    }

    void start(std::vector<CompileJob> batch, bool solo) {
        const std::string name = std::format("{:05}", ++report.workersStarted);
        BatchFiles files{run / (name + ".slice"), run / (name + ".heartbeat"),
                         run / (name + ".out"), run / (name + ".err")};
        std::vector<ModuleIdentity> modules;
        modules.reserve(batch.size());
        for (const CompileJob& job : batch) {
            modules.push_back(job.module);
        }
        WriteSlice(files.slice, modules);
        workers.push_back(std::make_unique<Worker>(std::move(batch), std::move(files), solo,
                                                   options, group));
    }

    void observeWorkers() {
        for (auto worker = workers.begin(); worker != workers.end();) {
            if (observe(**worker)) {
                ++worker;
            } else {
                worker = workers.erase(worker);
            }
        }
    }

    bool observe(Worker& worker) {
        const std::optional<std::int64_t> code = worker.process.ExitCode();
        const std::vector<HeartbeatLine> lines = worker.heartbeat.Read();
        if (!lines.empty()) {
            worker.lastSign = Clock::now();
        }
        for (const HeartbeatLine& line : lines) {
            apply(worker, line);
        }
        if (code) {
            finish(worker, std::format("the worker ended with code {:#x}", *code));
            return false;
        }
        const auto now = Clock::now();
        if (worker.terminatedAt) {
            if (now - *worker.terminatedAt <= options.exitTimeout) {
                return true;
            }
            log << "a worker could not be ended and was left behind: "
                << Utf8Path(worker.files.slice) << '\n'
                << std::flush;
            finish(worker, "the worker could not be ended");
            return false;
        }
        limit(worker, now);
        return true;
    }

    void limit(Worker& worker, Clock::time_point now) {
        if (worker.finishedAt) {
            if (now - *worker.finishedAt > options.exitTimeout) {
                stop(worker, {});
            }
        } else if (worker.pipelineStart && now - *worker.pipelineStart > options.pipelineTimeout) {
            stop(worker, std::format("a pipeline took longer than {} ms",
                                     options.pipelineTimeout.count()));
        } else if (now - worker.lastSign > options.silenceTimeout) {
            stop(worker, std::format("no heartbeat for {} ms", options.silenceTimeout.count()));
        }
    }

    static void stop(Worker& worker, std::string timeout) {
        worker.timeout = std::move(timeout);
        worker.terminatedAt = Clock::now();
        worker.process.Terminate();
    }

    void apply(Worker& worker, const HeartbeatLine& line) {
        if (line.kind == "worker") {
            worker.ready = true;
            setupFailures = 0;
        } else if (line.kind == "finished") {
            worker.finishedAt = Clock::now();
        }
        const auto job = std::ranges::find(worker.batch, line.module, [](const CompileJob& each) {
            return std::optional(each.module);
        });
        if (!line.module || job == worker.batch.end()) {
            return;
        }
        if (line.kind == "start") {
            worker.inFlight = job->module;
            worker.pipelineStart = Clock::now();
        }
        worker.modulePeak = std::max(worker.modulePeak, line.peakBytes);
        report.largestWorkerBytes = std::max(report.largestWorkerBytes, line.peakBytes);
        if (line.kind == "pipeline") {
            worker.pipelineStart.reset();
        } else if (line.kind == "written") {
            state.Clear(job->module);
            ++report.written;
            account(worker, job->module);
        } else if (line.kind == "skipped") {
            state.Skip(job->module, line.reason);
            ++report.skipped;
            account(worker, job->module);
        } else if (line.kind == "failed") {
            strike(worker, *job, ModuleOutcome::Failed, line.reason);
            account(worker, job->module);
        }
    }

    static void account(Worker& worker, const ModuleIdentity& module) {
        worker.accounted.insert(module);
        worker.inFlight.reset();
        worker.pipelineStart.reset();
        worker.modulePeak = 0;
    }

    void strike(Worker& worker, const CompileJob& job, ModuleOutcome outcome,
                const std::string& reason) {
        worker.struck = true;
        ++report.strikes;
        const std::uint64_t peak = worker.modulePeak;
        const std::uint32_t strikes = state.Strike(job.module, outcome, peak, reason);
        log << std::format("strike {} module={} outcome={} reason={}\n", strikes,
                           ModuleIdentityName(job.module), ModuleOutcomeName(outcome), reason);
        if (strikes >= StrikesBeforeBan) {
            ++report.banned;
            log << "banned module=" << ModuleIdentityName(job.module) << '\n';
        } else {
            CompileJob again = job;
            again.estimatedPeakBytes = std::max(again.estimatedPeakBytes, peak);
            retries.push_back(again);
        }
        log << std::flush;
    }

    void finish(Worker& worker, const std::string& ending) {
        if (!worker.ready) {
            failSetup(worker, ending);
            return;
        }
        std::vector<CompileJob> left;
        for (const CompileJob& job : worker.batch) {
            if (!worker.accounted.contains(job.module)) {
                left.push_back(job);
            }
        }
        std::optional<ModuleIdentity> victim = worker.inFlight;
        if (!victim && worker.accounted.empty() && !left.empty()) {
            victim = left.front().module;
        }
        const auto struck = std::ranges::find(left, victim, [](const CompileJob& job) {
            return std::optional(job.module);
        });
        if (victim && struck != left.end()) {
            const bool timedOut = !worker.timeout.empty();
            strike(worker, *struck, timedOut ? ModuleOutcome::TimedOut : ModuleOutcome::Crashed,
                   timedOut ? worker.timeout : ending);
            left.erase(struck);
        }
        requeue(left);
        if (!worker.struck && left.empty()) {
            removeFiles(worker.files);
        }
    }

    void failSetup(Worker& worker, const std::string& ending) {
        requeue(worker.batch);
        log << std::format("a worker ended before it was ready: {}; see {}\n",
                           worker.timeout.empty() ? ending : worker.timeout,
                           Utf8Path(worker.files.errors))
            << std::flush;
        const auto now = Clock::now();
        if (now < nextSetupTry) {
            return;
        }
        nextSetupTry = now + options.setupPause;
        if (++setupFailures >= SetupFailureLimit && setupError.empty()) {
            setupError = "workers fail before they are ready; see "
                         + Utf8Path(worker.files.errors);
            log << "no more workers are started; waiting for the running ones\n" << std::flush;
        }
    }

    void requeue(std::span<const CompileJob> jobs) {
        for (auto job = jobs.rbegin(); job != jobs.rend(); ++job) {
            (state.Find(job->module) != nullptr ? retries : queue).push_front(*job);
        }
    }

    static void removeFiles(const BatchFiles& files) {
        std::error_code ignored;
        for (const auto* file : {&files.slice, &files.heartbeat, &files.output, &files.errors}) {
            std::filesystem::remove(*file, ignored);
        }
    }

    void measure() {
        std::uint64_t pool = 0;
        for (const auto& worker : workers) {
            pool += worker->process.PrivateBytes();
            report.largestWorkerBytes =
                    std::max(report.largestWorkerBytes, worker->process.PeakPrivateBytes());
        }
        report.largestPoolBytes = std::max(report.largestPoolBytes, pool);
        report.leastAvailableBytes =
                std::min(report.leastAvailableBytes, options.availableMemory());
        report.mostWorkers = std::max(report.mostWorkers, workers.size());
        poolBytes = pool;
    }

    void writeProgress(Clock::duration elapsed) {
        log << std::format(
                "{}: {} of {} stored, {} skipped, {} banned, {} waiting for a retry; "
                "{} workers using {:.1f} GiB, {:.1f} GiB available",
                Duration(std::chrono::duration_cast<std::chrono::milliseconds>(elapsed)),
                report.alreadyStored + report.written, report.modules, report.skipped,
                report.banned, retries.size(), workers.size(), GiB(poolBytes),
                GiB(options.availableMemory()));
        if (waitingBytes != 0) {
            log << std::format("; waiting for memory (next batch needs {:.1f} GiB)",
                               GiB(waitingBytes));
        }
        log << '\n' << std::flush;
    }

    const DeviceStamps& device;
    const SupervisorOptions& options;
    std::ostream& log;
    CompileState state;
    const std::filesystem::path run;
    ProcessGroup group;
    std::deque<CompileJob> queue;
    std::deque<CompileJob> retries;
    std::vector<std::unique_ptr<Worker>> workers;
    SupervisorReport report;
    std::uint32_t setupFailures = 0;
    Clock::time_point nextSetupTry{};
    std::string setupError;
    std::uint64_t poolBytes = 0;
    std::uint64_t waitingBytes = 0;
};

}

std::filesystem::path CompileStatePath(const std::filesystem::path& work) {
    return work / StateName;
}

SupervisorReport CompileModules(std::vector<CompileJob> jobs, const DeviceStamps& device,
                                const SupervisorOptions& options, std::ostream& log) {
    if (options.workers == 0 || options.batchModules == 0 || !options.arguments) {
        throw std::invalid_argument("the supervisor needs workers, batches and a command line");
    }
    return CompilePool(device, options, log).Run(std::move(jobs));
}

}
