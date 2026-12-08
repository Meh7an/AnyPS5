#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_PRECOMPILE_INCLUDE_GRAPHICSRECORDS_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_PRECOMPILE_INCLUDE_GRAPHICSRECORDS_HPP

#include "prx/libSceAgcDriver/Precompile/include/Inventory.hpp"
#include "prx/libSceAgcDriver/Precompile/include/Store.hpp"
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace AgcDriver::Precompile {

constexpr std::uint32_t ConvertedSamplesFlag = 1u << 0u;
constexpr std::uint32_t LayerRowSamplesFlag = 1u << 1u;
constexpr std::uint32_t KnownModuleFlags = ConvertedSamplesFlag | LayerRowSamplesFlag;
constexpr std::uint32_t LibraryPipelineFlag = 1u << 0u;
constexpr std::uint32_t FragmentStage = 5;

enum class DeclarationKind : std::uint32_t { InterpolantPair, PrimitiveState };

struct GraphicsStageRef {
    std::uint8_t type = 0;
    std::uint64_t codeHash = 0;
    std::vector<std::byte> header;

    bool operator==(const GraphicsStageRef&) const = default;
};

struct GraphicsDeclaration {
    DeclarationKind kind = DeclarationKind::InterpolantPair;
    std::vector<GraphicsStageRef> stages;
    std::vector<RegisterEntry> contextRegisters;
    std::vector<RegisterEntry> userConfigRegisters;
    std::uint64_t runStartMs = 0;
    std::uint64_t seenMs = 0;

    bool operator==(const GraphicsDeclaration&) const = default;
};

struct GraphicsModuleRecord {
    ModuleIdentity identity;
    std::uint32_t stage = 0;
    std::uint32_t flags = 0;
    std::uint64_t codeHash = 0;
    std::uint64_t headerHash = 0;
    std::uint64_t runStartMs = 0;
    std::uint64_t seenMs = 0;
    std::uint64_t requestBytes = 0;
    std::vector<std::byte> packedRequest;

    bool operator==(const GraphicsModuleRecord&) const = default;
};

struct GraphicsStageModule {
    std::uint32_t stage = 0;
    ModuleIdentity identity;
    std::uint32_t pushConstantOffset = 0;
    bool generated = false;

    bool operator==(const GraphicsStageModule&) const = default;
};

struct GraphicsPipelineRecord {
    std::vector<GraphicsStageModule> stages;
    std::uint32_t flags = 0;
    std::uint64_t preRasterPart = 0;
    std::uint64_t fragmentPart = 0;
    std::vector<std::byte> recipe;
    std::uint64_t runStartMs = 0;
    std::uint64_t seenMs = 0;

    bool operator==(const GraphicsPipelineRecord&) const = default;
};

std::vector<std::byte> CanonicalShaderHeader(std::span<const std::byte> header,
                                             std::uint64_t headerAddress);
std::uint64_t ShaderHeaderHash(std::span<const std::byte> canonicalHeader);
std::uint64_t DeclarationKey(const GraphicsDeclaration& declaration);
std::uint64_t PipelineKey(const GraphicsPipelineRecord& record);

void PackRequest(GraphicsModuleRecord& record, std::string_view request);
std::string UnpackRequest(const GraphicsModuleRecord& record);

std::vector<std::byte> Serialize(const GraphicsDeclaration& declaration);
std::vector<std::byte> Serialize(const GraphicsModuleRecord& record);
std::vector<std::byte> Serialize(const GraphicsPipelineRecord& record);
GraphicsDeclaration ParseGraphicsDeclaration(std::span<const std::byte> bytes);
GraphicsModuleRecord ParseGraphicsModuleRecord(std::span<const std::byte> bytes);
GraphicsPipelineRecord ParseGraphicsPipelineRecord(std::span<const std::byte> bytes);
GraphicsDeclaration ReadGraphicsDeclaration(const std::filesystem::path& file);
GraphicsModuleRecord ReadGraphicsModuleRecord(const std::filesystem::path& file);
GraphicsPipelineRecord ReadGraphicsPipelineRecord(const std::filesystem::path& file);

std::filesystem::path GraphicsDeclarationPath(const std::filesystem::path& inventory,
                                              std::uint64_t key);
std::filesystem::path GraphicsModulePath(const std::filesystem::path& inventory,
                                         const ModuleIdentity& identity);
std::filesystem::path GraphicsPipelinePath(const std::filesystem::path& inventory,
                                           std::uint64_t key);
std::vector<std::filesystem::path> ListGraphicsDeclarations(
        const std::filesystem::path& inventory);
std::vector<std::filesystem::path> ListGraphicsModules(const std::filesystem::path& inventory);
std::vector<std::filesystem::path> ListGraphicsPipelines(const std::filesystem::path& inventory);

}

#endif
