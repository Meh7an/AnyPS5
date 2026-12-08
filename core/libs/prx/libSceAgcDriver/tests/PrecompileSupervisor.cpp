#include "prx/libSceAgcDriver/Precompile/include/StoreWriter.hpp"
#include "prx/libSceAgcDriver/tests/PrecompileTestSupport.hpp"
#include "prx/libSceAgcDriver/tools/precompile/ChildProcess.hpp"
#include "prx/libSceAgcDriver/tools/precompile/CompilePlan.hpp"
#include "prx/libSceAgcDriver/tools/precompile/CompileState.hpp"
#include "prx/libSceAgcDriver/tools/precompile/Heartbeat.hpp"
#include "prx/libSceAgcDriver/tools/precompile/ModuleSlice.hpp"
#include "prx/libSceAgcDriver/tools/precompile/Supervisor.hpp"
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <map>
#include <sstream>
#include <string>
#include <system_error>
#include <thread>
#include <vector>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <csignal>
#include <unistd.h>
#endif

namespace AgcDriver::Precompile::Testing {

namespace {

using namespace std::chrono_literals;

constexpr std::uint64_t MiB = 1ull << 20u;
constexpr std::uint64_t PlentyOfMemory = 1ull << 40u;
constexpr int CrashExitCode = 3;

#ifdef _WIN32
std::uint32_t CurrentProcessNumber() {
    return GetCurrentProcessId();
}

bool KillProcessNumber(std::uint32_t number) {
    const HANDLE process = OpenProcess(PROCESS_TERMINATE, FALSE, number);
    if (process == nullptr) {
        return false;
    }
    const bool killed = TerminateProcess(process, CrashExitCode);
    CloseHandle(process);
    return killed;
}

bool ProcessEnds(std::uint32_t number, std::chrono::milliseconds limit) {
    const HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, number);
    if (process == nullptr) {
        return true;
    }
    const bool ended =
            WaitForSingleObject(process, static_cast<DWORD>(limit.count())) == WAIT_OBJECT_0;
    CloseHandle(process);
    return ended;
}
#else
std::uint32_t CurrentProcessNumber() {
    return static_cast<std::uint32_t>(getpid());
}

bool KillProcessNumber(std::uint32_t number) {
    return kill(static_cast<pid_t>(number), SIGKILL) == 0;
}
#endif

struct Folders {
    std::filesystem::path store;
    std::filesystem::path work;
    std::filesystem::path control;
};

Folders MakeFolders(const std::filesystem::path& root) {
    Folders folders{root / "store", root / "work", root / "control"};
    std::filesystem::create_directories(folders.control / "attempts");
    std::filesystem::create_directories(folders.control / "writes");
    return folders;
}

StoreHeader FakeHeader() {
    constexpr std::array<std::uint8_t, 4> key{1, 2, 3, 4};
    DeviceStamps device{0x10de, 0x1e07, 1, {}, MakeStoreKey(key)};
    return {device,
            {1, RegistrationFormFlag | RuntimeBufferFormatsFlag | RuntimeImageStateFlag, 0}};
}

ModuleEntry FakeEntry(const ModuleIdentity& module) {
    StoredPipeline pipeline;
    pipeline.kind = StoredKind::PipelineCache;
    pipeline.spirvWords = 1;
    pipeline.buildMilliseconds = 1;
    pipeline.peakMemoryBytes = 1000;
    pipeline.blocks.push_back({{}, {std::byte{1}}});
    return {module, {pipeline}};
}

ModuleIdentity Module(std::uint64_t number) {
    return {number, 7};
}

std::vector<CompileJob> Jobs(std::uint64_t count) {
    std::vector<CompileJob> jobs;
    for (std::uint64_t number = 1; number <= count; ++number) {
        jobs.push_back({Module(number), Tier::Dispatched, 1, 10, 100 * MiB, false});
    }
    return jobs;
}

void Behave(const Folders& folders, const std::map<std::uint64_t, std::string>& behaviours) {
    std::ofstream output(folders.control / "behaviour.txt", std::ios::trunc);
    for (const auto& [number, behaviour] : behaviours) {
        output << ModuleIdentityName(Module(number)) << ' ' << behaviour << '\n';
    }
}

std::string BehaviourOf(const std::filesystem::path& control, const std::string& module) {
    std::ifstream input(control / "behaviour.txt");
    std::string name;
    for (std::string behaviour; input >> name >> behaviour;) {
        if (name == module) {
            return behaviour;
        }
    }
    return "ok";
}

void Note(const std::filesystem::path& directory, const std::string& module) {
    static std::uint32_t sequence = 0;
    std::ofstream(directory
                  / std::format("{}.{}.{}", module, CurrentProcessNumber(), ++sequence));
}

std::size_t Notes(const std::filesystem::path& directory, std::uint64_t number) {
    const std::string module = ModuleIdentityName(Module(number));
    std::size_t count = 0;
    for (const auto& file : std::filesystem::directory_iterator(directory)) {
        count += Utf8Path(file.path().filename()).starts_with(module) ? 1 : 0;
    }
    return count;
}

bool FirstTime(const std::filesystem::path& control, const std::string& module) {
    const std::filesystem::path marker = control / (module + ".once");
    if (std::filesystem::exists(marker)) {
        return false;
    }
    std::ofstream(marker).put('1');
    return true;
}

void PublishProcessNumber(const std::filesystem::path& control) {
    const std::filesystem::path temporary = control / "hanging.tmp";
    std::ofstream(temporary) << CurrentProcessNumber();
    std::error_code ignored;
    std::filesystem::remove(control / "hanging", ignored);
    std::filesystem::rename(temporary, control / "hanging");
}

std::uint32_t AwaitHangingWorker(const std::filesystem::path& control) {
    const auto deadline = std::chrono::steady_clock::now() + 30s;
    while (!std::filesystem::exists(control / "hanging")) {
        require(std::chrono::steady_clock::now() < deadline, "no worker reached its hang");
        std::this_thread::sleep_for(10ms);
    }
    std::uint32_t number = 0;
    std::ifstream(control / "hanging") >> number;
    require(number != 0, "the hanging worker did not name itself");
    return number;
}

[[noreturn]] void BeatForever(Heartbeat& heartbeat, const std::string& module) {
    for (;;) {
        std::this_thread::sleep_for(50ms);
        heartbeat.Write(std::format("beat module={} variant=base peak=2000", module));
    }
}

[[noreturn]] void SleepForever() {
    for (;;) {
        std::this_thread::sleep_for(1s);
    }
}

void Beat(Heartbeat& heartbeat, const std::string& module, int times) {
    for (int beat = 0; beat < times; ++beat) {
        std::this_thread::sleep_for(50ms);
        heartbeat.Write(std::format("beat module={} variant=base peak=2000", module));
    }
}

void FakeCompile(const std::filesystem::path& control, const PipelineStoreWriter& writer,
                 Heartbeat& heartbeat, const ModuleIdentity& identity) {
    const std::string module = ModuleIdentityName(identity);
    const std::string behaviour = BehaviourOf(control, module);
    Note(control / "attempts", module);
    if (behaviour == "die-before-start") {
        std::_Exit(CrashExitCode);
    }
    heartbeat.Write(std::format("start module={} variant=base words=1 private=1", module));
    if (behaviour == "crash" || (behaviour == "crash-once" && FirstTime(control, module))) {
        std::_Exit(CrashExitCode);
    }
    if (behaviour == "mute") {
        SleepForever();
    }
    if (behaviour == "hang" || (behaviour == "hang-once" && FirstTime(control, module))) {
        PublishProcessNumber(control);
        BeatForever(heartbeat, module);
    }
    if (behaviour == "slow") {
        Beat(heartbeat, module, 6);
    }
    if (behaviour == "long") {
        Beat(heartbeat, module, 20);
    }
    if (behaviour == "poison") {
        Beat(heartbeat, module, 6);
        std::ofstream(control / "setup-fails").put('1');
        Beat(heartbeat, module, 34);
    }
    if (behaviour == "fail" || behaviour == "skip") {
        const std::string_view kind = behaviour == "fail" ? "failed" : "skipped";
        heartbeat.Write(std::format("{} module={} reason=the fake worker says so", kind, module));
        return;
    }
    writer.Write(FakeEntry(identity));
    Note(control / "writes", module);
    heartbeat.Write(std::format("pipeline module={} variant=base peak=2000", module));
    heartbeat.Write(std::format("written module={} pipelines=1", module));
}

int FakeWorker(const std::filesystem::path& slice, const std::filesystem::path& store,
               const std::filesystem::path& beats, const std::filesystem::path& control) {
    if (std::filesystem::exists(control / "setup-fails")) {
        return 1;
    }
    const std::vector<ModuleIdentity> modules = ReadSlice(slice);
    const PipelineStoreWriter writer(store, FakeHeader());
    Heartbeat heartbeat(beats);
    heartbeat.Write(std::format("worker modules={} configuration=0x0", modules.size()));
    for (const ModuleIdentity& module : modules) {
        FakeCompile(control, writer, heartbeat, module);
    }
    heartbeat.Write("finished written=0 skipped=0 failed=0");
    if (std::filesystem::exists(control / "linger")) {
        SleepForever();
    }
    return 0;
}

SupervisorOptions Options(const Folders& folders) {
    SupervisorOptions options;
    options.store = folders.store;
    options.work = folders.work;
    options.executable = ExecutablePath();
    options.arguments = [folders](const BatchFiles& files) {
        return std::vector<std::string>{"fake-worker", Utf8Path(files.slice),
                                        Utf8Path(folders.store), Utf8Path(files.heartbeat),
                                        Utf8Path(folders.control)};
    };
    options.availableMemory = [] { return PlentyOfMemory; };
    options.workers = 4;
    options.reserveBytes = 0;
    options.pipelineTimeout = 20s;
    options.silenceTimeout = 20s;
    options.exitTimeout = 5s;
    options.setupPause = 10ms;
    options.pollPause = 5ms;
    options.lowPriority = false;
    return options;
}

SupervisorReport Supervise(std::vector<CompileJob> jobs, const SupervisorOptions& options) {
    std::ostringstream log;
    try {
        return CompileModules(std::move(jobs), FakeHeader().device, options, log);
    } catch (...) {
        std::cerr << log.str();
        throw;
    }
}

void RequireStoredOnce(const Folders& folders, std::uint64_t number) {
    const PipelineStore store = PipelineStore::Open(folders.store, FakeHeader().device);
    require(store.Holds(Module(number)) && store.Read(Module(number)).has_value(),
            std::format("module {} is not in the store", number));
    require(Notes(folders.control / "writes", number) == 1,
            std::format("module {} was not written exactly once", number));
}

ModuleRecord RequireRecord(const Folders& folders, std::uint64_t number) {
    const CompileState state(CompileStatePath(folders.work), FakeHeader().device);
    const ModuleRecord* record = state.Find(Module(number));
    require(record != nullptr, std::format("module {} has no record", number));
    return *record;
}

void RequireNoRecords(const Folders& folders) {
    const CompileState state(CompileStatePath(folders.work), FakeHeader().device);
    require(state.Records().empty(), "records were left behind");
}

void TestAllCompile(const std::filesystem::path& root) {
    const Folders folders = MakeFolders(root);
    SupervisorOptions options = Options(folders);
    options.batchModules = 3;
    const SupervisorReport report = Supervise(Jobs(12), options);
    require(report.written == 12 && report.banned == 0 && report.unfinished == 0
                    && report.strikes == 0,
            "twelve modules were not all written");
    require(report.workersStarted == 4, "twelve small modules did not make four batches");
    for (std::uint64_t number = 1; number <= 12; ++number) {
        RequireStoredOnce(folders, number);
    }
    RequireNoRecords(folders);
    require(std::filesystem::is_empty(folders.work / "runs"), "batch files were left behind");
    const SupervisorReport again = Supervise(Jobs(12), options);
    require(again.alreadyStored == 12 && again.workersStarted == 0,
            "a finished store was compiled again");
}

void TestBatching(const std::filesystem::path& root) {
    const Folders folders = MakeFolders(root);
    std::vector<CompileJob> jobs = Jobs(6);
    jobs[0].expectedMilliseconds = 120'000;
    jobs[1].estimatedPeakBytes = 4096 * MiB;
    const SupervisorReport report = Supervise(jobs, Options(folders));
    require(report.written == 6 && report.workersStarted == 3,
            "a long and a large module did not each get a worker of their own");
}

void TestCrash(const std::filesystem::path& root) {
    const Folders folders = MakeFolders(root);
    Behave(folders, {{2, "crash-once"}, {4, "crash"}});
    const SupervisorReport report = Supervise(Jobs(6), Options(folders));
    require(report.written == 5 && report.banned == 1 && report.strikes == 3
                    && report.unfinished == 0,
            "a crash once and a crash every time did not end as one write and one ban");
    for (const std::uint64_t number : {1, 2, 3, 5, 6}) {
        RequireStoredOnce(folders, number);
    }
    const ModuleRecord record = RequireRecord(folders, 4);
    require(record.outcome == ModuleOutcome::Crashed && IsBanned(record),
            "the module that always crashes is not banned as crashed");
    require(Notes(folders.control / "attempts", 4) == 2, "a banned module was tried again");
}

void TestExternalKill(const std::filesystem::path& root) {
    const Folders folders = MakeFolders(root);
    Behave(folders, {{2, "hang-once"}});
    bool killed = false;
    std::exception_ptr failure;
    std::thread killer([&] {
        try {
            killed = KillProcessNumber(AwaitHangingWorker(folders.control));
        } catch (...) {
            failure = std::current_exception();
        }
    });
    SupervisorReport report;
    try {
        report = Supervise(Jobs(4), Options(folders));
    } catch (...) {
        killer.join();
        throw;
    }
    killer.join();
    if (failure) {
        std::rethrow_exception(failure);
    }
    require(killed, "the worker could not be killed");
    require(report.written == 4 && report.strikes == 1 && report.banned == 0,
            "a worker killed in mid-compile did not resume");
    for (std::uint64_t number = 1; number <= 4; ++number) {
        RequireStoredOnce(folders, number);
    }
    require(Notes(folders.control / "attempts", 2) == 2, "the killed module was not retried");
    RequireNoRecords(folders);
}

void TestForcedTimeout(const std::filesystem::path& root) {
    const Folders folders = MakeFolders(root);
    Behave(folders, {{1, "hang"}});
    SupervisorOptions options = Options(folders);
    options.pipelineTimeout = 1s;
    const SupervisorReport report = Supervise(Jobs(3), options);
    require(report.written == 2 && report.banned == 1 && report.strikes == 2,
            "a module over the time limit twice was not banned");
    const ModuleRecord record = RequireRecord(folders, 1);
    require(record.outcome == ModuleOutcome::TimedOut && IsBanned(record),
            "the module over the time limit is not on the ban list as timed out");
    const SupervisorReport later = Supervise(Jobs(3), options);
    require(later.banned == 1 && later.workersStarted == 0 && later.alreadyStored == 2,
            "a later run did not leave the banned module alone");
    Behave(folders, {});
    options.retryBanned = true;
    const SupervisorReport retried = Supervise(Jobs(3), options);
    require(retried.written == 1 && retried.banned == 0, "a forgiven module was not compiled");
    RequireStoredOnce(folders, 1);
    RequireNoRecords(folders);
}

void TestSilence(const std::filesystem::path& root) {
    const Folders folders = MakeFolders(root);
    Behave(folders, {{1, "mute"}});
    SupervisorOptions options = Options(folders);
    options.silenceTimeout = 2s;
    const SupervisorReport report = Supervise(Jobs(2), options);
    require(report.written == 1 && report.banned == 1, "a silent worker was not given up on");
    require(RequireRecord(folders, 1).outcome == ModuleOutcome::TimedOut,
            "a silent worker was not counted as timed out");
}

void TestDeathBetweenModules(const std::filesystem::path& root) {
    const Folders folders = MakeFolders(root);
    Behave(folders, {{3, "die-before-start"}});
    const SupervisorReport report = Supervise(Jobs(5), Options(folders));
    require(report.written == 4 && report.banned == 1 && report.unfinished == 0,
            "a death before a module started was not pinned on that module");
    require(RequireRecord(folders, 3).outcome == ModuleOutcome::Crashed,
            "a death before a module started was not counted as a crash");
    for (const std::uint64_t number : {1, 2, 4, 5}) {
        RequireStoredOnce(folders, number);
    }
}

void TestFailedAndSkipped(const std::filesystem::path& root) {
    const Folders folders = MakeFolders(root);
    Behave(folders, {{1, "fail"}, {2, "skip"}});
    const SupervisorReport report = Supervise(Jobs(3), Options(folders));
    require(report.written == 1 && report.banned == 1 && report.skipped == 1
                    && report.strikes == 2,
            "a failing and a skipped module were not recorded");
    const ModuleRecord failed = RequireRecord(folders, 1);
    require(failed.outcome == ModuleOutcome::Failed && failed.reason == "the fake worker says so",
            "a failure lost its reason");
    require(RequireRecord(folders, 2).outcome == ModuleOutcome::Skipped,
            "a skipped module was not recorded");
    const SupervisorReport later = Supervise(Jobs(3), Options(folders));
    require(later.skipped == 1 && later.banned == 1 && later.workersStarted == 0,
            "a later run did not leave the skipped and banned modules alone");
}

void TestSetupFailure(const std::filesystem::path& root) {
    const Folders folders = MakeFolders(root);
    std::ofstream(folders.control / "setup-fails").put('1');
    bool refused = false;
    try {
        std::ostringstream log;
        static_cast<void>(
                CompileModules(Jobs(3), FakeHeader().device, Options(folders), log));
    } catch (const std::runtime_error&) {
        refused = true;
    }
    require(refused, "workers that never start were retried without end");
    RequireNoRecords(folders);
}

void TestSetupFailureKeepsRunningWork(const std::filesystem::path& root) {
    const Folders folders = MakeFolders(root);
    Behave(folders, {{1, "poison"}, {2, "long"}});
    SupervisorOptions options = Options(folders);
    options.workers = 2;
    options.batchModules = 1;
    bool refused = false;
    try {
        std::ostringstream log;
        static_cast<void>(CompileModules(Jobs(3), FakeHeader().device, options, log));
    } catch (const std::runtime_error&) {
        refused = true;
    }
    require(refused, "workers that stopped starting did not end the run");
    RequireStoredOnce(folders, 1);
    RequireStoredOnce(folders, 2);
    RequireNoRecords(folders);
}

void TestLingeringWorker(const std::filesystem::path& root) {
    const Folders folders = MakeFolders(root);
    std::ofstream(folders.control / "linger").put('1');
    SupervisorOptions options = Options(folders);
    options.exitTimeout = 500ms;
    const SupervisorReport report = Supervise(Jobs(2), options);
    require(report.written == 2 && report.strikes == 0,
            "a worker that finished but did not exit cost a strike");
}

void TestMemoryLimit(const std::filesystem::path& root) {
    const Folders folders = MakeFolders(root);
    Behave(folders, {{1, "slow"}, {2, "slow"}, {3, "slow"}});
    SupervisorOptions options = Options(folders);
    options.batchModules = 1;
    options.availableMemory = [] { return 150 * MiB; };
    const SupervisorReport tight = Supervise(Jobs(3), options);
    require(tight.written == 3 && tight.mostWorkers == 1,
            "workers were started beyond the memory limit");
    const Folders roomy = MakeFolders(root / "roomy");
    Behave(roomy, {{1, "slow"}, {2, "slow"}, {3, "slow"}});
    SupervisorOptions parallel = Options(roomy);
    parallel.batchModules = 1;
    const SupervisorReport report = Supervise(Jobs(3), parallel);
    require(report.written == 3 && report.mostWorkers == 3,
            "workers did not run side by side with memory to spare");
}

SupervisorOptions OneAtATime(const Folders& folders) {
    SupervisorOptions options = Options(folders);
    options.workers = 1;
    options.batchModules = 1;
    return options;
}

void TestResumeAfterSupervisorKill(const std::filesystem::path& root) {
    const Folders folders = MakeFolders(root);
    Behave(folders, {{3, "hang"}});
    std::uint32_t hanging = 0;
    {
        const ProcessGroup group;
        const std::vector<std::string> arguments{"supervise", Utf8Path(root)};
        SpawnedProcess supervisor(ExecutablePath(), arguments,
                                  {root / "supervisor.out", root / "supervisor.err", false},
                                  group);
        hanging = AwaitHangingWorker(folders.control);
        supervisor.Terminate();
        while (!supervisor.ExitCode()) {
            std::this_thread::sleep_for(10ms);
        }
#ifdef _WIN32
        require(ProcessEnds(hanging, 10s), "a worker outlived its killed supervisor");
#else
        static_cast<void>(KillProcessNumber(hanging));
#endif
    }
    Behave(folders, {});
    const SupervisorReport report = Supervise(Jobs(5), OneAtATime(folders));
    require(report.alreadyStored == 2 && report.written == 3 && report.strikes == 0,
            "a run after a killed one did not resume where it stopped");
    for (std::uint64_t number = 1; number <= 5; ++number) {
        RequireStoredOnce(folders, number);
    }
}

void TestState(const std::filesystem::path& root) {
    const std::filesystem::path file = root / "state.aps5state";
    const DeviceStamps device = FakeHeader().device;
    {
        CompileState state(file, device);
        state.Skip(Module(1), "skip");
        require(state.Strike(Module(2), ModuleOutcome::Crashed, 5, "once") == 1,
                "a first strike was not counted");
        require(state.Strike(Module(2), ModuleOutcome::TimedOut, 3, "twice") == 2,
                "a second strike was not counted");
        require(state.Strike(Module(3), ModuleOutcome::Failed, 0, "cleared") == 1,
                "a strike was not counted");
        state.Clear(Module(3));
    }
    const CompileState read(file, device);
    require(read.Records()
                    == std::vector<ModuleRecord>{
                            {Module(1), ModuleOutcome::Skipped, 0, 0, "skip"},
                            {Module(2), ModuleOutcome::TimedOut, 2, 5, "twice"}},
            "the state does not read back");
    DeviceStamps other = device;
    ++other.driverVersion;
    require(CompileState(file, other).Records().empty(),
            "records of another driver were kept");
    CompileState forgiving(file, device);
    forgiving.ForgiveBanned();
    require(forgiving.Records().size() == 1, "forgiving did not drop only the banned record");
    std::ofstream(file, std::ios::binary | std::ios::app).put('x');
    require(rejects([&] { CompileState(file, device); }), "a damaged state was accepted");
}

void TestHeartbeatReader(const std::filesystem::path& root) {
    const std::filesystem::path file = root / "heartbeat";
    HeartbeatReader reader(file);
    require(reader.Read().empty(), "a missing file produced lines");
    std::ofstream output(file, std::ios::binary);
    output << "worker modules=1\nfailed module=" << ModuleIdentityName(Module(9)) << std::flush;
    const auto first = reader.Read();
    require(first.size() == 1 && first.front().kind == "worker" && !first.front().module,
            "the first complete line was not read alone");
    output << " reason=two words\r\nbeat module=" << ModuleIdentityName(Module(9))
           << " peak=42\n"
           << std::flush;
    const auto rest = reader.Read();
    require(rest.size() == 2 && rest[0].kind == "failed" && rest[0].module == Module(9)
                    && rest[0].reason == "two words" && rest[1].peakBytes == 42,
            "the following lines were not parsed");
    require(reader.Read().empty(), "lines were read twice");
}

void TestPlan() {
    Manifest manifest;
    manifest.programs = {{1, 4, 1, {{100, 500}, {900, 9000}}}, {2, 4, 0, {}}, {3, 4, 0, {}}};
    const EntryKey shared{1, ProgramForm::Plain, 0};
    const EntryKey twin{1, ProgramForm::PartialGroups, 0};
    const EntryKey unseen{2, ProgramForm::Plain, 0};
    const EntryKey refused{3, ProgramForm::Plain, 0};
    manifest.entries = {{shared, 7, Tier::Built},
                        {twin, 7, Tier::Dispatched},
                        {unseen, 7, Tier::Unseen},
                        {refused, 7, Tier::Unseen}};
    std::vector<TranslationEntry> translated{
            {shared, TranslationStatus::Translated, Module(1), 100, 1, {}},
            {twin, TranslationStatus::Translated, Module(1), 100, 1, {}},
            {unseen, TranslationStatus::Translated, Module(2), 2000, 1, {}},
            {refused, TranslationStatus::Refused, {}, 0, 1, "no"}};
    const std::vector<CompileJob> jobs = PlanJobs(manifest, translated, {});
    require(jobs.size() == 2, "entries were not grouped by module");
    require(jobs[0].module == Module(1) && jobs[0].tier == Tier::Dispatched
                    && jobs[0].expectedMilliseconds == 500 && jobs[0].timeRecorded,
            "a module did not take the best tier and the matching recorded time");
    require(jobs[1].module == Module(2) && !jobs[1].timeRecorded
                    && jobs[1].expectedMilliseconds == EstimatedMilliseconds(2000)
                    && jobs[1].estimatedPeakBytes == EstimatedPeakBytes(2000),
            "a module without a recorded time was not estimated from its size");
    require(PlanJobs(manifest, translated, {2}).size() == 1, "the program filter was ignored");
    translated.pop_back();
    bool missing = false;
    try {
        static_cast<void>(PlanJobs(manifest, translated, {}));
    } catch (const std::runtime_error&) {
        missing = true;
    }
    require(missing, "an untranslated manifest entry was accepted");
}

void Run() {
    const TemporaryDirectory temporary("precompile-supervisor");
    const auto folder = [&](std::string_view name) {
        const std::filesystem::path path = temporary.path / name;
        std::filesystem::create_directories(path);
        return path;
    };
    TestPlan();
    TestState(folder("state"));
    TestHeartbeatReader(folder("reader"));
    TestAllCompile(folder("all"));
    TestBatching(folder("batching"));
    TestCrash(folder("crash"));
    TestExternalKill(folder("kill"));
    TestForcedTimeout(folder("timeout"));
    TestSilence(folder("silence"));
    TestDeathBetweenModules(folder("between"));
    TestFailedAndSkipped(folder("failed"));
    TestSetupFailure(folder("setup"));
    TestSetupFailureKeepsRunningWork(folder("drain"));
    TestLingeringWorker(folder("linger"));
    TestMemoryLimit(folder("memory"));
    TestResumeAfterSupervisorKill(folder("resume"));
}

void SuperviseUntilKilled(const std::filesystem::path& root) {
    const Folders folders = MakeFolders(root);
    static_cast<void>(Supervise(Jobs(5), OneAtATime(folders)));
}

}

}

int main(int argc, char** argv) {
    namespace Testing = AgcDriver::Precompile::Testing;
    try {
        if (argc == 6 && std::string_view(argv[1]) == "fake-worker") {
            return Testing::FakeWorker(argv[2], argv[3], argv[4], argv[5]);
        }
        if (argc == 3 && std::string_view(argv[1]) == "supervise") {
            Testing::SuperviseUntilKilled(argv[2]);
            return 0;
        }
        Testing::Run();
        std::cout << "precompile supervisor tests passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAILED: " << error.what() << '\n';
        return 1;
    }
}
