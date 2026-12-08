#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_PRECOMPILE_INCLUDE_MANIFEST_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_PRECOMPILE_INCLUDE_MANIFEST_HPP

#include "prx/libSceAgcDriver/Precompile/include/RecordCodec.hpp"
#include <compare>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <vector>

namespace AgcDriver::Precompile {

constexpr std::uint32_t RegistrationFormFlag = 1u << 0u;
constexpr std::uint32_t RuntimeBufferFormatsFlag = 1u << 1u;
constexpr std::uint32_t RuntimeImageStateFlag = 1u << 2u;
constexpr std::uint32_t KnownFormFlags =
        RegistrationFormFlag | RuntimeBufferFormatsFlag | RuntimeImageStateFlag;

enum class ProgramForm : std::uint32_t { Plain, PartialGroups, IndirectThreads };

enum class Tier : std::uint32_t { Dispatched, Built, Unseen };

struct EntryKey {
    std::uint64_t codeHash = 0;
    ProgramForm form = ProgramForm::Plain;
    std::uint32_t waveSize = 0;

    auto operator<=>(const EntryKey&) const = default;
};

struct BuildTime {
    std::uint32_t spirvWords = 0;
    std::uint32_t milliseconds = 0;

    bool operator==(const BuildTime&) const = default;
};

struct ManifestProgram {
    std::uint64_t codeHash = 0;
    std::uint32_t codeWords = 0;
    std::uint32_t dispatchedLogs = 0;
    std::vector<BuildTime> buildTimes;

    bool operator==(const ManifestProgram&) const = default;
};

struct ManifestEntry {
    EntryKey key;
    std::uint32_t formFlags = 0;
    Tier tier = Tier::Unseen;

    bool operator==(const ManifestEntry&) const = default;
};

struct Manifest {
    std::uint32_t logCount = 0;
    std::vector<ManifestProgram> programs;
    std::vector<ManifestEntry> entries;

    bool operator==(const Manifest&) const = default;
};

const ManifestProgram* FindProgram(const Manifest& manifest, std::uint64_t codeHash);
std::uint32_t LongestBuildMilliseconds(const ManifestProgram& program);
std::string EntryKeyName(const EntryKey& key);

std::vector<std::byte> Serialize(const Manifest& manifest);
Manifest ParseManifest(std::span<const std::byte> bytes);
Manifest ReadManifest(const std::filesystem::path& file);
void WriteManifest(const std::filesystem::path& file, const Manifest& manifest);

}

#endif
