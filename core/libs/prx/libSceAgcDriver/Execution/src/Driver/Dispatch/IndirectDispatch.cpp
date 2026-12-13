#include "prx/libSceAgcDriver/Execution/include/Driver/Driver.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Diagnostics.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Dispatch/IndirectDispatch.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Draw/DrawPipeline.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Execution/include/Pm4.hpp"
#include "prx/libSceAgcDriver/Graphics/include/GuestBufferMemory.hpp"
#include "prx/libSceAgcDriver/Execution/include/Mutex.hpp"
#include "prx/libSceAgcDriver/Execution/include/ProfileOutput.hpp"
#include <array>
#include <cstdio>
#include <cstdlib>
#include <unordered_map>

namespace AgcDriver::DriverDetail {

namespace {

const char* IndirectPathName(int path) {
    switch (path) {
    case IndirectGpu: return "gpu-side";
    case IndirectPendingImage: return "pending image results";
    case IndirectCopiedWrite: return "pending label or copied write";
    case IndirectNotImported: return "not imported";
    case IndirectThreadDimensions: return "thread dimensions";
    case IndirectFillKernel: return "fill kernel";
    case IndirectMisaligned: return "misaligned";
    case IndirectDisabled: return "disabled";
    case IndirectWorkgroupMemory: return "device memory LDS";
    case IndirectNoWorkYet: return "no work yet";
    default: return "unknown";
    }
}

struct IndirectProgram {
    std::uint64_t empty = 0;
    std::uint64_t worked = 0;
    bool prepared = false;
    bool reported = true;
    bool neverReady = false;
    std::chrono::steady_clock::time_point retryAt{};
};

struct IndirectPrograms {
    AgcDriver::Mutex mutex;
    std::unordered_map<std::uint64_t, IndirectProgram> byAddress;
    std::chrono::steady_clock::time_point lastReport = std::chrono::steady_clock::now();
};

IndirectPrograms& indirectPrograms() {
    static auto* programs = new IndirectPrograms();
    return *programs;
}

std::uint64_t computeProgram(const QueueState& queue) {
    const auto low = queue.shader.find(0x20c);
    const auto high = queue.shader.find(0x20d);
    if (low == queue.shader.end() || high == queue.shader.end()) return 0;
    return (static_cast<std::uint64_t>(low->second) << 8u) | (static_cast<std::uint64_t>(high->second & 0xffu) << 40u);
}

bool hadWork(std::uint64_t program) {
    auto& programs = indirectPrograms();
    std::lock_guard lock(programs.mutex);
    const auto found = programs.byAddress.find(program);
    return found != programs.byAddress.end() && found->second.prepared;
}

constexpr auto ReadyRetry = std::chrono::seconds(1);

bool mayBeReady(std::uint64_t program) {
    auto& programs = indirectPrograms();
    std::lock_guard lock(programs.mutex);
    const auto& entry = programs.byAddress[program];
    return !entry.neverReady && std::chrono::steady_clock::now() >= entry.retryAt;
}

void noteNotReady(std::uint64_t program, bool building) {
    auto& programs = indirectPrograms();
    std::lock_guard lock(programs.mutex);
    auto& entry = programs.byAddress[program];
    if (building) entry.retryAt = std::chrono::steady_clock::now() + ReadyRetry;
    else entry.neverReady = true;
}

void noteIndirectGroups(std::uint64_t program, bool empty) {
    static const bool profile = std::getenv("APS5_PROFILE_DRAW") != nullptr;
    auto& programs = indirectPrograms();
    std::lock_guard lock(programs.mutex);
    auto& entry = programs.byAddress[program];
    ++(empty ? entry.empty : entry.worked);
    entry.reported = false;
    if (!profile) return;
    const auto now = std::chrono::steady_clock::now();
    if (now - programs.lastReport < std::chrono::seconds(10)) return;
    programs.lastReport = now;
    for (auto& [address, counted] : programs.byAddress) {
        if (counted.reported) continue;
        counted.reported = true;
        AgcDriver::ProfilePrint_nid_no_patch("[indirect-program] 0x%llx (cumulative): %llu dispatches without groups, %llu with groups\n", static_cast<unsigned long long>(address), static_cast<unsigned long long>(counted.empty), static_cast<unsigned long long>(counted.worked));
    }
}

}

void NoteComputeProgramWork(std::uint64_t program) {
    auto& programs = indirectPrograms();
    std::lock_guard lock(programs.mutex);
    programs.byAddress[program].prepared = true;
}

void Driver::countIndirect(int path, double readMs) {
    static const bool profile = std::getenv("APS5_PROFILE_DRAW") != nullptr;
    if (!profile || path < 0 || path >= IndirectPaths) return;
    static AgcDriver::Mutex countsMutex;
    static std::uint64_t counts[IndirectPaths] = {};
    static double readWaitedMs = 0;
    static auto lastReport = std::chrono::steady_clock::now();
    std::lock_guard lock(countsMutex);
    ++counts[path];
    readWaitedMs += readMs;
    const auto now = std::chrono::steady_clock::now();
    if (now - lastReport < std::chrono::seconds(10)) return;
    lastReport = now;
    std::uint64_t cpu = 0;
    for (int i = 1; i < IndirectPaths; ++i) cpu += counts[i];
    AgcDriver::ProfilePrint_nid_no_patch("[indirect] (cumulative): gpu-side %llu, cpu-side %llu (thread dimensions %llu, fill kernel %llu, pending image results %llu, pending label or copied write %llu, not imported %llu, misaligned %llu, disabled %llu, device memory LDS %llu, no work yet %llu); CPU argument reads took %.1f s\n", static_cast<unsigned long long>(counts[IndirectGpu]), static_cast<unsigned long long>(cpu), static_cast<unsigned long long>(counts[IndirectThreadDimensions]), static_cast<unsigned long long>(counts[IndirectFillKernel]), static_cast<unsigned long long>(counts[IndirectPendingImage]), static_cast<unsigned long long>(counts[IndirectCopiedWrite]), static_cast<unsigned long long>(counts[IndirectNotImported]), static_cast<unsigned long long>(counts[IndirectMisaligned]), static_cast<unsigned long long>(counts[IndirectDisabled]), static_cast<unsigned long long>(counts[IndirectWorkgroupMemory]), static_cast<unsigned long long>(counts[IndirectNoWorkYet]), readWaitedMs / 1000);
}

int Driver::indirectArgumentsPath(const QueueState& queue, std::span<const std::uint32_t> packet, std::uint64_t arguments) {
    static const bool gpuIndirect = std::getenv("APS5_NO_GPU_INDIRECT") == nullptr;
    if (!gpuIndirect) return IndirectDisabled;
    static const bool gpuThreadDimensions = std::getenv("APS5_NO_GPU_THREAD_DIMENSIONS") == nullptr;
    if ((packet.back() & 0x20u) != 0 && !gpuThreadDimensions) return IndirectThreadDimensions;
    if (arguments % 4 != 0) return IndirectMisaligned;
    static const bool skipsEmpty = std::getenv("APS5_NO_EMPTY_DISPATCH_SKIP") == nullptr;
    if (!skipsEmpty) return IndirectGpu;
    if (!resolvingAhead()) {
        const auto& resolved = resolvedAhead();
        const auto found = resolved.find(currentPacketOffset());
        const bool countsRead = found != resolved.end() && found->second.indirectArguments == 0 && found->second.packet[0] == 0xc0031500u;
        if (countsRead || currentPacketOffset() < skippedEmptyIndirectEnd()) return IndirectNoWorkYet;
    }
    return hadWork(computeProgram(queue)) ? IndirectGpu : IndirectNoWorkYet;
}

Driver::IndirectSource& Driver::indirectSource() {
    static thread_local IndirectSource source;
    return source;
}

std::string Driver::describeIndirectSource() {
    const auto& source = indirectSource();
    if (source.arguments == 0) return {};
    const char* ahead = source.ahead == AheadArguments::Matched ? "adopted, its counts matched the re-read" : source.ahead == AheadArguments::Differed ? "dropped, its counts differed from the re-read" : "none";
    char text[256];
    std::snprintf(text, sizeof(text), "; DISPATCH_INDIRECT on queue 0x%x, arguments at 0x%llx, driver path %s, read-ahead %s", source.queue, static_cast<unsigned long long>(source.arguments), IndirectPathName(source.path), ahead);
    return text;
}

std::array<std::uint32_t, 5> Driver::readDispatchArguments(std::uint32_t queue, std::uint64_t arguments, std::uint32_t initiator) {
    recordQueuedLabelsBeforeRead(queue);
    if (!resolvingAhead() && Graphics::LeaseWritesMayBePending()) {
        GuestMemory::TagGpuLockSite(GuestMemory::GpuLockSite::Indirect);
        std::lock_guard gpuLock(GuestMemory::GpuMutex());
        Graphics::FinishLeaseWrites();
    }
    return Pm4::ReadDispatchArguments(arguments, initiator);
}

Driver::IndirectDispatchResult Driver::dispatchIndirect(QueueState& queue, std::span<const std::uint32_t> packet, const Submission& submission) {
    const auto arguments = Pm4::DispatchArgumentAddress(packet, queue);
    const auto initiator = packet.back();
    const std::array<std::uint32_t, 5> unresolved{0xc0031500u, 0, 0, 0, initiator};
    const int path = indirectArgumentsPath(queue, packet, arguments);
    struct Scope {
        IndirectSource& source;
        IndirectSource previous;
        ~Scope() { source = previous; }
    } scope{indirectSource(), indirectSource()};
    const auto program = computeProgram(queue);
    if (path == IndirectNoWorkYet && !resolvingAhead() && currentPacketOffset() >= skippedEmptyIndirectEnd() && !resolvedAhead().contains(currentPacketOffset()) && mayBeReady(program)) {
        scope.source = IndirectSource{arguments, IndirectGpu, submission.queue, AheadArguments::None};
        ReadyPipelineOnly readyOnly;
        try {
            dispatch(queue, unresolved, submission, arguments, &readyOnly);
        } catch (const std::exception&) {
            if (readyOnly.ready) throw;
            readyOnly.refused = true;
        }
        if (!readyOnly.refused) return IndirectDispatchResult::DispatchPath;
        noteNotReady(program, readyOnly.building);
    }
    scope.source = IndirectSource{arguments, path, submission.queue, AheadArguments::None};
    if (path != IndirectGpu) {
        if (DrawPipeline::Active() && DrawPipeline::Queue0().Overlaps(arguments, 12)) {
            const std::array<DrawPipeline::Range, 1> range{{{arguments, arguments + 12}}};
            DrawPipeline::Queue0().DrainWrites(range, DrawPipeline::DrainReason::Packet, 0x16, "indirect_arguments_read");
        }
        const auto readStart = std::chrono::steady_clock::now();
        const auto direct = readDispatchArguments(submission.queue, arguments, initiator);
        countIndirect(path, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - readStart).count());
        const bool empty = direct[1] == 0 || direct[2] == 0 || direct[3] == 0;
        if (!resolvingAhead()) {
            noteIndirectGroups(computeProgram(queue), empty);
            const auto offset = currentPacketOffset();
            auto& resolved = resolvedAhead();
            const auto found = resolved.find(offset);
            if (!empty && found == resolved.end() && offset < skippedEmptyIndirectEnd()) {
                clearResolvedAhead();
                ++groupCaptureStats().argumentMismatches;
                scope.source.ahead = AheadArguments::Differed;
            } else if (found != resolved.end() && found->second.indirectArguments == 0 && found->second.packet[0] == 0xc0031500u) {
                if (found->second.packet == direct) {
                    scope.source.ahead = AheadArguments::Matched;
                } else {
                    resolved.erase(found);
                    ++groupCaptureStats().argumentMismatches;
                    scope.source.ahead = AheadArguments::Differed;
                }
            }
            if (empty) {
                resolved.erase(offset);
                if (resolved.empty() && offset + packet.size() >= skippedEmptyIndirectEnd()) gateOpened() = true;
            }
        }
        if (empty) return IndirectDispatchResult::SkippedEmpty;
        dispatch(queue, direct, submission);
        return IndirectDispatchResult::DispatchPath;
    }

    dispatch(queue, unresolved, submission, arguments);
    return IndirectDispatchResult::DispatchPath;
}

}
