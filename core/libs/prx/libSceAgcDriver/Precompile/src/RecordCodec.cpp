#include "prx/libSceAgcDriver/Precompile/include/RecordCodec.hpp"
#include <format>
#include <fstream>
#include <limits>
#include <system_error>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace AgcDriver::Precompile {

namespace {

constexpr std::size_t SizeFieldOffset = sizeof(RecordMagic) + 2 * sizeof(std::uint32_t);
constexpr std::size_t PrefixBytes = SizeFieldOffset + sizeof(std::uint64_t);
constexpr std::size_t ChecksumBytes = sizeof(std::uint64_t);

void WriteFileBytes(const std::filesystem::path& file, std::span<const std::byte> bytes) {
    std::ofstream output(file, std::ios::binary | std::ios::trunc);
    output.write(reinterpret_cast<const char*>(bytes.data()),
                 static_cast<std::streamsize>(bytes.size()));
    output.close();
    if (!output) {
        std::error_code ignored;
        std::filesystem::remove(file, ignored);
        throw RecordError("cannot write " + Utf8Path(file));
    }
}

bool RenameUnlessPresent(const std::filesystem::path& from, const std::filesystem::path& to) {
#ifdef _WIN32
    return MoveFileExW(from.c_str(), to.c_str(), 0) != 0;
#else
    std::error_code error;
    std::filesystem::create_hard_link(from, to, error);
    if (!error) {
        std::filesystem::remove(from);
    }
    return !error;
#endif
}

}

std::uint32_t FieldCount(std::size_t size) {
    if (size > std::numeric_limits<std::uint32_t>::max()) {
        throw RecordError("a field is too large for the format");
    }
    return static_cast<std::uint32_t>(size);
}

std::string Utf8Path(const std::filesystem::path& path) {
    const std::u8string text = path.u8string();
    return std::string(text.begin(), text.end());
}

std::vector<std::byte> ReadFileBytes(const std::filesystem::path& file) {
    std::ifstream input(file, std::ios::binary | std::ios::ate);
    if (!input) {
        throw RecordError("cannot open the file");
    }
    const auto size = static_cast<std::streamoff>(input.tellg());
    if (size < 0) {
        throw RecordError("cannot read the file size");
    }
    std::vector<std::byte> bytes(static_cast<std::size_t>(size));
    input.seekg(0);
    if (!input.read(reinterpret_cast<char*>(bytes.data()), size)) {
        throw RecordError("cannot read the file");
    }
    return bytes;
}

void WriteThenRename(const std::filesystem::path& temporary, const std::filesystem::path& target,
                     std::span<const std::byte> bytes) {
    WriteFileBytes(temporary, bytes);
    std::error_code error;
    std::filesystem::rename(temporary, target, error);
    if (error) {
        std::filesystem::remove(target);
        std::filesystem::rename(temporary, target);
    }
}

void WriteThenRenameUnlessPresent(const std::filesystem::path& temporary,
                                  const std::filesystem::path& target,
                                  std::span<const std::byte> bytes) {
    WriteFileBytes(temporary, bytes);
    if (!RenameUnlessPresent(temporary, target)) {
        std::error_code ignored;
        std::filesystem::remove(temporary, ignored);
        if (!std::filesystem::exists(target)) {
            throw RecordError("cannot write " + Utf8Path(target));
        }
    }
}

RecordEncoder::RecordEncoder(const RecordMagic& magic, std::uint32_t version) {
    Bytes(std::as_bytes(std::span(magic)));
    Value(version);
    Value(std::uint32_t{0});
    Value(std::uint64_t{0});
}

void RecordEncoder::Bytes(std::span<const std::byte> data) {
    bytes.insert(bytes.end(), data.begin(), data.end());
}

std::vector<std::byte> RecordEncoder::Finish() {
    const std::uint64_t total = bytes.size() + ChecksumBytes;
    std::memcpy(bytes.data() + SizeFieldOffset, &total, sizeof(total));
    Value(Fnv1a(std::span<const std::byte>(bytes)));
    return std::move(bytes);
}

RecordDecoder::RecordDecoder(std::span<const std::byte> file, const RecordMagic& magic,
                             std::uint32_t version) : remaining(file) {
    if (file.size() < PrefixBytes + ChecksumBytes) {
        throw RecordError("truncated file");
    }
    const auto found = Bytes(sizeof(RecordMagic));
    if (std::memcmp(found.data(), magic.data(), magic.size()) != 0) {
        throw RecordError("wrong file magic");
    }
    const auto foundVersion = Value<std::uint32_t>();
    if (foundVersion != version) {
        throw RecordError(std::format("unsupported format version {}", foundVersion));
    }
    Value<std::uint32_t>();
    if (Value<std::uint64_t>() != file.size()) {
        throw RecordError("the file size does not match its header");
    }
    std::uint64_t checksum = 0;
    std::memcpy(&checksum, file.data() + file.size() - ChecksumBytes, ChecksumBytes);
    if (checksum != Fnv1a(file.first(file.size() - ChecksumBytes))) {
        throw RecordError("checksum mismatch");
    }
    remaining = remaining.first(remaining.size() - ChecksumBytes);
}

std::span<const std::byte> RecordDecoder::Bytes(std::size_t count) {
    if (count > remaining.size()) {
        throw RecordError("a field runs past the end of the file");
    }
    const auto taken = remaining.first(count);
    remaining = remaining.subspan(count);
    return taken;
}

void RecordDecoder::RequireRoom(std::size_t elements, std::size_t elementBytes) const {
    if (elements > remaining.size() / elementBytes) {
        throw RecordError("a field runs past the end of the file");
    }
}

void RecordDecoder::RequireEnd() const {
    if (!remaining.empty()) {
        throw RecordError("unexpected data after the last field");
    }
}

}
