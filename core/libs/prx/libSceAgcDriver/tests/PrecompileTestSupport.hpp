#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_TESTS_PRECOMPILETESTSUPPORT_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_TESTS_PRECOMPILETESTSUPPORT_HPP

#include "prx/libSceAgcDriver/Precompile/include/RecordCodec.hpp"
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <format>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace AgcDriver::Precompile::Testing {

inline void require(bool condition, std::string_view message) {
    if (!condition) {
        throw std::runtime_error(std::string(message));
    }
}

template<typename TCall>
bool rejects(TCall call) {
    try {
        call();
    } catch (const RecordError&) {
        return true;
    }
    return false;
}

template<typename TParse>
void requireDamageRejected(const std::vector<std::byte>& bytes, TParse parse) {
    for (std::size_t length = 0; length < bytes.size(); ++length) {
        require(rejects([&] { parse(std::span(bytes).first(length)); }),
                std::format("a file truncated to {} bytes was accepted", length));
    }
    auto extended = bytes;
    extended.push_back(std::byte{0});
    require(rejects([&] { parse(std::span<const std::byte>(extended)); }),
            "a file with a trailing byte was accepted");
    for (std::size_t index = 0; index < bytes.size(); ++index) {
        auto flipped = bytes;
        flipped[index] ^= std::byte{0x40};
        require(rejects([&] { parse(std::span<const std::byte>(flipped)); }),
                std::format("a file with byte {} flipped was accepted", index));
    }
}

inline void requireNoTemporaryFiles(const std::filesystem::path& directory) {
    for (const auto& entry : std::filesystem::recursive_directory_iterator(directory)) {
        require(entry.path().extension() != ".tmp", "a temporary file was left behind");
    }
}

class TemporaryDirectory {
public:
    explicit TemporaryDirectory(std::string_view name)
            : path(std::filesystem::temp_directory_path()
                   / std::format("aps5-{}-{}", name,
                                 std::chrono::steady_clock::now().time_since_epoch().count())) {
        std::filesystem::create_directories(path);
    }

    ~TemporaryDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }

    TemporaryDirectory(const TemporaryDirectory&) = delete;
    TemporaryDirectory& operator=(const TemporaryDirectory&) = delete;

    const std::filesystem::path path;
};

}

#endif
