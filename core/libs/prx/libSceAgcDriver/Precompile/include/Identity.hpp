#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_PRECOMPILE_INCLUDE_IDENTITY_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_PRECOMPILE_INCLUDE_IDENTITY_HPP

#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include <vulkan/vulkan.h>
#include <array>
#include <cstdint>
#include <string>

namespace AgcDriver::Precompile {

struct PipelineBinarySupport {
    bool extension = false;
    bool pipelineBinaries = false;
    bool internalCache = false;
    bool internalCacheControl = false;
    bool prefersInternalCache = false;
    bool precompiledInternalCache = false;
    bool compressedData = false;
};

struct DeviceIdentity {
    std::string deviceName;
    std::string driverInfo;
    std::uint32_t vendorId = 0;
    std::uint32_t deviceId = 0;
    std::uint32_t driverVersion = 0;
    std::array<std::uint8_t, VK_UUID_SIZE> pipelineCacheUuid{};
    PipelineBinarySupport pipelineBinary;
};

DeviceIdentity ReadDeviceIdentity(PFN_vkGetInstanceProcAddr instanceProc, VkInstance instance,
                                  VkPhysicalDevice physical);

std::uint64_t TranslatorSourceVersion();

}

#endif
