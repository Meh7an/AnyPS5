#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_TOOLS_PRECOMPILE_MODULESLICE_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_TOOLS_PRECOMPILE_MODULESLICE_HPP

#include "prx/libSceAgcDriver/Precompile/include/Store.hpp"
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace AgcDriver::Precompile {

std::string ModuleIdentityName(const ModuleIdentity& identity);
std::optional<ModuleIdentity> ParseModuleIdentity(std::string_view text);
std::vector<ModuleIdentity> ReadSlice(const std::filesystem::path& file);
void WriteSlice(const std::filesystem::path& file, std::span<const ModuleIdentity> modules);

}

#endif
