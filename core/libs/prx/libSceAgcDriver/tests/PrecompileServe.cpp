#include "Recompiler.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Execution/include/VulkanDevice.hpp"
#include "prx/libSceAgcDriver/Graphics/include/GuestBufferMemory.hpp"
#include "prx/libSceAgcDriver/Precompile/include/Identity.hpp"
#include "prx/libSceAgcDriver/Precompile/include/PipelineServer.hpp"
#include "prx/libSceAgcDriver/Precompile/include/StoreWriter.hpp"
#include "prx/libSceAgcDriver/tests/PrecompileTestSupport.hpp"
#include "prx/libSceAgcDriver/tools/precompile/ChildProcess.hpp"
#include "prx/libSceAgcDriver/tools/precompile/CompileWorker.hpp"
#include "prx/libSceAgcDriver/tools/precompile/TranslateOptions.hpp"
#include "prx/libSceAgcDriver/tools/precompile/TranslationFiles.hpp"
#include "prx/libc/include/GuestAllocations.hpp"
#include "prx/libc/include/GuestArena.hpp"
#include "prx/libc/include/GuestWriteWatch.hpp"
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <algorithm>
#include <array>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <mutex>
#include <span>
#include <string>
#include <vector>

namespace AgcDriver::Precompile::Testing {

namespace {

constexpr std::uint32_t Threads = 64;
constexpr std::size_t BlockBytes = 64 * 1024;
constexpr std::size_t HeapBytes = 2 * 1024 * 1024;
constexpr std::uint32_t StoredMarker = 0x5a000000u;
constexpr std::uint32_t UnstoredMarker = 0x6b000000u;
const std::string StoreSwitch = "APS5_PRECOMPILED_STORE";

alignas(256) constexpr std::array<std::uint32_t, 6> StoredCode{
        0x34020082u, 0x380402ffu, StoredMarker, 0xdc708000u, 0x00000201u, 0xbf810000u};
alignas(256) constexpr std::array<std::uint32_t, 6> UnstoredCode{
        0x34020082u, 0x380402ffu, UnstoredMarker, 0xdc708000u, 0x00000201u, 0xbf810000u};

class GuestBlock {
public:
    GuestBlock()
            : block(static_cast<std::uint32_t*>(
                      GuestArena::GuestArenaAllocate_nid_postfix(HeapBytes, BlockBytes))) {
        require(block != nullptr, "cannot allocate the guest heap");
        GuestArena::GuestArenaCommit_nid_postfix(block, HeapBytes, PAGE_READWRITE, HeapBytes);
        GuestWriteWatch::GuestWriteWatchRegister_nid_postfix(block, HeapBytes);
        GuestAllocations::Mutation().Add(block, HeapBytes, true, true, true);
        Graphics::SetHostImportBudget(Graphics::HostImportLiveBytes() + BlockBytes);
    }

    ~GuestBlock() {
        Graphics::SetHostImportBudget(0);
        GuestAllocations::Mutation().Remove(block);
        GuestWriteWatch::GuestWriteWatchUnregister_nid_postfix(block, HeapBytes);
        GuestArena::GuestArenaReset_nid_postfix(block, HeapBytes);
        GuestArena::GuestArenaRelease_nid_postfix(block, HeapBytes);
    }

    GuestBlock(const GuestBlock&) = delete;
    GuestBlock& operator=(const GuestBlock&) = delete;

    std::uint32_t* const block;
};

struct Program {
    std::span<const std::uint32_t> code;
    std::uint32_t marker = 0;

    [[nodiscard]] std::uint64_t Address() const {
        return reinterpret_cast<std::uintptr_t>(code.data());
    }
};

const Program Stored{StoredCode, StoredMarker};
const Program Unstored{UnstoredCode, UnstoredMarker};

ShaderRecompiler::RecompileResult Recompile(const VulkanDevice& device, const Program& program,
                                            const GuestBlock& guest) {
    const auto target = reinterpret_cast<std::uintptr_t>(guest.block);
    const std::vector<std::uint32_t> userData{
            static_cast<std::uint32_t>(target), static_cast<std::uint32_t>(target >> 32u)};
    const std::array<ShaderRecompiler::MemoryRegion, 1> memory{
            {{program.Address(), std::as_bytes(program.code)}}};
    const ShaderRecompiler::ShaderComputeStageInfo compute{
            {Threads, 1, 1}, 0, {false, false, false}, false, 1};
    ShaderRecompiler::RecompileRequest request{
            {ShaderRecompiler::ShaderStage::Compute, program.Address(), program.code, 0, {}},
            {32, 0, userData, compute, std::nullopt, std::nullopt, memory},
            device.Target(),
            {0, 0, 0, 128}};
    request.useCache = false;
    return ShaderRecompiler::Recompile(request);
}

void DispatchAndCheck(VulkanDevice& device, const Program& program, const GuestBlock& guest) {
    std::fill(guest.block, guest.block + Threads, 0xdeadbeefu);
    const ShaderRecompiler::RecompileResult result = Recompile(device, program, guest);
    auto prepared = device.PrepareDispatch(result, {}, Threads, program.Address());
    {
        std::lock_guard lock(GuestMemory::GpuMutex());
        device.Dispatch(result, 1, 1, 1, {}, program.Address(), std::move(prepared));
    }
    device.WaitIdle();
    for (std::uint32_t thread = 0; thread < Threads; ++thread) {
        require(guest.block[thread] == (program.marker | (thread * 4u)),
                std::format("thread {} stored 0x{:08x}", thread, guest.block[thread]));
    }
}

void RequireCounts(const ServingCounts& before, const ServingCounts& expected,
                   std::string_view where) {
    const ServingCounts now = PipelineServer::Counts();
    require(now.hits - before.hits == expected.hits
                    && now.misses - before.misses == expected.misses
                    && now.stale - before.stale == expected.stale,
            std::format("{}: hits {}, misses {}, stale {}", where, now.hits - before.hits,
                        now.misses - before.misses, now.stale - before.stale));
}

struct Written {
    ModuleIdentity module;
    DeviceStamps stamps;
};

Written WriteStore(const std::filesystem::path& root, const std::filesystem::path& store,
                   const GuestBlock& guest) {
    VulkanDevice producer(nullptr, VulkanDevice::PipelineBinaries{true});
    const ShaderRecompiler::RecompileResult result = Recompile(producer, Stored, guest);
    require(VulkanDevice::DeclaresStorePages(result), "the test shader declares no StorePages");
    const DeviceIdentity identity = producer.PrecompileIdentity();
    const TranslationDirectory translated(root / "translation");
    translated.Create();
    translated.RequireStamps({TranslatorSourceVersion(), TranslatedFormFlags,
                              RegistrationWordLimit, identity.vendorId, identity.deviceId,
                              identity.driverVersion});
    translated.WriteModule(result);
    const Written written{ResultIdentity(result), WorkerDeviceStamps(producer)};
    Heartbeat silent;
    const CompileOutcome outcome =
            CompileSlice({producer, translated, store, {written.module}}, false, silent);
    require(outcome.written == 1, "the test store was not written");
    return written;
}

std::filesystem::path Copy(const std::filesystem::path& store, std::string_view name) {
    const std::filesystem::path copy = store.parent_path() / name;
    std::filesystem::copy(store, copy, std::filesystem::copy_options::recursive);
    return copy;
}

void Overwrite(const std::filesystem::path& file, std::span<const std::byte> bytes) {
    std::ofstream output(file, std::ios::binary | std::ios::trunc);
    output.write(reinterpret_cast<const char*>(bytes.data()),
                 static_cast<std::streamsize>(bytes.size()));
    require(output.good(), "cannot rewrite a store file");
}

void TestServedDispatch(const std::filesystem::path& store, const Written& written,
                        const GuestBlock& guest) {
    SetProcessEnvironment(StoreSwitch, Utf8Path(store));
    VulkanDevice device;
    require(ResultIdentity(Recompile(device, Stored, guest)) == written.module,
            "the serving device translates another module");
    const ServingCounts before = PipelineServer::Counts();
    const auto created = VulkanDevice::ComputePipelineCounts().created;
    DispatchAndCheck(device, Stored, guest);
    RequireCounts(before, {2, 0, 0}, "a stored dispatch");
    require(VulkanDevice::ComputePipelineCounts().created == created + 2,
            "a stored dispatch did not create the base and StorePages pipelines");
    const ServingCounts served = PipelineServer::Counts();
    DispatchAndCheck(device, Unstored, guest);
    RequireCounts(served, {0, 2, 0}, "a dispatch of an unstored module");
}

void TestServedAhead(const std::filesystem::path& store, const GuestBlock& guest, bool stale) {
    SetProcessEnvironment(StoreSwitch, Utf8Path(store));
    const ServingCounts expected = stale ? ServingCounts{0, 0, 1} : ServingCounts{1, 0, 0};
    {
        VulkanDevice device;
        const ShaderRecompiler::RecompileResult result = Recompile(device, Stored, guest);
        const ServingCounts before = PipelineServer::Counts();
        device.PrebuildComputePipeline(result, Stored.Address());
        require(device.HasComputePipeline(result), "a prebuild left no pipeline");
        RequireCounts(before, expected, "a prebuild");
    }
    VulkanDevice device;
    const ShaderRecompiler::RecompileResult result = Recompile(device, Stored, guest);
    const ServingCounts before = PipelineServer::Counts();
    require(device.ReplayComputePipeline(result, !result.pushConstants.empty()),
            "a journal replay built nothing");
    require(device.HasComputePipeline(result), "a journal replay left no pipeline");
    RequireCounts(before, expected, "a journal replay");
}

void TestUnusableEntries(const std::filesystem::path& store, const GuestBlock& guest,
                         std::string_view where) {
    SetProcessEnvironment(StoreSwitch, Utf8Path(store));
    VulkanDevice device;
    const ServingCounts before = PipelineServer::Counts();
    DispatchAndCheck(device, Stored, guest);
    RequireCounts(before, {0, 0, 2}, where);
}

void TestOtherKey(const std::filesystem::path& store, const Written& written,
                  const GuestBlock& guest) {
    const std::filesystem::path copy = Copy(store, "store-other-key");
    const PipelineStore opened = PipelineStore::Open(copy, written.stamps);
    ModuleEntry entry = opened.Read(written.module).value();
    for (StoredPipeline& pipeline : entry.pipelines) {
        pipeline.pipelineKey.bytes.front() ^= 0xffu;
    }
    const ProducerStamps producer = opened.Producer();
    PipelineStoreWriter(copy, {written.stamps, producer}).Write(entry);
    TestUnusableEntries(copy, guest, "an entry with another pipeline key");
    TestServedAhead(copy, guest, true);
}

void TestDamagedFile(const std::filesystem::path& store, const Written& written,
                     const GuestBlock& guest) {
    const std::filesystem::path copy = Copy(store, "store-damaged");
    const std::filesystem::path file = StoreModulePath(copy, written.module);
    std::vector<std::byte> bytes = ReadFileBytes(file);
    bytes[bytes.size() / 2] ^= std::byte{0x40};
    Overwrite(file, bytes);
    TestUnusableEntries(copy, guest, "a damaged module file");
}

void TestStaleStore(const std::filesystem::path& store, const Written& written,
                    const GuestBlock& guest) {
    const std::filesystem::path copy = Copy(store, "store-stale");
    StoreHeader header = ReadStoreHeader(StoreHeaderPath(copy));
    ++header.device.driverVersion;
    Overwrite(StoreHeaderPath(copy), Serialize(header));
    require(PipelineStore::Open(copy, written.stamps).State() == StoreState::Stale,
            "the rewritten store is not stale");
    SetProcessEnvironment(StoreSwitch, Utf8Path(copy));
    VulkanDevice device;
    const ServingCounts before = PipelineServer::Counts();
    DispatchAndCheck(device, Stored, guest);
    RequireCounts(before, {0, 0, 0}, "a stale store");
}

void Run() {
    const TemporaryDirectory temporary("precompile-serve");
    const std::filesystem::path store = temporary.path / "store";
    const GuestBlock guest;
    UnsetProcessEnvironment(StoreSwitch);
    const Written written = WriteStore(temporary.path, store, guest);
    TestServedDispatch(store, written, guest);
    std::cout << "stored dispatch served\n";
    TestServedAhead(store, guest, false);
    std::cout << "prebuild and journal replay served\n";
    TestOtherKey(store, written, guest);
    TestDamagedFile(store, written, guest);
    std::cout << "unusable entries compiled\n";
    TestStaleStore(store, written, guest);
    std::cout << "stale store ignored\n";
    UnsetProcessEnvironment(StoreSwitch);
}

}

}

int main() {
    try {
        AgcDriver::Precompile::PrepareWorkerEnvironment();
        AgcDriver::Precompile::Testing::Run();
        std::cout << "precompile serve tests passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAILED: " << error.what() << '\n';
        return 1;
    }
}
