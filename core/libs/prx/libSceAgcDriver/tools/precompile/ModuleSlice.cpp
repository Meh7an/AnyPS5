#include "ModuleSlice.hpp"
#include "prx/libSceAgcDriver/Precompile/include/RecordCodec.hpp"
#include <charconv>
#include <format>
#include <fstream>
#include <stdexcept>

namespace AgcDriver::Precompile {

namespace {

constexpr std::size_t IdentityHalfDigits = 16;

std::optional<std::uint64_t> ParseHalf(std::string_view digits) {
    std::uint64_t value = 0;
    const char* const end = digits.data() + digits.size();
    const auto [stop, error] = std::from_chars(digits.data(), end, value, 16);
    if (error != std::errc{} || stop != end) {
        return std::nullopt;
    }
    return value;
}

}

std::string ModuleIdentityName(const ModuleIdentity& identity) {
    return std::format("{:016x}-{:016x}", identity.low, identity.high);
}

std::optional<ModuleIdentity> ParseModuleIdentity(std::string_view text) {
    if (text.size() != 2 * IdentityHalfDigits + 1 || text[IdentityHalfDigits] != '-') {
        return std::nullopt;
    }
    const auto low = ParseHalf(text.substr(0, IdentityHalfDigits));
    const auto high = ParseHalf(text.substr(IdentityHalfDigits + 1));
    if (!low || !high) {
        return std::nullopt;
    }
    return ModuleIdentity{*low, *high};
}

std::vector<ModuleIdentity> ReadSlice(const std::filesystem::path& file) {
    std::ifstream input(file);
    if (!input) {
        throw std::runtime_error("cannot open the slice file " + Utf8Path(file));
    }
    std::vector<ModuleIdentity> modules;
    for (std::string line; std::getline(input, line);) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.empty()) {
            continue;
        }
        const auto module = ParseModuleIdentity(line);
        if (!module) {
            throw std::runtime_error(std::format("not a module identity: {}", line));
        }
        modules.push_back(*module);
    }
    if (modules.empty()) {
        throw std::runtime_error(Utf8Path(file) + " names no module");
    }
    return modules;
}

void WriteSlice(const std::filesystem::path& file, std::span<const ModuleIdentity> modules) {
    std::ofstream output(file, std::ios::binary | std::ios::trunc);
    for (const ModuleIdentity& module : modules) {
        output << ModuleIdentityName(module) << '\n';
    }
    output.close();
    if (!output) {
        throw std::runtime_error("cannot write the slice file " + Utf8Path(file));
    }
}

}
