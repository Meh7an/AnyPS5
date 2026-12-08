#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_TOOLS_PRECOMPILE_GRAPHICSMANIFESTBUILDER_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_TOOLS_PRECOMPILE_GRAPHICSMANIFESTBUILDER_HPP

#include "prx/libSceAgcDriver/Precompile/include/GraphicsManifest.hpp"
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <set>
#include <utility>
#include <vector>

namespace AgcDriver::Precompile {

struct GraphicsBuildSummary {
    std::size_t moduleRecords = 0;
    std::size_t pipelineRecords = 0;
    std::size_t declarationRecords = 0;
    std::size_t pipelinesMissingModules = 0;

    bool operator==(const GraphicsBuildSummary&) const = default;
};

struct GraphicsBuild {
    GraphicsManifest manifest;
    GraphicsBuildSummary summary;
};

class GraphicsManifestBuilder {
public:
    void AddInventory(const std::filesystem::path& inventory);
    [[nodiscard]] GraphicsBuild Build() const;

private:
    struct Declared {
        DeclarationKind kind = DeclarationKind::InterpolantPair;
        std::vector<std::pair<std::uint64_t, std::uint64_t>> programs;
        std::uint32_t firstSeenMs = 0;
    };

    void addModule(const GraphicsModuleRecord& record);
    void addPipeline(const GraphicsPipelineRecord& record);
    void addDeclaration(const GraphicsDeclaration& declaration);
    void noteRun(std::uint64_t runStartMs);

    std::map<ModuleIdentity, GraphicsModuleEntry> modules;
    std::map<std::uint64_t, GraphicsPipelineRecord> pipelines;
    std::map<std::uint64_t, Declared> declarations;
    std::set<std::uint64_t> runs;
    GraphicsBuildSummary records;
};

}

#endif
