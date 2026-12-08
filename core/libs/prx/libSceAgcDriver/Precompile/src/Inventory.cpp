#include "prx/libSceAgcDriver/Precompile/include/Inventory.hpp"
#include <algorithm>
#include <cstring>
#include <format>
#include <limits>
#include <string_view>

namespace AgcDriver::Precompile {

namespace {

constexpr RecordMagic ShaderMagic{'A', 'P', 'S', '5', 'S', 'H', 'D', 'R'};
constexpr RecordMagic FormMagic{'A', 'P', 'S', '5', 'F', 'O', 'R', 'M'};
constexpr std::uint32_t FormatVersion = 1;

void EncodeRegisters(RecordEncoder& encoder, std::span<const RegisterEntry> registers) {
    for (const auto& [offset, value] : registers) {
        encoder.Value(offset);
        encoder.Value(value);
    }
}

std::vector<std::uint32_t> DecodeWords(RecordDecoder& decoder, std::size_t count) {
    const auto source = decoder.Bytes(count * sizeof(std::uint32_t));
    std::vector<std::uint32_t> words(count);
    if (count != 0) {
        std::memcpy(words.data(), source.data(), source.size());
    }
    return words;
}

std::vector<RegisterEntry> DecodeRegisters(RecordDecoder& decoder, std::size_t count) {
    decoder.RequireRoom(count, 2 * sizeof(std::uint32_t));
    std::vector<RegisterEntry> registers(count);
    for (auto& [offset, value] : registers) {
        offset = decoder.Value<std::uint32_t>();
        value = decoder.Value<std::uint32_t>();
    }
    return registers;
}

std::vector<std::filesystem::path> FilesWithExtension(const std::filesystem::path& directory,
                                                      std::string_view extension) {
    std::vector<std::filesystem::path> files;
    for (const auto& entry : std::filesystem::directory_iterator(directory)) {
        if (entry.is_regular_file() && entry.path().extension() == extension) {
            files.push_back(entry.path());
        }
    }
    std::ranges::sort(files);
    return files;
}

}

std::uint64_t CodeHash(std::span<const std::uint32_t> code) {
    return Fnv1a(code);
}

std::vector<std::byte> Serialize(const ShaderRecord& record) {
    RecordEncoder encoder(ShaderMagic, FormatVersion);
    for (const std::uint64_t value : {record.codeHash, record.codeAddress, record.headerAddress,
                                      record.runStartMs, record.seenMs}) {
        encoder.Value(value);
    }
    for (const std::uint32_t value :
         {static_cast<std::uint32_t>(record.type), FieldCount(record.header.size()),
          FieldCount(record.code.size()), FieldCount(record.shaderRegisters.size()),
          FieldCount(record.contextRegisters.size()),
          FieldCount(record.userConfigRegisters.size())}) {
        encoder.Value(value);
    }
    encoder.Bytes(record.header);
    encoder.Bytes(std::as_bytes(std::span(record.code)));
    EncodeRegisters(encoder, record.shaderRegisters);
    EncodeRegisters(encoder, record.contextRegisters);
    EncodeRegisters(encoder, record.userConfigRegisters);
    return encoder.Finish();
}

std::vector<std::byte> Serialize(const IndirectThreadsForm& form) {
    RecordEncoder encoder(FormMagic, FormatVersion);
    for (const std::uint64_t value : {form.codeHash, form.runStartMs, form.seenMs}) {
        encoder.Value(value);
    }
    encoder.Value(form.waveSize);
    return encoder.Finish();
}

ShaderRecord ParseShaderRecord(std::span<const std::byte> bytes) {
    RecordDecoder decoder(bytes, ShaderMagic, FormatVersion);
    ShaderRecord record;
    record.codeHash = decoder.Value<std::uint64_t>();
    record.codeAddress = decoder.Value<std::uint64_t>();
    record.headerAddress = decoder.Value<std::uint64_t>();
    record.runStartMs = decoder.Value<std::uint64_t>();
    record.seenMs = decoder.Value<std::uint64_t>();
    const auto type = decoder.Value<std::uint32_t>();
    if (type > std::numeric_limits<std::uint8_t>::max()) {
        throw InventoryError("the shader type is out of range");
    }
    record.type = static_cast<std::uint8_t>(type);
    const auto headerBytes = decoder.Value<std::uint32_t>();
    const auto codeWords = decoder.Value<std::uint32_t>();
    const auto shaderRegisters = decoder.Value<std::uint32_t>();
    const auto contextRegisters = decoder.Value<std::uint32_t>();
    const auto userConfigRegisters = decoder.Value<std::uint32_t>();
    const auto header = decoder.Bytes(headerBytes);
    record.header.assign(header.begin(), header.end());
    record.code = DecodeWords(decoder, codeWords);
    record.shaderRegisters = DecodeRegisters(decoder, shaderRegisters);
    record.contextRegisters = DecodeRegisters(decoder, contextRegisters);
    record.userConfigRegisters = DecodeRegisters(decoder, userConfigRegisters);
    decoder.RequireEnd();
    if (record.codeHash != CodeHash(record.code)) {
        throw InventoryError("the code hash does not match the code");
    }
    return record;
}

IndirectThreadsForm ParseIndirectThreadsForm(std::span<const std::byte> bytes) {
    RecordDecoder decoder(bytes, FormMagic, FormatVersion);
    IndirectThreadsForm form;
    form.codeHash = decoder.Value<std::uint64_t>();
    form.runStartMs = decoder.Value<std::uint64_t>();
    form.seenMs = decoder.Value<std::uint64_t>();
    form.waveSize = decoder.Value<std::uint32_t>();
    decoder.RequireEnd();
    return form;
}

ShaderRecord ReadShaderRecord(const std::filesystem::path& file) {
    return ParseShaderRecord(ReadFileBytes(file));
}

IndirectThreadsForm ReadIndirectThreadsForm(const std::filesystem::path& file) {
    return ParseIndirectThreadsForm(ReadFileBytes(file));
}

std::filesystem::path ShaderRecordDirectory(const std::filesystem::path& inventory) {
    return inventory / "shaders";
}

std::filesystem::path IndirectThreadsFormDirectory(const std::filesystem::path& inventory) {
    return inventory / "forms";
}

std::filesystem::path ShaderRecordPath(const std::filesystem::path& inventory,
                                       std::uint64_t codeHash) {
    return ShaderRecordDirectory(inventory) / std::format("{:016x}.aps5shader", codeHash);
}

std::filesystem::path IndirectThreadsFormPath(const std::filesystem::path& inventory,
                                              std::uint64_t codeHash, std::uint32_t waveSize) {
    return IndirectThreadsFormDirectory(inventory)
           / std::format("{:016x}-w{}.aps5form", codeHash, waveSize);
}

std::vector<std::filesystem::path> ListShaderRecords(const std::filesystem::path& inventory) {
    const auto directory = ShaderRecordDirectory(inventory);
    if (!std::filesystem::is_directory(directory)) {
        throw InventoryError("no inventory at " + Utf8Path(inventory));
    }
    return FilesWithExtension(directory, ".aps5shader");
}

std::vector<std::filesystem::path> ListIndirectThreadsForms(
        const std::filesystem::path& inventory) {
    const auto directory = IndirectThreadsFormDirectory(inventory);
    if (!std::filesystem::is_directory(directory)) {
        return {};
    }
    return FilesWithExtension(directory, ".aps5form");
}

}
