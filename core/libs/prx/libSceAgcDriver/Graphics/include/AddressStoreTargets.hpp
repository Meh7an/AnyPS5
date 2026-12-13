#pragma once
#include "prx/libSceAgcDriver/Graphics/include/Recorder.hpp"
#include "prx/libSceAgcDriver/Graphics/include/SpirvStoreReach.hpp"
#include "Recompiler.hpp"
#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace AgcDriver::Graphics {

struct AddressStoreTargetCounts {
    std::uint64_t exact = 0;
    std::uint64_t kept = 0;
    std::uint64_t pending = 0;
    std::uint64_t refused = 0;
    std::uint64_t ranges = 0;
    std::uint64_t lists = 0;
    std::uint64_t nanoseconds = 0;
};

bool AddressStoreTargetsEnabled();
bool VerifyAddressStoreTargets();
std::vector<StoreTable> SpirvStoreTables(std::span<const std::uint32_t> words);
std::shared_ptr<const std::vector<StoreTable>> ProgramStoreTables(const ShaderRecompiler::RecompileResult& program);
std::optional<std::uint64_t> BufferStoreExtent(const std::array<std::uint32_t, 4>& descriptor, std::uint32_t offset);
std::shared_ptr<const Recorder::ReadList> AddressStoreTargets(const Recorder& recorder, const ShaderRecompiler::RecompileResult& program);
void RequireStoresInTargets(std::span<const std::pair<std::uint64_t, std::uint64_t>> pages, std::span<const std::shared_ptr<const Recorder::ReadList>> targets);
AddressStoreTargetCounts CountedAddressStoreTargets();

}
