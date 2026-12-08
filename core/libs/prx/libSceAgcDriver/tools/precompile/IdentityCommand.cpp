#include "Commands.hpp"
#include "prx/libSceAgcDriver/Execution/include/VulkanDevice.hpp"
#include "prx/libSceAgcDriver/Precompile/include/Identity.hpp"
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>

namespace AgcDriver::Precompile {

namespace {

std::string Hex(std::uint64_t value, int width) {
    std::ostringstream text;
    text << std::hex << std::setw(width) << std::setfill('0') << value;
    return text.str();
}

std::string Uuid(std::span<const std::uint8_t> bytes) {
    std::string text;
    for (const std::uint8_t byte : bytes) {
        text += Hex(byte, 2);
    }
    return text;
}

std::string_view YesNo(bool value) {
    return value ? "yes" : "no";
}

void WriteIdentity(std::ostream& output, const DeviceIdentity& device, std::uint64_t translator) {
    const PipelineBinarySupport& binary = device.pipelineBinary;
    output << "GPU: " << device.deviceName << '\n'
           << "Vendor ID: 0x" << Hex(device.vendorId, 4) << '\n'
           << "Device ID: 0x" << Hex(device.deviceId, 4) << '\n'
           << "Driver: " << (device.driverInfo.empty() ? "not reported" : device.driverInfo) << '\n'
           << "Driver version: " << device.driverVersion
           << " (0x" << Hex(device.driverVersion, 8) << ")\n"
           << "Pipeline cache UUID: " << Uuid(device.pipelineCacheUuid) << '\n'
           << "VK_KHR_pipeline_binary extension: " << YesNo(binary.extension) << '\n'
           << "pipelineBinaries: " << YesNo(binary.pipelineBinaries) << '\n';
    if (binary.extension) {
        output << "pipelineBinaryInternalCache: " << YesNo(binary.internalCache) << '\n'
               << "pipelineBinaryInternalCacheControl: "
               << YesNo(binary.internalCacheControl) << '\n'
               << "pipelineBinaryPrefersInternalCache: "
               << YesNo(binary.prefersInternalCache) << '\n'
               << "pipelineBinaryPrecompiledInternalCache: "
               << YesNo(binary.precompiledInternalCache) << '\n'
               << "pipelineBinaryCompressedData: " << YesNo(binary.compressedData) << '\n';
    }
    output << "Translator source version: " << Hex(translator, 16) << '\n';
}

}

void RunIdentity(std::span<const std::string_view> arguments) {
    if (!arguments.empty()) {
        throw UsageError("identity takes no arguments");
    }
    const VulkanDevice device(VulkanDevice::CompileOnly{});
    WriteIdentity(std::cout, device.PrecompileIdentity(), TranslatorSourceVersion());
}

}
