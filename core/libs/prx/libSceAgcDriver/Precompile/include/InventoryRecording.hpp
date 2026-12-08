#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_PRECOMPILE_INCLUDE_INVENTORYRECORDING_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_PRECOMPILE_INCLUDE_INVENTORYRECORDING_HPP

#include <cstdint>
#include <optional>

namespace AgcDriver::DriverDetail {

struct ShaderSnapshot;

}

namespace AgcDriver::Precompile {

class InventoryWriter;

struct RecordingSession {
    InventoryWriter& writer;
    std::uint64_t runStartMs;
};

std::optional<RecordingSession> CurrentRecordingSession();
std::uint64_t RecordingClockMs();

void RecordShaderRegistration(const DriverDetail::ShaderSnapshot& snapshot);
void RecordIndirectThreadsDispatch(const DriverDetail::ShaderSnapshot& snapshot,
                                   std::uint32_t waveSize);
void CloseInventoryRecording();

}

#endif
