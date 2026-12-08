#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_PRECOMPILE_INCLUDE_PIPELINESERVER_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_PRECOMPILE_INCLUDE_PIPELINESERVER_HPP

#include "prx/libSceAgcDriver/Precompile/include/PipelineBinaries.hpp"
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string_view>

namespace AgcDriver::Precompile {

struct ServingCounts {
    std::uint64_t hits = 0;
    std::uint64_t misses = 0;
    std::uint64_t stale = 0;
};

struct ServedRequest {
    ModuleIdentity module;
    PipelineVariant variant;
    std::size_t spirvWords = 0;
    std::uint64_t program = 0;
};

std::filesystem::path ServedStoreDirectory();

class PipelineServer {
public:
    static std::unique_ptr<PipelineServer> Open(const std::filesystem::path& directory,
                                                const DeviceIdentity& identity,
                                                const PipelineBinaryDevice& device);
    static ServingCounts Counts();
    static void Miss(const ServedRequest& request, std::string_view reason);

    [[nodiscard]] bool Offers(const ModuleIdentity& module) const;
    VkResult Create(const ServedRequest& request, const VkComputePipelineCreateInfo& info,
                    VkPipeline* pipeline) const;

private:
    PipelineServer(PipelineStore store, const PipelineBinaryDevice& device);

    PipelineStore store;
    PipelineBinaryDevice device;
};

}

#endif
