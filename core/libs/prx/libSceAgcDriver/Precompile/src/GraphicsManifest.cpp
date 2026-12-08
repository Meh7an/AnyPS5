#include "prx/libSceAgcDriver/Precompile/include/GraphicsManifest.hpp"
#include <algorithm>
#include <chrono>
#include <format>
#include <set>

namespace AgcDriver::Precompile {

namespace {

constexpr RecordMagic GraphicsManifestMagic{'A', 'P', 'S', '5', 'G', 'M', 'N', 'F'};
constexpr std::uint32_t FormatVersion = 1;
constexpr std::size_t IdentityBytes = 2 * sizeof(std::uint64_t);
constexpr std::size_t ModuleEntryBytes = IdentityBytes + 2 * sizeof(std::uint64_t)
                                         + 3 * sizeof(std::uint32_t);
constexpr std::size_t PartMinimumBytes = sizeof(std::uint64_t) + 3 * sizeof(std::uint32_t);
constexpr std::size_t PipelineMinimumBytes = 3 * sizeof(std::uint64_t) + 3 * sizeof(std::uint32_t);
constexpr std::size_t DeclarationEntryBytes = sizeof(std::uint64_t) + 3 * sizeof(std::uint32_t);

void EncodeIdentities(RecordEncoder& encoder, std::span<const ModuleIdentity> identities) {
    encoder.Value(FieldCount(identities.size()));
    for (const ModuleIdentity& identity : identities) {
        encoder.Value(identity.low);
        encoder.Value(identity.high);
    }
}

std::vector<ModuleIdentity> DecodeIdentities(RecordDecoder& decoder) {
    const auto count = decoder.Value<std::uint32_t>();
    decoder.RequireRoom(count, IdentityBytes);
    std::vector<ModuleIdentity> identities(count);
    for (ModuleIdentity& identity : identities) {
        identity.low = decoder.Value<std::uint64_t>();
        identity.high = decoder.Value<std::uint64_t>();
    }
    return identities;
}

template<typename TEntry>
std::vector<TEntry> DecodeEntries(RecordDecoder& decoder, std::uint32_t count,
                                  std::size_t minimumBytes, TEntry (*decode)(RecordDecoder&)) {
    decoder.RequireRoom(count, minimumBytes);
    std::vector<TEntry> entries;
    entries.reserve(count);
    for (std::uint32_t index = 0; index < count; ++index) {
        entries.push_back(decode(decoder));
    }
    return entries;
}

GraphicsModuleEntry DecodeModule(RecordDecoder& decoder) {
    GraphicsModuleEntry module;
    module.identity.low = decoder.Value<std::uint64_t>();
    module.identity.high = decoder.Value<std::uint64_t>();
    module.codeHash = decoder.Value<std::uint64_t>();
    module.headerHash = decoder.Value<std::uint64_t>();
    module.stage = decoder.Value<std::uint32_t>();
    module.flags = decoder.Value<std::uint32_t>();
    module.firstSeenMs = decoder.Value<std::uint32_t>();
    return module;
}

GraphicsPartEntry DecodePart(RecordDecoder& decoder) {
    GraphicsPartEntry part;
    part.digest = decoder.Value<std::uint64_t>();
    part.kind = static_cast<GraphicsPartKind>(decoder.Value<std::uint32_t>());
    part.firstSeenMs = decoder.Value<std::uint32_t>();
    part.modules = DecodeIdentities(decoder);
    return part;
}

GraphicsPipelineEntry DecodePipeline(RecordDecoder& decoder) {
    GraphicsPipelineEntry pipeline;
    pipeline.key = decoder.Value<std::uint64_t>();
    pipeline.preRasterPart = decoder.Value<std::uint64_t>();
    pipeline.fragmentPart = decoder.Value<std::uint64_t>();
    pipeline.flags = decoder.Value<std::uint32_t>();
    pipeline.firstSeenMs = decoder.Value<std::uint32_t>();
    pipeline.modules = DecodeIdentities(decoder);
    return pipeline;
}

GraphicsDeclarationEntry DecodeDeclaration(RecordDecoder& decoder) {
    GraphicsDeclarationEntry declaration;
    declaration.key = decoder.Value<std::uint64_t>();
    declaration.kind = static_cast<DeclarationKind>(decoder.Value<std::uint32_t>());
    declaration.tier = static_cast<GraphicsTier>(decoder.Value<std::uint32_t>());
    declaration.firstSeenMs = decoder.Value<std::uint32_t>();
    return declaration;
}

template<typename TKey>
bool Unique(std::vector<TKey> keys) {
    std::ranges::sort(keys);
    return std::ranges::adjacent_find(keys) == keys.end();
}

void RequirePipelines(const GraphicsManifest& manifest) {
    std::set<std::pair<GraphicsPartKind, std::uint64_t>> parts;
    for (const GraphicsPartEntry& part : manifest.parts) {
        if (part.kind > GraphicsPartKind::Fragment || part.modules.empty()) {
            throw RecordError("a part has an unknown kind or no modules");
        }
        if (!parts.emplace(part.kind, part.digest).second) {
            throw RecordError("two parts have the same key");
        }
    }
    std::vector<std::uint64_t> keys;
    for (const GraphicsPipelineEntry& pipeline : manifest.pipelines) {
        keys.push_back(pipeline.key);
        if ((pipeline.flags & ~KnownPipelineEntryFlags) != 0 || pipeline.modules.empty()) {
            throw RecordError("a pipeline has unknown flags or no modules");
        }
        const bool libraries = (pipeline.flags & LibraryPipelineFlag) != 0;
        if (libraries
            && (!parts.contains({GraphicsPartKind::PreRaster, pipeline.preRasterPart})
                || !parts.contains({GraphicsPartKind::Fragment, pipeline.fragmentPart}))) {
            throw RecordError("a pipeline names a part the manifest does not list");
        }
    }
    if (!Unique(std::move(keys))) {
        throw RecordError("two pipelines have the same key");
    }
}

void RequireConsistent(const GraphicsManifest& manifest) {
    std::vector<ModuleIdentity> modules;
    for (const GraphicsModuleEntry& module : manifest.modules) {
        modules.push_back(module.identity);
    }
    if (!Unique(std::move(modules))) {
        throw RecordError("two modules have the same identity");
    }
    for (const GraphicsDeclarationEntry& declaration : manifest.declarations) {
        if (declaration.kind > DeclarationKind::PrimitiveState
            || declaration.tier > GraphicsTier::Declared) {
            throw RecordError("a declaration has an unknown kind or tier");
        }
    }
    RequirePipelines(manifest);
}

}

std::vector<std::byte> Serialize(const GraphicsManifest& manifest) {
    RecordEncoder encoder(GraphicsManifestMagic, FormatVersion);
    encoder.Value(manifest.recordings);
    encoder.Value(FieldCount(manifest.modules.size()));
    encoder.Value(FieldCount(manifest.parts.size()));
    encoder.Value(FieldCount(manifest.pipelines.size()));
    encoder.Value(FieldCount(manifest.declarations.size()));
    for (const GraphicsModuleEntry& module : manifest.modules) {
        for (const std::uint64_t value :
             {module.identity.low, module.identity.high, module.codeHash, module.headerHash}) {
            encoder.Value(value);
        }
        for (const std::uint32_t value : {module.stage, module.flags, module.firstSeenMs}) {
            encoder.Value(value);
        }
    }
    for (const GraphicsPartEntry& part : manifest.parts) {
        encoder.Value(part.digest);
        encoder.Value(static_cast<std::uint32_t>(part.kind));
        encoder.Value(part.firstSeenMs);
        EncodeIdentities(encoder, part.modules);
    }
    for (const GraphicsPipelineEntry& pipeline : manifest.pipelines) {
        for (const std::uint64_t value :
             {pipeline.key, pipeline.preRasterPart, pipeline.fragmentPart}) {
            encoder.Value(value);
        }
        encoder.Value(pipeline.flags);
        encoder.Value(pipeline.firstSeenMs);
        EncodeIdentities(encoder, pipeline.modules);
    }
    for (const GraphicsDeclarationEntry& declaration : manifest.declarations) {
        encoder.Value(declaration.key);
        encoder.Value(static_cast<std::uint32_t>(declaration.kind));
        encoder.Value(static_cast<std::uint32_t>(declaration.tier));
        encoder.Value(declaration.firstSeenMs);
    }
    return encoder.Finish();
}

GraphicsManifest ParseGraphicsManifest(std::span<const std::byte> bytes) {
    RecordDecoder decoder(bytes, GraphicsManifestMagic, FormatVersion);
    GraphicsManifest manifest;
    manifest.recordings = decoder.Value<std::uint32_t>();
    const auto modules = decoder.Value<std::uint32_t>();
    const auto parts = decoder.Value<std::uint32_t>();
    const auto pipelines = decoder.Value<std::uint32_t>();
    const auto declarations = decoder.Value<std::uint32_t>();
    manifest.modules = DecodeEntries(decoder, modules, ModuleEntryBytes, DecodeModule);
    manifest.parts = DecodeEntries(decoder, parts, PartMinimumBytes, DecodePart);
    manifest.pipelines = DecodeEntries(decoder, pipelines, PipelineMinimumBytes, DecodePipeline);
    manifest.declarations =
            DecodeEntries(decoder, declarations, DeclarationEntryBytes, DecodeDeclaration);
    decoder.RequireEnd();
    RequireConsistent(manifest);
    return manifest;
}

GraphicsManifest ReadGraphicsManifest(const std::filesystem::path& file) {
    try {
        return ParseGraphicsManifest(ReadFileBytes(file));
    } catch (const RecordError& error) {
        throw RecordError(std::format("{}: {}", Utf8Path(file), error.what()));
    }
}

void WriteGraphicsManifest(const std::filesystem::path& file, const GraphicsManifest& manifest) {
    auto temporary = file;
    temporary += std::format(".{:x}.tmp",
                             std::chrono::steady_clock::now().time_since_epoch().count());
    WriteThenRename(temporary, file, Serialize(manifest));
}

}
