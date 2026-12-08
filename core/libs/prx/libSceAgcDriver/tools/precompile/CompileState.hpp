#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_TOOLS_PRECOMPILE_COMPILESTATE_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_TOOLS_PRECOMPILE_COMPILESTATE_HPP

#include "prx/libSceAgcDriver/Precompile/include/Store.hpp"
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace AgcDriver::Precompile {

enum class ModuleOutcome : std::uint32_t { Skipped, Failed, Crashed, TimedOut };

constexpr std::uint32_t StrikesBeforeBan = 2;

struct ModuleRecord {
    ModuleIdentity module;
    ModuleOutcome outcome = ModuleOutcome::Failed;
    std::uint32_t strikes = 0;
    std::uint64_t peakBytes = 0;
    std::string reason;

    bool operator==(const ModuleRecord&) const = default;
};

std::string_view ModuleOutcomeName(ModuleOutcome outcome);
bool IsBanned(const ModuleRecord& record);

class CompileState {
public:
    CompileState(std::filesystem::path file, const DeviceStamps& device);

    [[nodiscard]] const ModuleRecord* Find(const ModuleIdentity& module) const;
    [[nodiscard]] std::vector<ModuleRecord> Records() const;
    void Skip(const ModuleIdentity& module, std::string reason);
    std::uint32_t Strike(const ModuleIdentity& module, ModuleOutcome outcome,
                         std::uint64_t peakBytes, std::string reason);
    void Clear(const ModuleIdentity& module);
    void ForgiveBanned();

private:
    void load();
    void save() const;

    std::filesystem::path file;
    std::vector<std::byte> stamps;
    std::map<ModuleIdentity, ModuleRecord> records;
};

}

#endif
