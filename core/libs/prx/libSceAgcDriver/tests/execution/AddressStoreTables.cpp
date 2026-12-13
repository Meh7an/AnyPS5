#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Execution/include/VulkanDevice.hpp"
#include "prx/libSceAgcDriver/Graphics/include/AddressStoreTargets.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Recorder.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Resources.hpp"
#include "prx/libSceAgcDriver/Graphics/include/ShaderResources.hpp"
#include "prx/libc/include/GuestAllocations.hpp"
#include "Recompiler.hpp"
#include "VulkanTestDevice.hpp"
#include "ExecutionHelpers.hpp"
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <iostream>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <vector>

namespace {

using AgcDriver::Graphics::Require;
using ShaderRecompiler::ShaderStage;
using Words = std::array<std::uint32_t, 4>;
using Ranges = AgcDriver::Graphics::Recorder::ReadList;

constexpr std::uint32_t Lanes = 32;
constexpr std::size_t BlockBytes = 65536;
constexpr std::uint32_t RecordBytes = 64;
constexpr std::uint32_t NumberOffset = 60;
constexpr std::uint32_t NumberMask = 0x00ffffffu;
constexpr std::uint32_t NumberTag = 0x5a000000u;
constexpr std::uint32_t TableEntries = 256;
constexpr std::uint32_t Untouched = 0xdeadbeefu;
constexpr std::uint32_t FirstNumber = 7;
constexpr std::uint32_t SecondNumber = 200;
constexpr std::uint32_t ThirdNumber = 31;
constexpr std::uint32_t FormatR32Uint = 0x00014facu;
constexpr std::size_t TableAt = 0x1000;
constexpr std::size_t FirstAt = 0x4000;
constexpr std::size_t SecondAt = 0x6000;
constexpr std::size_t ThirdAt = 0x8000;
constexpr std::uint64_t WidestElement = 16;

alignas(256) constexpr std::array<std::uint32_t, 21> Code{
    0xe030203c, 0x80000100, 0xbf8c3f70, 0x360202ff, 0x00ffffff, 0x4a0400ff, 0x00000100, 0xbe88037e, 0x7e120501, 0x7d840209, 0xbe8a3c6a,
    0x8f0b8409, 0xf4280302, 0x16000000, 0xbf8cc07f, 0xe0102000, 0x80030200, 0x897e0a7e, 0xbf89fff5, 0xbefe0308, 0xbf810000,
};

class GuestBlock {
public:
    GuestBlock() {
#ifdef _WIN32
        block = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, BlockBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
#else
        block = static_cast<std::uint8_t*>(std::aligned_alloc(BlockBytes, BlockBytes));
#endif
        Require(block != nullptr, "cannot allocate the guest block");
        std::memset(block, 0, BlockBytes);
        GuestAllocations::Mutation().Add(block, BlockBytes, true, true, true);
    }
    ~GuestBlock() { GuestAllocations::Mutation().Remove(block); }
    GuestBlock(const GuestBlock&) = delete;
    GuestBlock& operator=(const GuestBlock&) = delete;

    std::uint32_t* Dwords(std::size_t at) const { return reinterpret_cast<std::uint32_t*>(block + at); }
    std::uint64_t Address(std::size_t at) const { return reinterpret_cast<std::uintptr_t>(block + at); }

private:
    std::uint8_t* block = nullptr;
};

Words Buffer(std::uint64_t address, std::uint32_t stride, std::uint32_t records, std::uint32_t word3) {
    return {static_cast<std::uint32_t>(address), (static_cast<std::uint32_t>(address >> 32u) & 0xffffu) | (stride << 16u), records, word3};
}

void SetEntry(const GuestBlock& guest, std::uint32_t number, const Words& descriptor) {
    std::memcpy(guest.Dwords(TableAt) + number * 4u, descriptor.data(), sizeof(descriptor));
}

void SetNumber(const GuestBlock& guest, std::uint32_t record, std::uint32_t number) {
    guest.Dwords(0)[(record * RecordBytes + NumberOffset) / 4u] = number | NumberTag;
}

std::shared_ptr<const Ranges> Targets(const ShaderRecompiler::RecompileResult& result) {
    std::lock_guard gpu(AgcDriver::GuestMemory::GpuMutex());
    const auto* recorder = AgcDriver::Graphics::Recorder::Active();
    Require(recorder != nullptr, "the device has no command recorder");
    return AgcDriver::Graphics::AddressStoreTargets(*recorder, result);
}

void ExpectTargets(const ShaderRecompiler::RecompileResult& result, const Ranges& expected, const std::string& what) {
    const auto targets = Targets(result);
    Require(targets != nullptr, what + ": the stores were not bounded");
    Require(*targets == expected, what + ": " + std::to_string(targets->size()) + " ranges were named, expected " + std::to_string(expected.size()) + ", or they differ");
}

void ExpectExtent(const Words& descriptor, std::uint32_t offset, std::optional<std::uint64_t> expected, const std::string& what) {
    const auto extent = AgcDriver::Graphics::BufferStoreExtent(descriptor, offset);
    Require(extent == expected, what + ": stores reach " + (extent ? std::to_string(*extent) : std::string("any")) + " bytes, expected " + (expected ? std::to_string(*expected) : std::string("any")));
}

void ExtentTests() {
    constexpr std::uint64_t base = 0x10000000;
    const auto swizzled = [](Words descriptor) {
        descriptor[1] |= 0x80000000u;
        return descriptor;
    };
    ExpectExtent(Buffer(base, 4, 100, FormatR32Uint), 0, 400 + WidestElement, "a structured buffer");
    ExpectExtent(Buffer(base, 4, 100, FormatR32Uint | 0x10000000u), 8, 408 + WidestElement, "a buffer that checks only the index, with an offset");
    ExpectExtent(Buffer(base, 1, 1000, FormatR32Uint | 0x30000000u), 0, 1000 + WidestElement, "a raw buffer");
    ExpectExtent(Buffer(base, 0, 1000, FormatR32Uint | 0x30000000u), 0, 1000 + WidestElement, "a raw buffer without a stride");
    ExpectExtent(Buffer(base, 4, 100, FormatR32Uint | 0x20000000u), 0, std::nullopt, "a buffer without a bounds check");
    ExpectExtent(Buffer(base, 4, 0, FormatR32Uint | 0x20000000u), 0, 0, "an empty buffer without a bounds check");
    ExpectExtent(Buffer(base, 4, 100, 0x00000facu), 0, 0, "a buffer without a format");
    ExpectExtent(Buffer(base, 4, 100, FormatR32Uint | 0x80000000u), 0, 0, "a texture descriptor");
    ExpectExtent(Buffer(0, 4, 100, FormatR32Uint), 0, 0, "a null buffer");
    ExpectExtent(Buffer(base, 0x3fff, 0xffffffffu, FormatR32Uint), 0, (std::uint64_t{1} << 32u) + WidestElement, "a buffer past the 32-bit offset");
    ExpectExtent(swizzled(Buffer(base, 16, 100, FormatR32Uint)), 0, 1600 + 8 * 20 + WidestElement, "a swizzled buffer");
    ExpectExtent(swizzled(Buffer(base, 16, 100, FormatR32Uint | (3u << 21u))), 0, 1600 + 64 * 20 + WidestElement, "a swizzled buffer with 64 lanes");
}

void CheckOutput(const GuestBlock& guest, std::size_t at, std::uint32_t number, const std::vector<std::uint32_t>& numbers, const std::string& what) {
    for (std::uint32_t lane = 0; lane < Lanes; ++lane) {
        const auto expected = numbers[lane] == number ? 0x100u + lane : Untouched;
        const auto stored = guest.Dwords(at)[lane];
        Require(stored == expected, what + ": lane " + std::to_string(lane) + " of the buffer at " + Hex(static_cast<std::uint32_t>(at)) + " holds " + Hex(stored) + ", expected " + Hex(expected));
    }
}

}

int main() {
    try {
        ExtentTests();
        const auto device = OpenVulkanTestDevice();
        if (!device) return VulkanTestSkipped;
        GuestBlock guest;
        std::vector<std::uint32_t> numbers(Lanes);
        for (std::uint32_t lane = 0; lane < Lanes; ++lane) {
            numbers[lane] = lane % 4u == 3u ? 0u : lane % 2u == 0u ? FirstNumber : SecondNumber;
            SetNumber(guest, lane, numbers[lane]);
            for (const auto at : {FirstAt, SecondAt, ThirdAt}) guest.Dwords(at)[lane] = Untouched;
        }
        SetEntry(guest, FirstNumber, Buffer(guest.Address(FirstAt), 4, Lanes, FormatR32Uint));
        SetEntry(guest, SecondNumber, Buffer(guest.Address(SecondAt), 4, Lanes, FormatR32Uint));
        SetEntry(guest, ThirdNumber, Buffer(guest.Address(ThirdAt), 4, Lanes, FormatR32Uint));
        const auto range = [&](std::size_t at) { return std::pair{guest.Address(at), guest.Address(at) + Lanes * 4u + WidestElement}; };

        std::vector<std::uint32_t> userData;
        for (const auto& descriptor : {Buffer(guest.Address(0), RecordBytes, Lanes, FormatR32Uint), Buffer(guest.Address(TableAt), 16, TableEntries, FormatR32Uint)}) userData.insert(userData.end(), descriptor.begin(), descriptor.end());
        const std::array<ShaderRecompiler::MemoryRegion, 1> memory{{{reinterpret_cast<std::uintptr_t>(Code.data()), std::as_bytes(std::span(Code))}}};
        ShaderRecompiler::RecompileRequest request{
            {ShaderStage::Compute, reinterpret_cast<std::uintptr_t>(Code.data()), Code, 0, {}},
            {Lanes, 0, userData, ShaderRecompiler::ShaderComputeStageInfo{{Lanes, 1, 1}, 0, {false, false, false}, false, 1}, std::nullopt, std::nullopt, memory},
            device->Target(),
            {0, 0, 0, 128}
        };
        request.useCache = false;
        const auto result = ShaderRecompiler::Recompile(request);
        Require(AgcDriver::Graphics::ProgramStoresThroughAddresses(result), "a store through a descriptor read at run time did not count as a store through an address");
        const auto tables = AgcDriver::Graphics::ProgramStoreTables(result);
        Require(tables->size() == 1 && tables->front().offset == 0 && tables->front().numbers.size() == 1, "the program's stores did not name one descriptor table and one list: " + std::to_string(tables->size()) + " tables");
        const auto& number = tables->front().numbers.front();
        Require(number.buffer != tables->front().buffer && number.offset == NumberOffset && number.mask == NumberMask, "the list of descriptor numbers was misread: buffer " + std::to_string(number.buffer) + ", offset " + std::to_string(number.offset) + ", mask " + Hex(number.mask));

        static_cast<void>(device->graphicsContext());
        const auto dispatch = [&] { device->Dispatch(result, 1, 1, 1, {}, reinterpret_cast<std::uintptr_t>(Code.data())); };
        dispatch();
        {
            std::lock_guard gpu(AgcDriver::GuestMemory::GpuMutex());
            const auto* recorder = AgcDriver::Graphics::Recorder::Active();
            Require(recorder != nullptr, "the device has no command recorder");
            Require(recorder->PendingWriteOverlaps(guest.Address(FirstAt), 4) && recorder->PendingWriteOverlaps(guest.Address(SecondAt), 4), "the recorded dispatch left no pending write over a buffer it stores into");
            Require(!recorder->PendingWriteOverlaps(guest.Address(ThirdAt), 4) && !recorder->PendingWriteOverlaps(guest.Address(0), TableAt + TableEntries * 16u), "the recorded dispatch left a pending write over a buffer its list does not name, the list or the table");
        }
        device->WaitIdle();
        CheckOutput(guest, FirstAt, FirstNumber, numbers, "the first dispatch");
        CheckOutput(guest, SecondAt, SecondNumber, numbers, "the first dispatch");
        CheckOutput(guest, ThirdAt, ThirdNumber, numbers, "the first dispatch");
        ExpectTargets(result, {range(FirstAt), range(SecondAt)}, "the dispatch's list");
        ExpectTargets(result, {range(FirstAt), range(SecondAt)}, "the unchanged list");

        SetNumber(guest, 5, ThirdNumber);
        numbers[5] = ThirdNumber;
        ExpectTargets(result, {range(FirstAt), range(SecondAt), range(ThirdAt)}, "a list that gained a buffer");
        for (const auto at : {FirstAt, SecondAt}) {
            for (std::uint32_t lane = 0; lane < Lanes; ++lane) guest.Dwords(at)[lane] = Untouched;
        }
        dispatch();
        device->WaitIdle();
        CheckOutput(guest, ThirdAt, ThirdNumber, numbers, "the dispatch over the changed list");
        CheckOutput(guest, SecondAt, SecondNumber, numbers, "the dispatch over the changed list");

        SetEntry(guest, SecondNumber, Buffer(guest.Address(SecondAt), 4, 2u * Lanes, FormatR32Uint));
        ExpectTargets(result, {range(FirstAt), {guest.Address(SecondAt), guest.Address(SecondAt) + 2u * Lanes * 4u + WidestElement}, range(ThirdAt)}, "a table whose buffer grew");
        SetNumber(guest, 6, TableEntries + 3u);
        ExpectTargets(result, {range(FirstAt), {guest.Address(SecondAt), guest.Address(SecondAt) + 2u * Lanes * 4u + WidestElement}, range(ThirdAt)}, "a number past the table");
        SetEntry(guest, ThirdNumber, Buffer(guest.Address(ThirdAt), 4, Lanes, FormatR32Uint | 0x20000000u));
        Require(Targets(result) == nullptr, "a listed buffer without a bounds check was bounded");
        SetEntry(guest, ThirdNumber, Buffer(guest.Address(ThirdAt), 4, Lanes, FormatR32Uint));
        {
            std::lock_guard gpu(AgcDriver::GuestMemory::GpuMutex());
            AgcDriver::Graphics::Recorder::Active()->NotePendingWrite(guest.Address(TableAt), 16);
        }
        Require(Targets(result) == nullptr, "a table with a pending GPU write was read");
        device->WaitIdle();
        Require(Targets(result) != nullptr, "the stores stayed unbounded after the GPU finished writing the table");

        const std::array<std::shared_ptr<const Ranges>, 1> named{Targets(result)};
        const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> inside{{{guest.Address(FirstAt), guest.Address(FirstAt) + 4096u}}};
        const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> outside{{{guest.Address(TableAt), guest.Address(TableAt) + 4096u}}};
        AgcDriver::Graphics::RequireStoresInTargets(inside, named);
        std::string refusal;
        try {
            AgcDriver::Graphics::RequireStoresInTargets(outside, named);
        } catch (const std::exception& error) {
            refusal = error.what();
        }
        Require(refusal.find("outside the buffers its descriptor tables name") != std::string::npos, "a store outside the named buffers was accepted");
        std::puts("address store table tests passed");
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
