#include "prx/libSceAgcDriver/Precompile/include/InventoryWriter.hpp"
#include "prx/libSceAgcDriver/Precompile/include/Manifest.hpp"
#include "prx/libSceAgcDriver/tests/PrecompileTestSupport.hpp"
#include "prx/libSceAgcDriver/tools/precompile/ManifestBuilder.hpp"
#include <cstdint>
#include <exception>
#include <format>
#include <iostream>
#include <string>
#include <vector>

namespace {

using namespace AgcDriver::Precompile;
using namespace AgcDriver::Precompile::Testing;

constexpr std::uint32_t VersionOneFlags =
        RegistrationFormFlag | RuntimeBufferFormatsFlag | RuntimeImageStateFlag;

ShaderRecord shader(std::uint32_t words, std::uint8_t type, std::uint64_t codeAddress) {
    ShaderRecord record;
    record.codeAddress = codeAddress;
    record.headerAddress = codeAddress + 0x80;
    record.type = type;
    record.code.assign(words, 0xbf800000u + words);
    record.codeHash = CodeHash(record.code);
    return record;
}

struct Fixture {
    ShaderRecord dispatched = shader(4, 0, 0x1055c00100ull);
    ShaderRecord built = shader(5, 0, 0x1055c00200ull);
    ShaderRecord unseen = shader(6, 0, 0x1055c00300ull);
    ShaderRecord indirect = shader(7, 0, 0x1055c00400ull);
    ShaderRecord pixel = shader(8, 1, 0x1055c00500ull);

    [[nodiscard]] std::string FirstLog() const {
        return std::format(
                "[shader-register] time 1 program 0x1055c00900 entry 0x1055c00900 header 0x100 "
                "type 0 dwords 4 hash {:016x} outcome queued\n"
                "[compute-build] program 0x1055c00200 ahead: 0.3 s for 5000 SPIR-V words (x)\n"
                "[compute-build] program 0x1055c00200 ahead: 2.5 s for 5000 SPIR-V words (x)\n"
                "[code-skip] compute program 0x1055c00900 has 3324 code dwords: kept\n"
                "[dispatch] creating a pipeline for 200000 SPIR-V words (program 0x1055c00300)\n"
                "[dispatch] created a pipeline for 200000 SPIR-V words in 7 ms "
                "(program 0x1055c00300)\n"
                "[code-skip] compute program 0x1055cfff00 has 99 code dwords: kept\n",
                dispatched.codeHash);
    }

    [[nodiscard]] static std::string SecondLog() {
        return "[compute-build] program 0x1055c00100 at use: 9.3 s for 361771 SPIR-V words (x)\n"
               "[dispatch] 5x5x33 193229 words: program=0x1055c00100 resources=249.04ms\n";
    }
};

void writeInventory(const std::filesystem::path& inventory,
                    const std::vector<ShaderRecord>& records,
                    const std::vector<IndirectThreadsForm>& forms) {
    InventoryWriter writer(inventory, [](std::string_view message) {
        std::cerr << "writer: " << message << '\n';
    });
    for (const ShaderRecord& record : records) {
        writer.Add(record);
    }
    for (const IndirectThreadsForm& form : forms) {
        writer.Add(form);
    }
    require(writer.Close().failures == 0, "the fixture inventory was not written");
}

ManifestBuild build(const std::vector<std::filesystem::path>& inventories,
                    const std::vector<std::string>& logs) {
    ManifestBuilder builder;
    for (const auto& inventory : inventories) {
        builder.AddInventory(inventory);
    }
    for (const std::string& log : logs) {
        builder.AddLog(log);
    }
    return builder.Build();
}

ManifestEntry entry(std::uint64_t codeHash, ProgramForm form, Tier tier,
                    std::uint32_t waveSize = 0) {
    return {{codeHash, form, waveSize}, VersionOneFlags, tier};
}

const ManifestProgram& program(const Manifest& manifest, const ShaderRecord& record) {
    const ManifestProgram* found = FindProgram(manifest, record.codeHash);
    require(found != nullptr, "a compute program is missing");
    return *found;
}

void testLogEvidence() {
    const LogEvidence evidence = ReadLogEvidence(
            "[gpu] compute shader 0x100 recompile took 314 ms (72668 SPIR-V words)\r\n"
            "[Shaders/ShaderRegistry.cpp:906 ReportPreparedAtUse] Shader 0x200 stage 0 has no\n"
            "[Shaders/ShaderRegistry.cpp:906 ReportPreparedAtUse] Shader 0x300 stage 5 has no\n"
            "[dispatch] indirect 141108 words: program=0x400 resources=1912.01ms\n"
            "[dispatch] resources took 1912 ms (141108 words, program 0x500)\n"
            "[dispatch] created a pipeline for 202058 SPIR-V words in 7 ms (program 0x600)\n"
            "[dispatch] driver phases queue 0 direct (10 s, 28 dispatches, 0 cache hits)\n"
            "[Shaders/ShaderRegistry.cpp:1990 operator()] Shader 0x700 could not be prepared\n"
            "[spanned-wave] 0x800 falls back to two lanes per invocation\n"
            "[compute-build] program 0x900 ahead: 219.0 s for 1008768 SPIR-V words (x)\r\n"
            "[compute-build] program 0xa00 at use: 0.3 s for 77 SPIR-V words (x)\n"
            "[guestmem][shader-register] time 1 program 0xb00 entry 0xb00 header 0x1 type 0 "
            "dwords 140 hash 9e3e1cf089972f6f outcome budget\n"
            "[shader-register] time 1 program 0xc00 entry 0xc00 header 0x1 type 2 dwords 152 "
            "hash ca1669075f25df2a outcome queued");

    require(evidence.dispatched == std::set<std::uint64_t>{0x100, 0x200, 0x400, 0x500, 0xa00},
            "the wrong lines counted as dispatches");
    require(evidence.builds == std::vector<LoggedBuild>{{0x900, 1008768, 219000}, {0xa00, 77, 300}},
            "the build lines were read wrongly");
    require(evidence.registrations
                    == std::set<std::pair<std::uint64_t, std::uint64_t>>{
                            {0xb00, 0x9e3e1cf089972f6full}},
            "the registration lines were read wrongly");
}

void testBuildFromInventory(const std::filesystem::path& root) {
    const Fixture fixture;
    writeInventory(root, {fixture.dispatched, fixture.built, fixture.unseen, fixture.indirect,
                          fixture.pixel},
                   {{fixture.indirect.codeHash, 1, 2, 32}, {0x1234, 1, 2, 64}});

    const ManifestBuild result = build({root}, {fixture.FirstLog(), Fixture::SecondLog()});
    const Manifest& manifest = result.manifest;

    require(manifest.logCount == 2, "the logs were not counted");
    require(manifest.programs.size() == 4, "only compute programs belong in the manifest");
    require(program(manifest, fixture.dispatched)
                    == ManifestProgram{fixture.dispatched.codeHash, 4, 2, {{361771, 9300}}},
            "a dispatched program has wrong observations");
    require(program(manifest, fixture.built)
                    == ManifestProgram{fixture.built.codeHash, 5, 0, {{5000, 2500}}},
            "the longest build of a word count was not kept");
    require(program(manifest, fixture.unseen)
                    == ManifestProgram{fixture.unseen.codeHash, 6, 0, {}},
            "an unseen program has observations");

    const std::uint64_t indirect = fixture.indirect.codeHash;
    const std::vector<ManifestEntry> expected{
            entry(fixture.dispatched.codeHash, ProgramForm::Plain, Tier::Dispatched),
            entry(fixture.dispatched.codeHash, ProgramForm::PartialGroups, Tier::Dispatched),
            entry(indirect, ProgramForm::Plain, Tier::Dispatched),
            entry(indirect, ProgramForm::PartialGroups, Tier::Dispatched),
            entry(indirect, ProgramForm::IndirectThreads, Tier::Dispatched, 32),
            entry(fixture.built.codeHash, ProgramForm::Plain, Tier::Built),
            entry(fixture.built.codeHash, ProgramForm::PartialGroups, Tier::Built),
            entry(fixture.unseen.codeHash, ProgramForm::Plain, Tier::Unseen),
            entry(fixture.unseen.codeHash, ProgramForm::PartialGroups, Tier::Unseen),
    };
    require(manifest.entries == expected, "the entries, their tiers or their order are wrong");
    require(result.summary == ManifestBuildSummary{1, 2, 1, 0, 3, 1, 0}, "the summary is wrong");
}

void testAmbiguousAddressIsDropped(const std::filesystem::path& root) {
    const Fixture fixture;
    writeInventory(root, {fixture.dispatched, fixture.built}, {});
    const std::string log = std::format(
            "[shader-register] time 1 program 0x1055c00200 entry 0x1055c00200 header 0x100 "
            "type 0 dwords 4 hash {:016x} outcome queued\n"
            "[code-skip] compute program 0x1055c00200 has 9 code dwords: kept\n",
            fixture.dispatched.codeHash);

    const ManifestBuild result = build({root}, {log});

    require(result.summary.ambiguousAddresses == 1, "an ambiguous address was not reported");
    require(program(result.manifest, fixture.dispatched).dispatchedLogs == 0
                    && program(result.manifest, fixture.built).dispatchedLogs == 0,
            "an ambiguous address was attributed to a program");
}

void testMergingIsIdempotent(const std::filesystem::path& root) {
    const Fixture fixture;
    ShaderRecord moved = fixture.built;
    moved.codeAddress = 0x1055c00a00ull;
    const auto first = root / "first";
    const auto second = root / "second";
    writeInventory(first, {fixture.dispatched, fixture.built}, {});
    writeInventory(second, {moved, fixture.unseen, fixture.indirect},
                   {{fixture.indirect.codeHash, 1, 2, 64}});
    const std::string movedLog =
            "[code-skip] compute program 0x1055c00a00 has 9 code dwords: kept\n";
    const std::vector<std::string> logs{fixture.FirstLog(), Fixture::SecondLog(), movedLog};

    const ManifestBuild once = build({first, second}, logs);
    const ManifestBuild repeated =
            build({second, first, second, first}, {logs[2], logs[1], logs[0], logs[1]});

    require(once.manifest.entries.size() == 9, "the inventories were not merged");
    require(program(once.manifest, fixture.built).dispatchedLogs == 1,
            "the second address of a program was lost");
    require(repeated.manifest == once.manifest, "merging again changed the manifest");
    require(Serialize(repeated.manifest) == Serialize(once.manifest),
            "the same inputs gave different bytes");
    require(repeated.summary.repeatedLogs == 1, "a repeated log was not recognised");
}

void testDamagedInventoryIsRefused(const std::filesystem::path& root) {
    const Fixture fixture;
    writeInventory(root, {fixture.dispatched}, {});
    const auto file = ShaderRecordPath(root, fixture.dispatched.codeHash);
    std::filesystem::resize_file(file, std::filesystem::file_size(file) / 2);

    require(rejects([&] { static_cast<void>(build({root}, {})); }),
            "a damaged record was skipped silently");
    require(rejects([&] { static_cast<void>(build({root / "absent"}, {})); }),
            "a missing inventory was read as empty");
}

Manifest sampleManifest() {
    Manifest manifest;
    manifest.logCount = 3;
    manifest.programs = {{10, 100, 3, {{1000, 5}, {1001, 70000}}}, {20, 200, 0, {}}};
    manifest.entries = {
            entry(10, ProgramForm::Plain, Tier::Dispatched),
            entry(10, ProgramForm::IndirectThreads, Tier::Dispatched, 64),
            entry(20, ProgramForm::PartialGroups, Tier::Unseen),
    };
    return manifest;
}

void testRoundTripAndDamage() {
    const Manifest manifest = sampleManifest();
    require(ParseManifest(Serialize(manifest)) == manifest, "a manifest did not round trip");
    require(ParseManifest(Serialize(Manifest{})) == Manifest{},
            "an empty manifest did not round trip");
    requireDamageRejected(Serialize(manifest), [](std::span<const std::byte> data) {
        static_cast<void>(ParseManifest(data));
    });
}

template<typename TChange>
void requireRefused(TChange change, std::string_view message) {
    Manifest manifest = sampleManifest();
    change(manifest);
    require(rejects([&] { static_cast<void>(ParseManifest(Serialize(manifest))); }), message);
}

void testInconsistentManifestIsRefused() {
    requireRefused([](Manifest& m) { m.entries[0].key.codeHash = 15; }, "unknown program");
    requireRefused([](Manifest& m) { m.entries[0].key.waveSize = 32; }, "plain with a wave");
    requireRefused([](Manifest& m) { m.entries[1].key.waveSize = 0; }, "thread form, no wave");
    requireRefused([](Manifest& m) { m.entries[1] = m.entries[0]; }, "repeated key");
    requireRefused([](Manifest& m) { m.entries[0].formFlags = 1u << 31u; }, "unknown flag");
    requireRefused([](Manifest& m) { m.entries[0].tier = static_cast<Tier>(3); }, "unknown tier");
    requireRefused([](Manifest& m) { std::swap(m.programs[0], m.programs[1]); }, "unsorted");
    requireRefused([](Manifest& m) { m.logCount = 2; }, "more logs seen than read");
    requireRefused([](Manifest& m) { m.programs[0].buildTimes[1].spirvWords = 1000; },
                   "repeated word count");
}

void testManifestFile(const std::filesystem::path& root) {
    const auto file = root / u8"manifest-éا.aps5manifest";
    std::filesystem::create_directories(root);
    WriteManifest(file, Manifest{});
    WriteManifest(file, sampleManifest());

    require(ReadManifest(file) == sampleManifest(), "the written manifest reads back wrong");
    requireNoTemporaryFiles(root);
    require(rejects([&] { static_cast<void>(ReadManifest(root / "absent")); }),
            "a missing manifest was read");
}

void testKeyNames() {
    require(EntryKeyName({0xabc, ProgramForm::Plain, 0}) == "0000000000000abc plain",
            "wrong plain key name");
    require(EntryKeyName({0xabc, ProgramForm::IndirectThreads, 32})
                    == "0000000000000abc threads-w32",
            "wrong thread-count key name");
}

}

int main() {
    try {
        testLogEvidence();
        testRoundTripAndDamage();
        testInconsistentManifestIsRefused();
        testKeyNames();
        const TemporaryDirectory root("precompile-manifest");
        testBuildFromInventory(root.path / "build");
        testAmbiguousAddressIsDropped(root.path / "ambiguous");
        testMergingIsIdempotent(root.path / "merge");
        testDamagedInventoryIsRefused(root.path / "damaged");
        testManifestFile(root.path / "file");
    } catch (const std::exception& error) {
        std::cerr << "precompile manifest test failed: " << error.what() << '\n';
        return 1;
    }
    std::cout << "precompile manifest test passed\n";
    return 0;
}
