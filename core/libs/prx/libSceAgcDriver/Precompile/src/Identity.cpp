#include "prx/libSceAgcDriver/Precompile/include/Identity.hpp"
#include "ShaderDiskCache.hpp"
#include <algorithm>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace AgcDriver::Precompile {

namespace {

template<typename TFunction>
TFunction InstanceFunction(PFN_vkGetInstanceProcAddr instanceProc, VkInstance instance,
                           const char* name) {
    const auto function = reinterpret_cast<TFunction>(instanceProc(instance, name));
    if (function == nullptr) {
        throw std::runtime_error(std::string("device identity: missing Vulkan function ") + name);
    }
    return function;
}

std::vector<VkExtensionProperties> DeviceExtensions(
        PFN_vkEnumerateDeviceExtensionProperties enumerate, VkPhysicalDevice physical) {
    std::uint32_t count = 0;
    VkResult result = enumerate(physical, nullptr, &count, nullptr);
    std::vector<VkExtensionProperties> extensions(count);
    if (result == VK_SUCCESS) {
        result = enumerate(physical, nullptr, &count, extensions.data());
    }
    if (result != VK_SUCCESS) {
        throw std::runtime_error("device identity: vkEnumerateDeviceExtensionProperties returned "
                                 + std::to_string(result));
    }
    extensions.resize(count);
    return extensions;
}

}

DeviceIdentity ReadDeviceIdentity(PFN_vkGetInstanceProcAddr instanceProc, VkInstance instance,
                                  VkPhysicalDevice physical) {
    const auto extensions = DeviceExtensions(
            InstanceFunction<PFN_vkEnumerateDeviceExtensionProperties>(
                    instanceProc, instance, "vkEnumerateDeviceExtensionProperties"),
            physical);
    const auto offered = [&](std::string_view name) {
        return std::ranges::any_of(extensions, [&](const VkExtensionProperties& extension) {
            return name == extension.extensionName;
        });
    };
    const bool driverQueryable = offered(VK_KHR_DRIVER_PROPERTIES_EXTENSION_NAME);
    DeviceIdentity identity;
    PipelineBinarySupport& binary = identity.pipelineBinary;
    binary.extension = offered(VK_KHR_PIPELINE_BINARY_EXTENSION_NAME);

    VkPhysicalDevicePipelineBinaryPropertiesKHR binaryProperties{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_BINARY_PROPERTIES_KHR};
    VkPhysicalDeviceDriverProperties driver{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
    VkPhysicalDeviceProperties2 properties{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
    if (binary.extension) {
        properties.pNext = &binaryProperties;
    }
    if (driverQueryable) {
        driver.pNext = properties.pNext;
        properties.pNext = &driver;
    }
    InstanceFunction<PFN_vkGetPhysicalDeviceProperties2>(
            instanceProc, instance, "vkGetPhysicalDeviceProperties2")(physical, &properties);

    VkPhysicalDevicePipelineBinaryFeaturesKHR binaryFeatures{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_BINARY_FEATURES_KHR};
    if (binary.extension) {
        VkPhysicalDeviceFeatures2 features{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
                                           &binaryFeatures};
        InstanceFunction<PFN_vkGetPhysicalDeviceFeatures2>(
                instanceProc, instance, "vkGetPhysicalDeviceFeatures2")(physical, &features);
    }

    const VkPhysicalDeviceProperties& device = properties.properties;
    identity.deviceName = device.deviceName;
    identity.vendorId = device.vendorID;
    identity.deviceId = device.deviceID;
    identity.driverVersion = device.driverVersion;
    std::ranges::copy(device.pipelineCacheUUID, identity.pipelineCacheUuid.begin());
    if (driverQueryable) {
        identity.driverInfo = std::string(driver.driverName) + " " + driver.driverInfo;
    }
    binary.pipelineBinaries = binaryFeatures.pipelineBinaries == VK_TRUE;
    binary.internalCache = binaryProperties.pipelineBinaryInternalCache == VK_TRUE;
    binary.internalCacheControl = binaryProperties.pipelineBinaryInternalCacheControl == VK_TRUE;
    binary.prefersInternalCache = binaryProperties.pipelineBinaryPrefersInternalCache == VK_TRUE;
    binary.precompiledInternalCache =
            binaryProperties.pipelineBinaryPrecompiledInternalCache == VK_TRUE;
    binary.compressedData = binaryProperties.pipelineBinaryCompressedData == VK_TRUE;
    return identity;
}

std::uint64_t TranslatorSourceVersion() {
    return ShaderRecompiler::ShaderDiskCache::SourceVersion();
}

}
