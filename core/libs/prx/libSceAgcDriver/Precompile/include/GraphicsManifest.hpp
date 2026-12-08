#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_PRECOMPILE_INCLUDE_GRAPHICSMANIFEST_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_PRECOMPILE_INCLUDE_GRAPHICSMANIFEST_HPP

#include "prx/libSceAgcDriver/Precompile/include/GraphicsRecords.hpp"
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <vector>

namespace AgcDriver::Precompile {

constexpr std::uint32_t MissingModuleFlag = 1u << 1u;
constexpr std::uint32_t KnownPipelineEntryFlags = LibraryPipelineFlag | MissingModuleFlag;

enum class GraphicsTier : std::uint32_t { Drawn, Declared };

enum class GraphicsPartKind : std::uint32_t { PreRaster, Fragment };

struct GraphicsModuleEntry {
    ModuleIdentity identity;
    std::uint32_t stage = 0;
    std::uint32_t flags = 0;
    std::uint64_t codeHash = 0;
    std::uint64_t headerHash = 0;
    std::uint32_t firstSeenMs = 0;

    bool operator==(const GraphicsModuleEntry&) const = default;
};

struct GraphicsPartEntry {
    GraphicsPartKind kind = GraphicsPartKind::PreRaster;
    std::uint64_t digest = 0;
    std::uint32_t firstSeenMs = 0;
    std::vector<ModuleIdentity> modules;

    bool operator==(const GraphicsPartEntry&) const = default;
};

struct GraphicsPipelineEntry {
    std::uint64_t key = 0;
    std::uint32_t flags = 0;
    std::uint64_t preRasterPart = 0;
    std::uint64_t fragmentPart = 0;
    std::uint32_t firstSeenMs = 0;
    std::vector<ModuleIdentity> modules;

    bool operator==(const GraphicsPipelineEntry&) const = default;
};

struct GraphicsDeclarationEntry {
    std::uint64_t key = 0;
    DeclarationKind kind = DeclarationKind::InterpolantPair;
    GraphicsTier tier = GraphicsTier::Declared;
    std::uint32_t firstSeenMs = 0;

    bool operator==(const GraphicsDeclarationEntry&) const = default;
};

struct GraphicsManifest {
    std::uint32_t recordings = 0;
    std::vector<GraphicsModuleEntry> modules;
    std::vector<GraphicsPartEntry> parts;
    std::vector<GraphicsPipelineEntry> pipelines;
    std::vector<GraphicsDeclarationEntry> declarations;

    bool operator==(const GraphicsManifest&) const = default;
};

std::vector<std::byte> Serialize(const GraphicsManifest& manifest);
GraphicsManifest ParseGraphicsManifest(std::span<const std::byte> bytes);
GraphicsManifest ReadGraphicsManifest(const std::filesystem::path& file);
void WriteGraphicsManifest(const std::filesystem::path& file, const GraphicsManifest& manifest);

}

#endif
