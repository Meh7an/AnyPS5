#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Execution/include/VulkanDevice.hpp"
#include "prx/libSceAgcDriver/Graphics/include/RuntimeSwitches.hpp"
#include "prx/libSceAgcDriver/Graphics/include/ShaderResources.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Texture.hpp"
#include "prx/libc/include/GuestAllocations.hpp"
#include "prx/libc/include/GuestArena.hpp"
#include "prx/libc/include/GuestWriteWatch.hpp"
#include "Recompiler.hpp"
#include "VulkanTestDevice.hpp"
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/mman.h>
#endif
#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <span>
#include <string>
#include <vector>

namespace {

using AgcDriver::Graphics::Require;
using ShaderRecompiler::ShaderStage;

constexpr std::uint32_t Width = 64;
constexpr std::uint32_t Height = 64;
constexpr std::uint32_t TextureBytes = Width * Height * 4;
constexpr std::uint32_t Stride = 48;
constexpr std::uint32_t MaxRecords = 40000;
constexpr std::uint32_t DefaultRecords = 1024;
constexpr std::uint32_t Spare = 8;
constexpr std::uint32_t Lanes = 64;
constexpr std::uint32_t Format32Float = 22;
constexpr std::uint32_t Type2D = 9;
constexpr std::size_t PageBytes = 65536;

std::uint32_t Records = DefaultRecords;

alignas(256) std::array<std::uint32_t, MaxRecords> Keys{};
alignas(256) std::array<std::uint32_t, Lanes * 4> Output{};
alignas(256) std::array<std::uint32_t, 32> Srt{};

alignas(256) constexpr std::array<std::uint32_t, 28> TableCode{
    0xf4080100u, 0xfa000000u, 0xf4080200u, 0xfa000010u, 0xf4080700u, 0xfa000020u, 0x8f108202u, 0xf4200444u,
    0x20000000u, 0x9312b011u, 0xf42c0802u, 0x24000000u, 0x360200bfu, 0x7e020d01u, 0x060202f0u, 0x100202ffu,
    0x3c800000u, 0x7e0402ffu, 0x3c000000u, 0xf09c8f08u, 0x01090401u, 0x7e120202u, 0x34101286u, 0x4a101100u,
    0x34101084u, 0xe0781000u, 0x80070408u, 0xbf810000u,
};

constexpr std::array<std::uint32_t, 4> PointClamp{0x92u, (4u * 256u) << 12u, 0u, 0u};

std::uint64_t AddressOf(const void* data) {
    return static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(data));
}

std::size_t RoundUp(std::size_t value) {
    return (value + PageBytes - 1u) / PageBytes * PageBytes;
}

std::array<std::uint32_t, 4> Image(const void* texels, std::uint32_t width = Width, std::uint32_t height = Height) {
    const auto address = AddressOf(texels);
    return {static_cast<std::uint32_t>(address >> 8u), static_cast<std::uint32_t>((address >> 40u) & 0xffu) | (Format32Float << 20u) | (((width - 1u) & 3u) << 30u), ((width - 1u) >> 2u) | ((height - 1u) << 14u) | (1u << 31u), 0xfacu | (Type2D << 28u)};
}

std::array<std::uint32_t, 4> Buffer(const void* base, std::uint32_t bytes) {
    const auto address = AddressOf(base);
    return {static_cast<std::uint32_t>(address), static_cast<std::uint32_t>((address >> 32u) & 0xffffu), bytes, 0x31016facu};
}

std::uint8_t* AllocateLoose(std::size_t bytes) {
#ifdef _WIN32
    return static_cast<std::uint8_t*>(VirtualAlloc(nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
#else
    void* mapped = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return mapped == MAP_FAILED ? nullptr : static_cast<std::uint8_t*>(mapped);
#endif
}

void ReleaseLoose(std::uint8_t* memory, std::size_t bytes) {
#ifdef _WIN32
    static_cast<void>(bytes);
    VirtualFree(memory, 0, MEM_RELEASE);
#else
    munmap(memory, bytes);
#endif
}

class GuestBlock {
public:
    GuestBlock(bool looseTexels) : tableBytes(RoundUp(static_cast<std::size_t>(Records) * Stride)), texelBytes(RoundUp(static_cast<std::size_t>(Records + Spare) * TextureBytes)), total(tableBytes + (looseTexels ? 0u : texelBytes)) {
#ifdef _WIN32
        block = static_cast<std::uint8_t*>(GuestArena::GuestArenaAllocate_nid_postfix(total, PageBytes));
        if (block != nullptr) GuestArena::GuestArenaCommit_nid_postfix(block, total, PAGE_READWRITE, total);
#else
        constexpr std::uintptr_t alignment = PageBytes;
        void* mapped = mmap(nullptr, total + alignment, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (mapped != MAP_FAILED) {
            const auto begin = reinterpret_cast<std::uintptr_t>(mapped);
            const auto aligned = (begin + alignment - 1) & ~(alignment - 1);
            if (aligned != begin) munmap(mapped, aligned - begin);
            if (aligned + total != begin + total + alignment) munmap(reinterpret_cast<void*>(aligned + total), begin + alignment - aligned);
            block = reinterpret_cast<std::uint8_t*>(aligned);
            GuestWriteWatch::GuestWriteWatchRegister_nid_postfix(block, total);
        }
#endif
        Require(block != nullptr, "image table large: cannot allocate the guest block");
        GuestAllocations::Mutation().Add(block, total, true, true, true);
        if (looseTexels) {
            loose = AllocateLoose(texelBytes + PageBytes);
            Require(loose != nullptr, "image table large: cannot allocate the texels outside the guest block");
            texels = reinterpret_cast<std::uint8_t*>((reinterpret_cast<std::uintptr_t>(loose) + PageBytes - 1u) / PageBytes * PageBytes);
        } else {
            texels = block + tableBytes;
        }
    }

    GuestBlock(const GuestBlock&) = delete;
    GuestBlock& operator=(const GuestBlock&) = delete;

    ~GuestBlock() {
        GuestAllocations::Mutation().Remove(block);
#ifdef _WIN32
        GuestArena::GuestArenaReset_nid_postfix(block, total);
        GuestArena::GuestArenaRelease_nid_postfix(block, total);
#else
        munmap(block, total);
        GuestWriteWatch::GuestWriteWatchUnregister_nid_postfix(block, total);
#endif
        if (loose != nullptr) ReleaseLoose(loose, texelBytes + PageBytes);
    }

    std::uint32_t* Table() const { return reinterpret_cast<std::uint32_t*>(block); }
    float* Texels(std::uint32_t texture) const { return reinterpret_cast<float*>(texels + static_cast<std::size_t>(texture) * TextureBytes); }

private:
    std::size_t tableBytes;
    std::size_t texelBytes;
    std::size_t total;
    std::uint8_t* block = nullptr;
    std::uint8_t* loose = nullptr;
    std::uint8_t* texels = nullptr;
};

void SetRecord(const GuestBlock& block, std::uint32_t record, std::uint32_t texture) {
    auto* words = block.Table() + static_cast<std::size_t>(record) * (Stride / 4u);
    std::fill(words, words + Stride / 4u, 0u);
    std::copy(PointClamp.begin(), PointClamp.end(), words);
    const auto image = Image(block.Texels(texture));
    std::copy(image.begin(), image.end(), words + 4);
}

void Fill(const GuestBlock& block, std::uint32_t texture, float bias) {
    for (std::uint32_t texel = 0; texel < Width * Height; ++texel) block.Texels(texture)[texel] = bias + static_cast<float>(texture) * 100.0f + static_cast<float>(texel);
}

ShaderRecompiler::RecompileResult Compile(AgcDriver::VulkanDevice& device, const GuestBlock& block) {
    const auto srtAddress = AddressOf(Srt.data());
    const std::array<std::uint32_t, 2> userData{static_cast<std::uint32_t>(srtAddress), static_cast<std::uint32_t>(srtAddress >> 32u)};
    const std::span<const std::uint32_t> code(TableCode);
    const std::span<const std::uint32_t> table(block.Table(), static_cast<std::size_t>(Records) * Stride / 4u);
    const std::array<ShaderRecompiler::MemoryRegion, 4> memory{{
        {AddressOf(code.data()), std::as_bytes(code)},
        {srtAddress, std::as_bytes(std::span(Srt))},
        {AddressOf(table.data()), std::as_bytes(table)},
        {AddressOf(Keys.data()), std::as_bytes(std::span(Keys.data(), Records))},
    }};
    const ShaderRecompiler::ShaderComputeStageInfo compute{{Lanes, 1, 1}, 0u, {true, false, false}, false, 1};
    const ShaderRecompiler::RecompileRequest request{
        {ShaderStage::Compute, AddressOf(code.data()), code, 0, {}},
        {64, 0, userData, compute, std::nullopt, std::nullopt, memory},
        device.Target(),
        {0, 0, 0, 128}
    };
    auto result = ShaderRecompiler::Recompile(request);
    const auto binding = std::find_if(result.bindings.begin(), result.bindings.end(), [](const ShaderRecompiler::DescriptorBinding& candidate) { return candidate.role == ShaderRecompiler::DescriptorRole::ImageTable; });
    Require(binding != result.bindings.end() && binding->guestDescriptor.size() == static_cast<std::size_t>(Records) * 8u, "image table large: the shader does not bind the whole table");
    return result;
}

std::vector<std::uint32_t> Dispatch(AgcDriver::VulkanDevice& device, const ShaderRecompiler::RecompileResult& result, std::uint32_t record, double& milliseconds) {
    Keys[0] = record;
    std::fill(Output.begin(), Output.end(), 0xdeadbeefu);
    const auto start = std::chrono::steady_clock::now();
    device.Dispatch(result, 1, 1, 1, {}, AddressOf(TableCode.data()));
    device.WaitIdle();
    milliseconds = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    std::vector<std::uint32_t> red(Lanes);
    for (std::uint32_t lane = 0; lane < Lanes; ++lane) red[lane] = Output[lane * 4u];
    return red;
}

std::vector<std::uint32_t> Row(const float* texels) {
    std::vector<std::uint32_t> row(Lanes);
    for (std::uint32_t lane = 0; lane < Lanes; ++lane) row[lane] = std::bit_cast<std::uint32_t>(texels[lane % Width]);
    return row;
}

struct Step {
    std::uint64_t compared;
    std::uint64_t used;
    std::uint64_t skipped;
    std::uint64_t passes;
};

Step Sample(AgcDriver::VulkanDevice& device, const ShaderRecompiler::RecompileResult& result, std::uint32_t record, const float* expected, const std::string& what) {
    const auto before = AgcDriver::Graphics::ImageTableReuses();
    double milliseconds = 0.0;
    const auto red = Dispatch(device, result, record, milliseconds);
    const auto after = AgcDriver::Graphics::ImageTableReuses();
    Require(red == Row(expected), "image table large: " + what + " sampled the wrong texels");
    std::printf("image table large: %s: %.1f ms, %llu compared ahead, %llu used, %llu lookups skipped\n", what.c_str(), milliseconds, static_cast<unsigned long long>(after.precompared - before.precompared), static_cast<unsigned long long>(after.precompareUsed - before.precompareUsed), static_cast<unsigned long long>(after.lookupsSkipped - before.lookupsSkipped));
    return {after.precompared - before.precompared, after.precompareUsed - before.precompareUsed, after.lookupsSkipped - before.lookupsSkipped, after.precompareRuns - before.precompareRuns};
}

void Run(AgcDriver::VulkanDevice& device, bool parallel, bool loose, bool skip) {
    const bool persistent = std::getenv("APS5_NO_PERSIST_TABLES") == nullptr;
    const bool stateRefreshOff = AgcDriver::Graphics::RuntimeSwitches::Set(AgcDriver::Graphics::RuntimeSwitch::NoTableStateRefresh);
    AgcDriver::Graphics::RuntimeSwitches::Assign(AgcDriver::Graphics::RuntimeSwitch::NoTableStateRefresh, true);
    AgcDriver::Graphics::RuntimeSwitches::Assign(AgcDriver::Graphics::RuntimeSwitch::NoParallelTableCompare, !parallel);
    AgcDriver::Graphics::RuntimeSwitches::Assign(AgcDriver::Graphics::RuntimeSwitch::NoTableCompareSkip, !skip);
    const std::string mode = std::string(loose ? "outside the write watch" : "inside the write watch") + (parallel ? ", parallel compare" : ", sequential compare") + (skip ? ", lookups skipped on a proof" : ", no skipped lookups");
    std::printf("image table large: %s\n", mode.c_str());
    GuestBlock block(loose);
    for (std::uint32_t texture = 0; texture < Records + Spare; ++texture) Fill(block, texture, 0.25f);
    for (std::uint32_t texture = 0; texture < Records; ++texture) {
        SetRecord(block, texture, texture);
        Keys[texture] = texture;
    }
    const auto srt = Buffer(block.Table(), Records * Stride);
    const auto keys = Buffer(Keys.data(), Records * static_cast<std::uint32_t>(sizeof(std::uint32_t)));
    std::copy(srt.begin(), srt.end(), Srt.begin());
    std::copy(keys.begin(), keys.end(), Srt.begin() + 4);
    const auto output = Buffer(Output.data(), static_cast<std::uint32_t>(sizeof(Output)));
    std::copy(output.begin(), output.end(), Srt.begin() + 8);
    const auto result = Compile(device, block);

    AgcDriver::GuestMemory::BumpCollectEpoch();
    const auto first = Sample(device, result, 5, block.Texels(5), "the first dispatch over the table");
    AgcDriver::GuestMemory::BumpCollectEpoch();
    const auto second = Sample(device, result, 9, block.Texels(9), "the same table in the next epoch");
    if (!parallel) Require(first.used == 0u && second.used == 0u, "image table large: a parallel compare was used with the switch off");
    if (parallel && loose && !(persistent && skip)) Require(second.compared != 0u && second.used != 0u, "image table large: the next epoch's build over unwatched memory did not compare its entries ahead and use the results");
    Require(first.skipped == 0u && (persistent || second.skipped == 0u), "image table large: a build that resolved the table skipped lookups");

    const bool skipping = parallel && loose && skip;
    const auto again = Sample(device, result, 11, block.Texels(11), "the same table in the same epoch");
    if (skipping) Require(again.compared != 0u && again.skipped >= again.compared / 2u && again.used == 0u, "image table large: the reused table did not skip the lookups its compares proved");
    else Require(again.skipped == 0u, "image table large: lookups were skipped with the skip off, the compare off or the memory watched");

    if (loose) {
        Fill(block, 21, 0.625f);
        const auto stale = Sample(device, result, 21, block.Texels(21), "an entry the CPU wrote in the same epoch");
        if (skipping) Require(stale.skipped + 1u == again.skipped, "image table large: the skip did not leave exactly the written entry to a full lookup");
        const auto renewed = Sample(device, result, 22, block.Texels(22), "the table again after the same-epoch write");
        if (skipping) Require(renewed.skipped == again.skipped, "image table large: the written entry was not skipped again after its lookup");
        Sample(device, result, 21, block.Texels(21), "the written entry once more");
    }

    Fill(block, 33, 0.75f);
    AgcDriver::GuestMemory::BumpCollectEpoch();
    const auto written = Sample(device, result, 33, block.Texels(33), "an entry the CPU wrote since the last build");
    if (parallel && loose) Require(written.used != 0u, "image table large: the build after a CPU write did not use its compares");
    Sample(device, result, 35, block.Texels(35), "the table again after the write");

    const std::uint32_t moved = Records;
    SetRecord(block, 41, moved);
    AgcDriver::GuestMemory::BumpCollectEpoch();
    const auto changed = Compile(device, block);
    Sample(device, changed, 41, block.Texels(moved), "a table with one record pointed elsewhere");

    Fill(block, 43, 0.5f);
    Fill(block, 47, 0.5f);
    AgcDriver::GuestMemory::BumpCollectEpoch();
    Sample(device, changed, 43, block.Texels(43), "a table after two entries were written");
    Sample(device, changed, 47, block.Texels(47), "the other written entry");
    AgcDriver::Graphics::RuntimeSwitches::Assign(AgcDriver::Graphics::RuntimeSwitch::NoTableStateRefresh, stateRefreshOff);
}


std::uint64_t MoveAddress = 0;
std::uint64_t MoveBytes = 0;
bool MoveUnranged = false;
bool MoveFired = false;

void MoveDuringPass() {
    MoveFired = true;
    if (MoveUnranged) AgcDriver::Graphics::StorageTexture::BumpPendingSerial();
    else if (MoveBytes != 0) AgcDriver::Graphics::StorageTexture::BumpPendingSerial(MoveAddress, MoveBytes);
}

void PendingMoveRun(AgcDriver::VulkanDevice& device) {
    using AgcDriver::Graphics::RuntimeSwitch;
    AgcDriver::Graphics::RuntimeSwitches::Assign(RuntimeSwitch::NoParallelTableCompare, false);
    AgcDriver::Graphics::RuntimeSwitches::Assign(RuntimeSwitch::NoTableCompareSkip, true);
    AgcDriver::Graphics::RuntimeSwitches::Assign(RuntimeSwitch::NoPendingRangeProof, false);
    std::printf("image table large: pending registry moves between the compare ahead and the lookups\n");
    GuestBlock block(true);
    for (std::uint32_t texture = 0; texture < Records + Spare; ++texture) Fill(block, texture, 0.25f);
    for (std::uint32_t texture = 0; texture < Records; ++texture) {
        SetRecord(block, texture, texture);
        Keys[texture] = texture;
    }
    const auto srt = Buffer(block.Table(), Records * Stride);
    const auto keys = Buffer(Keys.data(), Records * static_cast<std::uint32_t>(sizeof(std::uint32_t)));
    std::copy(srt.begin(), srt.end(), Srt.begin());
    std::copy(keys.begin(), keys.end(), Srt.begin() + 4);
    const auto output = Buffer(Output.data(), static_cast<std::uint32_t>(sizeof(Output)));
    std::copy(output.begin(), output.end(), Srt.begin() + 8);
    const auto result = Compile(device, block);
    AgcDriver::GuestMemory::BumpCollectEpoch();
    Sample(device, result, 5, block.Texels(5), "pending moves: the first dispatch over the table");
    std::uint32_t record = 9;
    const auto step = [&](const std::string& what, std::uint64_t address, std::uint64_t bytes, bool unranged) {
        MoveAddress = address;
        MoveBytes = bytes;
        MoveUnranged = unranged;
        MoveFired = false;
        AgcDriver::GuestMemory::BumpCollectEpoch();
        AgcDriver::Graphics::SetPrecompareHookForTest(&MoveDuringPass);
        const auto measured = Sample(device, result, record, block.Texels(record), "pending moves: " + what);
        AgcDriver::Graphics::SetPrecompareHookForTest(nullptr);
        record = record == 9 ? 11 : 9;
        Require(MoveFired, "image table large: pending moves: the compare ahead never ran for " + what);
        return measured;
    };
    const auto baseline = step("no move", 0, 0, false);
    Require(baseline.compared >= Records / 2u && baseline.used >= Records / 2u, "image table large: pending moves: the table build did not compare ahead and use most entries");
    const auto outside = step("a move far from every texture", AddressOf(Output.data()), sizeof(Output), false);
    Require(outside.used == baseline.used, "image table large: pending moves: a move far from the table dropped compare results");
    const std::uint32_t target = 400;
    const auto begin = AddressOf(block.Texels(target));
    const auto exact = step("a move over exactly one texture", begin, TextureBytes, false);
    Require(exact.used + 1u == baseline.used, "image table large: pending moves: a move over exactly one texture did not drop exactly that texture's result (it must not touch the neighbours that end and start at its borders)");
    const auto inside = step("a move one byte inside one texture", begin + TextureBytes / 2u, 1, false);
    Require(inside.used + 1u == baseline.used, "image table large: pending moves: a one-byte move inside a texture did not drop its result");
    const auto straddle = step("a move over the last byte of one texture and the first byte of the next", begin + TextureBytes - 1u, 2, false);
    Require(straddle.used + 2u == baseline.used, "image table large: pending moves: a move over two neighbouring bytes did not drop exactly the two textures");
    const auto before = step("a move ending where one texture starts", begin - 64u, 64, false);
    Require(before.used + 1u == baseline.used, "image table large: pending moves: a move ending at a texture's first byte dropped the wrong number of results (only the texture before it)");
    const auto wide = step("an unranged move", 0, 0, true);
    Require(wide.used == 0u, "image table large: pending moves: an unranged move kept compare results");
    AgcDriver::Graphics::RuntimeSwitches::Assign(RuntimeSwitch::NoPendingRangeProof, true);
    const auto killed = step("a move far from every texture with the range proof off", AddressOf(Output.data()), sizeof(Output), false);
    Require(killed.used == 0u, "image table large: pending moves: the kill switch kept compare results after a move");
    const auto quiet = step("no move with the range proof off", 0, 0, false);
    Require(quiet.used == baseline.used, "image table large: pending moves: the kill switch dropped results although nothing moved");
    AgcDriver::Graphics::RuntimeSwitches::Assign(RuntimeSwitch::NoPendingRangeProof, false);
    std::printf("image table large: pending moves: baseline %llu used; far %llu; one texture %llu; one byte %llu; two textures %llu; before %llu; unranged %llu; switch off %llu\n", static_cast<unsigned long long>(baseline.used), static_cast<unsigned long long>(outside.used), static_cast<unsigned long long>(exact.used), static_cast<unsigned long long>(inside.used), static_cast<unsigned long long>(straddle.used), static_cast<unsigned long long>(before.used), static_cast<unsigned long long>(wide.used), static_cast<unsigned long long>(killed.used));
}

constexpr std::uint32_t LargeSide = 512;
constexpr std::uint32_t LargeBytes = LargeSide * LargeSide * 4;
constexpr std::uint32_t LargeCount = 8;

float LargeTexel(std::uint32_t index, float bias, std::uint32_t lane) {
    return 500000.0f + bias + static_cast<float>(index) * 1000.0f + static_cast<float>(lane);
}

void FillLarge(float* texels, std::uint32_t index, float bias) {
    for (std::uint32_t y = 0; y < LargeSide; ++y) {
        for (std::uint32_t x = 0; x < LargeSide; ++x) texels[static_cast<std::size_t>(y) * LargeSide + x] = LargeTexel(index, bias, x / (LargeSide / Width));
    }
}

std::uint32_t LargeRecord(std::uint32_t index) {
    return 100u + index * 50u;
}

class LargeTextures {
public:
    LargeTextures() : memory(AllocateLoose(Bytes)) {
        Require(memory != nullptr, "image table large: cannot allocate the large textures");
        first = reinterpret_cast<std::uint8_t*>((reinterpret_cast<std::uintptr_t>(memory) + PageBytes - 1u) / PageBytes * PageBytes);
    }

    LargeTextures(const LargeTextures&) = delete;
    LargeTextures& operator=(const LargeTextures&) = delete;

    ~LargeTextures() { ReleaseLoose(memory, Bytes); }

    float* Texels(std::uint32_t index) const { return reinterpret_cast<float*>(first + static_cast<std::size_t>(index) * LargeBytes); }

private:
    static constexpr std::size_t Bytes = static_cast<std::size_t>(LargeCount) * LargeBytes + PageBytes;
    std::uint8_t* memory;
    std::uint8_t* first = nullptr;
};

float* RewriteTexels = nullptr;
std::uint32_t RewriteIndex = 0;
float RewriteBias = 0.0f;
std::uint32_t Rewrites = 0;

void RewriteAfterCompare() {
    ++Rewrites;
    FillLarge(RewriteTexels, RewriteIndex, RewriteBias);
}

void FewLargeComparesRun(AgcDriver::VulkanDevice& device) {
    using AgcDriver::Graphics::ImageTableReuses;
    using AgcDriver::Graphics::PersistentTableCounted;
    using AgcDriver::Graphics::RuntimeSwitch;
    namespace Switches = AgcDriver::Graphics::RuntimeSwitches;
    const bool persistent = std::getenv("APS5_NO_PERSIST_TABLES") == nullptr && Records >= 1024u;
    const bool stateRefreshOff = Switches::Set(RuntimeSwitch::NoTableStateRefresh);
    Switches::Assign(RuntimeSwitch::NoTableStateRefresh, true);
    Switches::Assign(RuntimeSwitch::NoParallelTableCompare, false);
    Switches::Assign(RuntimeSwitch::NoTableCompareSkip, true);
    Switches::Assign(RuntimeSwitch::NoCompareAheadByBytes, false);
    std::printf("image table large: a few large textures outside the write watch\n");
    GuestBlock block(false);
    LargeTextures large;
    for (std::uint32_t texture = 0; texture < Records + Spare; ++texture) Fill(block, texture, 0.25f);
    for (std::uint32_t texture = 0; texture < Records; ++texture) {
        SetRecord(block, texture, texture);
        Keys[texture] = texture;
    }
    std::array<float, LargeCount> bias{};
    for (std::uint32_t index = 0; index < LargeCount; ++index) {
        bias[index] = 0.25f;
        FillLarge(large.Texels(index), index, bias[index]);
        auto* words = block.Table() + static_cast<std::size_t>(LargeRecord(index)) * (Stride / 4u);
        const auto image = Image(large.Texels(index), LargeSide, LargeSide);
        std::copy(image.begin(), image.end(), words + 4);
    }
    const auto srt = Buffer(block.Table(), Records * Stride);
    const auto keys = Buffer(Keys.data(), Records * static_cast<std::uint32_t>(sizeof(std::uint32_t)));
    std::copy(srt.begin(), srt.end(), Srt.begin());
    std::copy(keys.begin(), keys.end(), Srt.begin() + 4);
    const auto output = Buffer(Output.data(), static_cast<std::uint32_t>(sizeof(Output)));
    std::copy(output.begin(), output.end(), Srt.begin() + 8);
    const auto result = Compile(device, block);

    const auto sample = [&](std::uint32_t index, const std::string& what) {
        std::array<float, Width> expected{};
        for (std::uint32_t lane = 0; lane < Width; ++lane) expected[lane] = LargeTexel(index, bias[index], lane);
        return Sample(device, result, LargeRecord(index), expected.data(), "a few large: " + what);
    };
    const auto nextEpoch = [&](std::uint32_t index, const std::string& what) {
        AgcDriver::GuestMemory::BumpCollectEpoch();
        return sample(index, what);
    };
    const auto rewrite = [&](std::uint32_t index, float value) {
        bias[index] = value;
        FillLarge(large.Texels(index), index, value);
    };
    const auto rewriteAfterCompare = [&](std::uint32_t index, float value) {
        RewriteTexels = large.Texels(index);
        RewriteIndex = index;
        RewriteBias = value;
        Rewrites = 0;
        AgcDriver::Graphics::SetPrecompareHookForTest(&RewriteAfterCompare);
    };

    nextEpoch(0, "the first dispatch over the table");
    const auto ahead = nextEpoch(1, "the next epoch");
    Require(ahead.passes == 1u && ahead.compared == LargeCount && ahead.used == LargeCount, "image table large: a few large: the build did not compare its large textures ahead and use every result");
    rewrite(2, 0.5f);
    const auto changed = nextEpoch(2, "a texture the CPU rewrote");
    Require(changed.compared == LargeCount && changed.used == LargeCount, "image table large: a few large: the build after a rewrite did not use its compares");
    nextEpoch(3, "an unchanged texture beside it");

    rewriteAfterCompare(4, 0.75f);
    nextEpoch(4, "a texture rewritten after its compare ahead keeps the compared contents in that build");
    AgcDriver::Graphics::SetPrecompareHookForTest(nullptr);
    Require(Rewrites == 1u, "image table large: a few large: the compare ahead did not run");
    bias[4] = 0.75f;
    nextEpoch(4, "the same texture in the next build");

    Switches::Assign(RuntimeSwitch::VerifyPersistTables, true);
    rewriteAfterCompare(5, 0.5f);
    bias[5] = 0.5f;
    const auto unverified = ImageTableReuses();
    nextEpoch(5, "verification: a texture rewritten after its compare ahead is compared again");
    AgcDriver::Graphics::SetPrecompareHookForTest(nullptr);
    const auto verified = ImageTableReuses();
    Require(Rewrites == 1u && verified.precompareVerified - unverified.precompareVerified == LargeCount && verified.precompareVerifyDiffered - unverified.precompareVerifyDiffered == 1u, "image table large: a few large: verification did not count exactly the one result that no longer held");
    nextEpoch(5, "verification: the table with nothing written");
    const auto quiet = ImageTableReuses();
    Require(quiet.precompareVerified - verified.precompareVerified == LargeCount && quiet.precompareVerifyDiffered == verified.precompareVerifyDiffered, "image table large: a few large: verification counted a difference with nothing written");
    Switches::Assign(RuntimeSwitch::VerifyPersistTables, false);

    Switches::Assign(RuntimeSwitch::NoCompareAheadByBytes, true);
    const auto off = nextEpoch(6, "the byte floor switched off");
    Require(off.passes == 0u && off.compared == 0u && off.used == 0u, "image table large: a few large: eight textures were compared ahead with the switch off");
    rewrite(6, 0.5f);
    nextEpoch(6, "a rewritten texture with the byte floor switched off");
    Switches::Assign(RuntimeSwitch::NoCompareAheadByBytes, false);

    Switches::Assign(RuntimeSwitch::NoTableCompareSkip, false);
    nextEpoch(0, "skips: the build that remembers the compares");
    const auto servedBefore = PersistentTableCounted().servedCompared;
    const auto skipped = sample(1, "skips: the same epoch");
    Require(skipped.compared == LargeCount && skipped.skipped == LargeCount && skipped.used == 0u, "image table large: a few large: the lookups of the unchanged large textures were not skipped");
    Require(!persistent || PersistentTableCounted().servedCompared - servedBefore == LargeCount, "image table large: a few large: the persistent table did not serve the compared entries");
    rewrite(7, 0.5f);
    const auto rewritten = sample(7, "skips: a rewritten texture");
    Require(rewritten.skipped == LargeCount - 1u, "image table large: a few large: the skip did not leave exactly the rewritten texture to a full lookup");
    const auto renewed = sample(7, "skips: the rewritten texture again");
    Require(renewed.skipped == LargeCount, "image table large: a few large: the rewritten texture was not skipped again after its lookup");

    MoveUnranged = true;
    MoveFired = false;
    AgcDriver::Graphics::SetPrecompareHookForTest(&MoveDuringPass);
    const auto moved = sample(2, "skips: the pending serial moved after the compare ahead");
    AgcDriver::Graphics::SetPrecompareHookForTest(nullptr);
    Require(MoveFired && moved.skipped == 0u && moved.used == 0u, "image table large: a few large: compare results survived a move of the pending serial");
    sample(3, "skips: the table after that");

    Switches::Assign(RuntimeSwitch::VerifyPersistTables, true);
    AgcDriver::Graphics::SetPersistentVerifyRotationForTest(1);
    const auto beforeChecks = PersistentTableCounted();
    sample(3, "verification: every skipped lookup done again");
    const auto afterChecks = PersistentTableCounted();
    AgcDriver::Graphics::SetPersistentVerifyRotationForTest(0);
    Switches::Assign(RuntimeSwitch::VerifyPersistTables, false);
    Require(!persistent || (afterChecks.skipsVerified - beforeChecks.skipsVerified == LargeCount && afterChecks.skipsMismatched == beforeChecks.skipsMismatched), "image table large: a few large: verification did not resolve every skipped entry again, or one returned another texture");
    Switches::Assign(RuntimeSwitch::NoTableStateRefresh, stateRefreshOff);
    std::printf("image table large: a few large: passed (%s tables, %llu skips verified)\n", persistent ? "persistent" : "remembered", static_cast<unsigned long long>(afterChecks.skipsVerified - beforeChecks.skipsVerified));
}

std::uint64_t VerifyHookAddress = 0;
std::uint64_t VerifyHookFired = 0;

void WriteBesideVerify(std::uint64_t address) {
    if (address != VerifyHookAddress) return;
    ++VerifyHookFired;
    *reinterpret_cast<volatile std::uint8_t*>(address) ^= 0x01u;
}

void VerifyStampRun(AgcDriver::VulkanDevice& device) {
    using AgcDriver::Graphics::ImageTableReuses;
    using AgcDriver::Graphics::RuntimeSwitch;
    AgcDriver::Graphics::RuntimeSwitches::Assign(RuntimeSwitch::NoParallelTableCompare, false);
    AgcDriver::Graphics::RuntimeSwitches::Assign(RuntimeSwitch::NoTableCompareSkip, false);
    AgcDriver::Graphics::RuntimeSwitches::Assign(RuntimeSwitch::VerifyWriteStamps, false);
    std::printf("image table large: write stamp verification over watched textures\n");
    GuestBlock block(false);
    for (std::uint32_t texture = 0; texture < Records + Spare; ++texture) Fill(block, texture, 0.25f);
    for (std::uint32_t texture = 0; texture < Records; ++texture) {
        SetRecord(block, texture, texture);
        Keys[texture] = texture;
    }
    const auto srt = Buffer(block.Table(), Records * Stride);
    const auto keys = Buffer(Keys.data(), Records * static_cast<std::uint32_t>(sizeof(std::uint32_t)));
    std::copy(srt.begin(), srt.end(), Srt.begin());
    std::copy(keys.begin(), keys.end(), Srt.begin() + 4);
    const auto output = Buffer(Output.data(), static_cast<std::uint32_t>(sizeof(Output)));
    std::copy(output.begin(), output.end(), Srt.begin() + 8);
    const auto result = Compile(device, block);
    AgcDriver::GuestMemory::BumpCollectEpoch();
    Sample(device, result, 5, block.Texels(5), "verification off: the first dispatch over the table");
    AgcDriver::GuestMemory::BumpCollectEpoch();
    Sample(device, result, 9, block.Texels(9), "verification off: the next epoch");
    Sample(device, result, 11, block.Texels(11), "verification off: the same epoch");
    const auto off = ImageTableReuses();
    Require(off.stampsChecked == 0u && off.stampsStale == 0u && off.stampsRaced == 0u, "image table large: verification: entries were compared with the switch off");

    AgcDriver::Graphics::RuntimeSwitches::Assign(RuntimeSwitch::VerifyWriteStamps, true);
    AgcDriver::GuestMemory::BumpCollectEpoch();
    Sample(device, result, 13, block.Texels(13), "verification on: the next epoch");
    const auto lookups = ImageTableReuses();
    Require(lookups.stampsChecked - off.stampsChecked >= Records / 2u, "image table large: verification: the lookups proved by stamps were not compared with their snapshots (checked " + std::to_string(lookups.stampsChecked - off.stampsChecked) + ", skipped " + std::to_string(lookups.stampsSkipped - off.stampsSkipped) + ")");
    Sample(device, result, 15, block.Texels(15), "verification on: the same epoch");
    const auto tables = ImageTableReuses();
    Require(tables.stampsChecked - lookups.stampsChecked >= Records / 2u, "image table large: verification: the reused table's entries were not compared with their snapshots");
    Require(tables.stampsStale == 0u && tables.stampsRaced == 0u, "image table large: verification: a proof by write stamps was stale or raced with nothing writing");

    const std::uint32_t target = 100;
    VerifyHookAddress = AddressOf(block.Texels(target));
    VerifyHookFired = 0;
    AgcDriver::Graphics::SetStampVerifyHookForTest(&WriteBesideVerify);
    AgcDriver::GuestMemory::BumpCollectEpoch();
    Sample(device, result, 17, block.Texels(17), "verification on: a texel written while its proof is checked");
    AgcDriver::Graphics::SetStampVerifyHookForTest(nullptr);
    const auto raced = ImageTableReuses();
    Require(VerifyHookFired >= 1u, "image table large: verification: the hook never ran for the written texture");
    Require(raced.stampsRaced - tables.stampsRaced >= 1u && raced.stampsStale == 0u, "image table large: verification: a write between the proof and its check was not told apart from a stale proof (raced " + std::to_string(raced.stampsRaced - tables.stampsRaced) + ", stale " + std::to_string(raced.stampsStale) + ")");
    Sample(device, result, target, block.Texels(target), "verification on: the texture written while its proof was checked");
    AgcDriver::Graphics::RuntimeSwitches::Assign(RuntimeSwitch::VerifyWriteStamps, false);
    std::printf("image table large: verification: %llu entries compared, %llu raced with the hook's write, %llu stale\n", static_cast<unsigned long long>(raced.stampsChecked), static_cast<unsigned long long>(raced.stampsRaced), static_cast<unsigned long long>(raced.stampsStale));
}
}

int main(int argc, char** argv) {
    try {
        if (argc > 1) Records = static_cast<std::uint32_t>(std::strtoul(argv[1], nullptr, 10));
        Require(Records >= 512u && Records <= MaxRecords, "image table large: the record count is outside 512 to " + std::to_string(MaxRecords));
        const auto device = OpenVulkanTestDevice();
        if (!device) return VulkanTestSkipped;
        if (!AgcDriver::GuestMemory::WriteWatched()) {
            std::puts("guest memory has no write watch: the large image table test is skipped");
            return VulkanTestSkipped;
        }
        for (const bool loose : {false, true}) {
            Run(*device, true, loose, true);
            Run(*device, true, loose, false);
            Run(*device, false, loose, true);
        }
        PendingMoveRun(*device);
        FewLargeComparesRun(*device);
        VerifyStampRun(*device);
        AgcDriver::Graphics::RuntimeSwitches::Assign(AgcDriver::Graphics::RuntimeSwitch::NoParallelTableCompare, false);
        AgcDriver::Graphics::RuntimeSwitches::Assign(AgcDriver::Graphics::RuntimeSwitch::NoTableCompareSkip, false);
        std::puts("image table large tests passed");
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
