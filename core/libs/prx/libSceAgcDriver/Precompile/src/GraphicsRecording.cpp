#include "prx/libSceAgcDriver/Precompile/include/GraphicsRecording.hpp"
#include "ControlFlow/RequestSerializer.hpp"
#include "Recompiler.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Shaders/ShaderRegistry.hpp"
#include "prx/libSceAgcDriver/Graphics/include/PipelineJournal.hpp"
#include "prx/libSceAgcDriver/Precompile/include/GraphicsRecords.hpp"
#include "prx/libSceAgcDriver/Precompile/include/InventoryRecording.hpp"
#include "prx/libSceAgcDriver/Precompile/include/InventoryWriter.hpp"
#include "prx/libc/include/HostThreadLocal.hpp"
#include "prx/libc/include/general/LogMacros.hpp"
#include <algorithm>
#include <atomic>
#include <mutex>
#include <set>
#include <unordered_set>
#include <vector>

namespace AgcDriver::Precompile {

namespace {

static_assert(static_cast<std::uint32_t>(ShaderRecompiler::ShaderStage::Fragment)
              == FragmentStage);

struct RecordedGraphics {
    std::mutex mutex;
    std::unordered_set<std::uint64_t> declarations;
    std::set<ModuleIdentity> modules;
    std::unordered_set<std::uint64_t> pipelines;
    std::uint64_t pipelinesMissingModules = 0;
    std::atomic<std::uint64_t> unpairedInterpolants{0};
    std::atomic<std::uint64_t> failures{0};
};

RecordedGraphics& Recorded() {
    static auto* const recorded = new RecordedGraphics();
    return *recorded;
}

struct InterpolantInputs {
    std::uint64_t codeAddress = 0;
    std::uint64_t headerAddress = 0;
    std::vector<RegisterEntry> context;
    bool pending = false;
};

InterpolantInputs& PendingInterpolantInputs() {
    struct InterpolantInputsStorage {};
    return HostThreadLocal<InterpolantInputs, InterpolantInputsStorage>();
}

template<typename TRecord>
void Guarded(const char* what, TRecord record) {
    try {
        record();
    } catch (const std::exception& error) {
        if (Recorded().failures.fetch_add(1) == 0) {
            APS5_LOG_ERR("[precompile-inventory] first %s that cannot be recorded: %s", what,
                         error.what());
        }
    }
}

std::vector<RegisterEntry> Entries(std::span<const ShaderRegister> registers) {
    std::vector<RegisterEntry> entries;
    entries.reserve(registers.size());
    for (const ShaderRegister& reg : registers) {
        entries.emplace_back(reg.offset, reg.value);
    }
    return entries;
}

std::uint64_t HeaderHashOf(const DriverDetail::ShaderSnapshot& snapshot) {
    return ShaderHeaderHash(CanonicalShaderHeader(snapshot.header, snapshot.headerAddress));
}

GraphicsStageRef StageRef(const DriverDetail::ShaderSnapshot& snapshot) {
    return {snapshot.type, CodeHash(snapshot.code.Words()),
            CanonicalShaderHeader(snapshot.header, snapshot.headerAddress)};
}

void AddDeclaration(const RecordingSession& session, GraphicsDeclaration declaration) {
    declaration.runStartMs = session.runStartMs;
    declaration.seenMs = RecordingClockMs();
    const std::uint64_t key = DeclarationKey(declaration);
    {
        const std::lock_guard lock(Recorded().mutex);
        if (!Recorded().declarations.insert(key).second) {
            return;
        }
    }
    session.writer.Add(std::move(declaration));
}

}

bool GraphicsRecordingEnabled() {
    return CurrentRecordingSession().has_value();
}

void RecordInterpolantInputs(const DriverDetail::ShaderSnapshot& pixel,
                             std::span<const ShaderRegister> context) {
    if (!GraphicsRecordingEnabled()) {
        return;
    }
    Guarded("interpolant mapping", [&] {
        PendingInterpolantInputs() = {pixel.codeAddress, pixel.headerAddress, Entries(context),
                                      true};
    });
}

void RecordInterpolantPair(const DriverDetail::ShaderSnapshot& front,
                           const DriverDetail::ShaderSnapshot& pixel) {
    const auto session = CurrentRecordingSession();
    if (!session) {
        return;
    }
    Guarded("interpolant mapping", [&] {
        InterpolantInputs& inputs = PendingInterpolantInputs();
        if (!inputs.pending || inputs.codeAddress != pixel.codeAddress
            || inputs.headerAddress != pixel.headerAddress) {
            Recorded().unpairedInterpolants.fetch_add(1);
            return;
        }
        inputs.pending = false;
        AddDeclaration(*session, {DeclarationKind::InterpolantPair,
                                  {StageRef(front), StageRef(pixel)},
                                  std::move(inputs.context), {}});
    });
}

void RecordPrimitiveState(
        std::span<const std::shared_ptr<const DriverDetail::ShaderSnapshot>> stages,
        std::span<const ShaderRegister> context, std::span<const ShaderRegister> userConfig) {
    const auto session = CurrentRecordingSession();
    if (!session) {
        return;
    }
    Guarded("primitive state", [&] {
        GraphicsDeclaration declaration{DeclarationKind::PrimitiveState, {}, Entries(context),
                                        Entries(userConfig)};
        for (const auto& stage : stages) {
            declaration.stages.push_back(StageRef(*stage));
        }
        AddDeclaration(*session, std::move(declaration));
    });
}

void RecordGraphicsModule(const DriverDetail::ShaderSnapshot& snapshot,
                          const ShaderRecompiler::RecompileRequest& request,
                          const ShaderRecompiler::RecompileResult& result) {
    const auto session = CurrentRecordingSession();
    if (!session) {
        return;
    }
    Guarded("graphics module", [&] {
        const auto identity = result.Identity();
        if (identity.Empty()) {
            return;
        }
        const ModuleIdentity module{identity.low, identity.high};
        {
            const std::lock_guard lock(Recorded().mutex);
            if (Recorded().modules.contains(module)) {
                return;
            }
        }
        GraphicsModuleRecord record;
        record.identity = module;
        record.stage = static_cast<std::uint32_t>(request.shader.stage);
        record.flags = (request.context.convertedSamples ? ConvertedSamplesFlag : 0u)
                       | (request.context.layerRowSamples ? LayerRowSamplesFlag : 0u);
        record.codeHash = CodeHash(snapshot.code.Words());
        record.headerHash = HeaderHashOf(snapshot);
        record.runStartMs = session->runStartMs;
        record.seenMs = RecordingClockMs();
        std::string serialized = ShaderRecompiler::RequestSerializer{}.Serialize(request);
        {
            const std::lock_guard lock(Recorded().mutex);
            if (!Recorded().modules.insert(module).second) {
                return;
            }
        }
        session->writer.Add(std::move(record), std::move(serialized));
    });
}

void RecordGraphicsRecipe(const Graphics::GraphicsPipelineRecipe& recipe,
                          const std::array<std::uint64_t, 2>& libraryParts) {
    const auto session = CurrentRecordingSession();
    if (!session) {
        return;
    }
    Guarded("graphics pipeline", [&] {
        GraphicsPipelineRecord record;
        for (const auto& stage : recipe.stages) {
            record.stages.push_back({static_cast<std::uint32_t>(stage.stage),
                                     {stage.identity.low, stage.identity.high},
                                     stage.pushConstantOffset, stage.generated});
        }
        record.recipe = Graphics::EncodeGraphicsPipelineRecipe(recipe);
        if (libraryParts[0] != 0 && libraryParts[1] != 0) {
            record.flags = LibraryPipelineFlag;
            record.preRasterPart = libraryParts[0];
            record.fragmentPart = libraryParts[1];
        }
        record.runStartMs = session->runStartMs;
        record.seenMs = RecordingClockMs();
        {
            const std::lock_guard lock(Recorded().mutex);
            if (!Recorded().pipelines.insert(PipelineKey(record)).second) {
                return;
            }
            const bool missing = std::ranges::any_of(record.stages, [](const auto& stage) {
                return !stage.generated && !Recorded().modules.contains(stage.identity);
            });
            Recorded().pipelinesMissingModules += missing ? 1u : 0u;
        }
        session->writer.Add(std::move(record));
    });
}

void ReportGraphicsRecording() {
    RecordedGraphics& recorded = Recorded();
    const std::lock_guard lock(recorded.mutex);
    APS5_LOG_OUT("[precompile-inventory] graphics this run: %zu declarations, %zu modules, %zu "
                 "pipelines (%llu with a module not recorded), %llu unpaired interpolant "
                 "mappings, %llu failed",
                 recorded.declarations.size(), recorded.modules.size(), recorded.pipelines.size(),
                 static_cast<unsigned long long>(recorded.pipelinesMissingModules),
                 static_cast<unsigned long long>(recorded.unpairedInterpolants.load()),
                 static_cast<unsigned long long>(recorded.failures.load()));
}

}
