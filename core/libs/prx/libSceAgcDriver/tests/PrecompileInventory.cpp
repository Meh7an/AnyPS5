#include "prx/libSceAgcDriver/Precompile/include/Inventory.hpp"
#include "prx/libSceAgcDriver/Precompile/include/InventoryWriter.hpp"
#include "prx/libSceAgcDriver/tests/PrecompileTestSupport.hpp"
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <format>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace AgcDriver::Precompile;
using namespace AgcDriver::Precompile::Testing;

ShaderRecord sampleRecord(std::uint32_t lastWord, std::uint64_t headerAddress) {
    ShaderRecord record;
    record.codeAddress = 0x1055c0d400ull;
    record.headerAddress = headerAddress;
    record.runStartMs = 1000;
    record.seenMs = 1500;
    record.type = 0;
    record.header = {std::byte{0x31}, std::byte{0x32}, std::byte{0x33}};
    record.code = {0x7e020300u, 0xbf810000u, lastWord};
    record.codeHash = CodeHash(record.code);
    record.shaderRegisters = {{0x20cu, 0x10u}, {0x20du, 0u}};
    record.contextRegisters = {{0x1b6u, 2u}};
    record.userConfigRegisters = {{0x24au, 0u}};
    return record;
}

void testCodeHash() {
    require(CodeHash({}) == 0xcbf29ce484222325ull, "the empty code hash changed");
    const std::vector<std::uint32_t> code{0x7e020300u, 0xbf810000u};
    require(CodeHash(code) == 0xb301ddece922f4edull,
            "the code hash differs from the registration hash");
}

void testRoundTrip() {
    const ShaderRecord record = sampleRecord(7, 0x7f000100ull);
    require(ParseShaderRecord(Serialize(record)) == record, "a record did not round trip");
    ShaderRecord empty;
    empty.codeHash = CodeHash(empty.code);
    require(ParseShaderRecord(Serialize(empty)) == empty, "an empty record did not round trip");
    const IndirectThreadsForm form{record.codeHash, 1000, 2000, 32};
    require(ParseIndirectThreadsForm(Serialize(form)) == form, "a form did not round trip");
}

void testDamageIsRejected() {
    const ShaderRecord record = sampleRecord(7, 0x7f000100ull);
    requireDamageRejected(Serialize(record), [](std::span<const std::byte> data) {
        static_cast<void>(ParseShaderRecord(data));
    });
    const IndirectThreadsForm form{record.codeHash, 1000, 2000, 64};
    requireDamageRejected(Serialize(form), [](std::span<const std::byte> data) {
        static_cast<void>(ParseIndirectThreadsForm(data));
    });
    require(rejects([&] { static_cast<void>(ParseShaderRecord(Serialize(form))); }),
            "a form was read as a record");
    ShaderRecord mismatched = record;
    mismatched.codeHash ^= 1u;
    require(rejects([&] { static_cast<void>(ParseShaderRecord(Serialize(mismatched))); }),
            "a record whose hash does not match its code was accepted");
}

InventoryWriteSummary record(const std::filesystem::path& inventory,
                             const std::vector<ShaderRecord>& records) {
    InventoryWriter writer(inventory, [](std::string_view message) {
        std::cerr << "writer: " << message << '\n';
    });
    for (const ShaderRecord& entry : records) {
        writer.Add(entry);
    }
    return writer.Close();
}

void testWriterStoresEachCodeOnce(const std::filesystem::path& inventory) {
    const ShaderRecord first = sampleRecord(1, 0x100ull);
    const ShaderRecord repeated = sampleRecord(1, 0x200ull);
    const ShaderRecord other = sampleRecord(2, 0x300ull);

    const auto summary = record(inventory, {first, repeated, other});

    require(summary == InventoryWriteSummary{2, 0, 1, 0, 0, 0}, "wrong summary for the first run");
    require(ListShaderRecords(inventory).size() == 2, "duplicate code was stored twice");
    require(ReadShaderRecord(ShaderRecordPath(inventory, first.codeHash)) == first,
            "the first registration did not win");
    require(ReadShaderRecord(ShaderRecordPath(inventory, other.codeHash)) == other,
            "the second program was not stored");
    requireNoTemporaryFiles(inventory);
}

void testSecondRunKeepsFirstSeen(const std::filesystem::path& inventory) {
    const ShaderRecord first = sampleRecord(1, 0x100ull);
    record(inventory, {first});
    ShaderRecord later = sampleRecord(1, 0x900ull);
    later.runStartMs = 9000;
    later.seenMs = 9500;

    const auto summary = record(inventory, {later});

    require(summary == InventoryWriteSummary{0, 1, 0, 0, 0, 0}, "wrong summary for a second run");
    require(ReadShaderRecord(ShaderRecordPath(inventory, first.codeHash)) == first,
            "a second run replaced the first-seen record");
}

void testDamagedFileIsRewritten(const std::filesystem::path& inventory) {
    const ShaderRecord first = sampleRecord(1, 0x100ull);
    record(inventory, {first});
    const auto file = ShaderRecordPath(inventory, first.codeHash);
    std::filesystem::resize_file(file, std::filesystem::file_size(file) / 2);
    require(rejects([&] { static_cast<void>(ReadShaderRecord(file)); }),
            "a truncated file on disk was accepted");

    const auto summary = record(inventory, {first});

    require(summary.shadersWritten == 1, "a damaged record was not rewritten");
    require(ReadShaderRecord(file) == first, "the rewritten record is wrong");
    requireNoTemporaryFiles(inventory);
}

void testFormsStoredOnce(const std::filesystem::path& inventory) {
    InventoryWriter writer(inventory, {});
    writer.Add(IndirectThreadsForm{5, 1000, 2000, 32});
    writer.Add(IndirectThreadsForm{5, 1000, 3000, 32});
    writer.Add(IndirectThreadsForm{5, 1000, 3000, 64});

    const auto summary = writer.Close();

    require(summary == InventoryWriteSummary{0, 0, 0, 2, 1, 0}, "wrong summary for forms");
    require(ListIndirectThreadsForms(inventory).size() == 2, "a form was stored twice");
    require(ReadIndirectThreadsForm(IndirectThreadsFormPath(inventory, 5, 32)).seenMs == 2000,
            "the first form was not kept");
}

void testAddAfterCloseIsIgnored(const std::filesystem::path& inventory) {
    InventoryWriter writer(inventory, {});
    writer.Close();
    writer.Add(sampleRecord(1, 0x100ull));

    require(writer.Close() == InventoryWriteSummary{}, "a closed writer still counted work");
    require(ListShaderRecords(inventory).empty(), "a closed writer still wrote");
}

void testMissingInventoryIsReported(const std::filesystem::path& inventory) {
    require(rejects([&] { static_cast<void>(ListShaderRecords(inventory / "absent")); }),
            "a missing inventory was read as empty");
}

}

int main() {
    try {
        testCodeHash();
        testRoundTrip();
        testDamageIsRejected();
        const TemporaryDirectory root("precompile-inventory");
        testWriterStoresEachCodeOnce(root.path / "once");
        testSecondRunKeepsFirstSeen(root.path / "second");
        testDamagedFileIsRewritten(root.path / "damaged");
        testFormsStoredOnce(root.path / "forms");
        testAddAfterCloseIsIgnored(root.path / "closed");
        testMissingInventoryIsReported(root.path);
        testWriterStoresEachCodeOnce(root.path / u8"inventory-éا");
    } catch (const std::exception& error) {
        std::cerr << "precompile inventory test failed: " << error.what() << '\n';
        return 1;
    }
    std::cout << "precompile inventory test passed\n";
    return 0;
}
