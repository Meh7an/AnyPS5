#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_PRECOMPILE_INCLUDE_INVENTORY_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_PRECOMPILE_INCLUDE_INVENTORY_HPP

#include "prx/libSceAgcDriver/Precompile/include/RecordCodec.hpp"
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <utility>
#include <vector>

namespace AgcDriver::Precompile {

using InventoryError = RecordError;
using RegisterEntry = std::pair<std::uint32_t, std::uint32_t>;

struct ShaderRecord {
    std::uint64_t codeHash = 0;
    std::uint64_t codeAddress = 0;
    std::uint64_t headerAddress = 0;
    std::uint64_t runStartMs = 0;
    std::uint64_t seenMs = 0;
    std::uint8_t type = 0;
    std::vector<std::byte> header;
    std::vector<std::uint32_t> code;
    std::vector<RegisterEntry> shaderRegisters;
    std::vector<RegisterEntry> contextRegisters;
    std::vector<RegisterEntry> userConfigRegisters;

    bool operator==(const ShaderRecord&) const = default;
};

struct IndirectThreadsForm {
    std::uint64_t codeHash = 0;
    std::uint64_t runStartMs = 0;
    std::uint64_t seenMs = 0;
    std::uint32_t waveSize = 0;

    bool operator==(const IndirectThreadsForm&) const = default;
};

std::uint64_t CodeHash(std::span<const std::uint32_t> code);

std::vector<std::byte> Serialize(const ShaderRecord& record);
std::vector<std::byte> Serialize(const IndirectThreadsForm& form);
ShaderRecord ParseShaderRecord(std::span<const std::byte> bytes);
IndirectThreadsForm ParseIndirectThreadsForm(std::span<const std::byte> bytes);
ShaderRecord ReadShaderRecord(const std::filesystem::path& file);
IndirectThreadsForm ReadIndirectThreadsForm(const std::filesystem::path& file);

std::filesystem::path ShaderRecordDirectory(const std::filesystem::path& inventory);
std::filesystem::path IndirectThreadsFormDirectory(const std::filesystem::path& inventory);
std::filesystem::path ShaderRecordPath(const std::filesystem::path& inventory,
                                       std::uint64_t codeHash);
std::filesystem::path IndirectThreadsFormPath(const std::filesystem::path& inventory,
                                              std::uint64_t codeHash, std::uint32_t waveSize);
std::vector<std::filesystem::path> ListShaderRecords(const std::filesystem::path& inventory);
std::vector<std::filesystem::path> ListIndirectThreadsForms(
        const std::filesystem::path& inventory);

}

#endif
