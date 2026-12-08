#include "prx/libSceAgcDriver/Precompile/include/GraphicsRecords.hpp"
#include "SceShaders.hpp"
#include <zstd.h>
#include <algorithm>
#include <array>
#include <cstring>
#include <format>
#include <limits>

namespace AgcDriver::Precompile {

namespace {

constexpr RecordMagic DeclarationMagic{'A', 'P', 'S', '5', 'G', 'D', 'C', 'L'};
constexpr RecordMagic ModuleMagic{'A', 'P', 'S', '5', 'G', 'M', 'O', 'D'};
constexpr RecordMagic PipelineMagic{'A', 'P', 'S', '5', 'G', 'P', 'I', 'P'};
constexpr std::uint32_t FormatVersion = 1;
constexpr std::uint32_t MaximumStages = 8;
constexpr std::uint64_t MaximumRequestBytes = 512ull * 1024 * 1024;
constexpr int PackingLevel = 3;
constexpr std::size_t StageRefMinimumBytes = 2 * sizeof(std::uint32_t) + sizeof(std::uint64_t);
constexpr std::size_t StageModuleBytes = 3 * sizeof(std::uint32_t) + 2 * sizeof(std::uint64_t);
constexpr std::array<std::uint32_t, 7> ProgramAddressRegisters{0x008, 0x048, 0x088, 0x0c8,
                                                               0x108, 0x148, 0x20c};
constexpr std::size_t SharpKinds = 4;

constexpr std::array<std::size_t, 6> HeaderPointers{
        offsetof(Shader, user_data),       offsetof(Shader, cx_registers),
        offsetof(Shader, sh_registers),    offsetof(Shader, specials),
        offsetof(Shader, input_semantics), offsetof(Shader, output_semantics)};

constexpr std::array<std::size_t, 5> UserDataPointers{
        offsetof(ShaderUserData, direct_resource_offset),
        offsetof(ShaderUserData, sharp_resource_offset),
        offsetof(ShaderUserData, sharp_resource_offset) + sizeof(void*),
        offsetof(ShaderUserData, sharp_resource_offset) + 2 * sizeof(void*),
        offsetof(ShaderUserData, sharp_resource_offset) + 3 * sizeof(void*)};

class HeaderImage {
public:
    HeaderImage(std::span<const std::byte> header, std::uint64_t address)
            : bytes(header.begin(), header.end()), address(address) {}

    [[nodiscard]] bool Holds(std::uint64_t offset, std::uint64_t size) const {
        return offset <= bytes.size() && size <= bytes.size() - offset;
    }

    template<typename TValue>
    [[nodiscard]] TValue Read(std::size_t offset) const {
        TValue value;
        std::memcpy(&value, bytes.data() + offset, sizeof(value));
        return value;
    }

    template<typename TValue>
    void Write(std::size_t offset, TValue value) {
        std::memcpy(bytes.data() + offset, &value, sizeof(value));
    }

    std::uint64_t Rebase(std::size_t field) {
        const auto pointer = Read<std::uint64_t>(field);
        if (pointer < address || pointer - address >= bytes.size()) {
            return 0;
        }
        Write(field, pointer - address);
        return pointer - address;
    }

    std::vector<std::byte> Take() {
        return std::move(bytes);
    }

private:
    std::vector<std::byte> bytes;
    std::uint64_t address;
};

bool HoldsProgramAddress(std::uint32_t registerOffset) {
    return std::ranges::any_of(ProgramAddressRegisters, [&](std::uint32_t low) {
        return registerOffset == low || registerOffset == low + 1u;
    });
}

void ClearProgramAddresses(HeaderImage& image, std::uint64_t registers, std::uint32_t count) {
    if (registers == 0 || !image.Holds(registers, std::uint64_t{count} * sizeof(ShaderRegister))) {
        return;
    }
    for (std::uint32_t index = 0; index < count; ++index) {
        const std::size_t at = registers + index * sizeof(ShaderRegister);
        if (HoldsProgramAddress(image.Read<std::uint32_t>(at + offsetof(ShaderRegister, offset)))) {
            image.Write(at + offsetof(ShaderRegister, value), std::uint32_t{0});
        }
    }
}

void ClearIfUnused(HeaderImage& image, std::size_t field, std::uint32_t count) {
    if (count == 0) {
        image.Write(field, std::uint64_t{0});
    }
}

void ClearUnusedArrays(HeaderImage& image) {
    ClearIfUnused(image, offsetof(Shader, cx_registers),
                  image.Read<std::uint8_t>(offsetof(Shader, num_cx_registers)));
    ClearIfUnused(image, offsetof(Shader, sh_registers),
                  image.Read<std::uint8_t>(offsetof(Shader, num_sh_registers)));
    ClearIfUnused(image, offsetof(Shader, input_semantics),
                  image.Read<std::uint32_t>(offsetof(Shader, num_input_semantics)));
    ClearIfUnused(image, offsetof(Shader, output_semantics),
                  image.Read<std::uint16_t>(offsetof(Shader, num_output_semantics)));
}

void ClearUnusedUserData(HeaderImage& image, std::size_t userData) {
    ClearIfUnused(image, userData + offsetof(ShaderUserData, direct_resource_offset),
                  image.Read<std::uint16_t>(
                          userData + offsetof(ShaderUserData, direct_resource_count)));
    for (std::size_t index = 0; index < SharpKinds; ++index) {
        ClearIfUnused(
                image,
                userData + offsetof(ShaderUserData, sharp_resource_offset) + index * sizeof(void*),
                image.Read<std::uint16_t>(userData + offsetof(ShaderUserData, sharp_resource_count)
                                          + index * sizeof(std::uint16_t)));
    }
}

void EncodeRegisters(RecordEncoder& encoder, std::span<const RegisterEntry> registers) {
    for (const auto& [offset, value] : registers) {
        encoder.Value(offset);
        encoder.Value(value);
    }
}

std::vector<RegisterEntry> DecodeRegisters(RecordDecoder& decoder, std::uint32_t count) {
    decoder.RequireRoom(count, 2 * sizeof(std::uint32_t));
    std::vector<RegisterEntry> registers(count);
    for (auto& [offset, value] : registers) {
        offset = decoder.Value<std::uint32_t>();
        value = decoder.Value<std::uint32_t>();
    }
    return registers;
}

std::vector<std::byte> DecodeBytes(RecordDecoder& decoder, std::uint32_t count) {
    const auto source = decoder.Bytes(count);
    return {source.begin(), source.end()};
}

GraphicsStageRef DecodeStageRef(RecordDecoder& decoder) {
    GraphicsStageRef stage;
    const auto type = decoder.Value<std::uint32_t>();
    if (type > std::numeric_limits<std::uint8_t>::max()) {
        throw RecordError("a shader type is out of range");
    }
    stage.type = static_cast<std::uint8_t>(type);
    stage.codeHash = decoder.Value<std::uint64_t>();
    stage.header = DecodeBytes(decoder, decoder.Value<std::uint32_t>());
    return stage;
}

void RequireStageCount(std::uint32_t stages) {
    if (stages == 0 || stages > MaximumStages) {
        throw RecordError("the stage count is out of range");
    }
}

std::filesystem::path GraphicsDirectory(const std::filesystem::path& inventory,
                                        std::string_view kind) {
    return inventory / "graphics" / kind;
}

std::vector<std::filesystem::path> FilesWithExtension(const std::filesystem::path& directory,
                                                      std::string_view extension) {
    std::vector<std::filesystem::path> files;
    if (!std::filesystem::is_directory(directory)) {
        return files;
    }
    for (const auto& entry : std::filesystem::directory_iterator(directory)) {
        if (entry.is_regular_file() && entry.path().extension() == extension) {
            files.push_back(entry.path());
        }
    }
    std::ranges::sort(files);
    return files;
}

}

std::vector<std::byte> CanonicalShaderHeader(std::span<const std::byte> header,
                                             std::uint64_t headerAddress) {
    if (header.size() < sizeof(Shader)) {
        return {header.begin(), header.end()};
    }
    HeaderImage image(header, headerAddress);
    std::array<std::uint64_t, HeaderPointers.size()> offsets{};
    for (std::size_t index = 0; index < HeaderPointers.size(); ++index) {
        offsets[index] = image.Rebase(HeaderPointers[index]);
    }
    image.Write(offsetof(Shader, code), std::uint64_t{0});
    ClearUnusedArrays(image);
    const std::uint64_t userData = offsets[0];
    if (userData != 0 && image.Holds(userData, sizeof(ShaderUserData))) {
        for (const std::size_t field : UserDataPointers) {
            image.Rebase(userData + field);
        }
        ClearUnusedUserData(image, userData);
    }
    ClearProgramAddresses(image, offsets[2],
                          image.Read<std::uint8_t>(offsetof(Shader, num_sh_registers)));
    return image.Take();
}

std::uint64_t ShaderHeaderHash(std::span<const std::byte> canonicalHeader) {
    return Fnv1a(canonicalHeader);
}

std::uint64_t DeclarationKey(const GraphicsDeclaration& declaration) {
    GraphicsDeclaration content = declaration;
    content.runStartMs = 0;
    content.seenMs = 0;
    const auto bytes = Serialize(content);
    return Fnv1a(std::span<const std::byte>(bytes));
}

std::uint64_t PipelineKey(const GraphicsPipelineRecord& record) {
    return Fnv1a(std::span<const std::byte>(record.recipe));
}

void PackRequest(GraphicsModuleRecord& record, std::string_view request) {
    std::vector<std::byte> packed(ZSTD_compressBound(request.size()));
    const auto size = ZSTD_compress(packed.data(), packed.size(), request.data(), request.size(),
                                    PackingLevel);
    if (ZSTD_isError(size)) {
        throw RecordError("a request cannot be compressed");
    }
    packed.resize(size);
    record.requestBytes = request.size();
    record.packedRequest = std::move(packed);
}

std::string UnpackRequest(const GraphicsModuleRecord& record) {
    std::string request(record.requestBytes, '\0');
    const auto size = ZSTD_decompress(request.data(), request.size(), record.packedRequest.data(),
                                      record.packedRequest.size());
    if (ZSTD_isError(size) || size != request.size()) {
        throw RecordError("a stored request does not decompress");
    }
    return request;
}

std::vector<std::byte> Serialize(const GraphicsDeclaration& declaration) {
    RecordEncoder encoder(DeclarationMagic, FormatVersion);
    encoder.Value(static_cast<std::uint32_t>(declaration.kind));
    encoder.Value(declaration.runStartMs);
    encoder.Value(declaration.seenMs);
    encoder.Value(FieldCount(declaration.stages.size()));
    encoder.Value(FieldCount(declaration.contextRegisters.size()));
    encoder.Value(FieldCount(declaration.userConfigRegisters.size()));
    for (const GraphicsStageRef& stage : declaration.stages) {
        encoder.Value(std::uint32_t{stage.type});
        encoder.Value(stage.codeHash);
        encoder.Value(FieldCount(stage.header.size()));
        encoder.Bytes(stage.header);
    }
    EncodeRegisters(encoder, declaration.contextRegisters);
    EncodeRegisters(encoder, declaration.userConfigRegisters);
    return encoder.Finish();
}

std::vector<std::byte> Serialize(const GraphicsModuleRecord& record) {
    RecordEncoder encoder(ModuleMagic, FormatVersion);
    for (const std::uint64_t value : {record.identity.low, record.identity.high, record.codeHash,
                                      record.headerHash, record.runStartMs, record.seenMs,
                                      record.requestBytes}) {
        encoder.Value(value);
    }
    encoder.Value(record.stage);
    encoder.Value(record.flags);
    encoder.Value(FieldCount(record.packedRequest.size()));
    encoder.Bytes(record.packedRequest);
    return encoder.Finish();
}

std::vector<std::byte> Serialize(const GraphicsPipelineRecord& record) {
    RecordEncoder encoder(PipelineMagic, FormatVersion);
    for (const std::uint64_t value :
         {record.preRasterPart, record.fragmentPart, record.runStartMs, record.seenMs}) {
        encoder.Value(value);
    }
    encoder.Value(record.flags);
    encoder.Value(FieldCount(record.stages.size()));
    encoder.Value(FieldCount(record.recipe.size()));
    for (const GraphicsStageModule& stage : record.stages) {
        encoder.Value(stage.stage);
        encoder.Value(stage.identity.low);
        encoder.Value(stage.identity.high);
        encoder.Value(stage.pushConstantOffset);
        encoder.Value(std::uint32_t{stage.generated ? 1u : 0u});
    }
    encoder.Bytes(record.recipe);
    return encoder.Finish();
}

GraphicsDeclaration ParseGraphicsDeclaration(std::span<const std::byte> bytes) {
    RecordDecoder decoder(bytes, DeclarationMagic, FormatVersion);
    GraphicsDeclaration declaration;
    const auto kind = decoder.Value<std::uint32_t>();
    if (kind > static_cast<std::uint32_t>(DeclarationKind::PrimitiveState)) {
        throw RecordError("unknown declaration kind");
    }
    declaration.kind = static_cast<DeclarationKind>(kind);
    declaration.runStartMs = decoder.Value<std::uint64_t>();
    declaration.seenMs = decoder.Value<std::uint64_t>();
    const auto stages = decoder.Value<std::uint32_t>();
    const auto contextRegisters = decoder.Value<std::uint32_t>();
    const auto userConfigRegisters = decoder.Value<std::uint32_t>();
    RequireStageCount(stages);
    decoder.RequireRoom(stages, StageRefMinimumBytes);
    declaration.stages.reserve(stages);
    for (std::uint32_t index = 0; index < stages; ++index) {
        declaration.stages.push_back(DecodeStageRef(decoder));
    }
    declaration.contextRegisters = DecodeRegisters(decoder, contextRegisters);
    declaration.userConfigRegisters = DecodeRegisters(decoder, userConfigRegisters);
    decoder.RequireEnd();
    return declaration;
}

GraphicsModuleRecord ParseGraphicsModuleRecord(std::span<const std::byte> bytes) {
    RecordDecoder decoder(bytes, ModuleMagic, FormatVersion);
    GraphicsModuleRecord record;
    record.identity.low = decoder.Value<std::uint64_t>();
    record.identity.high = decoder.Value<std::uint64_t>();
    record.codeHash = decoder.Value<std::uint64_t>();
    record.headerHash = decoder.Value<std::uint64_t>();
    record.runStartMs = decoder.Value<std::uint64_t>();
    record.seenMs = decoder.Value<std::uint64_t>();
    record.requestBytes = decoder.Value<std::uint64_t>();
    record.stage = decoder.Value<std::uint32_t>();
    record.flags = decoder.Value<std::uint32_t>();
    record.packedRequest = DecodeBytes(decoder, decoder.Value<std::uint32_t>());
    decoder.RequireEnd();
    if ((record.flags & ~KnownModuleFlags) != 0) {
        throw RecordError("a module has unknown flags");
    }
    if (record.requestBytes == 0 || record.requestBytes > MaximumRequestBytes) {
        throw RecordError("the request size is out of range");
    }
    return record;
}

GraphicsPipelineRecord ParseGraphicsPipelineRecord(std::span<const std::byte> bytes) {
    RecordDecoder decoder(bytes, PipelineMagic, FormatVersion);
    GraphicsPipelineRecord record;
    record.preRasterPart = decoder.Value<std::uint64_t>();
    record.fragmentPart = decoder.Value<std::uint64_t>();
    record.runStartMs = decoder.Value<std::uint64_t>();
    record.seenMs = decoder.Value<std::uint64_t>();
    record.flags = decoder.Value<std::uint32_t>();
    const auto stages = decoder.Value<std::uint32_t>();
    const auto recipeBytes = decoder.Value<std::uint32_t>();
    RequireStageCount(stages);
    decoder.RequireRoom(stages, StageModuleBytes);
    record.stages.resize(stages);
    for (GraphicsStageModule& stage : record.stages) {
        stage.stage = decoder.Value<std::uint32_t>();
        stage.identity.low = decoder.Value<std::uint64_t>();
        stage.identity.high = decoder.Value<std::uint64_t>();
        stage.pushConstantOffset = decoder.Value<std::uint32_t>();
        stage.generated = decoder.Value<std::uint32_t>() != 0;
    }
    record.recipe = DecodeBytes(decoder, recipeBytes);
    decoder.RequireEnd();
    if ((record.flags & ~LibraryPipelineFlag) != 0) {
        throw RecordError("a pipeline has unknown flags");
    }
    const bool parts = record.preRasterPart != 0 && record.fragmentPart != 0;
    if (parts != ((record.flags & LibraryPipelineFlag) != 0)) {
        throw RecordError("the parts of a pipeline do not fit its flags");
    }
    return record;
}

GraphicsDeclaration ReadGraphicsDeclaration(const std::filesystem::path& file) {
    return ParseGraphicsDeclaration(ReadFileBytes(file));
}

GraphicsModuleRecord ReadGraphicsModuleRecord(const std::filesystem::path& file) {
    return ParseGraphicsModuleRecord(ReadFileBytes(file));
}

GraphicsPipelineRecord ReadGraphicsPipelineRecord(const std::filesystem::path& file) {
    return ParseGraphicsPipelineRecord(ReadFileBytes(file));
}

std::filesystem::path GraphicsDeclarationPath(const std::filesystem::path& inventory,
                                              std::uint64_t key) {
    return GraphicsDirectory(inventory, "declared") / std::format("{:016x}.aps5gdecl", key);
}

std::filesystem::path GraphicsModulePath(const std::filesystem::path& inventory,
                                         const ModuleIdentity& identity) {
    return GraphicsDirectory(inventory, "modules")
           / std::format("{:016x}-{:016x}.aps5gmod", identity.low, identity.high);
}

std::filesystem::path GraphicsPipelinePath(const std::filesystem::path& inventory,
                                           std::uint64_t key) {
    return GraphicsDirectory(inventory, "pipelines") / std::format("{:016x}.aps5gpipe", key);
}

std::vector<std::filesystem::path> ListGraphicsDeclarations(
        const std::filesystem::path& inventory) {
    return FilesWithExtension(GraphicsDirectory(inventory, "declared"), ".aps5gdecl");
}

std::vector<std::filesystem::path> ListGraphicsModules(const std::filesystem::path& inventory) {
    return FilesWithExtension(GraphicsDirectory(inventory, "modules"), ".aps5gmod");
}

std::vector<std::filesystem::path> ListGraphicsPipelines(const std::filesystem::path& inventory) {
    return FilesWithExtension(GraphicsDirectory(inventory, "pipelines"), ".aps5gpipe");
}

}
