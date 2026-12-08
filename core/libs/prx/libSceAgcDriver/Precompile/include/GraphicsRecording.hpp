#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_PRECOMPILE_INCLUDE_GRAPHICSRECORDING_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_PRECOMPILE_INCLUDE_GRAPHICSRECORDING_HPP

#include "SceShaders.hpp"
#include <array>
#include <cstdint>
#include <memory>
#include <span>

namespace AgcDriver::DriverDetail {

struct ShaderSnapshot;

}

namespace AgcDriver::Graphics {

struct GraphicsPipelineRecipe;

}

namespace ShaderRecompiler {

struct RecompileRequest;
struct RecompileResult;

}

namespace AgcDriver::Precompile {

bool GraphicsRecordingEnabled();
void RecordInterpolantInputs(const DriverDetail::ShaderSnapshot& pixel,
                             std::span<const ShaderRegister> context);
void RecordInterpolantPair(const DriverDetail::ShaderSnapshot& front,
                           const DriverDetail::ShaderSnapshot& pixel);
void RecordPrimitiveState(
        std::span<const std::shared_ptr<const DriverDetail::ShaderSnapshot>> stages,
        std::span<const ShaderRegister> context, std::span<const ShaderRegister> userConfig);
void RecordGraphicsModule(const DriverDetail::ShaderSnapshot& snapshot,
                          const ShaderRecompiler::RecompileRequest& request,
                          const ShaderRecompiler::RecompileResult& result);
void RecordGraphicsRecipe(const Graphics::GraphicsPipelineRecipe& recipe,
                          const std::array<std::uint64_t, 2>& libraryParts);
void ReportGraphicsRecording();

}

#endif
