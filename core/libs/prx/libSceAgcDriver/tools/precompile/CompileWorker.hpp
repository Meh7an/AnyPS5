#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_TOOLS_PRECOMPILE_COMPILEWORKER_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_TOOLS_PRECOMPILE_COMPILEWORKER_HPP

#include "Heartbeat.hpp"
#include "ModuleSlice.hpp"
#include "TranslationFiles.hpp"
#include "prx/libSceAgcDriver/Precompile/include/Store.hpp"
#include <cstddef>
#include <filesystem>
#include <vector>

namespace AgcDriver {

class VulkanDevice;

}

namespace AgcDriver::Precompile {

struct WorkerSlice {
    VulkanDevice& device;
    const TranslationDirectory& translated;
    std::filesystem::path store;
    std::vector<ModuleIdentity> modules;
};

struct CompileOutcome {
    std::size_t written = 0;
    std::size_t skipped = 0;
    std::size_t failed = 0;
};

struct VerifyOutcome {
    std::size_t loaded = 0;
    std::size_t skipped = 0;
    std::size_t missed = 0;
};

DeviceStamps WorkerDeviceStamps(const VulkanDevice& device);
void RequireTranslationFor(const TranslationStamps& translation, const DeviceStamps& device);
bool BakesProcessAddress(const ShaderRecompiler::RecompileResult& shader);
void PrepareWorkerEnvironment();
CompileOutcome CompileSlice(const WorkerSlice& slice, bool pipelineCacheOnly,
                            Heartbeat& heartbeat);
VerifyOutcome VerifySlice(const WorkerSlice& slice, Heartbeat& heartbeat);

}

#endif
