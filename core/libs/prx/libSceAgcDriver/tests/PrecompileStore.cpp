#include "prx/libSceAgcDriver/Precompile/include/StoreWriter.hpp"
#include "prx/libSceAgcDriver/tests/PrecompileTestSupport.hpp"
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <exception>
#include <format>
#include <fstream>
#include <functional>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace AgcDriver::Precompile;
using namespace AgcDriver::Precompile::Testing;

StoreKey key(std::uint8_t seed, std::size_t size = 8) {
    std::vector<std::uint8_t> bytes(size);
    for (std::size_t index = 0; index < size; ++index) {
        bytes[index] = static_cast<std::uint8_t>(seed + index);
    }
    return MakeStoreKey(bytes);
}

std::vector<std::byte> blockData(std::uint8_t seed, std::size_t size) {
    std::vector<std::byte> data(size);
    for (std::size_t index = 0; index < size; ++index) {
        data[index] = static_cast<std::byte>(seed + 3 * index);
    }
    return data;
}

DeviceStamps device() {
    DeviceStamps stamps;
    stamps.vendorId = 0x10de;
    stamps.deviceId = 0x1e07;
    stamps.driverVersion = 2605318144u;
    for (std::size_t index = 0; index < stamps.pipelineCacheUuid.size(); ++index) {
        stamps.pipelineCacheUuid[index] = static_cast<std::uint8_t>(0x90 + index);
    }
    stamps.globalBinaryKey = key(0x40);
    return stamps;
}

StoreHeader header() {
    return {device(), {0xfebd74a6b1852141ull, KnownFormFlags, 77}};
}

StoredPipeline binaries(PipelineVariant variant, std::uint8_t seed) {
    StoredPipeline pipeline;
    pipeline.variant = variant;
    pipeline.spirvWords = 2156619;
    pipeline.buildMilliseconds = 170200;
    pipeline.peakMemoryBytes = 3200000000ull;
    pipeline.pipelineKey = key(seed, StoreKeyCapacity);
    pipeline.blocks = {{key(seed + 1, 20), blockData(seed, 40)},
                       {key(seed + 2, 20), blockData(seed + 7, 24)}};
    return pipeline;
}

StoredPipeline cacheData(PipelineVariant variant, std::uint8_t seed) {
    StoredPipeline pipeline;
    pipeline.variant = variant;
    pipeline.kind = StoredKind::PipelineCache;
    pipeline.spirvWords = 100;
    pipeline.buildMilliseconds = 3;
    pipeline.blocks = {{{}, blockData(seed, 32)}};
    return pipeline;
}

ModuleEntry moduleEntry(std::uint64_t number) {
    return {{0x19a0576f8cec9d17ull + number, 0xdbb9afb94240a92bull},
            {binaries({true, false}, static_cast<std::uint8_t>(number)),
             binaries({true, true}, static_cast<std::uint8_t>(number + 100))}};
}

void writeBytes(const std::filesystem::path& file, std::span<const std::byte> bytes) {
    std::ofstream output(file, std::ios::binary | std::ios::trunc);
    output.write(reinterpret_cast<const char*>(bytes.data()),
                 static_cast<std::streamsize>(bytes.size()));
    require(output.good(), "the test could not write a file");
}

void flipByte(const std::filesystem::path& file) {
    auto bytes = ReadFileBytes(file);
    bytes[bytes.size() / 2] ^= std::byte{0x40};
    writeBytes(file, bytes);
}

void testRoundTrip() {
    require(ParseStoreHeader(Serialize(header())) == header(), "a header did not round trip");
    require(ParseModuleEntry(Serialize(moduleEntry(1), device()), device()) == moduleEntry(1),
            "a binary module did not round trip");
    const ModuleEntry cached{{5, 6}, {cacheData({false, false}, 9)}};
    require(ParseModuleEntry(Serialize(cached, device()), device()) == cached,
            "a pipeline cache module did not round trip");
}

void testFlippedBytes() {
    requireDamageRejected(Serialize(header()), [](std::span<const std::byte> data) {
        static_cast<void>(ParseStoreHeader(data));
    });
    requireDamageRejected(Serialize(moduleEntry(1), device()), [](std::span<const std::byte> data) {
        static_cast<void>(ParseModuleEntry(data, device()));
    });
}

void testBlockChecksum() {
    const ModuleEntry entry = moduleEntry(1);
    auto bytes = Serialize(entry, device());
    const auto& data = entry.pipelines.front().blocks.front().data;
    const auto found = std::ranges::search(bytes, data);
    require(!found.empty(), "the block data is not in the file");
    found.front() ^= std::byte{1};
    const std::size_t covered = bytes.size() - sizeof(std::uint64_t);
    const std::uint64_t checksum = Fnv1a(std::span<const std::byte>(bytes).first(covered));
    std::memcpy(bytes.data() + covered, &checksum, sizeof(checksum));

    require(rejects([&] { static_cast<void>(ParseModuleEntry(bytes, device())); }),
            "a damaged block with a repaired file checksum was accepted");
}

void requireRefused(const std::function<void(ModuleEntry&)>& change, std::string_view message) {
    ModuleEntry entry = moduleEntry(1);
    change(entry);
    require(rejects([&] {
        static_cast<void>(ParseModuleEntry(Serialize(entry, device()), device()));
    }), message);
}

void testInconsistentEntryIsRefused() {
    requireRefused([](ModuleEntry& e) { e.identity = {}; }, "empty identity");
    requireRefused([](ModuleEntry& e) { e.pipelines.clear(); }, "no pipeline");
    requireRefused([](ModuleEntry& e) { e.pipelines[1].variant = e.pipelines[0].variant; },
                   "repeated variant");
    requireRefused([](ModuleEntry& e) { e.pipelines[0].kind = static_cast<StoredKind>(2); },
                   "unknown kind");
    requireRefused([](ModuleEntry& e) { e.pipelines[0].blocks.clear(); }, "no block");
    requireRefused([](ModuleEntry& e) { e.pipelines[0].blocks[1].data.clear(); }, "empty block");
    requireRefused([](ModuleEntry& e) { e.pipelines[0].blocks[1].key = {}; }, "keyless binary");
    requireRefused([](ModuleEntry& e) { e.pipelines[0].pipelineKey = {}; }, "no pipeline key");
    requireRefused([](ModuleEntry& e) { e.pipelines[0].kind = StoredKind::PipelineCache; },
                   "cache data in two keyed blocks");
    require(rejects([] { static_cast<void>(key(1, StoreKeyCapacity + 1)); }), "an oversize key");
}

void testStoreRoundTrip(const std::filesystem::path& root) {
    require(PipelineStore::Open(root, device()).State() == StoreState::Absent,
            "a missing store was not reported absent");

    const PipelineStoreWriter writer(root, header());
    writer.Write(moduleEntry(1));
    writer.Write(moduleEntry(2));
    ModuleEntry replaced = moduleEntry(2);
    replaced.pipelines.pop_back();
    writer.Write(replaced);

    const PipelineStore store = PipelineStore::Open(root, device());
    require(store.State() == StoreState::Ready, "a written store is not ready");
    require(store.Producer() == header().producer, "the producer stamps were lost");
    require(store.ModuleCount() == 2 && store.Holds(moduleEntry(1).identity), "the index is wrong");
    require(store.Read(moduleEntry(1).identity) == moduleEntry(1), "a module reads back wrong");
    require(store.Read(replaced.identity) == replaced, "a rewritten module reads back old");
    require(!store.Read({1, 2}).has_value(), "an unknown module was found");
    requireNoTemporaryFiles(root);
}

void testDamagedFiles(const std::filesystem::path& root) {
    const PipelineStoreWriter writer(root, header());
    writer.Write(moduleEntry(1));
    writer.Write(moduleEntry(2));
    flipByte(StoreModulePath(root, moduleEntry(1).identity));
    std::filesystem::copy_file(StoreModulePath(root, moduleEntry(2).identity),
                               StoreModulePath(root, {7, 8}));

    const PipelineStore store = PipelineStore::Open(root, device());
    require(rejects([&] { static_cast<void>(store.Read(moduleEntry(1).identity)); }),
            "a damaged module was read");
    require(rejects([&] { static_cast<void>(store.Read({7, 8})); }),
            "a module under another name was read");
    require(store.Read(moduleEntry(2).identity) == moduleEntry(2),
            "damage spread to another module");

    flipByte(StoreHeaderPath(root));
    const PipelineStore damaged = PipelineStore::Open(root, device());
    require(damaged.State() == StoreState::Stale && damaged.ModuleCount() == 0,
            "a store with a damaged header was used");
    require(rejects([&] { const PipelineStoreWriter again(root, header()); }),
            "a store with a damaged header was written to");
}

void requireStale(const std::filesystem::path& root,
                  const std::function<void(DeviceStamps&)>& change, std::string_view named) {
    DeviceStamps other = device();
    change(other);
    const PipelineStore store = PipelineStore::Open(root, other);
    require(store.State() == StoreState::Stale && store.ModuleCount() == 0
                    && !store.Read(moduleEntry(1).identity).has_value(),
            std::format("a store for another {} was used", named));
    require(store.StaleReason().find(named) != std::string::npos,
            std::format("the stale reason does not name the {}", named));
    require(rejects([&] { const PipelineStoreWriter writer(root, {other, header().producer}); }),
            std::format("a store for another {} was written to", named));
}

void testStampMismatch(const std::filesystem::path& root) {
    PipelineStoreWriter(root, header()).Write(moduleEntry(1));

    requireStale(root, [](DeviceStamps& d) { ++d.vendorId; }, "GPU");
    requireStale(root, [](DeviceStamps& d) { ++d.deviceId; }, "GPU");
    requireStale(root, [](DeviceStamps& d) { ++d.driverVersion; }, "driver version");
    requireStale(root, [](DeviceStamps& d) { ++d.pipelineCacheUuid[15]; }, "pipeline cache UUID");
    requireStale(root, [](DeviceStamps& d) { ++d.globalBinaryKey.bytes[0]; }, "global binary key");
    require(ReadStoreHeader(StoreHeaderPath(root)) == header(),
            "a refused writer changed the header");
}

void testProducerChangeKeepsTheStore(const std::filesystem::path& root) {
    PipelineStoreWriter(root, header()).Write(moduleEntry(1));
    StoreHeader newer = header();
    newer.producer.translatorVersion = 0x6cc8c2554a205199ull;
    newer.producer.formFlags = RegistrationFormFlag;
    PipelineStoreWriter(root, newer).Write(moduleEntry(2));

    const PipelineStore store = PipelineStore::Open(root, device());
    require(store.State() == StoreState::Ready && store.Producer() == newer.producer,
            "another translator made the store stale or was not recorded");
    require(store.Read(moduleEntry(1).identity) == moduleEntry(1), "an older module was lost");
}

void testModuleFromAnotherDeviceIsRefused(const std::filesystem::path& root) {
    StoreHeader other = header();
    ++other.device.driverVersion;
    const auto current = root / "current";
    const auto old = root / "old";
    PipelineStoreWriter(old, other).Write(moduleEntry(1));
    const PipelineStoreWriter writer(current, header());
    std::filesystem::copy_file(StoreModulePath(old, moduleEntry(1).identity),
                               StoreModulePath(current, moduleEntry(1).identity));

    const PipelineStore store = PipelineStore::Open(current, device());
    require(rejects([&] { static_cast<void>(store.Read(moduleEntry(1).identity)); }),
            "a module written for another driver was read");
}

void testInvalidEntryIsNotWritten(const std::filesystem::path& root) {
    const PipelineStoreWriter writer(root, header());
    ModuleEntry entry = moduleEntry(1);
    entry.pipelines.front().blocks.clear();

    require(rejects([&] { writer.Write(entry); }), "an entry without data was written");
    require(std::filesystem::is_empty(StoreModuleDirectory(root)), "a refused entry left a file");
}

void testConcurrentWriters(const std::filesystem::path& root) {
    constexpr std::uint64_t Writers = 8;
    constexpr std::uint64_t ModulesPerWriter = 16;
    std::mutex failureMutex;
    std::string failure;
    {
        std::vector<std::jthread> threads;
        for (std::uint64_t writerIndex = 0; writerIndex < Writers; ++writerIndex) {
            threads.emplace_back([&, writerIndex] {
                try {
                    const PipelineStoreWriter writer(root, header());
                    for (std::uint64_t index = 0; index < ModulesPerWriter; ++index) {
                        writer.Write(moduleEntry(writerIndex * ModulesPerWriter + index));
                    }
                } catch (const std::exception& error) {
                    const std::lock_guard lock(failureMutex);
                    failure = error.what();
                }
            });
        }
    }
    require(failure.empty(), "a concurrent writer failed: " + failure);

    const PipelineStore store = PipelineStore::Open(root, device());
    require(store.ModuleCount() == Writers * ModulesPerWriter, "concurrent modules were lost");
    for (std::uint64_t number = 0; number < Writers * ModulesPerWriter; ++number) {
        require(store.Read(moduleEntry(number).identity) == moduleEntry(number),
                "a concurrently written module reads back wrong");
    }
    requireNoTemporaryFiles(root);
}

}

int main() {
    try {
        testRoundTrip();
        testFlippedBytes();
        testBlockChecksum();
        testInconsistentEntryIsRefused();
        const TemporaryDirectory root("precompile-store");
        testStoreRoundTrip(root.path / u8"store-éا");
        testDamagedFiles(root.path / "damaged");
        testStampMismatch(root.path / "stale");
        testProducerChangeKeepsTheStore(root.path / "producer");
        testModuleFromAnotherDeviceIsRefused(root.path / "mixed");
        testInvalidEntryIsNotWritten(root.path / "invalid");
        for (int round = 0; round < 5; ++round) {
            testConcurrentWriters(root.path / std::format("concurrent-{}", round));
        }
    } catch (const std::exception& error) {
        std::cerr << "precompile store test failed: " << error.what() << '\n';
        return 1;
    }
    std::cout << "precompile store test passed\n";
    return 0;
}
