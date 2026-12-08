#include "SceShaders.hpp"
#include "prx/libSceAgcDriver/Precompile/include/GraphicsManifest.hpp"
#include "prx/libSceAgcDriver/Precompile/include/InventoryWriter.hpp"
#include "prx/libSceAgcDriver/tests/PrecompileTestSupport.hpp"
#include "prx/libSceAgcDriver/tools/precompile/GraphicsManifestBuilder.hpp"
#include <array>
#include <cstdint>
#include <cstring>
#include <exception>
#include <iostream>
#include <string>
#include <vector>

namespace {

using namespace AgcDriver::Precompile;
using namespace AgcDriver::Precompile::Testing;

constexpr std::uint32_t VertexStage = 1;
constexpr std::uint32_t MeshStage = 7;
constexpr std::uint32_t EsProgramLow = 0x0c8;
constexpr std::uint32_t EsResource = 0x08b;

std::vector<std::byte> header(std::uint8_t program) {
    return {std::byte{program}, std::byte{0x11}};
}

GraphicsStageRef stageRef(std::uint8_t type, std::uint8_t program) {
    return {type, program, header(program)};
}

GraphicsModuleRecord moduleRecord(std::uint64_t identity, std::uint32_t stage,
                                  std::uint8_t program, std::uint64_t runStartMs,
                                  std::uint64_t seenMs) {
    GraphicsModuleRecord record;
    record.identity = {identity, identity + 1};
    record.stage = stage;
    record.codeHash = program;
    record.headerHash = ShaderHeaderHash(header(program));
    record.runStartMs = runStartMs;
    record.seenMs = seenMs;
    return record;
}

GraphicsStageModule stageModule(std::uint32_t stage, std::uint64_t identity,
                                bool generated = false) {
    return {stage, {identity, identity + 1}, 0, generated};
}

GraphicsPipelineRecord pipelineRecord(std::vector<GraphicsStageModule> stages,
                                      std::uint64_t preRaster, std::uint64_t fragment,
                                      std::uint8_t recipe, std::uint64_t runStartMs,
                                      std::uint64_t seenMs) {
    GraphicsPipelineRecord record;
    record.stages = std::move(stages);
    record.flags = preRaster != 0 ? LibraryPipelineFlag : 0u;
    record.preRasterPart = preRaster;
    record.fragmentPart = fragment;
    record.recipe = {std::byte{recipe}, std::byte{0x22}, std::byte{0x33}};
    record.runStartMs = runStartMs;
    record.seenMs = seenMs;
    return record;
}

GraphicsDeclaration pair(std::uint8_t front, std::uint8_t pixel, std::uint32_t interpolant,
                         std::uint64_t runStartMs, std::uint64_t seenMs) {
    return {DeclarationKind::InterpolantPair,
            {stageRef(2, front), stageRef(1, pixel)},
            {{0x191, interpolant}},
            {},
            runStartMs,
            seenMs};
}

struct Recording {
    std::vector<GraphicsModuleRecord> modules;
    std::vector<GraphicsPipelineRecord> pipelines;
    std::vector<GraphicsDeclaration> declarations;
};

InventoryWriteSummary writeRecording(const std::filesystem::path& inventory,
                                     const Recording& recording) {
    InventoryWriter writer(inventory, [](std::string_view message) {
        std::cerr << "writer: " << message << '\n';
    });
    for (const GraphicsModuleRecord& record : recording.modules) {
        writer.Add(record, std::string(64, static_cast<char>('a' + record.identity.low % 26)));
    }
    for (const GraphicsPipelineRecord& record : recording.pipelines) {
        writer.Add(record);
    }
    for (const GraphicsDeclaration& declaration : recording.declarations) {
        writer.Add(declaration);
    }
    const InventoryWriteSummary summary = writer.Close();
    require(summary.failures == 0, "the fixture recording was not written");
    return summary;
}

GraphicsBuild build(const std::vector<std::filesystem::path>& inventories) {
    GraphicsManifestBuilder builder;
    for (const auto& inventory : inventories) {
        builder.AddInventory(inventory);
    }
    return builder.Build();
}

std::vector<std::byte> shaderHeaderAt(std::uint64_t headerAddress, std::uint64_t codeAddress,
                                      std::uint32_t resource, std::uint64_t stale = 0x100a73bb40) {
    constexpr std::size_t Registers = sizeof(Shader);
    constexpr std::size_t UserData = Registers + 2 * sizeof(ShaderRegister);
    constexpr std::size_t Offsets = UserData + sizeof(ShaderUserData);
    Shader shader;
    std::memset(&shader, 0, sizeof(shader));
    shader.code = reinterpret_cast<const volatile void*>(codeAddress);
    shader.sh_registers = reinterpret_cast<ShaderRegister*>(headerAddress + Registers);
    shader.user_data = reinterpret_cast<ShaderUserData*>(headerAddress + UserData);
    shader.num_sh_registers = 2;
    shader.type = 2;
    const std::array<ShaderRegister, 2> registers{
            ShaderRegister{EsProgramLow, static_cast<std::uint32_t>(codeAddress >> 8u)},
            ShaderRegister{EsResource, resource}};
    ShaderUserData userData;
    std::memset(&userData, 0, sizeof(userData));
    userData.direct_resource_offset =
            reinterpret_cast<std::uint16_t*>(headerAddress + Offsets);
    userData.direct_resource_count = 2;
    for (auto& sharps : userData.sharp_resource_offset) {
        sharps = reinterpret_cast<ShaderSharp*>(stale);
    }
    shader.output_semantics = reinterpret_cast<ShaderSemantic*>(stale);
    std::vector<std::byte> bytes(Offsets + 2 * sizeof(std::uint16_t));
    std::memcpy(bytes.data(), &shader, sizeof(shader));
    std::memcpy(bytes.data() + Registers, registers.data(), sizeof(registers));
    std::memcpy(bytes.data() + UserData, &userData, sizeof(userData));
    return bytes;
}

void testHeaderKeyIgnoresLoadAddresses() {
    const auto first = CanonicalShaderHeader(shaderHeaderAt(0x1000, 0x20000, 5), 0x1000);
    const auto second = CanonicalShaderHeader(shaderHeaderAt(0x7f000, 0x1055c00100, 5), 0x7f000);
    require(first == second, "the load addresses changed the canonical header");
    const auto moved = CanonicalShaderHeader(shaderHeaderAt(0x1000, 0x20000, 5, 0x1006f41350),
                                             0x1000);
    require(first == moved, "a pointer to an empty array changed the canonical header");
    ShaderUserData userData;
    std::memcpy(&userData, first.data() + sizeof(Shader) + 2 * sizeof(ShaderRegister),
                sizeof(userData));
    require(userData.sharp_resource_offset[0] == nullptr
                    && userData.direct_resource_offset != nullptr,
            "an unused pointer was kept or a used one was lost");
    require(ShaderHeaderHash(first) == ShaderHeaderHash(second), "the header hashes differ");

    const auto other = CanonicalShaderHeader(shaderHeaderAt(0x1000, 0x20000, 6), 0x1000);
    require(first != other, "a different register value was lost");

    Shader canonical;
    std::memcpy(&canonical, first.data(), sizeof(canonical));
    require(reinterpret_cast<std::uint64_t>(canonical.sh_registers) == sizeof(Shader),
            "a header pointer is not an offset from the header");
    require(canonical.code == nullptr, "the code pointer was kept");

    const std::vector<std::byte> shortHeader{std::byte{1}, std::byte{2}};
    require(CanonicalShaderHeader(shortHeader, 0x1000) == shortHeader,
            "a header shorter than a shader was changed");
}

void testRecordsRoundTripAndDamage() {
    const GraphicsDeclaration declaration = pair(3, 4, 7, 100, 250);
    require(ParseGraphicsDeclaration(Serialize(declaration)) == declaration,
            "a declaration did not round trip");
    requireDamageRejected(Serialize(declaration), [](std::span<const std::byte> data) {
        static_cast<void>(ParseGraphicsDeclaration(data));
    });

    GraphicsModuleRecord module = moduleRecord(9, VertexStage, 3, 100, 260);
    module.flags = ConvertedSamplesFlag | LayerRowSamplesFlag;
    const std::string request(4000, 'q');
    PackRequest(module, request);
    require(module.packedRequest.size() < request.size(), "the request was not compressed");
    const GraphicsModuleRecord parsed = ParseGraphicsModuleRecord(Serialize(module));
    require(parsed == module, "a module did not round trip");
    require(UnpackRequest(parsed) == request, "the request did not come back");
    requireDamageRejected(Serialize(module), [](std::span<const std::byte> data) {
        static_cast<void>(ParseGraphicsModuleRecord(data));
    });

    const GraphicsPipelineRecord pipeline = pipelineRecord(
            {stageModule(VertexStage, 9), stageModule(FragmentStage, 11)}, 40, 41, 1, 100, 270);
    require(ParseGraphicsPipelineRecord(Serialize(pipeline)) == pipeline,
            "a pipeline did not round trip");
    requireDamageRejected(Serialize(pipeline), [](std::span<const std::byte> data) {
        static_cast<void>(ParseGraphicsPipelineRecord(data));
    });

    GraphicsPipelineRecord partless = pipeline;
    partless.fragmentPart = 0;
    require(rejects([&] {
        static_cast<void>(ParseGraphicsPipelineRecord(Serialize(partless)));
    }), "a library pipeline without a part was accepted");
    GraphicsModuleRecord unknownFlag = module;
    unknownFlag.flags = 1u << 31u;
    require(rejects([&] {
        static_cast<void>(ParseGraphicsModuleRecord(Serialize(unknownFlag)));
    }), "an unknown module flag was accepted");
    GraphicsDeclaration empty = declaration;
    empty.stages.clear();
    require(rejects([&] { static_cast<void>(ParseGraphicsDeclaration(Serialize(empty))); }),
            "a declaration without stages was accepted");
}

void testKeysIgnoreTimes() {
    require(DeclarationKey(pair(3, 4, 7, 100, 250)) == DeclarationKey(pair(3, 4, 7, 900, 901)),
            "the time changed a declaration key");
    require(DeclarationKey(pair(3, 4, 7, 100, 250)) != DeclarationKey(pair(3, 4, 8, 100, 250)),
            "the registers do not change a declaration key");
    GraphicsDeclaration otherHeader = pair(3, 4, 7, 100, 250);
    otherHeader.stages[1].header.push_back(std::byte{1});
    require(DeclarationKey(pair(3, 4, 7, 100, 250)) != DeclarationKey(otherHeader),
            "the header does not change a declaration key");
}

void testWriterStoresEachRecordOnce(const std::filesystem::path& root) {
    Recording recording;
    recording.modules = {moduleRecord(9, VertexStage, 3, 100, 260),
                         moduleRecord(9, VertexStage, 3, 100, 900)};
    recording.pipelines = {pipelineRecord({stageModule(VertexStage, 9)}, 0, 0, 1, 100, 270),
                           pipelineRecord({stageModule(VertexStage, 9)}, 0, 0, 1, 100, 990)};
    recording.declarations = {pair(3, 4, 7, 100, 250), pair(3, 4, 7, 100, 999)};

    const InventoryWriteSummary first = writeRecording(root, recording);
    require(first.modulesWritten == 1 && first.pipelinesWritten == 1
                    && first.declarationsWritten == 1,
            "a repeated record was written twice");
    const InventoryWriteSummary second = writeRecording(root, recording);
    require(second.modulesPresent == 1 && second.pipelinesPresent == 1
                    && second.declarationsPresent == 1 && second.modulesWritten == 0
                    && second.pipelinesWritten == 0 && second.declarationsWritten == 0,
            "a stored record was written again");

    const auto modules = ListGraphicsModules(root);
    require(modules.size() == 1, "one module file was expected");
    require(ReadGraphicsModuleRecord(modules.front()).seenMs == 260,
            "the first sighting of a module was replaced");
    require(UnpackRequest(ReadGraphicsModuleRecord(modules.front())) == std::string(64, 'j'),
            "the stored request differs");
    requireNoTemporaryFiles(root);
}

Recording fixtureRecording() {
    Recording recording;
    recording.modules = {moduleRecord(10, VertexStage, 1, 1000, 1500),
                         moduleRecord(20, FragmentStage, 2, 1000, 1500),
                         moduleRecord(30, FragmentStage, 3, 1000, 1700),
                         moduleRecord(40, MeshStage, 4, 1000, 1100)};
    recording.pipelines = {
            pipelineRecord({stageModule(VertexStage, 10), stageModule(FragmentStage, 20)}, 100,
                           200, 1, 1000, 1600),
            pipelineRecord({stageModule(VertexStage, 10), stageModule(FragmentStage, 30)}, 100,
                           300, 2, 1000, 1800),
            pipelineRecord({stageModule(MeshStage, 40), stageModule(2, 50, true),
                            stageModule(FragmentStage, 20)},
                           0, 0, 3, 1000, 1200),
            pipelineRecord({stageModule(VertexStage, 60), stageModule(FragmentStage, 20)}, 600,
                           200, 4, 1000, 1900)};
    recording.declarations = {pair(1, 2, 7, 1000, 1050), pair(1, 9, 7, 1000, 1010)};
    return recording;
}

void testFixtureStatesGiveTheExpectedParts(const std::filesystem::path& root) {
    writeRecording(root, fixtureRecording());
    const GraphicsBuild result = build({root});
    const GraphicsManifest& manifest = result.manifest;

    require(manifest.recordings == 1, "one recorded run was expected");
    require(manifest.modules.size() == 4, "four modules were expected");
    require(manifest.modules[0].identity == ModuleIdentity{10, 11}
                    && manifest.modules[0].firstSeenMs == 500,
            "a module entry is wrong");

    const std::vector<GraphicsPartEntry> parts{
            {GraphicsPartKind::PreRaster, 100, 600, {{10, 11}}},
            {GraphicsPartKind::Fragment, 200, 600, {{20, 21}}},
            {GraphicsPartKind::Fragment, 300, 800, {{30, 31}}},
            {GraphicsPartKind::PreRaster, 600, 900, {{60, 61}}}};
    require(manifest.parts == parts, "the parts or their order are wrong");

    require(manifest.pipelines.size() == 4, "four pipelines were expected");
    require(manifest.pipelines[0].firstSeenMs == 200 && manifest.pipelines[0].flags == 0
                    && manifest.pipelines[0].modules
                               == std::vector<ModuleIdentity>{{40, 41}, {20, 21}},
            "the whole pipeline is wrong, or its generated stage was kept");
    require(manifest.pipelines[1].flags == LibraryPipelineFlag
                    && manifest.pipelines[1].preRasterPart == 100
                    && manifest.pipelines[1].fragmentPart == 200,
            "a library pipeline is wrong");
    require(manifest.pipelines[3].flags == (LibraryPipelineFlag | MissingModuleFlag),
            "a pipeline with an unrecorded module is not marked");
    require(result.summary.pipelinesMissingModules == 1, "the missing module was not counted");

    require(manifest.declarations.size() == 2, "two declarations were expected");
    require(manifest.declarations[0].tier == GraphicsTier::Drawn
                    && manifest.declarations[0].firstSeenMs == 50
                    && manifest.declarations[1].tier == GraphicsTier::Declared
                    && manifest.declarations[1].firstSeenMs == 10,
            "the declaration tiers or their order are wrong");
}

void testMergingIsIdempotent(const std::filesystem::path& root) {
    const auto first = root / "first";
    const auto second = root / "second";
    writeRecording(first, fixtureRecording());
    Recording later;
    later.modules = {moduleRecord(10, VertexStage, 1, 9000, 9100),
                     moduleRecord(60, VertexStage, 6, 9000, 9200)};
    later.pipelines = {
            pipelineRecord({stageModule(VertexStage, 10), stageModule(FragmentStage, 20)}, 100,
                           200, 1, 9000, 9050),
            pipelineRecord({stageModule(VertexStage, 60), stageModule(FragmentStage, 20)}, 600,
                           200, 4, 9000, 9300)};
    later.declarations = {pair(1, 2, 7, 9000, 9020)};
    writeRecording(second, later);

    const GraphicsBuild once = build({first, second});
    const GraphicsBuild repeated = build({second, first, second, first});

    require(once.manifest.recordings == 2, "two recorded runs were expected");
    require(once.manifest.modules.size() == 5, "the modules were not merged");
    require(once.manifest.pipelines.size() == 4, "the pipelines were not merged");
    require(once.summary.pipelinesMissingModules == 0,
            "a module of the second run did not complete a pipeline");
    require(once.manifest.modules[0].firstSeenMs == 100,
            "the earliest sighting of a module was not kept");
    require(once.manifest.pipelines[0].firstSeenMs == 50,
            "the earliest sighting of a pipeline was not kept");
    require(repeated.manifest == once.manifest, "merging again changed the manifest");
    require(Serialize(repeated.manifest) == Serialize(once.manifest),
            "the same inputs gave different bytes");
}

void testManifestFile(const std::filesystem::path& root) {
    writeRecording(root / "inventory", fixtureRecording());
    const GraphicsManifest manifest = build({root / "inventory"}).manifest;
    require(ParseGraphicsManifest(Serialize(manifest)) == manifest,
            "a manifest did not round trip");
    require(ParseGraphicsManifest(Serialize(GraphicsManifest{})) == GraphicsManifest{},
            "an empty manifest did not round trip");
    requireDamageRejected(Serialize(manifest), [](std::span<const std::byte> data) {
        static_cast<void>(ParseGraphicsManifest(data));
    });

    GraphicsManifest orphan = manifest;
    orphan.parts.erase(orphan.parts.begin());
    require(rejects([&] { static_cast<void>(ParseGraphicsManifest(Serialize(orphan))); }),
            "a pipeline naming an absent part was accepted");
    GraphicsManifest repeated = manifest;
    repeated.modules.push_back(repeated.modules.front());
    require(rejects([&] { static_cast<void>(ParseGraphicsManifest(Serialize(repeated))); }),
            "a repeated module was accepted");

    const auto file = root / u8"graphics-éا.aps5gfxmanifest";
    WriteGraphicsManifest(file, GraphicsManifest{});
    WriteGraphicsManifest(file, manifest);
    require(ReadGraphicsManifest(file) == manifest, "the written manifest reads back wrong");
    requireNoTemporaryFiles(root);
    require(rejects([&] { static_cast<void>(ReadGraphicsManifest(root / "absent")); }),
            "a missing manifest was read");
}

void testDamagedRecordIsRefused(const std::filesystem::path& root) {
    writeRecording(root, fixtureRecording());
    const auto file = ListGraphicsPipelines(root).front();
    std::filesystem::resize_file(file, std::filesystem::file_size(file) / 2);
    require(rejects([&] { static_cast<void>(build({root})); }),
            "a damaged record was skipped silently");
    require(rejects([&] { static_cast<void>(build({root / "absent"})); }),
            "a missing inventory was read as empty");
}

}

int main() {
    try {
        testHeaderKeyIgnoresLoadAddresses();
        testRecordsRoundTripAndDamage();
        testKeysIgnoreTimes();
        const TemporaryDirectory root("precompile-graphics");
        testWriterStoresEachRecordOnce(root.path / "writer");
        testFixtureStatesGiveTheExpectedParts(root.path / "fixture");
        testMergingIsIdempotent(root.path / "merge");
        testManifestFile(root.path / "file");
        testDamagedRecordIsRefused(root.path / "damaged");
    } catch (const std::exception& error) {
        std::cerr << "precompile graphics test failed: " << error.what() << '\n';
        return 1;
    }
    std::cout << "precompile graphics test passed\n";
    return 0;
}
