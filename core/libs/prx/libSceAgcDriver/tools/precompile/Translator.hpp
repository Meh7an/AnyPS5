#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_TOOLS_PRECOMPILE_TRANSLATOR_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_TOOLS_PRECOMPILE_TRANSLATOR_HPP

#include "TranslationFiles.hpp"
#include "prx/libSceAgcDriver/Precompile/include/Inventory.hpp"
#include <memory>
#include <span>
#include <vector>

namespace AgcDriver {
class VulkanDevice;
}

namespace AgcDriver::Precompile {

struct Translation {
    TranslationEntry entry;
    std::shared_ptr<const ShaderRecompiler::RecompileResult> result;
};

std::vector<Translation> TranslateProgram(const ShaderRecord& record,
                                          std::span<const EntryKey> keys,
                                          const VulkanDevice& device);

}

#endif
