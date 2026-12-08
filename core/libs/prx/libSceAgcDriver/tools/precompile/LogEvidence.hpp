#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_TOOLS_PRECOMPILE_LOGEVIDENCE_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_TOOLS_PRECOMPILE_LOGEVIDENCE_HPP

#include <cstdint>
#include <set>
#include <string_view>
#include <utility>
#include <vector>

namespace AgcDriver::Precompile {

struct LoggedBuild {
    std::uint64_t address = 0;
    std::uint32_t spirvWords = 0;
    std::uint32_t milliseconds = 0;

    bool operator==(const LoggedBuild&) const = default;
};

struct LogEvidence {
    std::set<std::uint64_t> dispatched;
    std::vector<LoggedBuild> builds;
    std::set<std::pair<std::uint64_t, std::uint64_t>> registrations;
};

LogEvidence ReadLogEvidence(std::string_view text);

}

#endif
