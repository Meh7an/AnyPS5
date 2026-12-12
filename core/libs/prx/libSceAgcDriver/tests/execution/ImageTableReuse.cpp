#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Execution/include/VulkanDevice.hpp"
#include "prx/libSceAgcDriver/Graphics/include/DepthSurface.hpp"
#include "prx/libSceAgcDriver/Graphics/include/GuestBufferMemory.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Recorder.hpp"
#include "prx/libSceAgcDriver/Graphics/include/RuntimeSwitches.hpp"
#include "prx/libSceAgcDriver/Graphics/include/ShaderResources.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Texture.hpp"
#include "prx/libSceAgcDriver/Graphics/include/TextureService.hpp"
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
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <vector>

namespace {

using AgcDriver::Graphics::Require;
using ShaderRecompiler::ShaderStage;

constexpr std::uint32_t Width = 64;
constexpr std::uint32_t Height = 4;
constexpr std::uint32_t TextureBytes = Width * Height * 4;
constexpr std::uint32_t Stride = 48;
constexpr std::uint32_t Records = 48;
constexpr std::uint32_t Moved = 64;
constexpr std::uint32_t Viewed = 32;
constexpr std::uint32_t EntryLimit = 4;
constexpr std::uint32_t Lanes = 64;
constexpr std::uint32_t Format32Float = 22;
constexpr std::uint32_t Format32UInt = 20;
constexpr std::uint32_t Type2D = 9;
constexpr std::size_t TexturesOffset = 65536;
constexpr std::size_t BlockBytes = TexturesOffset + 2 * 65536;
constexpr std::size_t UnimportableBytes = BlockBytes - 256;
constexpr std::uint64_t CpuWriteResolutions = 1;
constexpr std::uint64_t TexturesPerPage = 4096 / TextureBytes;
constexpr std::uint32_t RetakenEntry = 0;
constexpr float RetakenClearDepth = 0.0625f;
constexpr float LoadedDepth = 0.75f;

bool chained = false;
bool HeapPath = false;

std::uint64_t HeapPinnedBytes(const AgcDriver::VulkanDevice& device) {
    const auto* service = device.BindlessService();
    return service != nullptr ? service->Totals().pinnedBytes : 0u;
}

alignas(256) std::array<std::uint32_t, Records> Keys = [] { std::array<std::uint32_t, Records> keys{}; for (std::uint32_t key = 0; key < Records; ++key) keys[key] = key; return keys; }();
alignas(256) std::array<std::uint32_t, Lanes * 4> Output{};
alignas(256) std::array<std::uint32_t, 32> Srt{};

alignas(256) constexpr std::array<std::uint32_t, 28> TableCode{
    0xf4080100u, 0xfa000000u, 0xf4080200u, 0xfa000010u, 0xf4080700u, 0xfa000020u, 0x8f108202u, 0xf4200444u,
    0x20000000u, 0x9312b011u, 0xf42c0802u, 0x24000000u, 0x360200bfu, 0x7e020d01u, 0x060202f0u, 0x100202ffu,
    0x3c800000u, 0x7e0402ffu, 0x3e000000u, 0xf09c8f08u, 0x01090401u, 0x7e120202u, 0x34101286u, 0x4a101100u,
    0x34101084u, 0xe0781000u, 0x80070408u, 0xbf810000u,
};

alignas(256) constexpr std::array<std::uint32_t, 28> DccTableCode{
    0xf4080100u, 0xfa000000u, 0xf4080200u, 0xfa000010u, 0xf4080700u, 0xfa000020u, 0x8f108202u, 0xf4200444u,
    0x20000000u, 0x9312b011u, 0xf4300802u, 0x24000000u, 0x360200bfu, 0x7e020d01u, 0x060202f0u, 0x100202ffu,
    0x3c800000u, 0x7e0402ffu, 0x3e000000u, 0xf09c0f08u, 0x01090401u, 0x7e120202u, 0x34101286u, 0x4a101100u,
    0x34101084u, 0xe0781000u, 0x80070408u, 0xbf810000u,
};

alignas(256) constexpr std::array<std::uint32_t, 30> DirectSamplerTableCode{
    0xf4080100u, 0xfa000000u, 0xf4080200u, 0xfa000010u, 0xf4080700u, 0xfa000020u, 0xf4080300u, 0xfa000030u,
    0x8f108202u, 0xf4200444u, 0x20000000u, 0x9312b011u, 0xf42c0802u, 0x24000000u, 0x360200bfu, 0x7e020d01u,
    0x060202f0u, 0x100202ffu, 0x3c800000u, 0x7e0402ffu, 0x3e000000u, 0xf09c8f08u, 0x00690401u, 0x7e120202u,
    0x34101286u, 0x4a101100u, 0x34101084u, 0xe0781000u, 0x80070408u, 0xbf810000u,
};

bool DccShader = false;
bool DirectSamplerShader = false;

std::span<const std::uint32_t> CurrentCode() {
    if (DirectSamplerShader) return DirectSamplerTableCode;
    if (DccShader) return DccTableCode;
    return TableCode;
}

alignas(256) constexpr std::array<std::uint32_t, 7> StoreCode{
    0x7e020d00u, 0x082802f7u, 0x7e3c0300u, 0x7e3e0280u, 0xf0201108u, 0x0001141eu, 0xbf810000u,
};

alignas(256) constexpr std::array<std::uint32_t, 7> RestoreCode{
    0x7e020d00u, 0x082802f6u, 0x7e3c0300u, 0x7e3e0280u, 0xf0201108u, 0x0001141eu, 0xbf810000u,
};

constexpr std::array<std::uint32_t, 4> PointClamp{0x92u, (4u * 256u) << 12u, 0u, 0u};

std::uint64_t AddressOf(const void* data) {
    return static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(data));
}

std::array<std::uint32_t, 4> ImageWithFormat(const void* texels, std::uint32_t height, std::uint32_t format) {
    const auto address = AddressOf(texels);
    return {static_cast<std::uint32_t>(address >> 8u), static_cast<std::uint32_t>((address >> 40u) & 0xffu) | (format << 20u) | (((Width - 1u) & 3u) << 30u), ((Width - 1u) >> 2u) | ((height - 1u) << 14u) | (1u << 31u), 0xfacu | (Type2D << 28u)};
}

std::array<std::uint32_t, 4> ImageWithHeight(const void* texels, std::uint32_t height) {
    return ImageWithFormat(texels, height, Format32Float);
}

std::array<std::uint32_t, 4> Image(const void* texels) {
    return ImageWithHeight(texels, Height);
}

std::array<std::uint32_t, 4> Buffer(const void* base, std::uint32_t bytes) {
    const auto address = AddressOf(base);
    return {static_cast<std::uint32_t>(address), static_cast<std::uint32_t>((address >> 32u) & 0xffffu), bytes, 0x31016facu};
}

class GuestBlock {
public:
    explicit GuestBlock(std::size_t registered = BlockBytes) : registered(registered) {
#ifdef _WIN32
        block = static_cast<std::uint8_t*>(GuestArena::GuestArenaAllocate_nid_postfix(BlockBytes, 65536));
        if (block != nullptr) GuestArena::GuestArenaCommit_nid_postfix(block, BlockBytes, PAGE_READWRITE, BlockBytes);
#else
        constexpr std::uintptr_t alignment = 65536;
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
        Require(block != nullptr, "image table reuse: cannot allocate the guest block");
        GuestAllocations::Mutation().Add(block, registered, true, true, true);
    }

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
    std::size_t Registered() const { return registered; }

private:
    std::size_t registered = BlockBytes;
    std::uint8_t* block = nullptr;
};

#ifdef _WIN32
class ZeroableBlock {
public:
    static constexpr std::size_t Granule = 65536;
    static constexpr std::size_t Bytes = 2 * Granule;

    ZeroableBlock() {
        base = static_cast<std::uint8_t*>(GuestArena::GuestArenaAllocate_nid_postfix(Bytes, Granule));
        Require(base != nullptr, "image table reuse: cannot allocate the zeroable block");
        GuestArena::GuestArenaCommit_nid_postfix(base, Bytes, PAGE_READWRITE, Granule);
        GuestAllocations::Mutation().Add(base, Bytes, true, true, true);
    }

    ~ZeroableBlock() {
        GuestAllocations::Mutation().Remove(base);
        GuestArena::GuestArenaReset_nid_postfix(base, Bytes);
        GuestArena::GuestArenaRelease_nid_postfix(base, Bytes);
    }

    ZeroableBlock(const ZeroableBlock&) = delete;
    ZeroableBlock& operator=(const ZeroableBlock&) = delete;
    std::uint8_t* Base() const { return base; }
    float* Texels() const { return reinterpret_cast<float*>(base); }

private:
    std::uint8_t* base = nullptr;
};
#endif

void SetRecord(const GuestBlock& block, std::uint32_t record, std::uint32_t texture, const GuestBlock* texels = nullptr) {
    auto* words = block.Table() + record * (Stride / 4u);
    std::fill(words, words + Stride / 4u, 0u);
    std::copy(PointClamp.begin(), PointClamp.end(), words);
    const auto image = Image((texels != nullptr ? *texels : block).Texels(texture));
    std::copy(image.begin(), image.end(), words + 4);
}

void Fill(const GuestBlock& block, std::uint32_t texture, float bias) {
    for (std::uint32_t texel = 0; texel < Width * Height; ++texel) block.Texels(texture)[texel] = bias + static_cast<float>(texture) * 100.0f + static_cast<float>(texel);
}

ShaderRecompiler::RecompileResult Compile(AgcDriver::VulkanDevice& device, const GuestBlock& block, const std::uint32_t* srt = Srt.data(), const std::uint32_t* keys = Keys.data()) {
    const auto srtAddress = AddressOf(srt);
    const std::array<std::uint32_t, 2> userData{static_cast<std::uint32_t>(srtAddress), static_cast<std::uint32_t>(srtAddress >> 32u)};
    const std::span<const std::uint32_t> code(CurrentCode());
    const std::span<const std::uint32_t> table(block.Table(), Records * Stride / 4u);
    const std::array<ShaderRecompiler::MemoryRegion, 4> memory{{
        {AddressOf(code.data()), std::as_bytes(code)},
        {srtAddress, std::as_bytes(std::span(srt, Srt.size()))},
        {AddressOf(table.data()), std::as_bytes(table)},
        {AddressOf(keys), std::as_bytes(std::span(keys, Keys.size()))},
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
    HeapPath = result.bindlessHeap;
    if (HeapPath) Require(binding == result.bindings.end(), "image table reuse: the heap-lowered shader also binds an image table");
    else Require(binding != result.bindings.end() && binding->guestDescriptor.size() == static_cast<std::size_t>(Records) * 8u, "image table reuse: the shader does not bind the whole table");
    return result;
}

void SetOutput(const void* output) {
    const auto view = Buffer(output, static_cast<std::uint32_t>(sizeof(Output)));
    std::copy(view.begin(), view.end(), Srt.begin() + 8);
}

void Store(AgcDriver::VulkanDevice& device, const GuestBlock& block, std::uint32_t texture, std::span<const std::uint32_t> code = StoreCode, std::uint32_t format = Format32Float) {
    std::vector<std::uint32_t> userData(16, 0u);
    const auto image = ImageWithFormat(block.Texels(texture), Height, format);
    std::copy(image.begin(), image.end(), userData.begin() + 4);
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

bool LazyHeapPath() {
    const char* value = std::getenv("APS5_BINDLESS_LAZY");
    return HeapPath && value != nullptr && std::string(value) == "1";
}

bool NullSampleWord(std::uint32_t word) {
    return word == 0u || word == 1u || word == std::bit_cast<std::uint32_t>(1.0f);
}

std::vector<std::uint32_t> DispatchOnce(AgcDriver::VulkanDevice& device, const ShaderRecompiler::RecompileResult& result, std::uint32_t record) {
    Keys[0] = record;
    std::fill(Output.begin(), Output.end(), 0xdeadbeefu);
    {
        std::unique_lock gpu(AgcDriver::GuestMemory::GpuMutex(), std::defer_lock);
        if (DccShader) gpu.lock();
        device.Dispatch(result, 1, 1, 1, {}, AddressOf(CurrentCode().data()));
    }
    device.WaitIdle();
    std::vector<std::uint32_t> red(Lanes);
    for (std::uint32_t lane = 0; lane < Lanes; ++lane) red[lane] = Output[lane * 4u];
    return red;
}

std::vector<std::uint32_t> Dispatch(AgcDriver::VulkanDevice& device, const ShaderRecompiler::RecompileResult& result, std::uint32_t record) {
    if (!LazyHeapPath()) return DispatchOnce(device, result, record);
    const auto first = DispatchOnce(device, result, record);
    const auto second = DispatchOnce(device, result, record);
    for (std::size_t word = 0; word < first.size(); ++word) Require(first[word] == second[word] || NullSampleWord(first[word]), "image table reuse, lazy: the first dispatch read a word that is neither the null sample nor the resolved one");
    return second;
}

std::vector<std::uint32_t> Row(const float* texels) {
    std::vector<std::uint32_t> row(Lanes);
    for (std::uint32_t lane = 0; lane < Lanes; ++lane) row[lane] = std::bit_cast<std::uint32_t>(texels[lane % Width]);
    return row;
}

struct Step {
    std::uint64_t reused;
    std::uint64_t resolved;
};

Step Since(const AgcDriver::Graphics::ImageTableReuseCounts& before) {
    const auto now = AgcDriver::Graphics::ImageTableReuses();
    return {now.reused - before.reused, now.resolved - before.resolved};
}

bool PersistentSuite() {
    const char* text = std::getenv("APS5_PERSIST_TABLE_MIN_ENTRIES");
    return text != nullptr && std::strtoull(text, nullptr, 10) <= Records && std::getenv("APS5_NO_PERSIST_TABLES") == nullptr;
}

void ExpectWrites(const AgcDriver::Graphics::ImageTableReuseCounts& before, std::uint64_t kept, std::uint64_t made, const std::string& what) {
    if (PersistentSuite()) return;
    static const bool keptSets = std::getenv("APS5_KEPT_DESCRIPTOR_SETS") == nullptr || std::string(std::getenv("APS5_KEPT_DESCRIPTOR_SETS")) != "0";
    const auto now = AgcDriver::Graphics::ImageTableReuses();
    const auto keptNow = now.writesKept - before.writesKept;
    const auto madeNow = now.writesMade - before.writesMade;
    if (HeapPath) {
        Require(keptNow == 0u && madeNow == 0u, "image table reuse: " + what + ": the heap path recorded per-draw table descriptors");
        return;
    }
    if (chained) {
        Require(keptNow == 0u && madeNow == 0u, "image table reuse: " + what + ": table descriptors were recorded for a set from the shared pool chain");
        return;
    }
    if (!keptSets) {
        Require(keptNow == 0u && madeNow == kept + made, "image table reuse: " + what + ": table descriptors were kept with kept sets turned off");
        return;
    }
    Require(keptNow == kept && madeNow == made, "image table reuse: " + what + ": " + std::to_string(keptNow) + " table descriptor writes kept and " + std::to_string(madeNow) + " made, expected " + std::to_string(kept) + " and " + std::to_string(made));
}

void Expect(const AgcDriver::Graphics::ImageTableReuseCounts& before, std::uint64_t reused, std::uint64_t resolved, const std::string& what) {
    if (PersistentSuite()) return;
    const auto step = Since(before);
    if (HeapPath) reused = resolved = 0u;
    Require(step.reused == reused && step.resolved == resolved, "image table reuse: " + what + ": " + std::to_string(step.reused) + " reused and " + std::to_string(step.resolved) + " resolved tables, expected " + std::to_string(reused) + " and " + std::to_string(resolved));
}

void RunImageStore(AgcDriver::VulkanDevice& device, const GuestBlock& block) {
    for (std::uint32_t texture = 0; texture < Records; ++texture) {
        Fill(block, texture, 0.125f);
        SetRecord(block, texture, texture);
    }
    const auto srt = Buffer(block.Table(), Records * Stride);
    std::copy(srt.begin(), srt.end(), Srt.begin());
    const auto result = Compile(device, block);
    AgcDriver::GuestMemory::BumpCollectEpoch();
    const auto before = AgcDriver::Graphics::ImageTableReuses();
    Require(Dispatch(device, result, 25) == Row(block.Texels(25)), "image table reuse: the table before an image store sampled the wrong entry");
    Require(Dispatch(device, result, 27) == Row(block.Texels(27)), "image table reuse: the table resolved again before an image store sampled the wrong entry");
    Require(Dispatch(device, result, 23) == Row(block.Texels(23)), "image table reuse: the table reused before an image store sampled the wrong entry");
    Store(device, block, 23);
    std::vector<float> stored(Width);
    for (std::uint32_t x = 0; x < Width; ++x) stored[x] = -4.0f - static_cast<float>(x);
    Require(Dispatch(device, result, 23) == Row(stored.data()), "image table reuse: an entry an image store left results pending over kept its old texels");
    Expect(before, 3 - CpuWriteResolutions, CpuWriteResolutions + 1, "CPU writes to a new table's 64 KiB block, then an image store leaving results pending over an entry");
    AgcDriver::Graphics::StorageTexture::FlushPending(AddressOf(block.Texels(23)), TextureBytes, nullptr, "test");
    device.WaitIdle();
    Require(Row(block.Texels(23)) == Row(stored.data()), "image table reuse: the image store wrote the wrong values");
}

void RunUntrackedImageTableMutation(AgcDriver::VulkanDevice& device, const GuestBlock& block) {
    alignas(256) static std::array<std::array<float, Width * Height>, Records> pixels;
    for (std::uint32_t record = 0; record < Records; ++record) {
        auto& image = pixels[record];
        for (std::size_t i = 0; i < image.size(); ++i) image[i] = static_cast<float>(record * image.size() + i);
        Require(AgcDriver::GuestMemory::CollectWrites(AddressOf(image.data()), sizeof(image)) == 0, "image table mutation: the source unexpectedly has a write generation");
        SetRecord(block, record, record);
        const auto entry = Image(image.data());
        std::copy(entry.begin(), entry.end(), block.Table() + record * (Stride / 4u) + 4);
        Keys[record] = record;
    }
    const auto table = Buffer(block.Table(), Records * Stride);
    const auto keys = Buffer(Keys.data(), static_cast<std::uint32_t>(sizeof(Keys)));
    std::copy(table.begin(), table.end(), Srt.begin());
    std::copy(keys.begin(), keys.end(), Srt.begin() + 4);
    SetOutput(Output.data());
    const auto result = Compile(device, block);
    constexpr std::uint32_t changed = 13;
    constexpr std::uint32_t neighbor = changed + 1;
    const auto original = Row(pixels[changed].data());
    Require(Dispatch(device, result, changed) == original, "image table mutation: the first sample of the untracked source was wrong");
    Require(Dispatch(device, result, changed) == original, "image table mutation: an unchanged source returned different texels");
    for (auto& texel : pixels[changed]) texel += 0.5f;
    AgcDriver::GuestMemory::BumpCollectEpoch();
    Require(AgcDriver::GuestMemory::CollectWrites(AddressOf(pixels[changed].data()), sizeof(pixels[changed])) == 0, "image table mutation: the CPU store unexpectedly supplied a write generation");
    Require(Dispatch(device, result, changed) == Row(pixels[changed].data()), "image table mutation: the texture contained stale texels after an untracked CPU write and epoch change");
    Require(Dispatch(device, result, neighbor) == Row(pixels[neighbor].data()), "image table mutation: an adjacent descriptor returned the changed image");
}

bool RunEntryMemo(AgcDriver::VulkanDevice& device, const GuestBlock& block, const GuestBlock& plain) {
    using AgcDriver::Graphics::ShaderResources;
    namespace RuntimeSwitches = AgcDriver::Graphics::RuntimeSwitches;
    using AgcDriver::Graphics::RuntimeSwitch;
    const auto& context = device.graphicsContext();
    auto* srt = block.Table() + 1024u;
    auto* keys = block.Table() + 2048u;
    auto* output = block.Table() + 4096u;
    for (std::uint32_t texture = 0; texture < Records; ++texture) {
        Fill(plain, texture, 0.375f);
        SetRecord(block, texture, texture, &plain);
    }
    for (std::uint32_t key = 0; key < Records; ++key) keys[key] = key;
    const auto table = Buffer(block.Table(), Records * Stride);
    const auto keyView = Buffer(keys, static_cast<std::uint32_t>(sizeof(Keys)));
    const auto outputView = Buffer(output, static_cast<std::uint32_t>(sizeof(Output)));
    std::copy(table.begin(), table.end(), srt);
    std::copy(keyView.begin(), keyView.end(), srt + 4);
    std::copy(outputView.begin(), outputView.end(), srt + 8);
    const auto program = Compile(device, block, srt, keys);
    AgcDriver::GuestMemory::BumpCollectEpoch();
    const AgcDriver::Graphics::CompiledShader shader{ShaderStage::Compute, &program, 0};
    std::lock_guard gpu(AgcDriver::GuestMemory::GpuMutex());
    struct Built {
        std::shared_ptr<ShaderResources> resources;
        std::uint64_t reused = 0;
        std::uint64_t resolved = 0;
        std::uint64_t memoHits = 0;
    };
    const auto make = [&](const std::string& what) {
        const auto before = AgcDriver::Graphics::ImageTableReuses();
        Built built{std::make_shared<ShaderResources>(context, shader)};
        const auto after = AgcDriver::Graphics::ImageTableReuses();
        built.reused = after.reused - before.reused;
        built.resolved = after.resolved - before.resolved;
        built.memoHits = after.entryMemoHits - before.entryMemoHits;
        Require(built.resources->SampledTextures().size() == Records, "image table entry memo: " + what + ": the build does not hold one texture per table entry");
        Require(built.reused + built.resolved == 1u, "image table entry memo: " + what + ": the build reused " + std::to_string(built.reused) + " and resolved " + std::to_string(built.resolved) + " tables, not one table");
        return built;
    };
    const auto describe = [](const Built& built) { return std::to_string(built.reused) + " reused, " + std::to_string(built.resolved) + " resolved, " + std::to_string(built.memoHits) + " memo hits"; };
    const auto build = [&](std::uint64_t reused, std::uint64_t memoHits, const std::string& what) {
        auto built = make(what);
        Require(built.reused == reused && built.memoHits == memoHits, "image table entry memo: " + what + ": " + describe(built) + "; expected " + std::to_string(reused) + " reused and " + std::to_string(memoHits) + " memo hits");
        return built.resources;
    };
    const auto settle = [&](const std::string& what) {
        for (std::uint64_t attempt = 0; attempt <= CpuWriteResolutions; ++attempt) {
            auto built = make(what);
            Require(built.memoHits == 0u, "image table entry memo: " + what + ": the memo served a build before any reuse checked the cache by key (" + describe(built) + ")");
            if (built.reused == 1u) return built.resources;
        }
        Require(false, "image table entry memo: " + what + ": the table was not reused within " + std::to_string(CpuWriteResolutions + 1u) + " builds after it was resolved");
        return std::shared_ptr<ShaderResources>{};
    };
    const auto first = build(0, 0, "the first build");
    const auto second = settle("the first reuse, which checks the cache by key");
    const auto third = build(1, 1, "the next build, with no cache entry erased since the first reuse");
    Require(third->SampledTextures() == second->SampledTextures(), "image table entry memo: the build through the memo holds other textures than the reuse that checked the cache by key");
    AgcDriver::Graphics::ClearCachedTextures(device.Device());
    const auto cleared = build(0, 0, "the build after the sampled-texture cache was cleared");
    for (std::size_t texture = 0; texture < Records; ++texture) Require(cleared->SampledTextures()[texture] != first->SampledTextures()[texture], "image table entry memo: the build after the cache was cleared kept texture " + std::to_string(texture) + " of the erased entries");
    const auto again = settle("the first reuse after the clear, which checks the cache by key");
    const auto memo = build(1, 1, "the next reuse after the clear");
    Require(memo->SampledTextures() == again->SampledTextures(), "image table entry memo: the memo after the clear holds other textures than the reuse before it");
    RuntimeSwitches::Assign(RuntimeSwitch::NoTableEntryMemo, true);
    const auto control = build(1, 0, "under APS5_NO_TABLE_ENTRY_MEMO");
    RuntimeSwitches::Assign(RuntimeSwitch::NoTableEntryMemo, false);
    Require(control->SampledTextures() == again->SampledTextures(), "image table entry memo: under APS5_NO_TABLE_ENTRY_MEMO the reuse holds other textures");
    AgcDriver::Graphics::ClearCachedTextures(device.Device());
    return true;
}

bool RunReusedTableRecords(AgcDriver::VulkanDevice& device, const GuestBlock& block, const GuestBlock& plain) {
    using AgcDriver::Graphics::ShaderResources;
    const bool extended = std::getenv("APS5_NO_EXTENDED_FAST_PROOFS") == nullptr;
    const auto& context = device.graphicsContext();
    if (context.hostImportAlignment == 0 || AgcDriver::Graphics::HostImportFor(context, AddressOf(block.Table()), BlockBytes) == nullptr) {
        Require(std::getenv("ANYPS5_REQUIRE_VULKAN") == nullptr, "image table reuse records: the table block needs a host import");
        std::puts("host imports are unavailable: the records of a reused table are not tested");
        return false;
    }
    auto* srt = block.Table() + 1024u;
    auto* keys = block.Table() + 2048u;
    auto* firstOutput = block.Table() + 4096u;
    auto* secondOutput = firstOutput + Lanes * 4u;
    for (std::uint32_t texture = 0; texture < Records; ++texture) {
        Fill(plain, texture, 0.625f);
        SetRecord(block, texture, texture, &plain);
    }
    for (std::uint32_t key = 0; key < Records; ++key) keys[key] = key;
    const auto table = Buffer(block.Table(), Records * Stride);
    const auto keyView = Buffer(keys, static_cast<std::uint32_t>(sizeof(Keys)));
    std::copy(table.begin(), table.end(), srt);
    std::copy(keyView.begin(), keyView.end(), srt + 4);
    const auto firstView = Buffer(firstOutput, static_cast<std::uint32_t>(sizeof(Output)));
    std::copy(firstView.begin(), firstView.end(), srt + 8);
    const auto first = Compile(device, block, srt, keys);
    const auto secondView = Buffer(secondOutput, static_cast<std::uint32_t>(sizeof(Output)));
    std::copy(secondView.begin(), secondView.end(), srt + 8);
    const auto second = Compile(device, block, srt, keys);
    AgcDriver::GuestMemory::BumpCollectEpoch();
    const AgcDriver::Graphics::CompiledShader firstShader{ShaderStage::Compute, &first, 0};
    const AgcDriver::Graphics::CompiledShader secondShader{ShaderStage::Compute, &second, 0};
    std::lock_guard gpu(AgcDriver::GuestMemory::GpuMutex());
    const auto before = AgcDriver::Graphics::ImageTableReuses();
    auto firstResources = std::make_shared<ShaderResources>(context, firstShader);
    auto secondResources = std::make_shared<ShaderResources>(context, secondShader);
    const auto built = Since(before);
    Require(built.resolved == 1u && built.reused == 1u, "image table reuse records: the second build did not reuse the first one's table (" + std::to_string(built.reused) + " reused and " + std::to_string(built.resolved) + " resolved tables)");
    Require(firstResources->Reusable() && secondResources->Reusable(), "image table reuse records: the builds over the table are not reusable");
    ShaderResources::ProofReport report{};
    Require(secondResources->Revalidate(secondShader, &report), "image table reuse records: the build over the reused table did not prove current");
    if (extended) Require(report.path == ShaderResources::ProofPath::Fast, "image table reuse records: the build over the reused table took the full walk instead of the fast proof");
    else Require(report.path == ShaderResources::ProofPath::Full, "image table reuse records: with the extended fast proofs off the build over the reused table took the fast proof, so the test no longer reaches the case");
    Require(firstResources->Revalidate(firstShader, &report) && report.path == ShaderResources::ProofPath::Fast, "image table reuse records: the build that resolved the table did not take the fast proof");
    secondResources.reset();
    firstResources.reset();
    return true;
}

void RunPendingWriteBack(AgcDriver::VulkanDevice& device, const GuestBlock& block) {
    if (!AgcDriver::GuestMemory::WriteWatched()) return;
    for (std::uint32_t texture = 0; texture < Records; ++texture) {
        Fill(block, texture, 0.875f);
        SetRecord(block, texture, texture);
    }
    const auto srt = Buffer(block.Table(), Records * Stride);
    const auto keys = Buffer(Keys.data(), static_cast<std::uint32_t>(sizeof(Keys)));
    std::copy(srt.begin(), srt.end(), Srt.begin());
    std::copy(keys.begin(), keys.end(), Srt.begin() + 4);
    SetOutput(Output.data());
    const auto result = Compile(device, block);
    SetOutput(block.Texels(13));
    const auto writer = Compile(device, block);
    SetOutput(Output.data());
    AgcDriver::GuestMemory::BumpCollectEpoch();
    const auto before = AgcDriver::Graphics::ImageTableReuses();
    const auto old = Row(block.Texels(13));
    Require(Dispatch(device, result, 25) == Row(block.Texels(25)), "image table reuse: the table before a write-back was left pending sampled the wrong entry");
    Require(Dispatch(device, result, 13) == old, "image table reuse: the table reused before a write-back was left pending sampled the wrong entry");
    Expect(before, 2 - CpuWriteResolutions, CpuWriteResolutions, "two dispatches of a table before a write-back is left pending");
    Keys[0] = 13;
    device.Dispatch(writer, 1, 1, 1, {}, AddressOf(TableCode.data()));
    const auto& context = device.graphicsContext();
    if (AgcDriver::Graphics::HostImportCovers(context, AddressOf(block.Texels(13)), TextureBytes) || !AgcDriver::Graphics::AnyPendingCpuWrites(context) || Row(block.Texels(13)) != old) {
        device.WaitIdle();
        std::puts("a dispatch's write-back over a table entry was not left pending: a table used over a pending write-back is not tested");
        return;
    }
    const auto sampled = Dispatch(device, result, 13);
    const auto written = Row(block.Texels(13));
    Require(written != old && written[4] == old[1], "image table reuse: the dispatch writing into an entry's texels with its write-back left pending stored the wrong values");
    const auto step = Since(before);
    Require(sampled == written, std::string("image table reuse: a table used while a dispatch's write-back was pending over an entry sampled ") + (sampled == old ? "the entry's old texels" : "neither the entry's old texels nor the written ones") + " (" + std::to_string(step.reused) + " reused and " + std::to_string(step.resolved) + " resolved tables in the step)");
    Expect(before, 3 - CpuWriteResolutions, CpuWriteResolutions + 1, "a write-back pending over an entry when its table is used again");
}

void RunViewedStore(AgcDriver::VulkanDevice& device, const GuestBlock& block, const GuestBlock& plain, bool proof, int dccMode = 0) {
    const bool dcc = dccMode != 0;
    DccShader = dcc;
    const auto& context = device.graphicsContext();
    if (context.hostImportAlignment == 0 || AgcDriver::Graphics::HostImportFor(context, AddressOf(block.Table()), BlockBytes) == nullptr) {
        Require(std::getenv("ANYPS5_REQUIRE_VULKAN") == nullptr, "image table reuse: storage-viewed entries require host imports");
        std::puts("host imports are unavailable: a table of storage-viewed entries is not tested");
        return;
    }
    if (!AgcDriver::GuestMemory::WriteWatched()) {
        std::puts("guest memory has no write watch: a table of storage-viewed entries is not tested");
        return;
    }
    AgcDriver::Graphics::SetViewProofMinimumEntriesForTest(proof ? 1 : 0);
    AgcDriver::Graphics::RuntimeSwitches::Assign(AgcDriver::Graphics::RuntimeSwitch::VerifyTableViews, proof);
    AgcDriver::Graphics::RuntimeSwitches::Assign(AgcDriver::Graphics::RuntimeSwitch::NoTableViewProof, !proof);
    AgcDriver::Graphics::RuntimeSwitches::Assign(AgcDriver::Graphics::RuntimeSwitch::NoDccViewProof, dccMode == 2);
    const auto started = AgcDriver::Graphics::ImageTableReuses();
    for (std::uint32_t texture = 0; texture < Records; ++texture) {
        const auto& texels = texture < Viewed ? block : plain;
        Fill(texels, texture, 0.375f);
        SetRecord(block, texture, texture, &texels);
    }
    if (proof) {
        auto* words = block.Table() + (Viewed - 1u) * (Stride / 4u) + 4u;
        const auto shifted = Image(block.Texels(Viewed - 2u) + Width);
        std::copy(shifted.begin(), shifted.end(), words);
    }
    auto* keyBytes = reinterpret_cast<std::uint8_t*>(plain.Texels(120));
    if (dcc) {
        std::fill(keyBytes, keyBytes + 64, std::uint8_t{0xff});
        const auto meta = AddressOf(keyBytes) >> 8u;
        for (std::uint32_t texture = 0; texture < Viewed; ++texture) {
            auto* words = block.Table() + texture * (Stride / 4u) + 4u;
            words[6] = (1u << 21u) | (static_cast<std::uint32_t>(meta & 0xffu) << 24u);
            words[7] = static_cast<std::uint32_t>(meta >> 8u);
        }
    }
    if (!device.BindlessImagesEnabled()) Require(!AgcDriver::Graphics::HostImportCovers(context, AddressOf(plain.Texels(Viewed)), TextureBytes), "image table reuse: the entries outside the storage-viewed block are host-imported");
    const auto srt = Buffer(block.Table(), Records * Stride);
    std::copy(srt.begin(), srt.end(), Srt.begin());
    const auto result = Compile(device, block);
    AgcDriver::GuestMemory::BumpCollectEpoch();
    Require(Dispatch(device, result, 23) == Row(block.Texels(23)), "image table reuse: a table of storage-viewed entries sampled the wrong entry");
    Store(device, block, 23);
    std::vector<float> stored(Width);
    for (std::uint32_t x = 0; x < Width; ++x) stored[x] = -4.0f - static_cast<float>(x);
    const auto before = AgcDriver::Graphics::ImageTableReuses();
    Require(Dispatch(device, result, 23) == Row(stored.data()), "image table reuse: a table reused over a storage-viewed entry an image store left pending sampled the old texels");
    Store(device, block, 23, RestoreCode);
    std::vector<float> restored(Width);
    for (std::uint32_t x = 0; x < Width; ++x) restored[x] = 4.0f - static_cast<float>(x);
    Require(Dispatch(device, result, 23) == Row(restored.data()), "image table reuse: a reused table kept the old texels of a storage-viewed entry a second image store left pending");
    Require(Dispatch(device, result, 21) == Row(block.Texels(21)), "image table reuse: a reused table of storage-viewed entries sampled the wrong entry");
    Require(Dispatch(device, result, 40) == Row(plain.Texels(40)), "image table reuse: a reused table sampled the wrong entry outside the storage-viewed block");
    Expect(before, 4, 0, "a table of storage-viewed and other entries, image stores leaving results pending over one between dispatches");
    if (proof) Require(Dispatch(device, result, Viewed - 1u) == Row(block.Texels(Viewed - 2u) + Width), "image table reuse: a table with two views over overlapping memory sampled the wrong texels");
    AgcDriver::Graphics::StorageTexture::FlushPending(AddressOf(block.Texels(23)), TextureBytes, nullptr, "test");
    device.WaitIdle();
    Require(Row(block.Texels(23)) == Row(restored.data()), "image table reuse: the image stores over a storage-viewed entry wrote the wrong values");
    if (dcc) {
        const auto proved = AgcDriver::Graphics::ImageTableReuses();
        if (dccMode == 2) Require(proved.viewsProvedDcc == started.viewsProvedDcc, "image table reuse: under APS5_NO_DCC_VIEW_PROOF an entry whose T# names DCC metadata was proved");
        else Require(proved.viewsProvedDcc > started.viewsProvedDcc, "image table reuse: no storage-viewed entry whose T# names DCC metadata was proved");
        std::fill(keyBytes, keyBytes + 4, std::uint8_t{0});
        AgcDriver::GuestMemory::BumpCollectEpoch();
        Require(Dispatch(device, result, 21) == std::vector<std::uint32_t>(Lanes, 0u), "image table reuse: a table of proved views with DCC metadata sampled the old texels of a view whose keys became a clear code");
        std::fill(keyBytes, keyBytes + 4, std::uint8_t{0xff});
        AgcDriver::GuestMemory::BumpCollectEpoch();
        Require(Dispatch(device, result, 21) == Row(block.Texels(21)), "image table reuse: a table of views with DCC metadata did not return to the texels once the keys were uncompressed again");
        const auto after = AgcDriver::Graphics::ImageTableReuses();
        Require(after.viewsMismatched == started.viewsMismatched, "image table reuse: a view with DCC metadata proved another texture than the lookup");
    }


    for (std::uint32_t texture = Viewed; texture < Records; ++texture) {
        Fill(block, texture, 0.625f);
        SetRecord(block, texture, texture);
    }
    const auto viewedOnly = Compile(device, block);
    AgcDriver::GuestMemory::BumpCollectEpoch();
    const auto kept = AgcDriver::Graphics::ImageTableReuses();
    Require(Dispatch(device, viewedOnly, 40) == Row(block.Texels(40)), "image table reuse: a table of only storage-viewed entries sampled the wrong entry");
    Require(Dispatch(device, viewedOnly, 41) == Row(block.Texels(41)), "image table reuse: a table of only storage-viewed entries resolved again sampled the wrong entry");
    Expect(kept, proof ? 1 : 0, proof ? 1 : 2, proof ? "a table of only storage-viewed entries, which proves its views" : "a table of only storage-viewed entries, which has nothing to reuse");
    if (proof) {
        auto written = block.Texels(41);
        written[2] = 123.5f;
        AgcDriver::GuestMemory::BumpCollectEpoch();
        Require(Dispatch(device, viewedOnly, 41) == Row(block.Texels(41)), "image table reuse: a table of proved views sampled the old texels of a view whose memory the CPU wrote");
        Require(Dispatch(device, viewedOnly, 40) == Row(block.Texels(40)), "image table reuse: a table of proved views sampled the wrong entry after the CPU wrote another view");
        const auto done = AgcDriver::Graphics::ImageTableReuses();
        Require(done.viewsProved > started.viewsProved, "image table reuse: no storage-viewed entry was proved from the image's own proofs");
        Require(done.viewsVerified > started.viewsVerified, "image table reuse: no proved view was checked against a lookup");
        if (dccMode != 2) Require(done.viewsNested > started.viewsNested, "image table reuse: a view inside another view of the same table was not counted");
        Require(done.viewsMismatched == started.viewsMismatched, "image table reuse: a proved view returned another texture than the lookup");
    }
    AgcDriver::Graphics::RuntimeSwitches::Assign(AgcDriver::Graphics::RuntimeSwitch::VerifyTableViews, false);
    AgcDriver::Graphics::RuntimeSwitches::Assign(AgcDriver::Graphics::RuntimeSwitch::NoTableViewProof, false);
    AgcDriver::Graphics::RuntimeSwitches::Assign(AgcDriver::Graphics::RuntimeSwitch::NoDccViewProof, false);
    AgcDriver::Graphics::SetViewProofMinimumEntriesForTest(0);
    DccShader = false;
}

void RunSameBaseViews() {
    std::vector<AgcDriver::Graphics::ViewSpanForTest> spans{
        {0x1000, 0x2000, true},
        {0x1000, 0x3000, true},
        {0x4000, 0x5000, true},
        {0x4100, 0x4800, true},
        {0x6000, 0x7000, true},
        {0x6000, 0x7000, true},
        {0x8000, 0x9000, true},
        {0x8000, 0x9800, false},
    };
    std::size_t nested = 0;
    const auto dropped = AgcDriver::Graphics::DropSameBaseViewsForTest(spans, nested);
    Require(dropped == 2 && !spans[0].view && !spans[1].view, "image table reuse: two views of one base address in different sizes were not both dropped");
    Require(spans[2].view && spans[3].view && spans[4].view && spans[5].view && spans[6].view, "image table reuse: a view that nests in another or repeats another was dropped");
    Require(!spans[7].view, "image table reuse: a span that was no view became one");
    Require(nested == 1, "image table reuse: the view inside another view was not counted once");
}

bool RunEntryLimit(AgcDriver::VulkanDevice& device, const GuestBlock& block) {
    using AgcDriver::Graphics::StorageTexture;
    const auto& context = device.graphicsContext();
    if (context.hostImportAlignment == 0 || AgcDriver::Graphics::HostImportFor(context, AddressOf(block.Table()), BlockBytes) == nullptr) {
        Require(std::getenv("ANYPS5_REQUIRE_VULKAN") == nullptr, "image table reuse: storage-viewed entries require host imports");
        std::puts("host imports are unavailable: a table of more storage-viewed entries than the storage cache's entry limit is not tested");
        return false;
    }
    if (!AgcDriver::GuestMemory::WriteWatched()) {
        std::puts("guest memory has no write watch: a table of more storage-viewed entries than the storage cache's entry limit is not tested");
        return false;
    }
    AgcDriver::Graphics::Recorder::CountPresent();
    for (std::uint32_t texture = 0; texture < Records; ++texture) {
        Fill(block, texture, 0.875f);
        SetRecord(block, texture, texture);
    }
    const auto srt = Buffer(block.Table(), Records * Stride);
    const auto keys = Buffer(Keys.data(), static_cast<std::uint32_t>(sizeof(Keys)));
    std::copy(srt.begin(), srt.end(), Srt.begin());
    std::copy(keys.begin(), keys.end(), Srt.begin() + 4);
    SetOutput(Output.data());
    const auto result = Compile(device, block);
    const auto live = [&](std::uint32_t texture) { return StorageTexture::FindLive(AddressOf(block.Texels(texture)), TextureBytes); };
    AgcDriver::GuestMemory::BumpCollectEpoch();
    Require(Dispatch(device, result, 23) == Row(block.Texels(23)), "image table reuse: a table of more storage-viewed entries than the entry limit sampled the wrong entry");
    std::vector<std::weak_ptr<StorageTexture>> images(Records);
    const bool lazy = LazyHeapPath();
    for (std::uint32_t texture = 0; texture < Records; ++texture) {
        if (lazy && texture != 23u) continue;
        images[texture] = live(texture);
        Require(!images[texture].expired(), "image table reuse: entry " + std::to_string(texture) + " of a table of " + std::to_string(Records) + " storage-viewed entries was evicted inside the dispatch that selected the table, under a limit of " + std::to_string(EntryLimit) + " entries");
    }
    AgcDriver::GuestMemory::BumpCollectEpoch();
    Require(Dispatch(device, result, 41) == Row(block.Texels(41)), "image table reuse: the second dispatch of a table of more storage-viewed entries than the entry limit sampled the wrong entry");
    for (std::uint32_t texture = 0; texture < Records; ++texture) {
        if (lazy && texture != 23u) continue;
        const auto again = live(texture);
        Require(again != nullptr && again == images[texture].lock(), "image table reuse: entry " + std::to_string(texture) + " of a table of " + std::to_string(Records) + " storage-viewed entries was made again by the next dispatch of the same table in the same present, under a limit of " + std::to_string(EntryLimit) + " entries");
    }
    return true;
}

std::array<std::uint32_t, 8> EntryWords(const GuestBlock& block, std::uint32_t texture) {
    std::array<std::uint32_t, 8> words{};
    const auto image = Image(block.Texels(texture));
    std::copy(image.begin(), image.end(), words.begin());
    return words;
}

std::vector<std::uint32_t> FilledRow(float value) {
    const std::vector<float> texels(Width, value);
    return Row(texels.data());
}

ShaderRecompiler::RecompileResult CompileTable(AgcDriver::VulkanDevice& device, const GuestBlock& block) {
    for (std::uint32_t texture = 0; texture < Records; ++texture) {
        Fill(block, texture, 0.625f);
        SetRecord(block, texture, texture);
    }
    const auto srt = Buffer(block.Table(), Records * Stride);
    const auto keys = Buffer(Keys.data(), static_cast<std::uint32_t>(sizeof(Keys)));
    std::copy(srt.begin(), srt.end(), Srt.begin());
    std::copy(keys.begin(), keys.end(), Srt.begin() + 4);
    SetOutput(Output.data());
    return Compile(device, block);
}

bool RunRetakenDepthSurface(AgcDriver::VulkanDevice& device, const GuestBlock& block) {
    const auto context = device.graphicsContext();
    const auto address = AddressOf(block.Texels(RetakenEntry));
    const auto planeBytes = static_cast<std::size_t>(AgcDriver::Graphics::DepthSliceBytes({Width, Height}, 4u));
    if (!AgcDriver::GuestMemory::WriteWatched() || !AgcDriver::GuestMemory::Watched(address, planeBytes)) {
        std::puts("guest memory has no write watch: a depth surface taken again under a kept image table is not tested");
        return false;
    }
    const auto result = CompileTable(device, block);
    const auto words = EntryWords(block, RetakenEntry);
    const auto resource = AgcDriver::Graphics::DecodeTextureResource(words);
    const AgcDriver::Graphics::DepthTarget target{address, 0, {Width, Height}, VK_FORMAT_D32_SFLOAT, RetakenClearDepth, 0};
    Require(AgcDriver::Graphics::DepthSurfaceView(context, target, false) != VK_NULL_HANDLE, "image table reuse: the depth surface at an entry was not created");
    AgcDriver::Graphics::RetireDepthSurfaces(context.device, address, TextureBytes);

    AgcDriver::GuestMemory::BumpCollectEpoch();
    auto before = AgcDriver::Graphics::ImageTableReuses();
    std::vector<std::uint32_t> remembered;
    for (std::uint64_t dispatch = 0; dispatch <= CpuWriteResolutions; ++dispatch) {
        remembered = Dispatch(device, result, RetakenEntry);
        Require(remembered == Row(block.Texels(RetakenEntry)), "image table reuse: the table over a retired depth surface sampled the wrong entry");
    }
    if (AgcDriver::Graphics::HostImportCovers(context, address, TextureBytes)) {
        std::puts("the entry over the retired depth surface is host-imported: a depth surface taken again under a kept image table is not tested");
        return false;
    }
    Expect(before, 1, CpuWriteResolutions, "a new table's dispatches over a retired depth surface");

    const auto stamp = AgcDriver::GuestMemory::NewestStamp(address, planeBytes);
    const auto serial = AgcDriver::Graphics::DepthSurfacesSerial();
    Require(AgcDriver::Graphics::DepthSurfaceTexture(context, words, resource, {}) == nullptr, "image table reuse: the retired depth surface at an entry serves it before it is taken again");
    Require(AgcDriver::Graphics::DepthSurfaceView(context, target, false) != VK_NULL_HANDLE, "image table reuse: the retired depth surface at an entry was not taken again");
    const auto retakenSerial = AgcDriver::Graphics::DepthSurfacesSerial();
    const auto served = AgcDriver::Graphics::DepthSurfaceTexture(context, words, resource, {});
    Require(served != nullptr && AgcDriver::Graphics::DepthSurfaceHolds(context, resource, served.get()), "image table reuse: the depth surface taken again at an entry does not serve it, so the step tests nothing");
    const auto retakenStamp = AgcDriver::GuestMemory::NewestStamp(address, planeBytes);

    before = AgcDriver::Graphics::ImageTableReuses();
    const auto kept = Dispatch(device, result, RetakenEntry);
    const auto step = Since(before);
    std::printf("a depth surface taken again at a kept table's entry: depth surfaces serial %llu before the take and %llu after, newest stamp over its plane %llu before and %llu after, %llu reused and %llu resolved tables in the dispatch after the take\n", static_cast<unsigned long long>(serial), static_cast<unsigned long long>(retakenSerial), static_cast<unsigned long long>(stamp), static_cast<unsigned long long>(retakenStamp), static_cast<unsigned long long>(step.reused), static_cast<unsigned long long>(step.resolved));

    AgcDriver::GuestMemory::BumpCollectEpoch();
    const auto walked = Dispatch(device, result, RetakenEntry);
    Require(walked != remembered, "image table reuse: the walk after the depth surface at an entry was taken again sampled what the kept table holds, so the step tests nothing");
    Require(walked == FilledRow(RetakenClearDepth), "image table reuse: the walk after the depth surface at an entry was taken again did not sample its cleared depth plane");
    Require(kept == walked, std::string("image table reuse: a table kept while the depth surface at an entry was retired sampled ") + (kept == remembered ? "the entry's guest memory" : "neither the entry's guest memory nor the depth plane") + " after the surface was taken again, where a walk samples the depth plane (" + std::to_string(step.reused) + " reused and " + std::to_string(step.resolved) + " resolved tables in that dispatch)");
    return true;
}

bool RunMirroredDepthSurface(AgcDriver::VulkanDevice& device, const GuestBlock& block, bool cleared) {
    const auto context = device.graphicsContext();
    const auto address = AddressOf(block.Texels(RetakenEntry));
    const VkExtent2D extent{Width, Height};
    const auto planeBytes = static_cast<std::size_t>(AgcDriver::Graphics::DepthSliceBytes(extent, 4u));
    const auto htileBytes = static_cast<std::size_t>(AgcDriver::Graphics::HtileMetadataBytes(extent));
    if (!AgcDriver::GuestMemory::WriteWatched() || !AgcDriver::GuestMemory::Watched(address, planeBytes + htileBytes)) {
        std::puts("guest memory has no write watch: a Z64KBX depth surface taken again under a kept image table is not tested");
        return false;
    }
    const auto result = CompileTable(device, block);
    const auto words = EntryWords(block, RetakenEntry);
    const auto resource = AgcDriver::Graphics::DecodeTextureResource(words);
    AgcDriver::Graphics::DepthTarget target{address, 0, extent, VK_FORMAT_D32_SFLOAT, RetakenClearDepth, 0};
    target.htileAddress = address + planeBytes;
    target.depthSwizzle = AgcDriver::Graphics::XorSwizzleMode(AgcDriver::Graphics::TextureTileMode::kZ64KBX);
    Require(AgcDriver::Graphics::DepthSurfaceView(context, target, false) != VK_NULL_HANDLE, "image table reuse: the Z64KBX depth surface at an entry was not created");
    std::fill_n(block.Texels(RetakenEntry), planeBytes / sizeof(float), LoadedDepth);
    Require(Dispatch(device, result, RetakenEntry) == FilledRow(LoadedDepth), "image table reuse: the Z64KBX depth surface at an entry did not load the depth the CPU wrote over its plane");
    const auto loaded = AgcDriver::Graphics::CachedSampledTexture(context, words);
    Require(loaded != nullptr && AgcDriver::Graphics::DepthSurfaceHolds(context, resource, loaded.get()), "image table reuse: the walk that loaded the Z64KBX depth surface's plane at an entry did not bind the surface's own view");
    AgcDriver::Graphics::RetireDepthSurfaces(context.device, address, TextureBytes);

    AgcDriver::GuestMemory::BumpCollectEpoch();
    auto before = AgcDriver::Graphics::ImageTableReuses();
    std::vector<std::uint32_t> remembered;
    for (std::uint64_t dispatch = 0; dispatch <= CpuWriteResolutions; ++dispatch) {
        remembered = Dispatch(device, result, RetakenEntry);
        Require(remembered == FilledRow(LoadedDepth), "image table reuse: the table over a retired Z64KBX depth surface sampled the wrong entry");
    }
    if (AgcDriver::Graphics::HostImportCovers(context, address, TextureBytes)) {
        std::puts("the entry over the retired depth surface is host-imported: a Z64KBX depth surface taken again under a kept image table is not tested");
        return false;
    }
    Expect(before, 1, CpuWriteResolutions, "a new table's dispatches over a retired Z64KBX depth surface");
    const auto snapshot = AgcDriver::Graphics::CachedSampledTexture(context, words);

    const auto stamp = AgcDriver::GuestMemory::NewestStamp(address, planeBytes);
    const auto serial = AgcDriver::Graphics::DepthSurfacesSerial();
    Require(!AgcDriver::Graphics::DepthPlanesStale(), "image table reuse: a depth plane is stale before the Z64KBX depth surface at an entry is taken again");
    Require(AgcDriver::Graphics::DepthSurfaceTexture(context, words, resource, {}) == nullptr, "image table reuse: the retired Z64KBX depth surface at an entry serves it before it is taken again");
    if (cleared) AgcDriver::Graphics::NoteHtileDepthClear(target.htileAddress, htileBytes, htileBytes);
    Require(AgcDriver::Graphics::DepthSurfaceView(context, target, cleared) != VK_NULL_HANDLE, "image table reuse: the retired Z64KBX depth surface at an entry was not taken again");
    const auto retakenSerial = AgcDriver::Graphics::DepthSurfacesSerial();
    Require(AgcDriver::Graphics::DepthPlanesStale() == cleared, cleared ? "image table reuse: the Z64KBX depth surface taken again after an HTILE clear with depth written left its plane current" : "image table reuse: the Z64KBX depth surface taken again with no depth work left its plane stale");
    const auto served = AgcDriver::Graphics::DepthSurfaceTexture(context, words, resource, {});
    Require(served != nullptr && AgcDriver::Graphics::DepthSurfaceHolds(context, resource, served.get()), "image table reuse: the Z64KBX depth surface taken again at an entry does not serve it, so the step tests nothing");
    const auto retakenStamp = AgcDriver::GuestMemory::NewestStamp(address, planeBytes);

    const auto storesBefore = AgcDriver::Graphics::DepthPlaneStoreCounts().stores;
    before = AgcDriver::Graphics::ImageTableReuses();
    const auto kept = Dispatch(device, result, RetakenEntry);
    const auto step = Since(before);
    const auto storesKept = AgcDriver::Graphics::DepthPlaneStoreCounts().stores;
    std::printf("%s at a kept table's entry: depth surfaces serial %llu before the take and %llu after, newest stamp over its plane %llu before and %llu after, %llu reused and %llu resolved tables in the dispatch after the take, depth plane stores %llu before that dispatch and %llu after it\n", cleared ? "a Z64KBX depth surface taken again after an HTILE clear with depth written" : "a Z64KBX depth surface taken again with no depth work", static_cast<unsigned long long>(serial), static_cast<unsigned long long>(retakenSerial), static_cast<unsigned long long>(stamp), static_cast<unsigned long long>(retakenStamp), static_cast<unsigned long long>(step.reused), static_cast<unsigned long long>(step.resolved), static_cast<unsigned long long>(storesBefore), static_cast<unsigned long long>(storesKept));

    AgcDriver::GuestMemory::BumpCollectEpoch();
    const auto walked = Dispatch(device, result, RetakenEntry);
    std::printf("depth plane stores after the walk: %llu\n", static_cast<unsigned long long>(AgcDriver::Graphics::DepthPlaneStoreCounts().stores));
    const auto walkedTexture = AgcDriver::Graphics::CachedSampledTexture(context, words);
    Require(walkedTexture != nullptr && walkedTexture != snapshot && AgcDriver::Graphics::DepthSurfaceHolds(context, resource, walkedTexture.get()), "image table reuse: the walk after the Z64KBX depth surface at an entry was taken again did not bind the surface's own view");
    if (!cleared) {
        Require(walked == remembered && kept == walked, "image table reuse: a Z64KBX depth surface whose plane was loaded from memory, taken again with no depth work, sampled other texels than its kept snapshot");
        return true;
    }
    Require(walked != remembered, "image table reuse: the walk after the HTILE-cleared Z64KBX depth surface at an entry was taken again sampled what the kept table holds, so the step tests nothing");
    Require(walked == FilledRow(RetakenClearDepth), "image table reuse: the walk after the Z64KBX depth surface at an entry was taken again did not sample the depth its HTILE clear left");
    Require(kept == walked, std::string("image table reuse: a table kept while the Z64KBX depth surface at an entry was retired sampled ") + (kept == remembered ? "the entry's guest memory" : "neither the entry's guest memory nor the depth plane") + " after the surface was taken again with an HTILE clear, where a walk samples the cleared depth plane (" + std::to_string(step.reused) + " reused and " + std::to_string(step.resolved) + " resolved tables in that dispatch)");
    return true;
}

bool RunRetiredDepthSurface(AgcDriver::VulkanDevice& device, const GuestBlock& block) {
    const auto context = device.graphicsContext();
    const auto address = AddressOf(block.Texels(RetakenEntry));
    const VkExtent2D extent{Width, 2u * Height};
    const auto planeBytes = static_cast<std::size_t>(AgcDriver::Graphics::DepthSliceBytes(extent, 4u));
    if (!AgcDriver::GuestMemory::WriteWatched() || !AgcDriver::GuestMemory::Watched(address, planeBytes)) {
        std::puts("guest memory has no write watch: a depth surface of another extent retired under a kept image table is not tested");
        return false;
    }
    const auto result = CompileTable(device, block);
    const auto words = EntryWords(block, RetakenEntry);
    const auto resource = AgcDriver::Graphics::DecodeTextureResource(words);
    const AgcDriver::Graphics::DepthTarget target{address, 0, extent, VK_FORMAT_D32_SFLOAT, RetakenClearDepth, 0};
    Require(AgcDriver::Graphics::DepthSurfaceView(context, target, false) != VK_NULL_HANDLE, "image table reuse: the depth surface of another extent at an entry was not created");

    AgcDriver::GuestMemory::BumpCollectEpoch();
    auto before = AgcDriver::Graphics::ImageTableReuses();
    std::vector<std::uint32_t> remembered;
    for (std::uint64_t dispatch = 0; dispatch <= CpuWriteResolutions; ++dispatch) {
        remembered = Dispatch(device, result, RetakenEntry);
        Require(remembered == Row(block.Texels(RetakenEntry)), "image table reuse: the table over a depth surface of another extent sampled the wrong entry");
    }
    if (AgcDriver::Graphics::HostImportCovers(context, address, TextureBytes)) {
        std::puts("the entry over the depth surface of another extent is host-imported: a depth surface retired under a kept image table is not tested");
        return false;
    }
    Expect(before, 1, CpuWriteResolutions, "a new table's dispatches over a depth surface of another extent");
    const auto snapshot = AgcDriver::Graphics::CachedSampledTexture(context, words);

    const auto stamp = AgcDriver::GuestMemory::NewestStamp(address, planeBytes);
    const auto serial = AgcDriver::Graphics::DepthSurfacesSerial();
    Require(AgcDriver::Graphics::DepthSurfaceAt(address) && AgcDriver::Graphics::DepthSurfaceTexture(context, words, resource, {}) == nullptr, "image table reuse: the depth surface of another extent at an entry is not live, or serves the entry, before its retire");
    AgcDriver::Graphics::RetireDepthSurfaces(context.device, address, TextureBytes);
    const auto retiredSerial = AgcDriver::Graphics::DepthSurfacesSerial();
    Require(!AgcDriver::Graphics::DepthSurfaceAt(address) && AgcDriver::Graphics::DepthSurfaceTexture(context, words, resource, {}) == nullptr, "image table reuse: the depth surface of another extent at an entry is still live, or serves the entry, after its retire");
    const auto retiredStamp = AgcDriver::GuestMemory::NewestStamp(address, planeBytes);

    before = AgcDriver::Graphics::ImageTableReuses();
    const auto kept = Dispatch(device, result, RetakenEntry);
    const auto step = Since(before);
    std::printf("a depth surface of another extent retired at a kept table's entry: depth surfaces serial %llu before the retire and %llu after, newest stamp over its plane %llu before and %llu after, %llu reused and %llu resolved tables in the dispatch after the retire\n", static_cast<unsigned long long>(serial), static_cast<unsigned long long>(retiredSerial), static_cast<unsigned long long>(stamp), static_cast<unsigned long long>(retiredStamp), static_cast<unsigned long long>(step.reused), static_cast<unsigned long long>(step.resolved));

    AgcDriver::GuestMemory::BumpCollectEpoch();
    const auto walked = Dispatch(device, result, RetakenEntry);
    Require(kept == remembered && walked == remembered, "image table reuse: a table kept while a depth surface of another extent was live at an entry sampled other texels after the surface was retired");
    Require(AgcDriver::Graphics::CachedSampledTexture(context, words) == snapshot, "image table reuse: the walk after the depth surface of another extent at an entry was retired made another texture object for it");
    return true;
}

void RunTests(AgcDriver::VulkanDevice& device, const GuestBlock& block, const GuestBlock& stores) {
    for (std::uint32_t texture = 0; texture < Records; ++texture) {
        Fill(block, texture, 0.25f);
        SetRecord(block, texture, texture);
    }
    Fill(block, Moved, 0.5f);
    for (std::uint32_t key = 0; key < Records; ++key) Keys[key] = key;
    const auto srt = Buffer(block.Table(), Records * Stride);
    const auto keys = Buffer(Keys.data(), static_cast<std::uint32_t>(sizeof(Keys)));
    std::copy(srt.begin(), srt.end(), Srt.begin());
    std::copy(keys.begin(), keys.end(), Srt.begin() + 4);
    SetOutput(Output.data());
    const auto result = Compile(device, block);
    const bool watched = AgcDriver::GuestMemory::WriteWatched();

    std::vector<std::uint32_t> unbumped[2];
    auto before = AgcDriver::Graphics::ImageTableReuses();
    const auto pools = device.graphicsContext().descriptorCache->Counters();
    std::thread thread([&] {
        unbumped[0] = Dispatch(device, result, 3);
        unbumped[1] = Dispatch(device, result, 3);
    });
    thread.join();
    const auto poolsNow = device.graphicsContext().descriptorCache->Counters();
    chained = poolsNow.dedicatedPools + poolsNow.reusedSets == pools.dedicatedPools + pools.reusedSets;
    if (chained) std::puts("the table's descriptor set fits the shared pool chain: kept table sets are not tested");
    Require(unbumped[0] == Row(block.Texels(3)) && unbumped[1] == Row(block.Texels(3)), "image table reuse: a thread without a collect epoch sampled the wrong entry");
    Expect(before, 0, 2, "a thread without a collect epoch");

    AgcDriver::GuestMemory::BumpCollectEpoch();
    before = AgcDriver::Graphics::ImageTableReuses();
    Require(Dispatch(device, result, 5) == Row(block.Texels(5)), "image table reuse: the first dispatch of the epoch sampled the wrong entry");
    Require(Dispatch(device, result, 9) == Row(block.Texels(9)), "image table reuse: a dispatch reusing the table sampled the wrong entry");
    Require(Dispatch(device, result, 5) == Row(block.Texels(5)), "image table reuse: the third dispatch of the epoch sampled the wrong entry");
    if (!watched) {
        Expect(before, 0, 3, "guest memory without a write watch");
        std::puts("guest memory has no write watch: image table reuse is not tested");
        return;
    }
    Expect(before, 2, 1, "three dispatches of one table in one epoch");
    if (std::getenv("APS5_NO_TABLE_REPLAY") == nullptr && !PersistentSuite()) Require(AgcDriver::Graphics::ImageTableReuses().replayed - before.replayed == (HeapPath ? 0u : 2u), "image table reuse: three dispatches of one table in one epoch did not replay the bound table twice");
    ExpectWrites(before, 3, 0, "three dispatches of one table in one epoch");

    before = AgcDriver::Graphics::ImageTableReuses();
    AgcDriver::Graphics::ClearCachedTextures(device.Device());
    Require(Dispatch(device, result, 7) == Row(block.Texels(7)), "image table reuse: the table after the texture cache was cleared sampled the wrong entry");
    Require(Dispatch(device, result, 9) == Row(block.Texels(9)), "image table reuse: the table resolved after the texture cache was cleared sampled the wrong entry");
    Expect(before, 1, 1, "a kept table whose textures the texture cache dropped");
    ExpectWrites(before, 1, 1, "a kept table whose textures the texture cache dropped");

    before = AgcDriver::Graphics::ImageTableReuses();
    std::vector<float> stored(Width * Height);
    for (std::uint32_t texel = 0; texel < Width * Height; ++texel) stored[texel] = -1.0f - static_cast<float>(texel);
    AgcDriver::GuestMemory::Write(AddressOf(block.Texels(11)), std::as_bytes(std::span(stored)));
    Require(Dispatch(device, result, 11) == Row(stored.data()), "image table reuse: an entry the driver stored over in the epoch kept its old texels");
    Require(Dispatch(device, result, 11) == Row(stored.data()), "image table reuse: the table resolved after a driver store sampled the wrong entry");
    Expect(before, 1, 1, "a driver store over an entry");

    before = AgcDriver::Graphics::ImageTableReuses();
    Fill(block, 17, 0.75f);
    AgcDriver::GuestMemory::BumpCollectEpoch();
    Require(Dispatch(device, result, 17) == Row(block.Texels(17)), "image table reuse: an entry the CPU wrote before the epoch kept its old texels");
    Require(Dispatch(device, result, 3) == Row(block.Texels(3)), "image table reuse: an entry stamped by another entry's collect sampled the wrong texels");
    Require(Dispatch(device, result, 17) == Row(block.Texels(17)), "image table reuse: the table of the new epoch sampled the wrong entry");
    Expect(before, 3 - CpuWriteResolutions, CpuWriteResolutions, "a CPU write collected in a new epoch, then two dispatches");

    before = AgcDriver::Graphics::ImageTableReuses();
    AgcDriver::GuestMemory::BumpCollectEpoch();
    Require(Dispatch(device, result, 21) == Row(block.Texels(21)), "image table reuse: a table kept across a collect epoch move sampled the wrong entry");
    const bool stateRefresh = std::getenv("APS5_NO_TABLE_STATE_REFRESH") == nullptr;
    Expect(before, stateRefresh ? 1 : 0, stateRefresh ? 0 : 1, "a collect epoch move with no write to the table's memory");

    before = AgcDriver::Graphics::ImageTableReuses();
    SetRecord(block, 19, Moved);
    AgcDriver::GuestMemory::BumpCollectEpoch();
    const auto moved = Compile(device, block);
    Require(Dispatch(device, moved, 19) == Row(block.Texels(Moved)), "image table reuse: a record pointed at another texture sampled the old one");
    if (HeapPath) Require(Dispatch(device, result, 19) == Row(block.Texels(Moved)), "image table reuse: the heap's original table did not sample the moved record from the live table");
    else Require(Dispatch(device, result, 19) == Row(block.Texels(19)), "image table reuse: the original table sampled the moved record");
    Require(Dispatch(device, moved, 19) == Row(block.Texels(Moved)), "image table reuse: the moved table sampled the wrong entry when reused");
    Require(Dispatch(device, result, 21) == Row(block.Texels(21)), "image table reuse: the original table sampled the wrong entry when reused");
    Expect(before, stateRefresh ? 3 : 2, stateRefresh ? 1 : 2, "two tables that differ in one record");
    ExpectWrites(before, 0, 4, "two tables that differ in one record, alternating");

    SetOutput(block.Texels(13));
    const auto writer = Compile(device, block);
    SetOutput(Output.data());
    before = AgcDriver::Graphics::ImageTableReuses();
    static_cast<void>(Dispatch(device, writer, 7));
    const auto sampled = Dispatch(device, result, 13);
    const std::vector<float> written(block.Texels(13), block.Texels(13) + Width * Height);
    Require(std::bit_cast<std::uint32_t>(written[0]) == Row(block.Texels(7))[0], "image table reuse: the dispatch writing into an entry's texels stored the wrong values");
    Require(sampled == Row(written.data()), "image table reuse: an entry a dispatch wrote in the epoch kept its old texels");
    Expect(before, 1, 1, "a dispatch writing an entry's texels");
    Require(Dispatch(device, result, 15) == Row(block.Texels(15)), "image table reuse: the table after a dispatch wrote an entry sampled the wrong entry");

    RunImageStore(device, stores);

    AgcDriver::Graphics::ReleaseTextureCaches(~std::uint64_t{0});
    Require(HeapPath ? AgcDriver::Graphics::SampledTextureMemory() <= HeapPinnedBytes(device) : AgcDriver::Graphics::SampledTextureMemory() == 0u, "image table reuse: " + std::to_string(AgcDriver::Graphics::SampledTextureMemory()) + " bytes of sampled textures outlived a full release of the texture caches after the kept-table steps");

    AgcDriver::GuestMemory::BumpCollectEpoch();
    Require(Dispatch(device, result, 29) == Row(block.Texels(29)), "image table reuse: the table before its textures were destroyed sampled the wrong entry");
    before = AgcDriver::Graphics::ImageTableReuses();
    Require(Dispatch(device, result, 29) == Row(block.Texels(29)), "image table reuse: the table built again before its textures were destroyed sampled the wrong entry");
    ExpectWrites(before, 1, 0, "a kept table built again before its textures were destroyed");
    AgcDriver::Graphics::ReleaseTextureCaches(~std::uint64_t{0});
    Require(HeapPath ? AgcDriver::Graphics::SampledTextureMemory() <= HeapPinnedBytes(device) : AgcDriver::Graphics::SampledTextureMemory() == 0u, "image table reuse: " + std::to_string(AgcDriver::Graphics::SampledTextureMemory()) + " bytes of sampled textures outlived a full release of the texture caches after a table's set was kept");
    before = AgcDriver::Graphics::ImageTableReuses();
    Require(Dispatch(device, result, 29) == Row(block.Texels(29)), "image table reuse: a kept table whose textures were destroyed sampled the wrong entry");
    ExpectWrites(before, 0, 1, "a kept table whose textures were destroyed");
}

}

AgcDriver::Graphics::PersistTableCounts PersistSince(const AgcDriver::Graphics::PersistTableCounts& before) {
    const auto now = AgcDriver::Graphics::PersistTableCounted();
    AgcDriver::Graphics::PersistTableCounts result{now.builds - before.builds, now.firstBuilds - before.firstBuilds, now.addresses - before.addresses, now.firstEntries - before.firstEntries, now.unchanged - before.unchanged, now.newWords - before.newWords, now.otherTexture - before.otherTexture, now.sourceWritten - before.sourceWritten, now.perUseCopy - before.perUseCopy, now.shaderWritten - before.shaderWritten, now.droppedWords - before.droppedWords, now.tableBlocks - before.tableBlocks, now.blocksWritten - before.blocksWritten, now.blocksCpuWritten - before.blocksCpuWritten, now.blocksUnknown - before.blocksUnknown};
    for (std::size_t bucket = 0; bucket < result.deltaBuilds.size(); ++bucket) {
        result.deltaBuilds[bucket] = now.deltaBuilds[bucket] - before.deltaBuilds[bucket];
        result.deltaEntries[bucket] = now.deltaEntries[bucket] - before.deltaEntries[bucket];
    }
    for (std::size_t outcome = 0; outcome < result.outcomes.size(); ++outcome) {
        result.outcomes[outcome][0] = now.outcomes[outcome][0] - before.outcomes[outcome][0];
        result.outcomes[outcome][1] = now.outcomes[outcome][1] - before.outcomes[outcome][1];
    }
    return result;
}

std::string PersistText(const AgcDriver::Graphics::PersistTableCounts& counts) {
    return std::to_string(counts.builds) + " builds (" + std::to_string(counts.firstBuilds) + " first, " + std::to_string(counts.addresses) + " new addresses), entries: " + std::to_string(counts.firstEntries) + " first, " + std::to_string(counts.unchanged) + " unchanged, " + std::to_string(counts.newWords) + " new words, " + std::to_string(counts.otherTexture) + " other texture, " + std::to_string(counts.sourceWritten) + " source written, " + std::to_string(counts.perUseCopy) + " per-use copies, " + std::to_string(counts.shaderWritten) + " shader-written, " + std::to_string(counts.droppedWords) + " old words gone; table blocks " + std::to_string(counts.tableBlocks) + ": " + std::to_string(counts.blocksWritten) + " written, " + std::to_string(counts.blocksCpuWritten) + " by the CPU, " + std::to_string(counts.blocksUnknown) + " not watched";
}

bool RunPersistCounters(AgcDriver::VulkanDevice& device, const GuestBlock& block, const GuestBlock& plain, bool fromStorage) {
    using AgcDriver::Graphics::ShaderResources;
    using AgcDriver::Graphics::PersistTableCounts;
    constexpr std::uint32_t ChangedEntry = 5;
    constexpr std::uint32_t WrittenEntry = 9;
    constexpr std::uint32_t WrittenTexture = 70;
    constexpr std::uint32_t NewTexture = 100;
    const auto& context = device.graphicsContext();
    const bool profiled = std::getenv("APS5_PROFILE_DRAW") != nullptr;
    if (!AgcDriver::GuestMemory::WriteWatched()) {
        Require(std::getenv("ANYPS5_REQUIRE_VULKAN") == nullptr, "persistent table counters: guest memory is not write-watched");
        std::puts("guest memory is not write-watched: the persistent table counters are not tested");
        return false;
    }
    const std::string path = fromStorage ? "storage-image views: " : "snapshots: ";
    AgcDriver::Graphics::SampledFromStorageForTest(fromStorage);
    AgcDriver::Graphics::SetPersistTableMinimumEntriesForTest(Records);
    auto* srt = plain.Table() + 1024u;
    auto* keys = plain.Table() + 2048u;
    for (std::uint32_t texture = 0; texture < Records; ++texture) Fill(plain, texture, 0.25f);
    Fill(plain, WrittenTexture, 0.25f);
    Fill(plain, NewTexture, 0.25f);
    for (std::uint32_t record = 0; record < Records; ++record) SetRecord(block, record, record == WrittenEntry ? WrittenTexture : record, &plain);
    for (std::uint32_t key = 0; key < Records; ++key) keys[key] = key;
    const auto table = Buffer(block.Table(), Records * Stride);
    const auto keyView = Buffer(keys, static_cast<std::uint32_t>(sizeof(Keys)));
    const auto outputView = Buffer(Output.data(), static_cast<std::uint32_t>(sizeof(Output)));
    std::copy(table.begin(), table.end(), srt);
    std::copy(keyView.begin(), keyView.end(), srt + 4);
    std::copy(outputView.begin(), outputView.end(), srt + 8);
    std::vector<std::shared_ptr<ShaderResources>> held;
    const auto build = [&](const ShaderRecompiler::RecompileResult& program, const std::optional<PersistTableCounts>& expected, const std::string& what) {
        for (const auto& [base, size] : program.imageTableRanges) static_cast<void>(AgcDriver::GuestMemory::CollectWrites(base, static_cast<std::size_t>(size)));
        AgcDriver::GuestMemory::BumpCollectEpoch();
        const AgcDriver::Graphics::CompiledShader shader{ShaderStage::Compute, &program, 0};
        std::lock_guard gpu(AgcDriver::GuestMemory::GpuMutex());
        const auto before = AgcDriver::Graphics::PersistTableCounted();
        held.push_back(std::make_shared<ShaderResources>(context, shader));
        const auto step = PersistSince(before);
        Require(held.back()->SampledTextures().size() == Records, "persistent table counters: " + path + what + ": the build does not hold one texture per table entry");
        if (!expected.has_value()) return;
        const auto wanted = profiled ? *expected : PersistTableCounts{};
        Require(PersistText(step) == PersistText(wanted), "persistent table counters: " + path + what + ": counted " + PersistText(step) + "; expected " + PersistText(wanted));
    };
    const std::uint64_t blocks = 2;
    const auto first = Compile(device, block, srt, keys);
    build(first, PersistTableCounts{1, 1, 1, Records, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}, "the first build at the table's address");
    build(first, std::nullopt, "the first build after the CPU wrote the textures");
    build(first, PersistTableCounts{1, 0, 0, 0, Records, 0, 0, 0, 0, 0, 0, blocks, 0, 0, 0}, "a build with nothing changed");
    const bool viewed = held.back()->SampledTextures()[WrittenEntry]->ViewsStorageImage();
    Require(viewed == fromStorage, "persistent table counters: " + path + "the written texture is " + (viewed ? "" : "not ") + "a view of a storage image");
    SetRecord(block, ChangedEntry, NewTexture, &plain);
    Fill(plain, WrittenTexture, 0.75f);
    const auto second = Compile(device, block, srt, keys);
    build(second, PersistTableCounts{1, 0, 0, 0, Records - 2, 1, viewed ? 0u : 1u, viewed ? 1u : 0u, 0, 0, 1, blocks, 1, 1, 0}, "the build after one T# and one texture changed");
    build(second, PersistTableCounts{1, 0, 0, 0, Records, 0, 0, 0, 0, 0, 0, blocks, 0, 0, 0}, "the next build with nothing changed");
    AgcDriver::Graphics::SetPersistTableMinimumEntriesForTest(0);
    {
        std::lock_guard gpu(AgcDriver::GuestMemory::GpuMutex());
        held.clear();
    }
    AgcDriver::Graphics::ClearCachedTextures(device.Device());
    AgcDriver::Graphics::SampledFromStorageForTest(true);
    return true;
}

AgcDriver::Graphics::PersistentTableStats PersistentStep(const AgcDriver::Graphics::PersistentTableStats& before) {
    auto now = AgcDriver::Graphics::PersistentTableCounted();
    now.builds -= before.builds;
    now.entries -= before.entries;
    now.servedStamped -= before.servedStamped;
    now.servedCompared -= before.servedCompared;
    now.servedViews -= before.servedViews;
    for (std::size_t why = 0; why < now.resolved.size(); ++why) now.resolved[why] -= before.resolved[why];
    now.recordsMade -= before.recordsMade;
    now.recordsRefused -= before.recordsRefused;
    now.named -= before.named;
    now.overflows -= before.overflows;
    now.sweeps -= before.sweeps;
    now.verified -= before.verified;
    now.mismatched -= before.mismatched;
    now.offKeyViews -= before.offKeyViews;
    return now;
}

std::uint64_t PersistentServed(const AgcDriver::Graphics::PersistentTableStats& step) {
    return step.servedStamped + step.servedCompared + step.servedViews;
}

std::uint64_t PersistentResolved(const AgcDriver::Graphics::PersistentTableStats& step) {
    std::uint64_t resolved = 0;
    for (const auto count : step.resolved) resolved += count;
    return resolved;
}

std::string PersistentText(const AgcDriver::Graphics::PersistentTableStats& step) {
    using AgcDriver::Graphics::PersistentTableMiss;
    const auto resolved = [&](PersistentTableMiss why) { return std::to_string(step.resolved[static_cast<std::size_t>(why)]); };
    return std::to_string(step.builds) + " persistent builds; served " + std::to_string(step.servedStamped) + " stamped, " + std::to_string(step.servedCompared) + " compared, " + std::to_string(step.servedViews) + " views; resolved " + resolved(PersistentTableMiss::New) + " new, " + resolved(PersistentTableMiss::Named) + " named by an event, " + resolved(PersistentTableMiss::Gone) + " texture ended, " + resolved(PersistentTableMiss::Cache) + " cache entry gone, " + resolved(PersistentTableMiss::Refused) + " proof refused, " + resolved(PersistentTableMiss::Landed) + " write landed, " + resolved(PersistentTableMiss::Verify) + " verify samples; records made " + std::to_string(step.recordsMade) + ", refused " + std::to_string(step.recordsRefused) + "; events naming records " + std::to_string(step.named) + ", overflows " + std::to_string(step.overflows) + "; verify " + std::to_string(step.verified) + " checked, " + std::to_string(step.mismatched) + " mismatched";
}

bool RunPersistentTables(AgcDriver::VulkanDevice& device, const GuestBlock& block, bool fromStorage, bool verifyAll) {
    namespace Graphics = AgcDriver::Graphics;
    using Graphics::PersistentTableStats;
    using Graphics::RuntimeSwitch;
    if (!AgcDriver::GuestMemory::WriteWatched()) {
        Require(std::getenv("ANYPS5_REQUIRE_VULKAN") == nullptr, "persistent tables: guest memory is not write-watched");
        std::puts("guest memory is not write-watched: persistent image tables are not tested");
        return false;
    }
    const char* broken = std::getenv("APS5_PERSIST_TABLES_BREAK");
    const bool naive = broken != nullptr && std::string(broken).find("all") != std::string::npos;
    const std::string mode = std::string(fromStorage ? "storage-image views" : "snapshots") + (naive ? ", write events broken" : "") + (verifyAll ? ", every record verified" : "") + ": ";
    Graphics::SampledFromStorageForTest(fromStorage);
    Graphics::SetViewProofMinimumEntriesForTest(1);
    Graphics::SetPersistentTableMinimumEntriesForTest(Records);
    Graphics::SetPersistentVerifyRotationForTest(verifyAll ? 1u : 0u);
    Graphics::RuntimeSwitches::Assign(RuntimeSwitch::VerifyPersistTables, verifyAll);
    for (std::uint32_t texture = 0; texture < Records; ++texture) {
        Fill(block, texture, 0.25f);
        SetRecord(block, texture, texture);
    }
    Fill(block, Moved, 0.5f);
    for (std::uint32_t key = 0; key < Records; ++key) Keys[key] = key;
    const auto srt = Buffer(block.Table(), Records * Stride);
    const auto keys = Buffer(Keys.data(), static_cast<std::uint32_t>(sizeof(Keys)));
    std::copy(srt.begin(), srt.end(), Srt.begin());
    std::copy(keys.begin(), keys.end(), Srt.begin() + 4);
    SetOutput(Output.data());
    const auto result = Compile(device, block);
    const auto& context = device.graphicsContext();
    const auto start = Graphics::PersistentTableCounted();
    const bool strictViews = !Graphics::RuntimeSwitches::Set(RuntimeSwitch::RelaxPersistViews);
    const bool probed = std::getenv("APS5_PROFILE_DRAW") != nullptr && !naive;
    if (probed) Graphics::SetPersistTableMinimumEntriesForTest(Records);
    const auto probeStart = Graphics::PersistTableCounted();
    const auto outcomeTotal = [](const Graphics::PersistTableCounts& counts) {
        std::uint64_t total = 0;
        for (const auto& outcome : counts.outcomes) total += outcome[0] + outcome[1];
        return total;
    };
    std::vector<std::string> stale;
    const auto judge = [&](bool fresh, const PersistentTableStats& step, const std::string& what) {
        if (fresh) return;
        Require(naive, "persistent tables: " + mode + what + ": sampled old texels (" + PersistentText(step) + ")");
        stale.push_back(what);
    };
    const auto sample = [&](const ShaderRecompiler::RecompileResult& program, std::uint32_t record, const std::vector<std::uint32_t>& expected, const std::string& what) {
        const auto before = Graphics::PersistentTableCounted();
        const bool fresh = Dispatch(device, program, record) == expected;
        const auto step = PersistentStep(before);
        Require(step.builds == 1u, "persistent tables: " + mode + what + ": the dispatch did not build its table on the persistent path (" + PersistentText(step) + ")");
        judge(fresh, step, what);
        return step;
    };
    const auto expectResolved = [&](const PersistentTableStats& step, const std::string& what) {
        if (naive || verifyAll) return;
        Require(PersistentResolved(step) >= 1u, "persistent tables: " + mode + what + ": every entry was served from its record (" + PersistentText(step) + ")");
    };
    std::uint64_t unprovable = 0;
    const auto settle = [&](const std::string& what) {
        PersistentTableStats step{};
        for (std::uint64_t attempt = 0; attempt <= CpuWriteResolutions + 1u; ++attempt) {
            step = sample(result, 3, Row(block.Texels(3)), what + " (settling)");
            if (PersistentServed(step) == Records) break;
        }
        if (naive || verifyAll) return;
        const auto lookedUp = step.resolved[static_cast<std::size_t>(Graphics::PersistentTableMiss::Refused)] + step.resolved[static_cast<std::size_t>(Graphics::PersistentTableMiss::New)];
        Require(PersistentServed(step) + lookedUp == Records && PersistentResolved(step) == lookedUp && lookedUp <= unprovable, "persistent tables: " + mode + what + ": a quiet build did not serve every entry from its record (" + PersistentText(step) + ")");
    };

    AgcDriver::GuestMemory::BumpCollectEpoch();
    auto step = sample(result, 5, Row(block.Texels(5)), "the first build");
    if (probed && !verifyAll) {
        const auto firstProbe = PersistSince(probeStart);
        constexpr std::size_t NewOutcome = 3;
        Require(firstProbe.deltaBuilds[0] == 1u && firstProbe.outcomes[NewOutcome][0] + firstProbe.outcomes[NewOutcome][1] == Records, "persistent tables: " + mode + "the probe did not count the first build as the first at its address with every entry as having no record (" + std::to_string(firstProbe.deltaBuilds[0]) + " first builds, " + std::to_string(firstProbe.outcomes[NewOutcome][0] + firstProbe.outcomes[NewOutcome][1]) + " entries without a record)");
    }
    if (!naive && !verifyAll) Require(step.resolved[static_cast<std::size_t>(Graphics::PersistentTableMiss::New)] == Records, "persistent tables: " + mode + "the first build did not resolve every entry as new (" + PersistentText(step) + ")");
    settle("the builds after the first");

    if (!fromStorage && !naive && !verifyAll) {
        const auto beforeQuiet = Graphics::PersistentTableCounted();
        sample(result, 3, Row(block.Texels(3)), "a quiet build that leaves its records as they are");
        const auto afterQuiet = Graphics::PersistentTableCounted();
        Require(afterQuiet.skippedWriteBacks > beforeQuiet.skippedWriteBacks && afterQuiet.writeBacks == beforeQuiet.writeBacks, "persistent tables: " + mode + "a quiet build wrote stamp records back again (" + std::to_string(afterQuiet.writeBacks - beforeQuiet.writeBacks) + " written, " + std::to_string(afterQuiet.skippedWriteBacks - beforeQuiet.skippedWriteBacks) + " left as they were)");
        Graphics::RuntimeSwitches::Assign(RuntimeSwitch::NoPersistWriteBackSkip, true);
        sample(result, 3, Row(block.Texels(3)), "a quiet build that writes every record back");
        Graphics::RuntimeSwitches::Assign(RuntimeSwitch::NoPersistWriteBackSkip, false);
        const auto afterAll = Graphics::PersistentTableCounted();
        Require(afterAll.writeBacks > afterQuiet.writeBacks && afterAll.skippedWriteBacks == afterQuiet.skippedWriteBacks, "persistent tables: " + mode + "the switch did not bring back the write back of every stamp record");
    }

    if (!fromStorage && !naive && !verifyAll) {
        constexpr std::array<std::uint32_t, 4> LowerMaximumLod{0x92u, (2u * 256u) << 12u, 0u, 0u};
        constexpr std::array<std::uint32_t, 4> ClampBorder{0x1b6u, (4u * 256u) << 12u, 0u, 0u};
        const auto withSampler = [&](const std::array<std::uint32_t, 4>& words) {
            std::copy(words.begin(), words.end(), Srt.begin() + 12);
            AgcDriver::GuestMemory::BumpCollectEpoch();
            return Compile(device, block);
        };
        DirectSamplerShader = true;
        const auto checks = [&](const std::array<std::uint32_t, 4>& words, const std::string& what) {
            const auto program = withSampler(words);
            const auto before = Graphics::PersistentTableCounted();
            sample(program, 3, Row(block.Texels(3)), what);
            const auto after = Graphics::PersistentTableCounted();
            Require(after.checksDiffered == before.checksDiffered, "persistent tables: " + mode + what + ": a fresh sampler check contradicted a saved one");
            return std::pair<std::uint64_t, std::uint64_t>{after.checksReused - before.checksReused, after.checksRedone - before.checksRedone};
        };
        const auto counted = [&](const std::pair<std::uint64_t, std::uint64_t>& step) { return " (" + std::to_string(step.first) + " reused, " + std::to_string(step.second) + " done again)"; };
        checks(PointClamp, "a build with the first sampler");
        auto checked = checks(PointClamp, "the same sampler again");
        Require(checked.first != 0u && checked.second == 0u, "persistent tables: " + mode + "an unchanged sampler was checked again" + counted(checked));
        checked = checks(LowerMaximumLod, "a sampler that differs only in its LOD limit");
        Require(checked.first != 0u && checked.second == 0u, "persistent tables: " + mode + "a sampler the check cannot tell apart was checked again" + counted(checked));
        checked = checks(ClampBorder, "a border sampler");
        Require(checked.second != 0u, "persistent tables: " + mode + "a sampler the check reads differently was not checked" + counted(checked));
        checked = checks(PointClamp, "the first sampler after the border one");
        Require(checked.first != 0u && checked.second == 0u, "persistent tables: " + mode + "the first sampler's checks were forgotten when another sampler used the table" + counted(checked));
        checked = checks(ClampBorder, "the border sampler after the first");
        Require(checked.first != 0u && checked.second == 0u, "persistent tables: " + mode + "the border sampler's checks were not kept" + counted(checked));
        Graphics::RuntimeSwitches::Assign(RuntimeSwitch::VerifyPersistTables, true);
        checks(PointClamp, "saved checks verified against fresh ones");
        checks(ClampBorder, "saved checks of the border sampler verified");
        Graphics::RuntimeSwitches::Assign(RuntimeSwitch::VerifyPersistTables, false);
        Graphics::RuntimeSwitches::Assign(RuntimeSwitch::NoPersistSamplerKey, true);
        checks(PointClamp, "the old key, first sampler");
        checks(LowerMaximumLod, "the old key, other sampler");
        checked = checks(PointClamp, "the old key, back to the first sampler");
        Require(checked.second != 0u, "persistent tables: " + mode + "the switch did not bring back the check after another sampler used the table" + counted(checked));
        Graphics::RuntimeSwitches::Assign(RuntimeSwitch::NoPersistSamplerKey, false);
        DirectSamplerShader = false;
        std::fill(Srt.begin() + 12, Srt.begin() + 16, 0u);
        AgcDriver::GuestMemory::BumpCollectEpoch();
        settle("the builds after the other samplers");
    }

    if (!naive && !verifyAll) {
        Graphics::RuntimeSwitches::Assign(RuntimeSwitch::NoPersistScratchReuse, true);
        sample(result, 3, Row(block.Texels(3)), "a build with new work arrays");
        Graphics::RuntimeSwitches::Assign(RuntimeSwitch::NoPersistScratchReuse, false);
        const auto reused = sample(result, 5, Row(block.Texels(5)), "a build with the thread's work arrays");
        const auto again = sample(result, 7, Row(block.Texels(7)), "a second build with the thread's work arrays");
        Require(PersistentServed(again) == PersistentServed(reused) && PersistentResolved(again) == PersistentResolved(reused), "persistent tables: " + mode + "reused work arrays changed what a quiet build served (" + PersistentText(again) + " after " + PersistentText(reused) + ")");
    }

    std::vector<std::uint32_t> elsewhere;
    const auto beforeThread = Graphics::PersistentTableCounted();
    std::thread other([&] {
        AgcDriver::GuestMemory::BumpCollectEpoch();
        elsewhere = Dispatch(device, result, 9);
    });
    other.join();
    step = PersistentStep(beforeThread);
    Require(elsewhere == Row(block.Texels(9)), "persistent tables: " + mode + "a build on another thread sampled the wrong entry");
    const auto refusedElsewhere = step.resolved[static_cast<std::size_t>(Graphics::PersistentTableMiss::Refused)];
    if (!naive && !verifyAll) Require(step.builds == 1u && PersistentServed(step) + refusedElsewhere == Records && PersistentResolved(step) == refusedElsewhere && (!strictViews || step.servedViews == 0u) && (fromStorage || refusedElsewhere == 0u), "persistent tables: " + mode + "a build on another thread did not serve the write-stamped records this thread made, or proved a view this thread looked up in another table state (" + PersistentText(step) + ")");

    Fill(block, 17, 0.75f);
    AgcDriver::GuestMemory::BumpCollectEpoch();
    const auto beforeCpuWrite = Graphics::PersistTableCounted();
    const bool viewChecked = fromStorage && !naive && !verifyAll && !strictViews;
    if (viewChecked) Graphics::RuntimeSwitches::Assign(RuntimeSwitch::VerifyTableViews, true);
    const auto viewsBeforeWrite = Graphics::ImageTableReuses();
    step = sample(result, 17, Row(block.Texels(17)), "texture memory written by the CPU");
    if (viewChecked) {
        const auto viewsAfterWrite = Graphics::ImageTableReuses();
        Graphics::RuntimeSwitches::Assign(RuntimeSwitch::VerifyTableViews, false);
        Require(viewsAfterWrite.viewsMismatched == viewsBeforeWrite.viewsMismatched, "persistent tables: " + mode + "a view served in a new collect epoch returned another texture than the lookup after the CPU wrote its memory (" + std::to_string(viewsAfterWrite.viewsMismatched - viewsBeforeWrite.viewsMismatched) + " mismatches in " + std::to_string(viewsAfterWrite.viewsVerified - viewsBeforeWrite.viewsVerified) + " checks)");
    }
    if (probed && !verifyAll) {
        const auto cpuProbe = PersistSince(beforeCpuWrite);
        Require(cpuProbe.deltaBuilds[2] == 1u && cpuProbe.deltaEntries[2] == 1u, "persistent tables: " + mode + "the probe did not count the build after a CPU write to one texture as a build with one changed entry (builds with 1-9 changed entries " + std::to_string(cpuProbe.deltaBuilds[2]) + ", changed entries " + std::to_string(cpuProbe.deltaEntries[2]) + ")");
    }
    expectResolved(step, "texture memory written by the CPU");
    if (!naive && !verifyAll && strictViews) Require(step.servedViews == 0u, "persistent tables: " + mode + "the first build of a new collect epoch proved a storage-image view no lookup of that epoch made (" + PersistentText(step) + ")");
    settle("after a CPU write");

    std::vector<float> stored(Width * Height);
    for (std::uint32_t texel = 0; texel < Width * Height; ++texel) stored[texel] = -1.0f - static_cast<float>(texel);
    AgcDriver::GuestMemory::Write(AddressOf(block.Texels(11)), std::as_bytes(std::span(stored)));
    step = sample(result, 11, Row(stored.data()), "texture memory stored by the driver");
    expectResolved(step, "texture memory stored by the driver");
    settle("after a driver store");

    SetOutput(block.Texels(13));
    const auto writer = Compile(device, block);
    SetOutput(Output.data());
    static_cast<void>(Dispatch(device, writer, 7));
    const auto beforeWritten = Graphics::PersistentTableCounted();
    const auto sampledWritten = Dispatch(device, result, 13);
    step = PersistentStep(beforeWritten);
    Graphics::CompletePendingCpuWrites(context, AddressOf(block.Texels(13)), TextureBytes);
    const std::vector<float> written(block.Texels(13), block.Texels(13) + Width * Height);
    Require(std::bit_cast<std::uint32_t>(written[0]) == Row(block.Texels(7))[0], "persistent tables: " + mode + "the dispatch writing into an entry's texels stored the wrong values");
    judge(sampledWritten == Row(written.data()), step, "texture memory written by a dispatch");
    expectResolved(step, "texture memory written by a dispatch");
    settle("after a dispatch wrote an entry");

    Store(device, block, 23);
    std::vector<float> imaged(Width);
    for (std::uint32_t x = 0; x < Width; ++x) imaged[x] = -4.0f - static_cast<float>(x);
    step = sample(result, 23, Row(imaged.data()), "a texture an image store left results pending over");
    if (!fromStorage) expectResolved(step, "a texture an image store left results pending over");
    Graphics::StorageTexture::FlushPending(AddressOf(block.Texels(23)), TextureBytes, nullptr, "test");
    device.WaitIdle();
    settle("after an image store");

    if (fromStorage && !naive) {
        constexpr std::uint32_t OffKeyRecord = 15;
        Graphics::RuntimeSwitches::Assign(RuntimeSwitch::VerifyTableViews, true);
        const auto offKeyStarted = Graphics::ImageTableReuses();
        const auto offKeyBefore = Graphics::PersistentTableCounted();
        Store(device, block, OffKeyRecord, StoreCode, Format32UInt);
        std::vector<float> offKeyTexels(Width);
        for (std::uint32_t x = 0; x < Width; ++x) offKeyTexels[x] = -4.0f - static_cast<float>(x);
        static_cast<void>(sample(result, OffKeyRecord, Row(offKeyTexels.data()), "a texture an image store of another format left results pending over"));
        static_cast<void>(sample(result, OffKeyRecord, Row(offKeyTexels.data()), "a second build while another format's image is pending over a texture"));
        const auto offKeyMade = PersistentStep(offKeyBefore);
        Graphics::StorageTexture::FlushPending(AddressOf(block.Texels(OffKeyRecord)), TextureBytes, nullptr, "test");
        device.WaitIdle();
        static_cast<void>(sample(result, OffKeyRecord, Row(offKeyTexels.data()), "a texture whose other-format image no longer holds results"));
        static_cast<void>(sample(result, OffKeyRecord, Row(offKeyTexels.data()), "a second build after another format's image flushed"));
        const auto offKeyDone = Graphics::ImageTableReuses();
        std::printf("persistent tables, %sa view over another format's pending image: %llu off-key records, %llu views verified, %llu mismatched\n", mode.c_str(), static_cast<unsigned long long>(offKeyMade.offKeyViews), static_cast<unsigned long long>(offKeyDone.viewsVerified - offKeyStarted.viewsVerified), static_cast<unsigned long long>(offKeyDone.viewsMismatched - offKeyStarted.viewsMismatched));
        Require(offKeyMade.offKeyViews != 0u, "persistent tables: " + mode + "no record held a view over a storage image of another format than the lookup's, so the off-key case tests nothing (" + PersistentText(offKeyMade) + ")");
        Require(offKeyDone.viewsMismatched == offKeyStarted.viewsMismatched, "persistent tables: " + mode + "a record served a view over another format's image after its results flushed, where the lookup returns the image of the T#'s own format");
        Graphics::RuntimeSwitches::Assign(RuntimeSwitch::VerifyTableViews, false);
        settle("after a view over another format's image");
    }

    if (fromStorage && !naive && !verifyAll && !strictViews) {
        constexpr std::uint32_t Unrelated = 63;
        const auto beforeQuiet = Graphics::PersistentTableCounted();
        static_cast<void>(sample(result, 3, Row(block.Texels(3)), "a quiet build before an unrelated storage image is made"));
        const auto quietViews = PersistentStep(beforeQuiet);
        Store(device, block, Unrelated);
        const auto beforeMade = Graphics::PersistentTableCounted();
        static_cast<void>(sample(result, 3, Row(block.Texels(3)), "a build after an unrelated storage image was made"));
        const auto madeViews = PersistentStep(beforeMade);
        std::printf("persistent tables, %sviews after an unrelated storage image was made: before %s; after %s\n", mode.c_str(), PersistentText(quietViews).c_str(), PersistentText(madeViews).c_str());
        Require(quietViews.servedViews != 0u && madeViews.servedViews != 0u, "persistent tables: " + mode + "the views were refused after a storage image that no entry views was made (" + PersistentText(madeViews) + ")");
        settle("after an unrelated storage image was made");
    }

    const auto beforeEpoch = Graphics::PersistentTableCounted();
    static_cast<void>(sample(result, 7, Row(block.Texels(7)), "a quiet build before a new collect epoch"));
    const auto quiet = PersistentStep(beforeEpoch);
    AgcDriver::GuestMemory::BumpCollectEpoch();
    step = sample(result, 7, Row(block.Texels(7)), "a new collect epoch with nothing written");
    std::printf("persistent tables, %sthe quiet build before a new collect epoch: %s; the first build of the new epoch: %s\n", mode.c_str(), PersistentText(quiet).c_str(), PersistentText(step).c_str());
    if (!naive && !verifyAll) {
        Require(!fromStorage || quiet.servedViews != 0u, "persistent tables: " + mode + "no storage-image view was served before the new collect epoch, so the epoch case tests nothing (" + PersistentText(quiet) + ")");
        Require(strictViews ? step.servedViews == 0u : (!fromStorage || step.servedViews != 0u), "persistent tables: " + mode + (strictViews ? "the first build of a new collect epoch with nothing written proved a storage-image view no lookup of that epoch made (" : "the first build of a new collect epoch with nothing written served no storage-image view after collecting their ranges (") + PersistentText(step) + ")");
    }
    settle("after a new collect epoch with nothing written");

    if (fromStorage && !naive && !verifyAll) {
        constexpr std::uint32_t SharedBase = 9;
        auto* words = block.Table() + SharedBase * (Stride / 4u) + 4u;
        const auto halved = ImageWithHeight(block.Texels(SharedBase), Height / 2u);
        std::copy(halved.begin(), halved.end(), words);
        const auto other = Compile(device, block);
        SetRecord(block, SharedBase, SharedBase);
        const auto beforeShared = Graphics::PersistentTableCounted();
        const auto sharedStarted = Graphics::ImageTableReuses();
        if (!strictViews) Graphics::RuntimeSwitches::Assign(RuntimeSwitch::VerifyTableViews, true);
        static_cast<void>(sample(result, 3, Row(block.Texels(3)), "a quiet build before another table views a texture's base in another size"));
        const auto alone = PersistentStep(beforeShared);
        static_cast<void>(sample(other, SharedBase, Row(block.Texels(SharedBase)), "another table viewing a texture's base in another size"));
        step = sample(result, SharedBase, Row(block.Texels(SharedBase)), "the first table after another table viewed its texture's base in another size");
        std::printf("persistent tables, %sviews of one base in two sizes: before %s; after %s\n", mode.c_str(), PersistentText(alone).c_str(), PersistentText(step).c_str());
        if (strictViews) {
            Require(alone.servedViews != 0u && step.servedViews < alone.servedViews && step.resolved[static_cast<std::size_t>(Graphics::PersistentTableMiss::Refused)] >= 1u, "persistent tables: " + mode + "a view was proved while another table's view of the same base address in another size was recorded (" + PersistentText(step) + ")");
        } else {
            const auto sharedDone = Graphics::ImageTableReuses();
            Graphics::RuntimeSwitches::Assign(RuntimeSwitch::VerifyTableViews, false);
            Require(alone.servedViews != 0u && step.servedViews != 0u, "persistent tables: " + mode + "no view was served around another table's view of the same base address in another size (" + PersistentText(step) + ")");
            Require(sharedDone.viewsVerified > sharedStarted.viewsVerified && sharedDone.viewsMismatched == sharedStarted.viewsMismatched, "persistent tables: " + mode + "a view served beside another table's view of the same base address in another size returned another texture than the lookup (" + std::to_string(sharedDone.viewsMismatched - sharedStarted.viewsMismatched) + " mismatches in " + std::to_string(sharedDone.viewsVerified - sharedStarted.viewsVerified) + " checks)");
        }
        if (strictViews) unprovable += 1u;
        settle("after another table viewed a texture's base in another size");
    }

    Graphics::ReleaseTextureCaches(~std::uint64_t{0});
    Fill(block, 29, 0.875f);
    AgcDriver::GuestMemory::BumpCollectEpoch();
    step = sample(result, 29, Row(block.Texels(29)), "an image made again at the same address");
    expectResolved(step, "an image made again at the same address");
    settle("after the images were made again");

    const auto unwatched = AddressOf(block.Texels(25));
    const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> unwatchedRange{{{unwatched, unwatched + TextureBytes}}};
    AgcDriver::GuestMemory::Unwatch(unwatched, TextureBytes);
    Fill(block, 25, 0.375f);
    AgcDriver::GuestMemory::BumpCollectEpoch();
    step = sample(result, 25, Row(block.Texels(25)), "a texture range written by the CPU after it left the write watch");
    expectResolved(step, "a texture range written by the CPU after it left the write watch");
    AgcDriver::GuestMemory::Rewatch(unwatchedRange);
    AgcDriver::GuestMemory::BumpCollectEpoch();
    unprovable += TexturesPerPage;
    settle("after a texture range left the write watch and came back");

    const auto imported = AddressOf(block.Texels(35));
    if (AgcDriver::GuestMemory::ImportWatched(imported, TextureBytes, [] { return true; }, true)) {
        step = sample(result, 35, Row(block.Texels(35)), "a texture range imported again");
        if (!fromStorage || strictViews) expectResolved(step, "a texture range imported again");
        settle("after an import");
    } else {
        std::puts("the import of a texture range was refused: the import case is not tested");
    }

    const auto forgetsBefore = AgcDriver::GuestMemory::WriteIndexCounted().bySource[static_cast<std::size_t>(AgcDriver::GuestMemory::WriteBumpSource::Forget)];
    {
        GuestAllocations::Mutation mutation;
        mutation.Remove(block.Table());
    }
    {
        GuestAllocations::Mutation mutation;
        mutation.Add(block.Table(), block.Registered(), true, true, true);
    }
    const bool forgotten = AgcDriver::GuestMemory::WriteIndexCounted().bySource[static_cast<std::size_t>(AgcDriver::GuestMemory::WriteBumpSource::Forget)] > forgetsBefore;
    step = sample(result, 31, Row(block.Texels(31)), "the table and its textures unmapped and mapped again");
    if (forgotten) expectResolved(step, "the table and its textures unmapped and mapped again");
    else std::puts("the guest allocation change sent no forget event: the remap case checks only the texels");
    settle("after a remap");

    AgcDriver::GuestMemory::Unwatch(AddressOf(block.Table()), Records * Stride);
    step = sample(result, 33, Row(block.Texels(33)), "the table's pages left the write watch");
    const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> tableRange{{{AddressOf(block.Table()), AddressOf(block.Table()) + Records * Stride}}};
    AgcDriver::GuestMemory::Rewatch(tableRange);
    AgcDriver::GuestMemory::BumpCollectEpoch();
    settle("after the table's pages came back to the write watch");

    SetRecord(block, 19, Moved);
    AgcDriver::GuestMemory::BumpCollectEpoch();
    const auto moved = Compile(device, block);
    step = sample(moved, 19, Row(block.Texels(Moved)), "a T# rewritten to another texture");
    if (!naive && !verifyAll) Require(step.resolved[static_cast<std::size_t>(Graphics::PersistentTableMiss::New)] >= 1u, "persistent tables: " + mode + "the rewritten T# was served from another entry's record (" + PersistentText(step) + ")");
    static_cast<void>(sample(result, 19, Row(block.Texels(19)), "the table that still holds the old T#"));
    static_cast<void>(sample(moved, 21, Row(block.Texels(21)), "the rewritten table's other entries"));

#ifdef _WIN32
    {
        constexpr std::uint32_t ZeroedRecord = 37;
        ZeroableBlock zone;
        for (std::uint32_t texel = 0; texel < Width * Height; ++texel) zone.Texels()[texel] = 0.25f + static_cast<float>(texel);
        SetRecord(block, ZeroedRecord, ZeroedRecord);
        const auto words = Image(zone.Texels());
        std::copy(words.begin(), words.end(), block.Table() + ZeroedRecord * (Stride / 4u) + 4u);
        AgcDriver::GuestMemory::BumpCollectEpoch();
        const auto zeroedTable = Compile(device, block);
        for (std::uint64_t build = 0; build <= CpuWriteResolutions + 1u; ++build) static_cast<void>(sample(zeroedTable, ZeroedRecord, Row(zone.Texels()), "a table over the block to be mapped to the zero page"));
        const auto forgetSource = static_cast<std::size_t>(AgcDriver::GuestMemory::WriteBumpSource::Forget);
        const auto forgetsBefore = AgcDriver::GuestMemory::WriteIndexCounted().bySource[forgetSource];
        GuestArena::GuestArenaMapZero_nid_postfix(zone.Base(), ZeroableBlock::Granule);
        const bool observed = AgcDriver::GuestMemory::WriteIndexCounted().bySource[forgetSource] > forgetsBefore;
        const std::vector<float> zeros(Width * Height, 0.0f);
        step = sample(zeroedTable, ZeroedRecord, Row(zeros.data()), "a texture's block mapped to the zero page with nothing written");
        if (observed) expectResolved(step, "a texture's block mapped to the zero page with nothing written");
        else std::puts("mapping the zero page sent no forget event: the zero-page case checks only the texels");
        SetRecord(block, ZeroedRecord, ZeroedRecord);
    }
#endif

    if (probed) {
        const auto probeTotals = PersistSince(probeStart);
        if (!verifyAll) {
            const auto classEntries = probeTotals.firstEntries + probeTotals.unchanged + probeTotals.newWords + probeTotals.otherTexture + probeTotals.sourceWritten + probeTotals.perUseCopy + probeTotals.shaderWritten;
            Require(outcomeTotal(probeTotals) == classEntries, "persistent tables: " + mode + "the probe counted " + std::to_string(outcomeTotal(probeTotals)) + " entries by what the persistent path did and " + std::to_string(classEntries) + " against the last build at the address");
            std::uint64_t bucketed = 0;
            for (const auto builds : probeTotals.deltaBuilds) bucketed += builds;
            Require(bucketed == probeTotals.builds, "persistent tables: " + mode + "the probe put " + std::to_string(bucketed) + " of " + std::to_string(probeTotals.builds) + " builds in a bucket of changed entries");
            Require(probeTotals.deltaBuilds[1] >= 1u, "persistent tables: " + mode + "no quiet build was counted as a build with no changed entry");
        }
        Graphics::SetPersistTableMinimumEntriesForTest(0);
    }
    const auto totals = PersistentStep(start);
    std::string staleList;
    for (const auto& what : stale) staleList += " " + what + ";";
    std::printf("persistent tables, %s%zu stale cases:%s %s\n", mode.c_str(), stale.size(), stale.empty() ? " none;" : staleList.c_str(), PersistentText(totals).c_str());
    if (verifyAll) {
        Require(totals.verified > 0u, "persistent tables: " + mode + "the verify mode checked no record");
        if (naive) Require(totals.mismatched > 0u, "persistent tables: " + mode + "the verify mode found no mismatch while the write events were broken");
        else Require(totals.mismatched == 0u, "persistent tables: " + mode + "the verify mode found " + std::to_string(totals.mismatched) + " records that a full resolve disagrees with");
    } else if (naive) {
        const auto went = [&](const char* what) { return std::find(stale.begin(), stale.end(), std::string(what)) != stale.end(); };
        Require(went("texture memory written by the CPU"), "persistent tables: " + mode + "the cache with its write events broken did not sample old texels after a CPU write, so the CPU case tests nothing");
        if (!fromStorage) {
            for (const char* what : {"texture memory stored by the driver", "a texture range written by the CPU after it left the write watch"}) {
                Require(went(what), "persistent tables: " + mode + "the cache with its write events broken did not sample old texels in the case '" + what + "', so the case tests nothing");
            }
        }
    }
    Graphics::RuntimeSwitches::Assign(RuntimeSwitch::VerifyPersistTables, false);
    Graphics::SetPersistentVerifyRotationForTest(0);
    Graphics::SetPersistentTableMinimumEntriesForTest(0);
    Graphics::SetViewProofMinimumEntriesForTest(0);
    Graphics::ClearPersistentTablesForTest();
    {
        std::lock_guard gpu(AgcDriver::GuestMemory::GpuMutex());
        Graphics::ClearCachedTextures(device.Device());
    }
    Graphics::SampledFromStorageForTest(true);
    return true;
}

void CheckPersistentSuite() {
    if (!PersistentSuite()) return;
    const auto stats = AgcDriver::Graphics::PersistentTableCounted();
    std::printf("persistent tables in this run: %s\n", PersistentText(stats).c_str());
    Require(stats.builds > 0u, "persistent tables: the run with APS5_PERSIST_TABLE_MIN_ENTRIES set built no table on the persistent path");
}

int main(int argc, char** argv) {
    try {
        const std::string selected = argc > 1 ? argv[1] : "";
        if (selected == "persistent" || selected == "persistent-verify") {
            const bool verifyAll = selected == "persistent-verify";
            GuestBlock viewedBlock;
            GuestBlock snapshotBlock(UnimportableBytes);
            const auto device = OpenVulkanTestDevice();
            if (!device) return VulkanTestSkipped;
            if (!RunPersistentTables(*device, viewedBlock, true, verifyAll)) return VulkanTestSkipped;
            if (!RunPersistentTables(*device, snapshotBlock, false, verifyAll)) return VulkanTestSkipped;
            std::puts("persistent image table tests passed");
            return 0;
        }
        if (selected == "persist-counters") {
            GuestBlock shared;
            GuestBlock plain;
            GuestBlock snapshotShared;
            GuestBlock snapshotPlain;
            const auto device = OpenVulkanTestDevice();
            if (!device) return VulkanTestSkipped;
            if (!RunPersistCounters(*device, shared, plain, true)) return VulkanTestSkipped;
            if (!RunPersistCounters(*device, snapshotShared, snapshotPlain, false)) return VulkanTestSkipped;
            std::puts(std::getenv("APS5_PROFILE_DRAW") != nullptr ? "persistent table counter tests passed" : "persistent table counters stay at zero without APS5_PROFILE_DRAW");
            return 0;
        }
        if (selected == "--untracked-mutation") {
            GuestBlock block;
            const auto device = OpenVulkanTestDevice();
            if (!device) return VulkanTestSkipped;
            RunUntrackedImageTableMutation(*device, block);
            CheckPersistentSuite();
            std::puts("untracked image table mutation test passed");
            return 0;
        }
        if (selected == "--retaken-depth-surface" || selected == "--retaken-cleared-depth-surface" || selected == "--retaken-mirrored-depth-surface" || selected == "--retired-depth-surface") {
            GuestBlock block(UnimportableBytes);
            const auto device = OpenVulkanTestDevice();
            if (!device) return VulkanTestSkipped;
            const bool tested = selected == "--retaken-depth-surface" ? RunRetakenDepthSurface(*device, block) : selected == "--retired-depth-surface" ? RunRetiredDepthSurface(*device, block) : RunMirroredDepthSurface(*device, block, selected == "--retaken-cleared-depth-surface");
            if (!tested) return VulkanTestSkipped;
            auto name = selected.substr(2);
            std::replace(name.begin(), name.end(), '-', ' ');
            CheckPersistentSuite();
            std::puts(("image table reuse: the " + name + " test passed").c_str());
            return 0;
        }
        if (selected == "--entry-limit") {
#ifdef _WIN32
            Require(_putenv_s("APS5_STORAGE_CACHE_ENTRIES", std::to_string(EntryLimit).c_str()) == 0, "cannot set the storage cache's entry limit");
#else
            Require(setenv("APS5_STORAGE_CACHE_ENTRIES", std::to_string(EntryLimit).c_str(), 1) == 0, "cannot set the storage cache's entry limit");
#endif
            GuestBlock viewed;
            const auto device = OpenVulkanTestDevice();
            if (!device) return VulkanTestSkipped;
            if (!RunEntryLimit(*device, viewed)) return VulkanTestSkipped;
            CheckPersistentSuite();
            std::puts("image table reuse: the entry limit test passed");
            return 0;
        }
        if (argc > 1 && std::string(argv[1]) == "entry-memo") {
            GuestBlock shared;
            GuestBlock plain;
            const auto device = OpenVulkanTestDevice();
            if (!device) return VulkanTestSkipped;
            if (!RunEntryMemo(*device, shared, plain)) return VulkanTestSkipped;
            std::puts("image table entry memo tests passed");
            return 0;
        }
        if (argc > 1 && std::string(argv[1]) == "records") {
            GuestBlock shared;
            GuestBlock plain;
            const auto device = OpenVulkanTestDevice();
            if (!device) return VulkanTestSkipped;
            if (!RunReusedTableRecords(*device, shared, plain)) return VulkanTestSkipped;
            std::puts("image table reuse record tests passed");
            return 0;
        }
        RunSameBaseViews();
        GuestBlock block;
        GuestBlock stores(UnimportableBytes);
        GuestBlock pending(UnimportableBytes);
        GuestBlock viewed;
        GuestBlock plain;
        GuestBlock viewedProof;
        GuestBlock plainProof;
        GuestBlock viewedDcc;
        GuestBlock plainDcc;
        GuestBlock viewedKilled;
        GuestBlock plainKilled;
        const auto device = OpenVulkanTestDevice();
        if (!device) return VulkanTestSkipped;
        RunTests(*device, block, stores);
        RunPendingWriteBack(*device, pending);
        RunViewedStore(*device, viewed, plain, false);
        RunViewedStore(*device, viewedProof, plainProof, true);
        RunViewedStore(*device, viewedDcc, plainDcc, true, 1);
        RunViewedStore(*device, viewedKilled, plainKilled, true, 2);
        CheckPersistentSuite();
        std::puts("image table reuse tests passed");
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
