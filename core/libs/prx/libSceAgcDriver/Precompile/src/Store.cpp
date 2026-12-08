#include "prx/libSceAgcDriver/Precompile/include/Store.hpp"
#include <algorithm>
#include <charconv>
#include <format>
#include <string_view>
#include <system_error>

namespace AgcDriver::Precompile {

namespace {

constexpr RecordMagic HeaderMagic{'A', 'P', 'S', '5', 'S', 'T', 'O', 'R'};
constexpr RecordMagic ModuleMagic{'A', 'P', 'S', '5', 'M', 'O', 'D', 'L'};
constexpr std::uint32_t FormatVersion = 1;
constexpr std::uint32_t PushConstantsBit = 1u << 0u;
constexpr std::uint32_t StorePagesBit = 1u << 1u;
constexpr std::size_t PipelineMinimumBytes = 6 * sizeof(std::uint32_t) + sizeof(std::uint64_t);
constexpr std::size_t BlockMinimumBytes = sizeof(std::uint32_t) + 2 * sizeof(std::uint64_t);
constexpr std::size_t IdentityHalfDigits = 16;
constexpr std::string_view HeaderName = "store.aps5store";
constexpr std::string_view ModuleDirectoryName = "modules";
constexpr std::string_view ModuleExtension = ".aps5module";

void EncodeKey(RecordEncoder& encoder, const StoreKey& key) {
    if (key.size > StoreKeyCapacity) {
        throw RecordError("a key is longer than the format allows");
    }
    encoder.Value(key.size);
    encoder.Bytes(std::as_bytes(std::span(key.bytes).first(key.size)));
}

StoreKey DecodeKey(RecordDecoder& decoder) {
    StoreKey key;
    key.size = decoder.Value<std::uint32_t>();
    if (key.size > StoreKeyCapacity) {
        throw RecordError("a key is longer than the format allows");
    }
    const auto bytes = decoder.Bytes(key.size);
    std::memcpy(key.bytes.data(), bytes.data(), bytes.size());
    return key;
}

std::uint64_t DeviceDigest(const DeviceStamps& device) {
    const std::vector<std::byte> bytes = Serialize(StoreHeader{device, {}});
    return Fnv1a(std::span<const std::byte>(bytes));
}

void EncodePipeline(RecordEncoder& encoder, const StoredPipeline& pipeline) {
    const std::uint32_t variant = (pipeline.variant.pushConstants ? PushConstantsBit : 0u)
                                  | (pipeline.variant.storePages ? StorePagesBit : 0u);
    encoder.Value(variant);
    encoder.Value(static_cast<std::uint32_t>(pipeline.kind));
    encoder.Value(pipeline.spirvWords);
    encoder.Value(pipeline.buildMilliseconds);
    encoder.Value(pipeline.peakMemoryBytes);
    EncodeKey(encoder, pipeline.pipelineKey);
    encoder.Value(FieldCount(pipeline.blocks.size()));
    for (const StoredBlock& block : pipeline.blocks) {
        EncodeKey(encoder, block.key);
        encoder.Value(static_cast<std::uint64_t>(block.data.size()));
        encoder.Value(Fnv1a(std::span<const std::byte>(block.data)));
        encoder.Bytes(block.data);
    }
}

StoredBlock DecodeBlock(RecordDecoder& decoder) {
    StoredBlock block;
    block.key = DecodeKey(decoder);
    const auto size = decoder.Value<std::uint64_t>();
    const auto checksum = decoder.Value<std::uint64_t>();
    const auto data = decoder.Bytes(size);
    if (checksum != Fnv1a(data)) {
        throw RecordError("a data block does not match its checksum");
    }
    block.data.assign(data.begin(), data.end());
    return block;
}

StoredPipeline DecodePipeline(RecordDecoder& decoder) {
    StoredPipeline pipeline;
    const auto variant = decoder.Value<std::uint32_t>();
    if ((variant & ~(PushConstantsBit | StorePagesBit)) != 0) {
        throw RecordError("a pipeline has unknown variant flags");
    }
    pipeline.variant = {(variant & PushConstantsBit) != 0, (variant & StorePagesBit) != 0};
    pipeline.kind = static_cast<StoredKind>(decoder.Value<std::uint32_t>());
    pipeline.spirvWords = decoder.Value<std::uint32_t>();
    pipeline.buildMilliseconds = decoder.Value<std::uint32_t>();
    pipeline.peakMemoryBytes = decoder.Value<std::uint64_t>();
    pipeline.pipelineKey = DecodeKey(decoder);
    const auto blocks = decoder.Value<std::uint32_t>();
    decoder.RequireRoom(blocks, BlockMinimumBytes);
    pipeline.blocks.reserve(blocks);
    for (std::uint32_t index = 0; index < blocks; ++index) {
        pipeline.blocks.push_back(DecodeBlock(decoder));
    }
    return pipeline;
}

void RequireBinaries(const StoredPipeline& pipeline) {
    const bool keyed = std::ranges::all_of(pipeline.blocks, [](const StoredBlock& block) {
        return block.key.size != 0;
    });
    if (pipeline.pipelineKey.size == 0 || !keyed) {
        throw RecordError("a pipeline binary entry is missing a key");
    }
}

void RequirePipeline(const StoredPipeline& pipeline) {
    if (pipeline.kind > StoredKind::PipelineCache) {
        throw RecordError("a pipeline has an unknown kind of data");
    }
    const bool filled = std::ranges::none_of(pipeline.blocks, [](const StoredBlock& block) {
        return block.data.empty();
    });
    if (pipeline.blocks.empty() || !filled) {
        throw RecordError("a pipeline has no data");
    }
    if (pipeline.kind == StoredKind::Binaries) {
        RequireBinaries(pipeline);
    } else if (pipeline.blocks.size() != 1 || pipeline.blocks.front().key.size != 0) {
        throw RecordError("a pipeline cache entry must hold one block without a key");
    }
}

std::string ModuleName(const ModuleIdentity& identity) {
    return std::format("{:016x}-{:016x}{}", identity.low, identity.high, ModuleExtension);
}

std::optional<std::uint64_t> ParseHalf(std::string_view digits) {
    std::uint64_t value = 0;
    const char* const end = digits.data() + digits.size();
    const auto [stop, error] = std::from_chars(digits.data(), end, value, 16);
    if (error != std::errc{} || stop != end) {
        return std::nullopt;
    }
    return value;
}

std::optional<ModuleIdentity> ParseModuleName(std::string_view name) {
    if (name.size() != 2 * IdentityHalfDigits + 1 + ModuleExtension.size()) {
        return std::nullopt;
    }
    const auto low = ParseHalf(name.substr(0, IdentityHalfDigits));
    const auto high = ParseHalf(name.substr(IdentityHalfDigits + 1, IdentityHalfDigits));
    if (!low || !high) {
        return std::nullopt;
    }
    const ModuleIdentity identity{*low, *high};
    return ModuleName(identity) == name ? std::optional(identity) : std::nullopt;
}

std::set<ModuleIdentity> ListModules(const std::filesystem::path& store) {
    std::set<ModuleIdentity> modules;
    const auto directory = StoreModuleDirectory(store);
    if (!std::filesystem::exists(directory)) {
        return modules;
    }
    for (const auto& file : std::filesystem::directory_iterator(directory)) {
        if (const auto identity = ParseModuleName(Utf8Path(file.path().filename()))) {
            modules.insert(*identity);
        }
    }
    return modules;
}

}

StoreKey MakeStoreKey(std::span<const std::uint8_t> bytes) {
    if (bytes.size() > StoreKeyCapacity) {
        throw RecordError("a key is longer than the format allows");
    }
    StoreKey key;
    key.size = static_cast<std::uint32_t>(bytes.size());
    std::ranges::copy(bytes, key.bytes.begin());
    return key;
}

std::vector<std::string> DifferingDeviceStamps(const DeviceStamps& stored,
                                               const DeviceStamps& current) {
    std::vector<std::string> differing;
    if (stored.vendorId != current.vendorId || stored.deviceId != current.deviceId) {
        differing.emplace_back("GPU");
    }
    if (stored.driverVersion != current.driverVersion) {
        differing.emplace_back("driver version");
    }
    if (stored.pipelineCacheUuid != current.pipelineCacheUuid) {
        differing.emplace_back("pipeline cache UUID");
    }
    if (stored.globalBinaryKey != current.globalBinaryKey) {
        differing.emplace_back("global binary key");
    }
    return differing;
}

void RequireConsistent(const ModuleEntry& entry) {
    if (entry.identity == ModuleIdentity{}) {
        throw RecordError("a module has an empty identity");
    }
    if (entry.pipelines.empty()) {
        throw RecordError("a module holds no pipeline");
    }
    std::set<PipelineVariant> variants;
    for (const StoredPipeline& pipeline : entry.pipelines) {
        RequirePipeline(pipeline);
        if (!variants.insert(pipeline.variant).second) {
            throw RecordError("a module holds the same pipeline variant twice");
        }
    }
}

std::vector<std::byte> Serialize(const StoreHeader& header) {
    RecordEncoder encoder(HeaderMagic, FormatVersion);
    encoder.Value(header.device.vendorId);
    encoder.Value(header.device.deviceId);
    encoder.Value(header.device.driverVersion);
    encoder.Value(header.device.pipelineCacheUuid);
    EncodeKey(encoder, header.device.globalBinaryKey);
    encoder.Value(header.producer.translatorVersion);
    encoder.Value(header.producer.formFlags);
    encoder.Value(header.producer.deviceConfiguration);
    return encoder.Finish();
}

std::vector<std::byte> Serialize(const ModuleEntry& entry, const DeviceStamps& device) {
    RecordEncoder encoder(ModuleMagic, FormatVersion);
    encoder.Value(entry.identity.low);
    encoder.Value(entry.identity.high);
    encoder.Value(DeviceDigest(device));
    encoder.Value(FieldCount(entry.pipelines.size()));
    for (const StoredPipeline& pipeline : entry.pipelines) {
        EncodePipeline(encoder, pipeline);
    }
    return encoder.Finish();
}

StoreHeader ParseStoreHeader(std::span<const std::byte> bytes) {
    RecordDecoder decoder(bytes, HeaderMagic, FormatVersion);
    StoreHeader header;
    header.device.vendorId = decoder.Value<std::uint32_t>();
    header.device.deviceId = decoder.Value<std::uint32_t>();
    header.device.driverVersion = decoder.Value<std::uint32_t>();
    header.device.pipelineCacheUuid =
            decoder.Value<std::array<std::uint8_t, PipelineCacheUuidBytes>>();
    header.device.globalBinaryKey = DecodeKey(decoder);
    header.producer.translatorVersion = decoder.Value<std::uint64_t>();
    header.producer.formFlags = decoder.Value<std::uint32_t>();
    header.producer.deviceConfiguration = decoder.Value<std::uint64_t>();
    decoder.RequireEnd();
    if ((header.producer.formFlags & ~KnownFormFlags) != 0) {
        throw RecordError("the store header has unknown form flags");
    }
    return header;
}

ModuleEntry ParseModuleEntry(std::span<const std::byte> bytes, const DeviceStamps& device) {
    RecordDecoder decoder(bytes, ModuleMagic, FormatVersion);
    ModuleEntry entry;
    entry.identity.low = decoder.Value<std::uint64_t>();
    entry.identity.high = decoder.Value<std::uint64_t>();
    if (decoder.Value<std::uint64_t>() != DeviceDigest(device)) {
        throw RecordError("the module was written under other device stamps");
    }
    const auto pipelines = decoder.Value<std::uint32_t>();
    decoder.RequireRoom(pipelines, PipelineMinimumBytes);
    entry.pipelines.reserve(pipelines);
    for (std::uint32_t index = 0; index < pipelines; ++index) {
        entry.pipelines.push_back(DecodePipeline(decoder));
    }
    decoder.RequireEnd();
    RequireConsistent(entry);
    return entry;
}

StoreHeader ReadStoreHeader(const std::filesystem::path& file) {
    try {
        return ParseStoreHeader(ReadFileBytes(file));
    } catch (const RecordError& error) {
        throw RecordError(std::format("{}: {}", Utf8Path(file), error.what()));
    }
}

std::filesystem::path StoreHeaderPath(const std::filesystem::path& store) {
    return store / HeaderName;
}

std::filesystem::path StoreModuleDirectory(const std::filesystem::path& store) {
    return store / ModuleDirectoryName;
}

std::filesystem::path StoreModulePath(const std::filesystem::path& store,
                                      const ModuleIdentity& identity) {
    return StoreModuleDirectory(store) / ModuleName(identity);
}

PipelineStore::PipelineStore(std::filesystem::path directory, const DeviceStamps& device)
        : directory(std::move(directory)), device(device) {}

PipelineStore PipelineStore::Open(const std::filesystem::path& directory,
                                  const DeviceStamps& device) {
    PipelineStore store(directory, device);
    try {
        store.load();
    } catch (const std::exception& error) {
        store.state = StoreState::Stale;
        store.staleReason = error.what();
    }
    return store;
}

void PipelineStore::load() {
    const auto headerFile = StoreHeaderPath(directory);
    if (!std::filesystem::exists(headerFile)) {
        return;
    }
    const StoreHeader header = ReadStoreHeader(headerFile);
    std::string differing;
    for (const std::string& name : DifferingDeviceStamps(header.device, device)) {
        differing += (differing.empty() ? "" : ", ") + name;
    }
    if (!differing.empty()) {
        state = StoreState::Stale;
        staleReason = "written for another " + differing;
        return;
    }
    producer = header.producer;
    modules = ListModules(directory);
    state = StoreState::Ready;
}

StoreState PipelineStore::State() const {
    return state;
}

const std::string& PipelineStore::StaleReason() const {
    return staleReason;
}

const ProducerStamps& PipelineStore::Producer() const {
    return producer;
}

std::size_t PipelineStore::ModuleCount() const {
    return modules.size();
}

bool PipelineStore::Holds(const ModuleIdentity& identity) const {
    return modules.contains(identity);
}

std::optional<ModuleEntry> PipelineStore::Read(const ModuleIdentity& identity) const {
    if (!Holds(identity)) {
        return std::nullopt;
    }
    const auto file = StoreModulePath(directory, identity);
    try {
        ModuleEntry entry = ParseModuleEntry(ReadFileBytes(file), device);
        if (entry.identity != identity) {
            throw RecordError("the file holds another module");
        }
        return entry;
    } catch (const RecordError& error) {
        throw RecordError(std::format("{}: {}", Utf8Path(file), error.what()));
    }
}

}
