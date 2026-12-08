#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_TOOLS_PRECOMPILE_COMMANDS_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_TOOLS_PRECOMPILE_COMMANDS_HPP

#include <charconv>
#include <filesystem>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>

namespace AgcDriver::Precompile {

class UsageError final : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

struct ExitRequest {
    int code = 0;
};

inline std::filesystem::path PathFromUtf8(std::string_view text) {
    return std::filesystem::path(std::u8string(text.begin(), text.end()));
}

template<typename TValue>
TValue ParseNumber(std::string_view text, int base) {
    TValue value{};
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value, base);
    if (error != std::errc{} || end != text.data() + text.size()) {
        throw UsageError("not a number: " + std::string(text));
    }
    return value;
}

void RunIdentity(std::span<const std::string_view> arguments);
void RunInventory(std::span<const std::string_view> arguments);
void RunManifest(std::span<const std::string_view> arguments);
void RunTranslate(std::span<const std::string_view> arguments);
void RunWorker(std::span<const std::string_view> arguments);
void RunCompile(std::span<const std::string_view> arguments);
void RunGraphics(std::span<const std::string_view> arguments);

}

#endif
