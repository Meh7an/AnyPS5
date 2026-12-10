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
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <span>
#include <string>
#include <vector>

namespace {

using AgcDriver::Graphics::Require;
using ShaderRecompiler::ShaderStage;

constexpr std::uint32_t Wide = 64;
constexpr std::uint32_t Narrow = 32;
constexpr std::uint32_t Height = 4;
constexpr std::uint32_t TextureBytes = Wide * Height * 4;
constexpr std::uint32_t Stride = 48;
constexpr std::uint32_t Records = 17000;
constexpr std::uint32_t Lanes = 64;
constexpr std::uint32_t Format32Float = 22;
constexpr std::uint32_t Type2D = 9;
constexpr std::uint32_t ExtraTextures = 4;
constexpr std::size_t PageBytes = 65536;
constexpr std::size_t TableBytes = (static_cast<std::size_t>(Records) * Stride + PageBytes - 1u) / PageBytes * PageBytes;
constexpr std::size_t TexturesOffset = TableBytes;
constexpr std::size_t TextureBlockBytes = (static_cast<std::size_t>(Records + ExtraTextures) * TextureBytes + PageBytes - 1u) / PageBytes * PageBytes;
constexpr std::size_t BlockBytes = TexturesOffset + TextureBlockBytes;

alignas(256) std::array<std::uint32_t, Records> Keys{};
alignas(256) std::array<std::uint32_t, Lanes * 4> Output{};
alignas(256) std::array<std::uint32_t, 32> Srt{};

alignas(256) constexpr std::array<std::uint32_t, 28> TableCode{
    0xf4080100u, 0xfa000000u, 0xf4080200u, 0xfa000010u, 0xf4080700u, 0xfa000020u, 0x8f108202u, 0xf4200444u,
    0x20000000u, 0x9312b011u, 0xf42c0802u, 0x24000000u, 0x360200bfu, 0x7e020d01u, 0x060202f0u, 0x100202ffu,
    0x3c800000u, 0x7e0402ffu, 0x3e000000u, 0xf09c8f08u, 0x01090401u, 0x7e120202u, 0x34101286u, 0x4a101100u,
    0x34101084u, 0xe0781000u, 0x80070408u, 0xbf810000u,
};

alignas(256) constexpr std::array<std::uint32_t, 7> StoreCode{
    0x7e020d00u, 0x082802f7u, 0x7e3c0300u, 0x7e3e0280u, 0xf0201108u, 0x0001141eu, 0xbf810000u,
};

constexpr std::array<std::uint32_t, 4> PointClamp{0x92u, (4u * 256u) << 12u, 0u, 0u};

std::uint64_t AddressOf(const void* data) {
    return static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(data));
}

std::array<std::uint32_t, 4> Image(const void* texels, std::uint32_t width) {
    const auto address = AddressOf(texels);
    return {static_cast<std::uint32_t>(address >> 8u), static_cast<std::uint32_t>((address >> 40u) & 0xffu) | (Format32Float << 20u) | (((width - 1u) & 3u) << 30u), ((width - 1u) >> 2u) | ((Height - 1u) << 14u) | (1u << 31u), 0xfacu | (Type2D << 28u)};
}

std::array<std::uint32_t, 4> Buffer(const void* base, std::uint32_t bytes) {
    const auto address = AddressOf(base);
    return {static_cast<std::uint32_t>(address), static_cast<std::uint32_t>((address >> 32u) & 0xffffu), bytes, 0x31016facu};
}

class GuestBlock {
public:
    GuestBlock() {
#ifdef _WIN32
        block = static_cast<std::uint8_t*>(GuestArena::GuestArenaAllocate_nid_postfix(BlockBytes, PageBytes));
        if (block != nullptr) GuestArena::GuestArenaCommit_nid_postfix(block, BlockBytes, PAGE_READWRITE, BlockBytes);
#else
        constexpr std::uintptr_t alignment = PageBytes;
        void* mapped = mmap(nullptr, BlockBytes + alignment, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (mapped != MAP_FAILED) {
            const auto begin = reinterpret_cast<std::uintptr_t>(mapped);
            const auto aligned = (begin + alignment - 1) & ~(alignment - 1);
            if (aligned != begin) munmap(mapped, aligned - begin);
            if (aligned + BlockBytes != begin + BlockBytes + alignment) munmap(reinterpret_cast<void*>(aligned + BlockBytes), begin + alignment - aligned);
            block = reinterpret_cast<std::uint8_t*>(aligned);
            GuestWriteWatch::GuestWriteWatchRegister_nid_postfix(block, BlockBytes);
        }
#endif
        Require(block != nullptr, "image table layout memo: cannot allocate the guest block");
        GuestAllocations::Mutation().Add(block, BlockBytes, true, true, true);
    }

    GuestBlock(const GuestBlock&) = delete;
    GuestBlock& operator=(const GuestBlock&) = delete;

    ~GuestBlock() {
        GuestAllocations::Mutation().Remove(block);
#ifdef _WIN32
        GuestArena::GuestArenaReset_nid_postfix(block, BlockBytes);
        GuestArena::GuestArenaRelease_nid_postfix(block, BlockBytes);
#else
        munmap(block, BlockBytes);
        GuestWriteWatch::GuestWriteWatchUnregister_nid_postfix(block, BlockBytes);
#endif
    }

    std::uint32_t* Table() const { return reinterpret_cast<std::uint32_t*>(block); }
    float* Texels(std::uint32_t texture) const { return reinterpret_cast<float*>(block + TexturesOffset + static_cast<std::size_t>(texture) * TextureBytes); }

private:
    std::uint8_t* block = nullptr;
};

void SetRecord(const GuestBlock& table, std::uint32_t record, const float* texels, std::uint32_t width) {
    auto* words = table.Table() + static_cast<std::size_t>(record) * (Stride / 4u);
    std::fill(words, words + Stride / 4u, 0u);
    std::copy(PointClamp.begin(), PointClamp.end(), words);
    const auto image = Image(texels, width);
    std::copy(image.begin(), image.end(), words + 4);
}

void Fill(float* texels, float bias) {
    for (std::uint32_t texel = 0; texel < Wide * Height; ++texel) texels[texel] = bias + static_cast<float>(texel);
}

void FillTable(const GuestBlock& block, std::uint32_t pair) {
    for (std::uint32_t texture = 0; texture < Records + ExtraTextures; ++texture) Fill(block.Texels(texture), 0.25f + static_cast<float>(texture) * 100.0f);
    for (std::uint32_t record = 2; record < Records; ++record) SetRecord(block, record, block.Texels(record), Wide);
    SetRecord(block, 0, block.Texels(pair), Wide);
    SetRecord(block, 1, block.Texels(pair), Narrow);
    for (std::uint32_t key = 0; key < Records; ++key) Keys[key] = key;
    const auto srt = Buffer(block.Table(), Records * Stride);
    const auto keys = Buffer(Keys.data(), static_cast<std::uint32_t>(sizeof(Keys)));
    const auto output = Buffer(Output.data(), static_cast<std::uint32_t>(sizeof(Output)));
    std::copy(srt.begin(), srt.end(), Srt.begin());
    std::copy(keys.begin(), keys.end(), Srt.begin() + 4);
    std::copy(output.begin(), output.end(), Srt.begin() + 8);
}

ShaderRecompiler::RecompileResult Compile(AgcDriver::VulkanDevice& device, const GuestBlock& table) {
    const auto srtAddress = AddressOf(Srt.data());
    const std::array<std::uint32_t, 2> userData{static_cast<std::uint32_t>(srtAddress), static_cast<std::uint32_t>(srtAddress >> 32u)};
    const std::span<const std::uint32_t> code(TableCode);
    const std::span<const std::uint32_t> words(table.Table(), static_cast<std::size_t>(Records) * Stride / 4u);
    const std::array<ShaderRecompiler::MemoryRegion, 4> memory{{
        {AddressOf(code.data()), std::as_bytes(code)},
        {srtAddress, std::as_bytes(std::span(Srt))},
        {AddressOf(words.data()), std::as_bytes(words)},
        {AddressOf(Keys.data()), std::as_bytes(std::span(Keys))},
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
    Require(binding != result.bindings.end() && binding->guestDescriptor.size() == static_cast<std::size_t>(Records) * 8u, "image table layout memo: the shader does not bind the whole table (" + std::to_string(binding != result.bindings.end() ? binding->guestDescriptor.size() / 8u : 0u) + " of " + std::to_string(Records) + " records bound)");
    return result;
}

void Store(AgcDriver::VulkanDevice& device, const float* texels, std::uint32_t width) {
    std::vector<std::uint32_t> userData(16, 0u);
    const auto image = Image(texels, width);
    std::copy(image.begin(), image.end(), userData.begin() + 4);
    const std::span<const std::uint32_t> code(StoreCode);
    const std::array<ShaderRecompiler::MemoryRegion, 1> memory{{{AddressOf(code.data()), std::as_bytes(code)}}};
    const ShaderRecompiler::ShaderComputeStageInfo compute{{Lanes, 1, 1}, 0u, {false, false, false}, false, 1};
    ShaderRecompiler::RecompileRequest request{
        {ShaderStage::Compute, AddressOf(code.data()), code, 0, {}},
        {32, 0, userData, compute, std::nullopt, std::nullopt, memory},
        device.Target(),
        {0, 0, 0, 128}
    };
    request.useCache = false;
    const auto result = ShaderRecompiler::Recompile(request);
    device.Dispatch(result, 1, 1, 1, {}, AddressOf(code.data()));
    device.WaitIdle();
}

std::vector<std::uint32_t> Dispatch(AgcDriver::VulkanDevice& device, const ShaderRecompiler::RecompileResult& result, std::uint32_t record) {
    Keys[0] = record;
    std::fill(Output.begin(), Output.end(), 0xdeadbeefu);
    AgcDriver::GuestMemory::BumpCollectEpoch();
    device.Dispatch(result, 1, 1, 1, {}, AddressOf(TableCode.data()));
    device.WaitIdle();
    std::vector<std::uint32_t> red(Lanes);
    for (std::uint32_t lane = 0; lane < Lanes; ++lane) red[lane] = Output[lane * 4u];
    return red;
}

std::vector<std::uint32_t> Row(const float* texels, std::uint32_t width) {
    std::vector<std::uint32_t> row(Lanes);
    for (std::uint32_t lane = 0; lane < Lanes; ++lane) row[lane] = std::bit_cast<std::uint32_t>(texels[lane * width / Lanes]);
    return row;
}

std::vector<float> Stored(std::uint32_t width) {
    std::vector<float> texels(width);
    for (std::uint32_t x = 0; x < width; ++x) texels[x] = -4.0f - static_cast<float>(x);
    return texels;
}

struct Memo {
    std::uint64_t hits;
    std::uint64_t misses;
};

Memo MemoNow() {
    const auto stats = AgcDriver::Graphics::PersistentTableCounted();
    return {stats.layoutHits, stats.layoutMisses};
}

void RunScenario(AgcDriver::VulkanDevice& device, const GuestBlock& block, std::uint32_t pair, bool memoOff, bool persistent) {
    using AgcDriver::Graphics::RuntimeSwitch;
    AgcDriver::Graphics::RuntimeSwitches::Assign(RuntimeSwitch::NoSharedLayoutMemo, memoOff);
    const std::string mode = std::string(memoOff ? "memo off" : "memo on") + ": ";
    std::printf("image table layout memo: %s\n", memoOff ? "the shared memo switched off" : "the shared memo on");
    FillTable(block, pair);
    const auto result = Compile(device, block);

    const auto start = MemoNow();
    const auto startStats = AgcDriver::Graphics::PersistentTableCounted();
    Require(Dispatch(device, result, 1) == Row(block.Texels(pair), Wide), "image table layout memo: " + mode + "with no write and no depth surface, the narrow variant did not borrow the wide one");
    const auto first = MemoNow();
    Require(Dispatch(device, result, 1) == Row(block.Texels(pair), Wide), "image table layout memo: " + mode + "the narrow variant of the same table in the next epoch did not borrow the wide one");
    const auto second = MemoNow();
    Require(Dispatch(device, result, 5) == Row(block.Texels(5), Wide), "image table layout memo: " + mode + "an entry outside the family sampled the wrong texels");

    Store(device, block.Texels(pair), Narrow);
    const auto narrow = Stored(Narrow);
    const auto before = MemoNow();
    Require(Dispatch(device, result, 0) == Row(narrow.data(), Narrow), "image table layout memo: " + mode + "after a write of the narrow variant, the wide variant of a table whose families the memo holds did not borrow it");
    const auto afterNarrow = MemoNow();

    Store(device, block.Texels(pair), Wide);
    const auto wide = Stored(Wide);
    Require(Dispatch(device, result, 1) == Row(wide.data(), Wide), "image table layout memo: " + mode + "after a write of the wide variant, the narrow variant of a table whose families the memo holds did not borrow it");
    const auto afterWide = MemoNow();

    const std::uint32_t spare = Records + 2;
    SetRecord(block, 1, block.Texels(spare), Wide);
    const auto moved = Compile(device, block);
    const auto beforeMoved = AgcDriver::Graphics::PersistentTableCounted();
    Require(Dispatch(device, moved, 1) == Row(block.Texels(spare), Wide), "image table layout memo: " + mode + "a record pointed at another texture still borrowed from its old family");
    const auto afterMoved = AgcDriver::Graphics::PersistentTableCounted();
    if (persistent && !memoOff) Require(afterMoved.reuseBuilds > beforeMoved.reuseBuilds && afterMoved.reuseStamped == beforeMoved.reuseStamped, "image table layout memo: a build of a table with a changed record counted as one the last build could serve");
    Require(Dispatch(device, moved, 0) == Row(wide.data(), Wide), "image table layout memo: " + mode + "the record left alone in its family sampled the wrong texels");
    if (persistent && !memoOff) Require(AgcDriver::Graphics::PersistentTableCounted().reuseStamped > afterMoved.reuseStamped, "image table layout memo: the same table built again did not count as one the last build could serve");    const auto afterMove = MemoNow();

    const std::uint32_t otherSpare = Records + 3;
    SetRecord(block, 9, block.Texels(otherSpare), Wide);
    const auto other = Compile(device, block);
    Require(Dispatch(device, other, 9) == Row(block.Texels(otherSpare), Wide), "image table layout memo: " + mode + "a record changed outside the family sampled the wrong texels");
    const auto afterOther = MemoNow();

    const auto looked = [](const Memo& from, const Memo& to) { return (to.hits - from.hits) + (to.misses - from.misses); };
    if (memoOff || !persistent) {
        Require(looked(start, afterOther) == 0u, "image table layout memo: " + mode + "the shared memo was consulted although it is off or the table is not built through the persistent path");
        const auto offStats = AgcDriver::Graphics::PersistentTableCounted();
        Require(offStats.indexUsed == startStats.indexUsed && offStats.indexRebuilt == startStats.indexRebuilt, "image table layout memo: " + mode + "the record index was used without the shared memo");
        return;
    }
    Require(looked(start, first) >= 1u, "image table layout memo: the first build of a table over 16,384 entries did not consult the shared memo");
    Require(second.hits > first.hits && second.misses == first.misses, "image table layout memo: the same table in the next epoch did not hit the memo (hits " + std::to_string(second.hits - first.hits) + ", misses " + std::to_string(second.misses - first.misses) + ")");
    Require(afterNarrow.hits > before.hits && afterNarrow.misses == before.misses, "image table layout memo: the build after a write of the narrow variant did not hit the memo, so the test no longer proves that the representative is chosen again on a hit");
    Require(afterWide.hits > afterNarrow.hits && afterWide.misses == afterNarrow.misses, "image table layout memo: the build after a write of the wide variant did not hit the memo");
    Require(afterMove.misses > afterWide.misses, "image table layout memo: a table with a record pointed elsewhere hit the memo of the old table");
    Require(afterOther.misses > afterMove.misses, "image table layout memo: a table with a changed record outside the family hit the memo of the old table");
    const auto endStats = AgcDriver::Graphics::PersistentTableCounted();
    Require(endStats.indexMismatched == 0u, "image table layout memo: the record index named a record the hash lookup does not (" + std::to_string(endStats.indexMismatched) + " entries)");
    if (std::getenv("APS5_PERSIST_TABLE_MIB") != nullptr) Require(endStats.records < Records, "image table layout memo: no record was evicted under the small byte cap (" + std::to_string(endStats.records) + " held)");
    if (std::getenv("APS5_PERSIST_TABLE_MIB") == nullptr) Require(endStats.indexUsed > startStats.indexUsed && endStats.indexAvoided > startStats.indexAvoided, "image table layout memo: no build of the unchanged table followed the record index");
    if (AgcDriver::Graphics::RuntimeSwitches::Set(RuntimeSwitch::VerifyPersistTables)) {
        const auto stats = AgcDriver::Graphics::PersistentTableCounted();
        Require(stats.layoutVerified >= afterOther.hits - start.hits && stats.layoutMismatched == 0u, "image table layout memo: the memo's families and partners differed from a fresh computation (" + std::to_string(stats.layoutMismatched) + " of " + std::to_string(stats.layoutVerified) + " verified hits)");
    }
    std::printf("image table layout memo: hits %llu, misses %llu over the scenario\n", static_cast<unsigned long long>(afterOther.hits - start.hits), static_cast<unsigned long long>(afterOther.misses - start.misses));
}

}

int main() {
#ifdef _WIN32
    _putenv_s("APS5_NO_FAST_REVALIDATE", "1");
#else
    setenv("APS5_NO_FAST_REVALIDATE", "1", 1);
#endif
    try {
        const auto device = OpenVulkanTestDevice();
        if (!device) return VulkanTestSkipped;
        if (!AgcDriver::GuestMemory::WriteWatched()) {
            std::puts("guest memory has no write watch: the image table layout memo test is skipped");
            return VulkanTestSkipped;
        }
        const bool persistent = std::getenv("APS5_NO_PERSIST_TABLES") == nullptr;
        AgcDriver::Graphics::SetPersistentTableMinimumEntriesForTest(Records);
        GuestBlock block;
        RunScenario(*device, block, Records, false, persistent);
        RunScenario(*device, block, Records + 1, true, persistent);
        AgcDriver::Graphics::RuntimeSwitches::Assign(AgcDriver::Graphics::RuntimeSwitch::NoSharedLayoutMemo, false);
        AgcDriver::Graphics::SetPersistentTableMinimumEntriesForTest(0);
        std::puts("image table layout memo tests passed");
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
