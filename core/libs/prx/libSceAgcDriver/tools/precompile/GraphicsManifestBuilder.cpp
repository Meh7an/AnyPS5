#include "GraphicsManifestBuilder.hpp"
#include <algorithm>
#include <format>
#include <limits>
#include <tuple>

namespace AgcDriver::Precompile {

namespace {

template<typename TRead>
auto ReadChecked(const std::filesystem::path& file, TRead read) {
    try {
        return read(file);
    } catch (const RecordError& error) {
        throw RecordError(std::format("rejected {}: {}", Utf8Path(file), error.what()));
    }
}

std::uint32_t MillisecondsIntoRun(std::uint64_t runStartMs, std::uint64_t seenMs) {
    const std::uint64_t elapsed = seenMs > runStartMs ? seenMs - runStartMs : 0;
    return static_cast<std::uint32_t>(
            std::min<std::uint64_t>(elapsed, std::numeric_limits<std::uint32_t>::max()));
}

auto ModuleRank(const GraphicsModuleEntry& module) {
    return std::tuple(module.firstSeenMs, module.codeHash, module.headerHash, module.stage,
                      module.flags);
}

auto PipelineRank(const GraphicsPipelineRecord& record) {
    return std::tuple(record.seenMs, record.preRasterPart, record.fragmentPart, record.flags);
}

GraphicsPartEntry& Part(
        std::map<std::pair<GraphicsPartKind, std::uint64_t>, GraphicsPartEntry>& parts,
        GraphicsPartKind kind, std::uint64_t digest, std::span<const ModuleIdentity> modules,
        std::uint32_t firstSeenMs) {
    const auto [found, added] = parts.try_emplace(
            {kind, digest},
            GraphicsPartEntry{kind, digest, firstSeenMs, {modules.begin(), modules.end()}});
    if (!added) {
        if (!std::ranges::equal(found->second.modules, modules)) {
            throw RecordError(std::format("part {:016x} names different modules", digest));
        }
        found->second.firstSeenMs = std::min(found->second.firstSeenMs, firstSeenMs);
    }
    return found->second;
}

}

void GraphicsManifestBuilder::AddInventory(const std::filesystem::path& inventory) {
    if (!std::filesystem::is_directory(inventory)) {
        throw RecordError("no inventory at " + Utf8Path(inventory));
    }
    for (const auto& file : ListGraphicsModules(inventory)) {
        addModule(ReadChecked(file, ReadGraphicsModuleRecord));
    }
    for (const auto& file : ListGraphicsPipelines(inventory)) {
        addPipeline(ReadChecked(file, ReadGraphicsPipelineRecord));
    }
    for (const auto& file : ListGraphicsDeclarations(inventory)) {
        addDeclaration(ReadChecked(file, ReadGraphicsDeclaration));
    }
}

void GraphicsManifestBuilder::addModule(const GraphicsModuleRecord& record) {
    ++records.moduleRecords;
    noteRun(record.runStartMs);
    const GraphicsModuleEntry entry{record.identity,
                                    record.stage,
                                    record.flags,
                                    record.codeHash,
                                    record.headerHash,
                                    MillisecondsIntoRun(record.runStartMs, record.seenMs)};
    const auto [found, added] = modules.try_emplace(record.identity, entry);
    if (!added && ModuleRank(entry) < ModuleRank(found->second)) {
        found->second = entry;
    }
}

void GraphicsManifestBuilder::addPipeline(const GraphicsPipelineRecord& record) {
    ++records.pipelineRecords;
    noteRun(record.runStartMs);
    GraphicsPipelineRecord relative = record;
    relative.seenMs = MillisecondsIntoRun(record.runStartMs, record.seenMs);
    relative.runStartMs = 0;
    const auto [found, added] = pipelines.try_emplace(PipelineKey(record), relative);
    if (!added && PipelineRank(relative) < PipelineRank(found->second)) {
        found->second = relative;
    }
}

void GraphicsManifestBuilder::addDeclaration(const GraphicsDeclaration& declaration) {
    ++records.declarationRecords;
    noteRun(declaration.runStartMs);
    Declared entry{declaration.kind,
                   {},
                   MillisecondsIntoRun(declaration.runStartMs, declaration.seenMs)};
    for (const GraphicsStageRef& stage : declaration.stages) {
        entry.programs.emplace_back(stage.codeHash, ShaderHeaderHash(stage.header));
    }
    const auto [found, added] = declarations.try_emplace(DeclarationKey(declaration), entry);
    if (!added) {
        found->second.firstSeenMs = std::min(found->second.firstSeenMs, entry.firstSeenMs);
    }
}

void GraphicsManifestBuilder::noteRun(std::uint64_t runStartMs) {
    runs.insert(runStartMs);
}

GraphicsBuild GraphicsManifestBuilder::Build() const {
    GraphicsBuild build;
    build.summary = records;
    GraphicsManifest& manifest = build.manifest;
    manifest.recordings = FieldCount(runs.size());

    std::set<std::pair<std::uint64_t, std::uint64_t>> drawn;
    for (const auto& [identity, module] : modules) {
        manifest.modules.push_back(module);
        drawn.emplace(module.codeHash, module.headerHash);
    }

    std::map<std::pair<GraphicsPartKind, std::uint64_t>, GraphicsPartEntry> parts;
    for (const auto& [key, record] : pipelines) {
        const auto firstSeenMs = static_cast<std::uint32_t>(record.seenMs);
        GraphicsPipelineEntry pipeline{key,         record.flags, record.preRasterPart,
                                       record.fragmentPart, firstSeenMs, {}};
        std::vector<ModuleIdentity> preRaster;
        std::vector<ModuleIdentity> fragment;
        for (const GraphicsStageModule& stage : record.stages) {
            if (stage.generated) {
                continue;
            }
            pipeline.modules.push_back(stage.identity);
            (stage.stage == FragmentStage ? fragment : preRaster).push_back(stage.identity);
            if (!modules.contains(stage.identity)) {
                pipeline.flags |= MissingModuleFlag;
            }
        }
        if ((record.flags & LibraryPipelineFlag) != 0) {
            Part(parts, GraphicsPartKind::PreRaster, record.preRasterPart, preRaster, firstSeenMs);
            Part(parts, GraphicsPartKind::Fragment, record.fragmentPart, fragment, firstSeenMs);
        }
        build.summary.pipelinesMissingModules += (pipeline.flags & MissingModuleFlag) != 0 ? 1 : 0;
        manifest.pipelines.push_back(std::move(pipeline));
    }
    std::ranges::sort(manifest.pipelines, {}, [](const GraphicsPipelineEntry& pipeline) {
        return std::tuple(pipeline.firstSeenMs, pipeline.key);
    });

    for (auto& [key, part] : parts) {
        manifest.parts.push_back(std::move(part));
    }
    std::ranges::sort(manifest.parts, {}, [](const GraphicsPartEntry& part) {
        return std::tuple(part.firstSeenMs, part.kind, part.digest);
    });

    for (const auto& [key, declared] : declarations) {
        const bool allDrawn = std::ranges::all_of(
                declared.programs, [&](const auto& program) { return drawn.contains(program); });
        manifest.declarations.push_back({key, declared.kind,
                                         allDrawn ? GraphicsTier::Drawn : GraphicsTier::Declared,
                                         declared.firstSeenMs});
    }
    std::ranges::sort(manifest.declarations, {}, [](const GraphicsDeclarationEntry& entry) {
        return std::tuple(entry.tier, entry.firstSeenMs, entry.key);
    });
    return build;
}

}
