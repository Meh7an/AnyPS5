#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_TOOLS_PRECOMPILE_COMPILEPLAN_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_TOOLS_PRECOMPILE_COMPILEPLAN_HPP

#include "TranslationFiles.hpp"
#include "prx/libSceAgcDriver/Precompile/include/Manifest.hpp"
#include "prx/libSceAgcDriver/Precompile/include/Store.hpp"
#include <cstdint>
#include <set>
#include <span>
#include <vector>

namespace AgcDriver::Precompile {

struct CompileJob {
    ModuleIdentity module;
    Tier tier = Tier::Unseen;
    std::uint32_t spirvWords = 0;
    std::uint64_t expectedMilliseconds = 0;
    std::uint64_t estimatedPeakBytes = 0;
    bool timeRecorded = false;
};

std::uint64_t EstimatedMilliseconds(std::uint32_t spirvWords);
std::uint64_t EstimatedPeakBytes(std::uint32_t spirvWords);
std::vector<CompileJob> PlanJobs(const Manifest& manifest,
                                 std::span<const TranslationEntry> translated,
                                 const std::set<std::uint64_t>& programs);

}

#endif
