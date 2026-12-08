#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_TOOLS_PRECOMPILE_MANIFESTBUILDER_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_TOOLS_PRECOMPILE_MANIFESTBUILDER_HPP

#include "LogEvidence.hpp"
#include "prx/libSceAgcDriver/Precompile/include/Manifest.hpp"
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <set>
#include <string_view>
#include <utility>
#include <vector>

namespace AgcDriver::Precompile {

struct ManifestBuildSummary {
    std::size_t otherRecords = 0;
    std::size_t forms = 0;
    std::size_t formsWithoutProgram = 0;
    std::size_t repeatedLogs = 0;
    std::size_t matchedAddresses = 0;
    std::size_t unmatchedAddresses = 0;
    std::size_t ambiguousAddresses = 0;

    bool operator==(const ManifestBuildSummary&) const = default;
};

struct ManifestBuild {
    Manifest manifest;
    ManifestBuildSummary summary;
};

class ManifestBuilder {
public:
    void AddInventory(const std::filesystem::path& inventory);
    void AddLog(std::string_view text);
    void AddLogFile(const std::filesystem::path& file);
    [[nodiscard]] ManifestBuild Build() const;

private:
    struct Program {
        std::uint32_t codeWords = 0;
        std::set<std::uint64_t> addresses;
    };

    std::map<std::uint64_t, Program> computePrograms;
    std::set<std::uint64_t> otherPrograms;
    std::set<std::pair<std::uint64_t, std::uint32_t>> forms;
    std::set<std::uint64_t> logHashes;
    std::vector<LogEvidence> logs;
    std::size_t repeatedLogs = 0;
};

}

#endif
