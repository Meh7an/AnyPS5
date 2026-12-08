#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_PRECOMPILE_INCLUDE_STORE_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_PRECOMPILE_INCLUDE_STORE_HPP

#include "prx/libSceAgcDriver/Precompile/include/Manifest.hpp"
#include "prx/libSceAgcDriver/Precompile/include/RecordCodec.hpp"
#include <array>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <vector>

namespace AgcDriver::Precompile {

constexpr std::size_t StoreKeyCapacity = 32;
constexpr std::size_t PipelineCacheUuidBytes = 16;

struct StoreKey {
    std::uint32_t size = 0;
    std::array<std::uint8_t, StoreKeyCapacity> bytes{};

    bool operator==(const StoreKey&) const = default;
};

struct DeviceStamps {
    std::uint32_t vendorId = 0;
    std::uint32_t deviceId = 0;
    std::uint32_t driverVersion = 0;
    std::array<std::uint8_t, PipelineCacheUuidBytes> pipelineCacheUuid{};
    StoreKey globalBinaryKey;

    bool operator==(const DeviceStamps&) const = default;
};

struct ProducerStamps {
    std::uint64_t translatorVersion = 0;
    std::uint32_t formFlags = 0;
    std::uint64_t deviceConfiguration = 0;

    bool operator==(const ProducerStamps&) const = default;
};

struct StoreHeader {
    DeviceStamps device;
    ProducerStamps producer;

    bool operator==(const StoreHeader&) const = default;
};

struct ModuleIdentity {
    std::uint64_t low = 0;
    std::uint64_t high = 0;

    auto operator<=>(const ModuleIdentity&) const = default;
};

struct PipelineVariant {
    bool pushConstants = false;
    bool storePages = false;

    auto operator<=>(const PipelineVariant&) const = default;
};

enum class StoredKind : std::uint32_t { Binaries, PipelineCache };

struct StoredBlock {
    StoreKey key;
    std::vector<std::byte> data;

    bool operator==(const StoredBlock&) const = default;
};

struct StoredPipeline {
    PipelineVariant variant;
    StoredKind kind = StoredKind::Binaries;
    std::uint32_t spirvWords = 0;
    std::uint32_t buildMilliseconds = 0;
    std::uint64_t peakMemoryBytes = 0;
    StoreKey pipelineKey;
    std::vector<StoredBlock> blocks;

    bool operator==(const StoredPipeline&) const = default;
};

struct ModuleEntry {
    ModuleIdentity identity;
    std::vector<StoredPipeline> pipelines;

    bool operator==(const ModuleEntry&) const = default;
};

StoreKey MakeStoreKey(std::span<const std::uint8_t> bytes);
std::vector<std::string> DifferingDeviceStamps(const DeviceStamps& stored,
                                               const DeviceStamps& current);
void RequireConsistent(const ModuleEntry& entry);

std::vector<std::byte> Serialize(const StoreHeader& header);
std::vector<std::byte> Serialize(const ModuleEntry& entry, const DeviceStamps& device);
StoreHeader ParseStoreHeader(std::span<const std::byte> bytes);
ModuleEntry ParseModuleEntry(std::span<const std::byte> bytes, const DeviceStamps& device);
StoreHeader ReadStoreHeader(const std::filesystem::path& file);

std::filesystem::path StoreHeaderPath(const std::filesystem::path& store);
std::filesystem::path StoreModuleDirectory(const std::filesystem::path& store);
std::filesystem::path StoreModulePath(const std::filesystem::path& store,
                                      const ModuleIdentity& identity);

enum class StoreState { Absent, Stale, Ready };

class PipelineStore {
public:
    static PipelineStore Open(const std::filesystem::path& directory, const DeviceStamps& device);

    [[nodiscard]] StoreState State() const;
    [[nodiscard]] const std::string& StaleReason() const;
    [[nodiscard]] const ProducerStamps& Producer() const;
    [[nodiscard]] std::size_t ModuleCount() const;
    [[nodiscard]] bool Holds(const ModuleIdentity& identity) const;
    [[nodiscard]] std::optional<ModuleEntry> Read(const ModuleIdentity& identity) const;

private:
    PipelineStore(std::filesystem::path directory, const DeviceStamps& device);

    void load();

    std::filesystem::path directory;
    DeviceStamps device;
    ProducerStamps producer;
    std::set<ModuleIdentity> modules;
    StoreState state = StoreState::Absent;
    std::string staleReason;
};

}

#endif
