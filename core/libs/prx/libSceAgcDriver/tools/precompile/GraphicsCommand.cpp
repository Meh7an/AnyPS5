#include "Commands.hpp"
#include "GraphicsManifestBuilder.hpp"
#include "prx/libSceAgcDriver/Precompile/include/GraphicsManifest.hpp"
#include <algorithm>
#include <array>
#include <format>
#include <iostream>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace AgcDriver::Precompile {

namespace {

constexpr std::string_view Usage =
        "usage: graphics build <file> --inventory <directory>...\n"
        "       graphics list|stats <file>";
constexpr std::array<std::string_view, 8> StageNames{
        "compute", "vertex", "tessellation control", "tessellation evaluation",
        "geometry", "fragment", "local", "mesh"};
constexpr std::array<std::string_view, 2> PartNames{"pre-raster", "fragment"};
constexpr std::array<std::string_view, 2> DeclarationNames{"interpolant pair",
                                                           "primitive state"};
constexpr std::array<std::string_view, 2> TierNames{"drawn", "declared only"};

std::string StageName(std::uint32_t stage) {
    return stage < StageNames.size() ? std::string(StageNames[stage]) : std::format("{}", stage);
}

std::string IdentityName(const ModuleIdentity& identity) {
    return std::format("{:016x}-{:016x}", identity.low, identity.high);
}

std::string IdentityNames(std::span<const ModuleIdentity> identities) {
    std::string names;
    for (const ModuleIdentity& identity : identities) {
        names += ' ';
        names += IdentityName(identity);
    }
    return names;
}

void WriteStats(std::ostream& output, const GraphicsManifest& manifest) {
    std::map<std::uint32_t, std::size_t> stages;
    for (const GraphicsModuleEntry& module : manifest.modules) {
        ++stages[module.stage];
    }
    std::array<std::size_t, PartNames.size()> parts{};
    for (const GraphicsPartEntry& part : manifest.parts) {
        ++parts[static_cast<std::size_t>(part.kind)];
    }
    std::size_t libraries = 0;
    std::size_t incomplete = 0;
    for (const GraphicsPipelineEntry& pipeline : manifest.pipelines) {
        libraries += (pipeline.flags & LibraryPipelineFlag) != 0 ? 1 : 0;
        incomplete += (pipeline.flags & MissingModuleFlag) != 0 ? 1 : 0;
    }
    std::map<std::pair<DeclarationKind, GraphicsTier>, std::size_t> declarations;
    for (const GraphicsDeclarationEntry& declaration : manifest.declarations) {
        ++declarations[{declaration.kind, declaration.tier}];
    }
    output << std::format("Graphics manifest from {} recorded runs\n", manifest.recordings);
    output << std::format("Modules: {}\n", manifest.modules.size());
    for (const auto& [stage, count] : stages) {
        output << std::format("  {}: {}\n", StageName(stage), count);
    }
    output << std::format("Parts: {} pre-raster, {} fragment\n", parts[0], parts[1]);
    output << std::format("Pipelines: {} ({} from parts, {} whole), {} missing a module\n",
                          manifest.pipelines.size(), libraries,
                          manifest.pipelines.size() - libraries, incomplete);
    output << std::format("Load-time declarations: {}\n", manifest.declarations.size());
    for (const auto& [key, count] : declarations) {
        output << std::format("  {}, {}: {}\n",
                              DeclarationNames[static_cast<std::size_t>(key.first)],
                              TierNames[static_cast<std::size_t>(key.second)], count);
    }
}

void WriteList(std::ostream& output, const GraphicsManifest& manifest) {
    for (const GraphicsPipelineEntry& pipeline : manifest.pipelines) {
        output << std::format("pipeline {:016x} at {} ms, flags {:#x}, parts {:016x} {:016x}:{}\n",
                              pipeline.key, pipeline.firstSeenMs, pipeline.flags,
                              pipeline.preRasterPart, pipeline.fragmentPart,
                              IdentityNames(pipeline.modules));
    }
    for (const GraphicsPartEntry& part : manifest.parts) {
        output << std::format("part {} {:016x} at {} ms:{}\n",
                              PartNames[static_cast<std::size_t>(part.kind)], part.digest,
                              part.firstSeenMs, IdentityNames(part.modules));
    }
    for (const GraphicsModuleEntry& module : manifest.modules) {
        output << std::format("module {} {} code {:016x} header {:016x} flags {:#x} at {} ms\n",
                              IdentityName(module.identity), StageName(module.stage),
                              module.codeHash, module.headerHash, module.flags,
                              module.firstSeenMs);
    }
    for (const GraphicsDeclarationEntry& declaration : manifest.declarations) {
        output << std::format("declaration {:016x} {}, {} at {} ms\n", declaration.key,
                              DeclarationNames[static_cast<std::size_t>(declaration.kind)],
                              TierNames[static_cast<std::size_t>(declaration.tier)],
                              declaration.firstSeenMs);
    }
}

void Build(std::span<const std::string_view> arguments) {
    if (arguments.size() < 3 || arguments.front().starts_with("--")
        || arguments[1] != "--inventory") {
        throw UsageError(std::string(Usage));
    }
    const std::filesystem::path output = PathFromUtf8(arguments.front());
    GraphicsManifestBuilder builder;
    const auto inventories = arguments.subspan(2);
    for (const std::string_view inventory : inventories) {
        if (inventory.starts_with("--")) {
            throw UsageError(std::string(Usage));
        }
        builder.AddInventory(PathFromUtf8(inventory));
    }
    const GraphicsBuild build = builder.Build();
    WriteGraphicsManifest(output, build.manifest);
    std::cout << std::format(
            "Read {} inventories: {} module, {} pipeline and {} declaration records, "
            "{} pipelines missing a module\n",
            inventories.size(), build.summary.moduleRecords, build.summary.pipelineRecords,
            build.summary.declarationRecords, build.summary.pipelinesMissingModules);
    WriteStats(std::cout, build.manifest);
}

}

void RunGraphics(std::span<const std::string_view> arguments) {
    if (!arguments.empty() && arguments.front() == "build") {
        Build(arguments.subspan(1));
        return;
    }
    if (arguments.size() != 2 || (arguments[0] != "list" && arguments[0] != "stats")) {
        throw UsageError(std::string(Usage));
    }
    const GraphicsManifest manifest = ReadGraphicsManifest(PathFromUtf8(arguments[1]));
    if (arguments[0] == "list") {
        WriteList(std::cout, manifest);
    } else {
        WriteStats(std::cout, manifest);
    }
}

}
