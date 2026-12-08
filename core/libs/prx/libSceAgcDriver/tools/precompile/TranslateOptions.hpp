#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_TOOLS_PRECOMPILE_TRANSLATEOPTIONS_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_TOOLS_PRECOMPILE_TRANSLATEOPTIONS_HPP

#include "TranslationFiles.hpp"
#include <cstdint>
#include <filesystem>
#include <set>
#include <vector>

namespace AgcDriver::Precompile {

constexpr std::uint32_t RegistrationWordLimit = 8000000;
constexpr std::uint32_t TranslatedFormFlags =
        RegistrationFormFlag | RuntimeBufferFormatsFlag | RuntimeImageStateFlag;
constexpr int RecycleExitCode = 75;

struct TranslateOptions {
    std::filesystem::path output;
    std::filesystem::path manifest;
    std::vector<std::filesystem::path> inventories;
    std::set<std::uint64_t> programs;
    std::uint32_t threads = 0;
    std::uint64_t memoryLimitMiB = 0;
    bool worker = false;
};

struct ProgramWork {
    std::uint64_t codeHash = 0;
    std::vector<ManifestEntry> entries;
};

std::vector<ProgramWork> SelectWork(const Manifest& manifest,
                                    const std::set<std::uint64_t>& programs);
std::vector<ProgramWork> RemainingWork(const TranslationDirectory& output,
                                       std::span<const ProgramWork> work);
void RunTranslateWorker(const TranslateOptions& options);

}

#endif
