#include "TranslationFiles.hpp"
#include "ShaderDiskCache.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Pipeline.hpp"
#include <algorithm>
#include <atomic>
#include <format>
#include <random>
#include <string_view>
#include <zstd.h>

namespace AgcDriver::Precompile {

namespace {

constexpr RecordMagic StampsMagic{'A', 'P', 'S', '5', 'T', 'R', 'U', 'N'};
constexpr RecordMagic EntryMagic{'A', 'P', 'S', '5', 'T', 'E', 'N', 'T'};
constexpr RecordMagic ModuleMagic{'A', 'P', 'S', '5', 'T', 'M', 'O', 'D'};
constexpr std::uint32_t FormatVersion = 1;
constexpr int CompressionLevel = 1;
constexpr std::uint64_t ModuleBytesLimit = 1ull << 30u;
constexpr std::string_view StampsName = "translation.aps5trun";
constexpr std::string_view EntryDirectoryName = "entries";
constexpr std::string_view ModuleDirectoryName = "modules";
constexpr std::string_view InFlightDirectoryName = "inflight";
constexpr std::string_view EntryExtension = ".aps5entry";
constexpr std::string_view ModuleExtension = ".aps5tmod";

std::filesystem::path TemporaryFor(const std::filesystem::path& target) {
    static const std::uint32_t process = std::random_device{}();
    static std::atomic<std::uint64_t> next{0};
    std::filesystem::path temporary = target;
    temporary += std::format(".{:08x}-{}.tmp", process, next.fetch_add(1));
    return temporary;
}

std::string EntryFileName(const EntryKey& key) {
    switch (key.form) {
        case ProgramForm::Plain:
            return std::format("{:016x}-plain{}", key.codeHash, EntryExtension);
        case ProgramForm::PartialGroups:
            return std::format("{:016x}-partial{}", key.codeHash, EntryExtension);
        case ProgramForm::IndirectThreads:
            return std::format("{:016x}-threads-w{}{}", key.codeHash, key.waveSize,
                               EntryExtension);
    }
    throw RecordError("an entry has an unknown form");
}

template<typename TParse>
auto ReadChecked(const std::filesystem::path& file, TParse parse) {
    try {
        const std::vector<std::byte> bytes = ReadFileBytes(file);
        return parse(std::span<const std::byte>(bytes));
    } catch (const RecordError& error) {
        throw RecordError(std::format("rejected {}: {}", Utf8Path(file), error.what()));
    }
}

}

std::string_view TranslationStatusName(TranslationStatus status) {
    switch (status) {
        case TranslationStatus::Translated: return "translated";
        case TranslationStatus::Refused: return "refused";
        case TranslationStatus::NoRegistrationResult: return "no-registration-result";
        case TranslationStatus::Failed: return "failed";
    }
    throw RecordError("an entry has an unknown status");
}

ModuleIdentity ResultIdentity(const ShaderRecompiler::RecompileResult& result) {
    const auto identity = Graphics::DescribedPipelineIdentity(result);
    return {identity.low, identity.high};
}

std::vector<std::byte> Serialize(const TranslationStamps& stamps) {
    RecordEncoder encoder(StampsMagic, FormatVersion);
    encoder.Value(stamps.translatorVersion);
    encoder.Value(stamps.formFlags);
    encoder.Value(stamps.registrationWordLimit);
    encoder.Value(stamps.vendorId);
    encoder.Value(stamps.deviceId);
    encoder.Value(stamps.driverVersion);
    return encoder.Finish();
}

TranslationStamps ParseTranslationStamps(std::span<const std::byte> bytes) {
    RecordDecoder decoder(bytes, StampsMagic, FormatVersion);
    TranslationStamps stamps;
    stamps.translatorVersion = decoder.Value<std::uint64_t>();
    stamps.formFlags = decoder.Value<std::uint32_t>();
    stamps.registrationWordLimit = decoder.Value<std::uint32_t>();
    stamps.vendorId = decoder.Value<std::uint32_t>();
    stamps.deviceId = decoder.Value<std::uint32_t>();
    stamps.driverVersion = decoder.Value<std::uint32_t>();
    decoder.RequireEnd();
    return stamps;
}

std::vector<std::byte> Serialize(const TranslationEntry& entry) {
    RecordEncoder encoder(EntryMagic, FormatVersion);
    encoder.Value(entry.key.codeHash);
    encoder.Value(static_cast<std::uint32_t>(entry.key.form));
    encoder.Value(entry.key.waveSize);
    encoder.Value(static_cast<std::uint32_t>(entry.status));
    encoder.Value(entry.module.low);
    encoder.Value(entry.module.high);
    encoder.Value(entry.spirvWords);
    encoder.Value(entry.milliseconds);
    encoder.Value(FieldCount(entry.reason.size()));
    encoder.Bytes(std::as_bytes(std::span(entry.reason)));
    return encoder.Finish();
}

TranslationEntry ParseTranslationEntry(std::span<const std::byte> bytes) {
    RecordDecoder decoder(bytes, EntryMagic, FormatVersion);
    TranslationEntry entry;
    entry.key.codeHash = decoder.Value<std::uint64_t>();
    entry.key.form = static_cast<ProgramForm>(decoder.Value<std::uint32_t>());
    entry.key.waveSize = decoder.Value<std::uint32_t>();
    entry.status = static_cast<TranslationStatus>(decoder.Value<std::uint32_t>());
    entry.module.low = decoder.Value<std::uint64_t>();
    entry.module.high = decoder.Value<std::uint64_t>();
    entry.spirvWords = decoder.Value<std::uint32_t>();
    entry.milliseconds = decoder.Value<std::uint32_t>();
    const auto reason = decoder.Bytes(decoder.Value<std::uint32_t>());
    entry.reason.assign(reinterpret_cast<const char*>(reason.data()), reason.size());
    decoder.RequireEnd();
    if (entry.key.form > ProgramForm::IndirectThreads || entry.status > TranslationStatus::Failed) {
        throw RecordError("an entry has an unknown form or status");
    }
    return entry;
}

std::vector<std::byte> SerializeModule(const ShaderRecompiler::RecompileResult& result) {
    std::vector<std::byte> raw;
    ShaderRecompiler::ShaderDiskCache::EncodeResult(result, raw);
    std::vector<std::byte> packed(ZSTD_compressBound(raw.size()));
    const std::size_t size = ZSTD_compress(packed.data(), packed.size(), raw.data(), raw.size(),
                                           CompressionLevel);
    if (ZSTD_isError(size)) {
        throw RecordError("cannot compress a module");
    }
    packed.resize(size);
    const ModuleIdentity identity = ResultIdentity(result);
    RecordEncoder encoder(ModuleMagic, FormatVersion);
    encoder.Value(identity.low);
    encoder.Value(identity.high);
    encoder.Value(static_cast<std::uint64_t>(raw.size()));
    encoder.Value(static_cast<std::uint64_t>(packed.size()));
    encoder.Bytes(packed);
    return encoder.Finish();
}

std::shared_ptr<ShaderRecompiler::RecompileResult> ParseModule(std::span<const std::byte> bytes) {
    RecordDecoder decoder(bytes, ModuleMagic, FormatVersion);
    ModuleIdentity identity;
    identity.low = decoder.Value<std::uint64_t>();
    identity.high = decoder.Value<std::uint64_t>();
    const auto rawSize = decoder.Value<std::uint64_t>();
    const auto packed = decoder.Bytes(decoder.Value<std::uint64_t>());
    decoder.RequireEnd();
    if (rawSize > ModuleBytesLimit) {
        throw RecordError("a module is larger than the format allows");
    }
    std::vector<std::byte> raw(rawSize);
    const std::size_t size = ZSTD_decompress(raw.data(), raw.size(), packed.data(), packed.size());
    if (ZSTD_isError(size) || size != raw.size()) {
        throw RecordError("a module does not decompress");
    }
    auto result = std::make_shared<ShaderRecompiler::RecompileResult>();
    if (!ShaderRecompiler::ShaderDiskCache::DecodeResult(raw, *result)
        || ResultIdentity(*result) != identity) {
        throw RecordError("a module does not decode to its identity");
    }
    return result;
}

TranslationDirectory::TranslationDirectory(std::filesystem::path root) : root(std::move(root)) {}

void TranslationDirectory::Create() const {
    std::filesystem::create_directories(root / EntryDirectoryName);
    std::filesystem::create_directories(root / ModuleDirectoryName);
    std::filesystem::create_directories(InFlightDirectory());
}

void TranslationDirectory::RequireStamps(const TranslationStamps& stamps) const {
    const std::filesystem::path file = root / StampsName;
    if (!std::filesystem::exists(file)) {
        WriteThenRenameUnlessPresent(TemporaryFor(file), file, Serialize(stamps));
    }
    if (ReadStamps() != stamps) {
        throw RecordError(std::format(
                "{} was filled by another translator version, device or switches; "
                "use a new folder",
                Utf8Path(root)));
    }
}

bool TranslationDirectory::HasStamps() const {
    return std::filesystem::exists(root / StampsName);
}

TranslationStamps TranslationDirectory::ReadStamps() const {
    return ReadChecked(root / StampsName, ParseTranslationStamps);
}

bool TranslationDirectory::Holds(const EntryKey& key) const {
    return std::filesystem::exists(EntryPath(key));
}

void TranslationDirectory::Write(const TranslationEntry& entry) const {
    const std::filesystem::path file = EntryPath(entry.key);
    WriteThenRename(TemporaryFor(file), file, Serialize(entry));
}

void TranslationDirectory::WriteModule(const ShaderRecompiler::RecompileResult& result) const {
    const std::filesystem::path file = ModulePath(ResultIdentity(result));
    if (std::filesystem::exists(file)) {
        return;
    }
    WriteThenRenameUnlessPresent(TemporaryFor(file), file, SerializeModule(result));
}

TranslationEntry TranslationDirectory::Read(const EntryKey& key) const {
    const TranslationEntry entry = ReadChecked(EntryPath(key), ParseTranslationEntry);
    if (entry.key != key) {
        throw RecordError("an entry file names another key");
    }
    return entry;
}

std::vector<TranslationEntry> TranslationDirectory::ReadAll() const {
    std::vector<TranslationEntry> entries;
    for (const auto& file : std::filesystem::directory_iterator(root / EntryDirectoryName)) {
        if (file.path().extension() == EntryExtension) {
            entries.push_back(ReadChecked(file.path(), ParseTranslationEntry));
        }
    }
    std::ranges::sort(entries, {}, &TranslationEntry::key);
    return entries;
}

std::shared_ptr<ShaderRecompiler::RecompileResult> TranslationDirectory::ReadModule(
        const ModuleIdentity& identity) const {
    return ReadChecked(ModulePath(identity), ParseModule);
}

std::filesystem::path TranslationDirectory::EntryPath(const EntryKey& key) const {
    return root / EntryDirectoryName / EntryFileName(key);
}

std::filesystem::path TranslationDirectory::ModulePath(const ModuleIdentity& identity) const {
    return root / ModuleDirectoryName
           / std::format("{:016x}-{:016x}{}", identity.low, identity.high, ModuleExtension);
}

std::filesystem::path TranslationDirectory::InFlightDirectory() const {
    return root / InFlightDirectoryName;
}

}
