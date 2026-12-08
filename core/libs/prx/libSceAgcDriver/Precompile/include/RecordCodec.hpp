#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_PRECOMPILE_INCLUDE_RECORDCODEC_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_PRECOMPILE_INCLUDE_RECORDCODEC_HPP

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

namespace AgcDriver::Precompile {

using RecordMagic = std::array<char, 8>;

class RecordError final : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

template<typename TUnit>
std::uint64_t Fnv1a(std::span<const TUnit> units) {
    std::uint64_t hash = 0xcbf29ce484222325ull;
    for (const TUnit unit : units) {
        hash = (hash ^ static_cast<std::uint64_t>(unit)) * 0x100000001b3ull;
    }
    return hash;
}

std::uint32_t FieldCount(std::size_t size);
std::string Utf8Path(const std::filesystem::path& path);
std::vector<std::byte> ReadFileBytes(const std::filesystem::path& file);
void WriteThenRename(const std::filesystem::path& temporary, const std::filesystem::path& target,
                     std::span<const std::byte> bytes);
void WriteThenRenameUnlessPresent(const std::filesystem::path& temporary,
                                  const std::filesystem::path& target,
                                  std::span<const std::byte> bytes);

class RecordEncoder {
public:
    RecordEncoder(const RecordMagic& magic, std::uint32_t version);

    template<typename TValue>
    void Value(TValue value) {
        Bytes(std::as_bytes(std::span(&value, 1)));
    }

    void Bytes(std::span<const std::byte> data);
    std::vector<std::byte> Finish();

private:
    std::vector<std::byte> bytes;
};

class RecordDecoder {
public:
    RecordDecoder(std::span<const std::byte> file, const RecordMagic& magic,
                  std::uint32_t version);

    template<typename TValue>
    TValue Value() {
        TValue value;
        std::memcpy(&value, Bytes(sizeof(value)).data(), sizeof(value));
        return value;
    }

    std::span<const std::byte> Bytes(std::size_t count);
    void RequireRoom(std::size_t elements, std::size_t elementBytes) const;
    void RequireEnd() const;

private:
    std::span<const std::byte> remaining;
};

}

#endif
