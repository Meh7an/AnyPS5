#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_EXECUTION_INCLUDE_DRIVER_SHADERS_RESULTMEMOSIZING_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_EXECUTION_INCLUDE_DRIVER_SHADERS_RESULTMEMOSIZING_HPP

#include "Recompiler.hpp"
#include <algorithm>
#include <cstdint>
#include <optional>

namespace AgcDriver::DriverDetail {

inline constexpr std::uint64_t ResultMemoFloorBytes = std::uint64_t{256} << 20u;
inline constexpr std::uint64_t ResultMemoPhysicalShare = 16u;

inline std::optional<std::uint64_t> SizedResultMemoBudget(const char* configured, const char* disabled, std::optional<std::uint64_t> physicalBytes) {
    if ((configured != nullptr && *configured != '\0') || disabled != nullptr || !physicalBytes) return std::nullopt;
    return std::max(ResultMemoFloorBytes, *physicalBytes / ResultMemoPhysicalShare);
}

inline std::optional<std::uint64_t> ApplyResultMemoSizing(const char* configured, const char* disabled, std::optional<std::uint64_t> physicalBytes) {
    const auto budget = SizedResultMemoBudget(configured, disabled, physicalBytes);
    if (budget) ShaderRecompiler::SetResultMemoBudget(*budget);
    return budget;
}

}

#endif
