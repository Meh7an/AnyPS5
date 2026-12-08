#include "prx/libSceAgcDriver/Precompile/include/PipelineBinaries.hpp"
#include <algorithm>
#include <format>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace AgcDriver::Precompile {

namespace {

static_assert(StoreKeyCapacity == VK_MAX_PIPELINE_BINARY_KEY_SIZE_KHR);

template<typename TFunction>
TFunction DeviceFunction(const PipelineBinaryDevice& device, const char* name) {
    const auto function = reinterpret_cast<TFunction>(device.deviceProc(device.device, name));
    if (function == nullptr) {
        throw std::runtime_error(std::format("pipeline binaries: missing Vulkan function {}",
                                             name));
    }
    return function;
}

void Require(VkResult result, std::string_view operation) {
    if (result != VK_SUCCESS) {
        throw std::runtime_error(std::format("pipeline binaries: {} returned {}", operation,
                                             static_cast<int>(result)));
    }
}

StoreKey KeyOf(const VkPipelineBinaryKeyKHR& key) {
    return MakeStoreKey(std::span(key.key, key.keySize));
}

VkPipelineBinaryKeyKHR VulkanKey(const StoreKey& key) {
    VkPipelineBinaryKeyKHR result{VK_STRUCTURE_TYPE_PIPELINE_BINARY_KEY_KHR};
    result.keySize = key.size;
    std::ranges::copy(key.bytes, result.key);
    return result;
}

__attribute__((noinline)) VkResult QueryPipelineKey(PFN_vkGetPipelineKeyKHR query,
                                                    VkDevice device,
                                                    const VkPipelineCreateInfoKHR* info,
                                                    VkPipelineBinaryKeyKHR* key) {
    const VkResult result = query(device, info, key);
#if defined(__x86_64__)
    asm volatile("" ::: "rdi");
#endif
    return result;
}

class BinaryHandles {
public:
    explicit BinaryHandles(const PipelineBinaryDevice& device)
            : device(device.device),
              destroy(DeviceFunction<PFN_vkDestroyPipelineBinaryKHR>(
                      device, "vkDestroyPipelineBinaryKHR")) {}

    BinaryHandles(const BinaryHandles&) = delete;
    BinaryHandles& operator=(const BinaryHandles&) = delete;

    ~BinaryHandles() {
        for (const VkPipelineBinaryKHR handle : handles) {
            if (handle != VK_NULL_HANDLE) {
                destroy(device, handle, nullptr);
            }
        }
    }

    std::vector<VkPipelineBinaryKHR> handles;

private:
    VkDevice device;
    PFN_vkDestroyPipelineBinaryKHR destroy;
};

class PipelineCacheHandle {
public:
    PipelineCacheHandle(const PipelineBinaryDevice& device, std::span<const std::byte> initial)
            : device(device.device),
              destroy(DeviceFunction<PFN_vkDestroyPipelineCache>(device,
                                                                 "vkDestroyPipelineCache")) {
        VkPipelineCacheCreateInfo info{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
        info.initialDataSize = initial.size();
        info.pInitialData = initial.data();
        Require(DeviceFunction<PFN_vkCreatePipelineCache>(device, "vkCreatePipelineCache")(
                        device.device, &info, nullptr, &cache),
                "vkCreatePipelineCache");
    }

    PipelineCacheHandle(const PipelineCacheHandle&) = delete;
    PipelineCacheHandle& operator=(const PipelineCacheHandle&) = delete;

    ~PipelineCacheHandle() {
        destroy(device, cache, nullptr);
    }

    VkPipelineCache cache = VK_NULL_HANDLE;

private:
    VkDevice device;
    PFN_vkDestroyPipelineCache destroy;
};

bool RetrieveBinaries(const PipelineBinaryDevice& device, VkPipeline pipeline,
                      std::vector<StoredBlock>& blocks) {
    const auto create = DeviceFunction<PFN_vkCreatePipelineBinariesKHR>(
            device, "vkCreatePipelineBinariesKHR");
    const auto data = DeviceFunction<PFN_vkGetPipelineBinaryDataKHR>(device,
                                                                    "vkGetPipelineBinaryDataKHR");
    VkPipelineBinaryCreateInfoKHR info{VK_STRUCTURE_TYPE_PIPELINE_BINARY_CREATE_INFO_KHR};
    info.pipeline = pipeline;
    VkPipelineBinaryHandlesInfoKHR handles{VK_STRUCTURE_TYPE_PIPELINE_BINARY_HANDLES_INFO_KHR};
    const VkResult counted = create(device.device, &info, nullptr, &handles);
    if (counted == VK_PIPELINE_BINARY_MISSING_KHR) {
        return false;
    }
    Require(counted, "vkCreatePipelineBinariesKHR count");
    if (handles.pipelineBinaryCount == 0) {
        return false;
    }
    BinaryHandles binaries(device);
    binaries.handles.assign(handles.pipelineBinaryCount, VK_NULL_HANDLE);
    handles.pPipelineBinaries = binaries.handles.data();
    const VkResult created = create(device.device, &info, nullptr, &handles);
    if (created == VK_PIPELINE_BINARY_MISSING_KHR) {
        return false;
    }
    Require(created, "vkCreatePipelineBinariesKHR");
    for (const VkPipelineBinaryKHR handle : binaries.handles) {
        const VkPipelineBinaryDataInfoKHR dataInfo{
                VK_STRUCTURE_TYPE_PIPELINE_BINARY_DATA_INFO_KHR, nullptr, handle};
        VkPipelineBinaryKeyKHR key{VK_STRUCTURE_TYPE_PIPELINE_BINARY_KEY_KHR};
        std::size_t size = 0;
        Require(data(device.device, &dataInfo, &key, &size, nullptr),
                "vkGetPipelineBinaryDataKHR size");
        StoredBlock block;
        block.data.resize(size);
        Require(data(device.device, &dataInfo, &key, &size, block.data.data()),
                "vkGetPipelineBinaryDataKHR");
        block.data.resize(size);
        block.key = KeyOf(key);
        blocks.push_back(std::move(block));
    }
    return true;
}

VkResult CreateFromBinaries(const PipelineBinaryDevice& device,
                            const VkComputePipelineCreateInfo& info, const StoredPipeline& stored,
                            VkPipeline* pipeline) {
    std::vector<VkPipelineBinaryKeyKHR> keys;
    std::vector<VkPipelineBinaryDataKHR> datas;
    for (const StoredBlock& block : stored.blocks) {
        keys.push_back(VulkanKey(block.key));
        datas.push_back({block.data.size(), const_cast<std::byte*>(block.data.data())});
    }
    const VkPipelineBinaryKeysAndDataKHR keysAndData{static_cast<std::uint32_t>(keys.size()),
                                                     keys.data(), datas.data()};
    VkPipelineBinaryCreateInfoKHR create{VK_STRUCTURE_TYPE_PIPELINE_BINARY_CREATE_INFO_KHR};
    create.pKeysAndDataInfo = &keysAndData;
    BinaryHandles binaries(device);
    binaries.handles.assign(keys.size(), VK_NULL_HANDLE);
    VkPipelineBinaryHandlesInfoKHR handles{VK_STRUCTURE_TYPE_PIPELINE_BINARY_HANDLES_INFO_KHR};
    handles.pipelineBinaryCount = static_cast<std::uint32_t>(binaries.handles.size());
    handles.pPipelineBinaries = binaries.handles.data();
    const VkResult made = DeviceFunction<PFN_vkCreatePipelineBinariesKHR>(
            device, "vkCreatePipelineBinariesKHR")(device.device, &create, nullptr, &handles);
    if (made != VK_SUCCESS) {
        return made;
    }
    const VkPipelineBinaryInfoKHR binaryInfo{VK_STRUCTURE_TYPE_PIPELINE_BINARY_INFO_KHR,
                                             info.pNext, handles.pipelineBinaryCount,
                                             binaries.handles.data()};
    VkComputePipelineCreateInfo fromBinaries = info;
    fromBinaries.pNext = &binaryInfo;
    return DeviceFunction<PFN_vkCreateComputePipelines>(device, "vkCreateComputePipelines")(
            device.device, VK_NULL_HANDLE, 1, &fromBinaries, nullptr, pipeline);
}

}

DeviceStamps MakeDeviceStamps(const DeviceIdentity& identity, const StoreKey& globalKey) {
    static_assert(PipelineCacheUuidBytes == VK_UUID_SIZE);
    DeviceStamps stamps;
    stamps.vendorId = identity.vendorId;
    stamps.deviceId = identity.deviceId;
    stamps.driverVersion = identity.driverVersion;
    stamps.pipelineCacheUuid = identity.pipelineCacheUuid;
    stamps.globalBinaryKey = globalKey;
    return stamps;
}

StoreKey GlobalBinaryKey(const PipelineBinaryDevice& device) {
    if (!device.pipelineBinaries) {
        return {};
    }
    VkPipelineBinaryKeyKHR key{VK_STRUCTURE_TYPE_PIPELINE_BINARY_KEY_KHR};
    Require(QueryPipelineKey(DeviceFunction<PFN_vkGetPipelineKeyKHR>(device,
                                                                     "vkGetPipelineKeyKHR"),
                             device.device, nullptr, &key),
            "vkGetPipelineKeyKHR global");
    return KeyOf(key);
}

StoreKey PipelineBinaryKey(const PipelineBinaryDevice& device,
                           const VkComputePipelineCreateInfo& info) {
    if (!device.pipelineBinaries) {
        return {};
    }
    VkComputePipelineCreateInfo described = info;
    const VkPipelineCreateInfoKHR wrapper{VK_STRUCTURE_TYPE_PIPELINE_CREATE_INFO_KHR, &described};
    VkPipelineBinaryKeyKHR key{VK_STRUCTURE_TYPE_PIPELINE_BINARY_KEY_KHR};
    Require(QueryPipelineKey(DeviceFunction<PFN_vkGetPipelineKeyKHR>(device,
                                                                     "vkGetPipelineKeyKHR"),
                             device.device, &wrapper, &key),
            "vkGetPipelineKeyKHR");
    return KeyOf(key);
}

VkResult CaptureBinaries(const PipelineBinaryDevice& device,
                         const VkComputePipelineCreateInfo& info, VkPipeline* pipeline,
                         StoredPipeline& stored) {
    VkPipelineCreateFlags2CreateInfo flags{VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO};
    flags.pNext = info.pNext;
    flags.flags = static_cast<VkPipelineCreateFlags2>(info.flags)
                  | VK_PIPELINE_CREATE_2_CAPTURE_DATA_BIT_KHR;
    VkComputePipelineCreateInfo captured = info;
    captured.pNext = &flags;
    const VkResult created = DeviceFunction<PFN_vkCreateComputePipelines>(
            device, "vkCreateComputePipelines")(device.device, VK_NULL_HANDLE, 1, &captured,
                                                nullptr, pipeline);
    if (created != VK_SUCCESS) {
        return created;
    }
    stored.kind = StoredKind::Binaries;
    stored.blocks.clear();
    if (RetrieveBinaries(device, *pipeline, stored.blocks)) {
        stored.pipelineKey = PipelineBinaryKey(device, info);
    }
    const VkReleaseCapturedPipelineDataInfoKHR release{
            VK_STRUCTURE_TYPE_RELEASE_CAPTURED_PIPELINE_DATA_INFO_KHR, nullptr, *pipeline};
    Require(DeviceFunction<PFN_vkReleaseCapturedPipelineDataKHR>(
                    device, "vkReleaseCapturedPipelineDataKHR")(device.device, &release, nullptr),
            "vkReleaseCapturedPipelineDataKHR");
    return VK_SUCCESS;
}

VkResult CaptureCache(const PipelineBinaryDevice& device, const VkComputePipelineCreateInfo& info,
                      VkPipeline* pipeline, StoredPipeline& stored) {
    const PipelineCacheHandle cache(device, {});
    const VkResult created = DeviceFunction<PFN_vkCreateComputePipelines>(
            device, "vkCreateComputePipelines")(device.device, cache.cache, 1, &info, nullptr,
                                                pipeline);
    if (created != VK_SUCCESS) {
        return created;
    }
    const auto read = DeviceFunction<PFN_vkGetPipelineCacheData>(device, "vkGetPipelineCacheData");
    std::size_t size = 0;
    Require(read(device.device, cache.cache, &size, nullptr), "vkGetPipelineCacheData size");
    StoredBlock block;
    block.data.resize(size);
    Require(read(device.device, cache.cache, &size, block.data.data()), "vkGetPipelineCacheData");
    block.data.resize(size);
    stored.kind = StoredKind::PipelineCache;
    stored.pipelineKey = PipelineBinaryKey(device, info);
    stored.blocks.clear();
    stored.blocks.push_back(std::move(block));
    return VK_SUCCESS;
}

VkResult CreateStoredPipeline(const PipelineBinaryDevice& device,
                              const VkComputePipelineCreateInfo& info,
                              const StoredPipeline& stored, VkPipeline* pipeline) {
    if (stored.kind == StoredKind::Binaries) {
        if (!device.pipelineBinaries) {
            return VK_ERROR_FEATURE_NOT_PRESENT;
        }
        return CreateFromBinaries(device, info, stored, pipeline);
    }
    const PipelineCacheHandle cache(device, stored.blocks.front().data);
    return DeviceFunction<PFN_vkCreateComputePipelines>(device, "vkCreateComputePipelines")(
            device.device, cache.cache, 1, &info, nullptr, pipeline);
}

}
