#include "LogEvidence.hpp"
#include <charconv>
#include <cmath>
#include <optional>

namespace AgcDriver::Precompile {

namespace {

class Cursor {
public:
    explicit Cursor(std::string_view text) : rest(text) {}

    bool Take(std::string_view expected) {
        if (!rest.starts_with(expected)) {
            return false;
        }
        rest.remove_prefix(expected.size());
        return true;
    }

    template<typename TValue, typename... TFormat>
    std::optional<TValue> Number(TFormat... format) {
        TValue value{};
        const auto parsed = std::from_chars(rest.data(), rest.data() + rest.size(), value,
                                            format...);
        if (parsed.ec != std::errc{}) {
            return std::nullopt;
        }
        rest.remove_prefix(static_cast<std::size_t>(parsed.ptr - rest.data()));
        return value;
    }

    [[nodiscard]] std::string_view Rest() const {
        return rest;
    }

private:
    std::string_view rest;
};

std::optional<Cursor> After(std::string_view line, std::string_view marker) {
    const auto found = line.find(marker);
    if (found == std::string_view::npos) {
        return std::nullopt;
    }
    return Cursor(line.substr(found + marker.size()));
}

std::optional<std::uint64_t> AddressBetween(std::string_view line, std::string_view before,
                                            std::string_view after) {
    auto cursor = After(line, before);
    if (!cursor) {
        return std::nullopt;
    }
    const auto address = cursor->Number<std::uint64_t>(16);
    if (!address || !cursor->Take(after)) {
        return std::nullopt;
    }
    return address;
}

std::optional<std::uint64_t> DispatchedAddress(std::string_view line) {
    if (const auto skip = AddressBetween(line, "[code-skip] compute program 0x", " has ")) {
        return skip;
    }
    if (const auto gpu = AddressBetween(line, "[gpu] compute shader 0x", " recompile took ")) {
        return gpu;
    }
    if (const auto prepared = AddressBetween(line, "ReportPreparedAtUse] Shader 0x", " stage 0 ")) {
        return prepared;
    }
    if (line.find("[dispatch] ") == std::string_view::npos) {
        return std::nullopt;
    }
    if (const auto slow = AddressBetween(line, " words: program=0x", "")) {
        return slow;
    }
    return AddressBetween(line, " words, program 0x", ")");
}

void ReadBuild(std::string_view line, LogEvidence& evidence) {
    auto cursor = After(line, "[compute-build] program 0x");
    if (!cursor) {
        return;
    }
    const auto address = cursor->Number<std::uint64_t>(16);
    const bool atUse = cursor->Take(" at use: ");
    if (!address || (!atUse && !cursor->Take(" ahead: "))) {
        return;
    }
    if (atUse) {
        evidence.dispatched.insert(*address);
    }
    const auto seconds = cursor->Number<double>();
    if (!seconds || !cursor->Take(" s for ")) {
        return;
    }
    const auto words = cursor->Number<std::uint32_t>();
    if (!words || !cursor->Take(" SPIR-V words")) {
        return;
    }
    evidence.builds.push_back(
            {*address, *words, static_cast<std::uint32_t>(std::llround(*seconds * 1000.0))});
}

void ReadRegistration(std::string_view line, LogEvidence& evidence) {
    const auto registration = After(line, "[shader-register] time ");
    if (!registration) {
        return;
    }
    const auto fields = registration->Rest();
    auto program = After(fields, "program 0x");
    auto hash = After(fields, " hash ");
    if (!program || !hash || fields.find(" type 0 ") == std::string_view::npos) {
        return;
    }
    const auto address = program->Number<std::uint64_t>(16);
    const auto codeHash = hash->Number<std::uint64_t>(16);
    if (address && codeHash) {
        evidence.registrations.emplace(*address, *codeHash);
    }
}

}

LogEvidence ReadLogEvidence(std::string_view text) {
    LogEvidence evidence;
    while (!text.empty()) {
        const auto end = text.find('\n');
        const auto line = text.substr(0, end);
        text.remove_prefix(end == std::string_view::npos ? text.size() : end + 1);
        ReadRegistration(line, evidence);
        ReadBuild(line, evidence);
        if (const auto address = DispatchedAddress(line)) {
            evidence.dispatched.insert(*address);
        }
    }
    return evidence;
}

}
