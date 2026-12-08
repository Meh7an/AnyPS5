#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_PRECOMPILE_INCLUDE_PIPELINEBINARIES_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_PRECOMPILE_INCLUDE_PIPELINEBINARIES_HPP

#include "prx/libSceAgcDriver/Precompile/include/Identity.hpp"
#include "prx/libSceAgcDriver/Precompile/include/Store.hpp"
#include <cstdint>

namespace AgcDriver::Precompile {

constexpr std::uint64_t ConfigurationPipelineBinaries = 1u << 0u;
constexpr std::uint64_t ConfigurationPipelineLibraries = 1u << 1u;
constexpr std::uint64_t ConfigurationMaintenance5 = 1u << 2u;
constexpr std::uint64_t ConfigurationRobustBufferAccess2 = 1u << 3u;
constexpr std::uint64_t ConfigurationComputeFullSubgroups = 1u << 4u;
constexpr std::uint64_t ConfigurationPipelineStatistics = 1u << 5u;
constexpr std::uint64_t ConfigurationInternalCacheDisabled = 1u << 6u;

struct PipelineBinaryDevice {
    VkDevice device = VK_NULL_HANDLE;
    PFN_vkGetDeviceProcAddr deviceProc = nullptr;
    bool pipelineBinaries = false;
    std::uint64_t configuration = 0;
};

DeviceStamps MakeDeviceStamps(const DeviceIdentity& identity, const StoreKey& globalKey);
StoreKey GlobalBinaryKey(const PipelineBinaryDevice& device);
StoreKey PipelineBinaryKey(const PipelineBinaryDevice& device,
                           const VkComputePipelineCreateInfo& info);
VkResult CaptureBinaries(const PipelineBinaryDevice& device,
                         const VkComputePipelineCreateInfo& info, VkPipeline* pipeline,
                         StoredPipeline& stored);
VkResult CaptureCache(const PipelineBinaryDevice& device, const VkComputePipelineCreateInfo& info,
                      VkPipeline* pipeline, StoredPipeline& stored);
VkResult CreateStoredPipeline(const PipelineBinaryDevice& device,
                              const VkComputePipelineCreateInfo& info,
                              const StoredPipeline& stored, VkPipeline* pipeline);

}

#endif
