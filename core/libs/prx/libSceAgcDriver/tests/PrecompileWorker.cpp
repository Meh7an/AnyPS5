#include "PipelineSpecialization.hpp"
#include "prx/libSceAgcDriver/Execution/include/VulkanDevice.hpp"
#include "prx/libSceAgcDriver/Precompile/include/Identity.hpp"
#include "prx/libSceAgcDriver/Precompile/include/StoreWriter.hpp"
#include "prx/libSceAgcDriver/tests/PrecompileShaderFixture.hpp"
#include "prx/libSceAgcDriver/tests/PrecompileTestSupport.hpp"
#include "prx/libSceAgcDriver/tools/precompile/ChildProcess.hpp"
#include "prx/libSceAgcDriver/tools/precompile/Commands.hpp"
#include "prx/libSceAgcDriver/tools/precompile/CompileWorker.hpp"
#include "prx/libSceAgcDriver/tools/precompile/Supervisor.hpp"
#include "prx/libSceAgcDriver/tools/precompile/TranslateOptions.hpp"
#include "prx/libSceAgcDriver/tools/precompile/Translator.hpp"
#include <algorithm>
#include <cstdint>
#include <exception>
#include <format>
#include <fstream>
#include <iostream>
#include <memory>
#include <set>
#include <span>
#include <sstream>
#include <string>
#include <vector>

namespace AgcDriver::Precompile::Testing {

namespace {

constexpr std::uint64_t CodeAddress = 0x1000000000ull;
constexpr std::uint64_t HeaderAddress = 0x2000000000ull;
const ModuleIdentity Untranslated{1, 2};

std::unique_ptr<VulkanDevice> WorkerDevice() {
    return std::make_unique<VulkanDevice>(nullptr, VulkanDevice::PipelineBinaries{true});
}

std::vector<ModuleIdentity> TranslateModules(const VulkanDevice& device,
                                             const TranslationDirectory& translated) {
    const DeviceIdentity identity = device.PrecompileIdentity();
    translated.Create();
    translated.RequireStamps({TranslatorSourceVersion(), TranslatedFormFlags,
                              RegistrationWordLimit, identity.vendorId, identity.deviceId,
                              identity.driverVersion});
    const ShaderRecord record = Fixture(CodeAddress, HeaderAddress);
    std::set<ModuleIdentity> modules;
    for (const Translation& translation :
         TranslateProgram(record, FixtureKeys(record), device)) {
        require(translation.entry.status == TranslationStatus::Translated,
                "a fixture form was not translated: " + translation.entry.reason);
        translated.WriteModule(*translation.result);
        modules.insert(translation.entry.module);
    }
    return {modules.begin(), modules.end()};
}

std::string Contents(const std::filesystem::path& file) {
    const std::vector<std::byte> bytes = ReadFileBytes(file);
    return std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size());
}

void TestSliceFile(const std::filesystem::path& file, const std::vector<ModuleIdentity>& modules) {
    {
        std::ofstream output(file, std::ios::binary);
        for (const ModuleIdentity& module : modules) {
            output << ModuleIdentityName(module) << "\r\n\n";
        }
    }
    require(ReadSlice(file) == modules, "a slice file does not read back");
    const std::filesystem::path damaged = file.parent_path() / "damaged.txt";
    std::ofstream(damaged, std::ios::binary) << "0123\n";
    bool refused = false;
    try {
        static_cast<void>(ReadSlice(damaged));
    } catch (const std::runtime_error&) {
        refused = true;
    }
    require(refused, "a slice file with a damaged line was accepted");
}

void RequireStored(const PipelineStore& store, const std::vector<ModuleIdentity>& modules,
                   StoredKind kind) {
    require(store.State() == StoreState::Ready, "the store is not ready: " + store.StaleReason());
    require(store.ModuleCount() == modules.size(), "the store does not hold every module");
    for (const ModuleIdentity& module : modules) {
        const auto entry = store.Read(module);
        require(entry.has_value() && !entry->pipelines.empty(), "a module has no entry");
        for (const StoredPipeline& pipeline : entry->pipelines) {
            require(pipeline.kind == kind, "a pipeline was stored as the other kind of data");
            require(!pipeline.blocks.empty() && pipeline.spirvWords != 0
                            && pipeline.peakMemoryBytes != 0,
                    "a stored pipeline lacks data, size or peak memory");
        }
    }
}

void CompileAndReload(VulkanDevice& device, const std::filesystem::path& root,
                      const std::vector<ModuleIdentity>& modules, bool pipelineCacheOnly) {
    const std::string name = pipelineCacheOnly ? "cache" : "binaries";
    const TranslationDirectory translated(root / "translation");
    const std::filesystem::path store = root / ("store-" + name);
    const std::filesystem::path log = root / ("heartbeat-" + name + ".txt");
    std::vector<ModuleIdentity> asked = modules;
    asked.push_back(Untranslated);
    {
        Heartbeat heartbeat(log);
        const CompileOutcome outcome =
                CompileSlice({device, translated, store, asked}, pipelineCacheOnly, heartbeat);
        require(outcome.written == modules.size() && outcome.failed == 1,
                "the slice did not compile every module and fail the missing one");
    }
    const std::string beats = Contents(log);
    require(beats.find(std::format("finished written={} skipped=0 failed=1", modules.size()))
                    != std::string::npos,
            "the heartbeat file does not end the slice");
    require(beats.find("failed module=" + ModuleIdentityName(Untranslated))
                    != std::string::npos,
            "the heartbeat file does not name the failed module");
    RequireStored(PipelineStore::Open(store, WorkerDeviceStamps(device)), modules,
                  pipelineCacheOnly ? StoredKind::PipelineCache : StoredKind::Binaries);
    requireNoTemporaryFiles(store);
    const std::filesystem::path slice = root / ("slice-" + name + ".txt");
    TestSliceFile(slice, modules);
    const std::vector<std::string> arguments{"verify", Utf8Path(root / "translation"),
                                             Utf8Path(store), Utf8Path(slice)};
    require(RunProcess(ExecutablePath(), arguments) == 0,
            "another process could not create the stored pipelines");
}

void TestDamagedBinaryKey(VulkanDevice& device, const std::filesystem::path& root,
                          const std::vector<ModuleIdentity>& modules) {
    const std::filesystem::path store = root / "store-binaries";
    const DeviceStamps stamps = WorkerDeviceStamps(device);
    const PipelineStore opened = PipelineStore::Open(store, stamps);
    ModuleEntry entry = opened.Read(modules.front()).value();
    entry.pipelines.front().blocks.front().key.bytes.front() ^= 0xffu;
    const ProducerStamps producer = opened.Producer();
    PipelineStoreWriter(store, {stamps, producer}).Write(entry);
    Heartbeat silent;
    const TranslationDirectory translated(root / "translation");
    const VerifyOutcome outcome =
            VerifySlice({device, translated, store, {modules.front()}}, silent);
    require(outcome.missed == 1 && outcome.loaded == 0,
            "a pipeline with a damaged binary key was reported as loaded");
}

void TestProcessAddress(const TranslationDirectory& translated,
                        const std::vector<ModuleIdentity>& modules) {
    ShaderRecompiler::RecompileResult shader = *translated.ReadModule(modules.front());
    require(!BakesProcessAddress(shader), "the fixture module needs a process address");
    shader.specialization.push_back(
            {ShaderRecompiler::PipelineSpecialization::AtomicLockTableBase, 0});
    require(BakesProcessAddress(shader), "a lock table address was not noticed");
}

void TestSupervisedWorkers(const VulkanDevice& device, const std::filesystem::path& root,
                           const std::vector<ModuleIdentity>& modules) {
    const std::filesystem::path translation = root / "translation";
    const std::filesystem::path store = root / "store-supervised";
    std::vector<CompileJob> jobs;
    for (const ModuleIdentity& module : modules) {
        jobs.push_back({module, Tier::Dispatched, 1, 10, 1ull << 28u, false});
    }
    jobs.push_back({Untranslated, Tier::Unseen, 1, 10, 1ull << 28u, false});
    SupervisorOptions options;
    options.store = store;
    options.work = store / "compile";
    options.executable = ExecutablePath();
    options.reserveBytes = 0;
    options.arguments = [&](const BatchFiles& files) {
        return std::vector<std::string>{"worker",
                                        "--slice",
                                        Utf8Path(files.slice),
                                        "--translated",
                                        Utf8Path(translation),
                                        "--store",
                                        Utf8Path(store),
                                        "--heartbeat",
                                        Utf8Path(files.heartbeat)};
    };
    const DeviceStamps stamps = WorkerDeviceStamps(device);
    std::ostringstream log;
    const SupervisorReport report = CompileModules(jobs, stamps, options, log);
    std::cout << log.str();
    require(report.written == modules.size() && report.banned == 1 && report.unfinished == 0
                    && report.strikes == 2,
            "supervised workers did not write every module and ban the missing one");
    RequireStored(PipelineStore::Open(store, stamps), modules,
                  device.BinaryDevice().pipelineBinaries ? StoredKind::Binaries
                                                         : StoredKind::PipelineCache);
    requireNoTemporaryFiles(store);
    const SupervisorReport again = CompileModules(jobs, stamps, options, log);
    require(again.alreadyStored == modules.size() && again.banned == 1
                    && again.workersStarted == 0,
            "a second supervised run compiled again");
}

void Run() {
    const TemporaryDirectory temporary("precompile-worker");
    const auto device = WorkerDevice();
    const TranslationDirectory translated(temporary.path / "translation");
    const std::vector<ModuleIdentity> modules = TranslateModules(*device, translated);
    std::cout << std::format("fixture modules: {}\n", modules.size());
    TestProcessAddress(translated, modules);
    if (device->BinaryDevice().pipelineBinaries) {
        CompileAndReload(*device, temporary.path, modules, false);
        TestDamagedBinaryKey(*device, temporary.path, modules);
    } else {
        std::cout << "this device has no pipeline binaries; testing the cache only\n";
    }
    CompileAndReload(*device, temporary.path, modules, true);
    TestSupervisedWorkers(*device, temporary.path, modules);
}

int Worker(std::span<char*> arguments) {
    const std::vector<std::string> owned(arguments.begin(), arguments.end());
    const std::vector<std::string_view> views(owned.begin(), owned.end());
    try {
        RunWorker(views);
    } catch (const ExitRequest& request) {
        return request.code;
    }
    return 0;
}

int Verify(const std::filesystem::path& translation, const std::filesystem::path& store,
           const std::filesystem::path& slice) {
    const auto device = WorkerDevice();
    const TranslationDirectory translated(translation);
    Heartbeat silent;
    const std::vector<ModuleIdentity> modules = ReadSlice(slice);
    const VerifyOutcome outcome = VerifySlice({*device, translated, store, modules}, silent);
    return outcome.missed == 0 && outcome.loaded == modules.size() ? 0 : 1;
}

}

}

int main(int argc, char** argv) {
    namespace Testing = AgcDriver::Precompile::Testing;
    try {
        AgcDriver::Precompile::PrepareWorkerEnvironment();
        if (argc >= 2 && std::string_view(argv[1]) == "worker") {
            return Testing::Worker({argv + 2, argv + argc});
        }
        if (argc == 5 && std::string_view(argv[1]) == "verify") {
            return Testing::Verify(argv[2], argv[3], argv[4]);
        }
        Testing::Run();
        std::cout << "precompile worker tests passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAILED: " << error.what() << '\n';
        return 1;
    }
}
