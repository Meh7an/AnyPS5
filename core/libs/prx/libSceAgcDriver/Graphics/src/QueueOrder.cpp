#include "prx/libSceAgcDriver/Graphics/include/QueueOrder.hpp"
#include "prx/libSceAgcDriver/Execution/include/Mutex.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <map>
#include <mutex>

namespace AgcDriver::Graphics {

namespace {

constexpr std::uint32_t FirstSideQueue = 0x20u;
constexpr std::uint32_t QueuesPerPipe = 8u;
constexpr std::size_t LongestLabel = 64u;
constexpr std::size_t KnownLabels = 1u << 16u;

using Clock = std::array<std::uint64_t, QueueOrder::Slots>;

struct OrderState {
    Mutex mutex;
    std::array<std::array<std::atomic<std::uint64_t>, QueueOrder::Slots>, QueueOrder::Slots> seen{};
    std::array<std::atomic<std::uint64_t>, QueueOrder::Slots> versions{};
    std::array<std::atomic<std::uint64_t>, QueueOrder::Slots> ownWrites{};
    std::atomic<std::uint64_t> orderedWrites{0};
    std::atomic<std::uint64_t> lastNote{0};
    std::map<std::uint64_t, Clock> labels;
};

OrderState& Order() {
    static auto* state = new OrderState;
    return *state;
}

std::atomic<bool>& EnabledFlag() {
    static std::atomic<bool> enabled{std::getenv("APS5_UNORDERED_READS") != nullptr};
    return enabled;
}

void Raise(OrderState& order, std::uint8_t reader, std::size_t writer, std::uint64_t note) {
    auto& seen = order.seen[reader][writer];
    if (note <= seen.load(std::memory_order_relaxed)) return;
    seen.store(note, std::memory_order_release);
    order.versions[reader].fetch_add(1, std::memory_order_release);
}

}

bool QueueOrder::Enabled() {
    return EnabledFlag().load(std::memory_order_relaxed);
}

void QueueOrder::EnableForTest(bool enabled) {
    EnabledFlag().store(enabled, std::memory_order_relaxed);
}

std::uint8_t QueueOrder::SlotOf(std::uint32_t queue) {
    if (queue == 0) return 0;
    if (queue < FirstSideQueue) return NoSlot;
    const auto slot = (queue - FirstSideQueue) / QueuesPerPipe + 1u;
    return slot < Slots ? static_cast<std::uint8_t>(slot) : NoSlot;
}

void QueueOrder::NoteWrite(std::uint64_t note, std::uint8_t writer) {
    auto& order = Order();
    if (writer < Slots) order.ownWrites[writer].fetch_add(1, std::memory_order_release);
    else order.orderedWrites.fetch_add(1, std::memory_order_release);
    order.lastNote.store(note, std::memory_order_release);
}

void QueueOrder::Release(std::uint32_t queue, std::uint64_t address, std::size_t bytes) {
    if (!Enabled() || bytes == 0) return;
    auto& order = Order();
    const auto first = address & ~std::uint64_t{3};
    const auto end = address + bytes;
    const auto slot = SlotOf(queue);
    std::lock_guard lock(order.mutex);
    if (slot == NoSlot || bytes > LongestLabel) {
        order.labels.erase(order.labels.lower_bound(first), order.labels.lower_bound(end));
        return;
    }
    if (order.labels.size() >= KnownLabels) order.labels.clear();
    Clock clock{};
    for (std::size_t writer = 0; writer < Slots; ++writer) clock[writer] = order.seen[slot][writer].load(std::memory_order_acquire);
    clock[slot] = order.lastNote.load(std::memory_order_acquire);
    for (auto word = first; word < end; word += 4) {
        auto& known = order.labels[word];
        for (std::size_t writer = 0; writer < Slots; ++writer) known[writer] = std::max(known[writer], clock[writer]);
    }
}

void QueueOrder::Acquire(std::uint32_t queue, std::uint64_t address, std::size_t bytes) {
    if (!Enabled()) return;
    const auto slot = SlotOf(queue);
    if (slot == NoSlot) return;
    auto& order = Order();
    std::lock_guard lock(order.mutex);
    const auto end = address + std::max<std::size_t>(bytes, 1);
    for (auto word = address & ~std::uint64_t{3}; word < end; word += 4) {
        const auto found = order.labels.find(word);
        const auto newest = order.lastNote.load(std::memory_order_acquire);
        for (std::size_t writer = 0; writer < Slots; ++writer) Raise(order, slot, writer, found == order.labels.end() ? newest : found->second[writer]);
    }
}

bool QueueOrder::Unordered(std::uint8_t reader, std::uint8_t writer, std::uint64_t note) {
    if (reader >= Slots || writer >= Slots || writer == 0 || writer == reader) return false;
    return note > Order().seen[reader][writer].load(std::memory_order_acquire);
}

std::uint64_t QueueOrder::Version(std::uint8_t reader) {
    auto& order = Order();
    auto version = order.versions[reader].load(std::memory_order_acquire) + order.orderedWrites.load(std::memory_order_acquire);
    version += order.ownWrites[0].load(std::memory_order_acquire);
    if (reader != 0) version += order.ownWrites[reader].load(std::memory_order_acquire);
    return version;
}

void QueueOrder::ResetForTest() {
    auto& order = Order();
    std::lock_guard lock(order.mutex);
    order.labels.clear();
    for (std::size_t reader = 0; reader < Slots; ++reader) {
        for (auto& seen : order.seen[reader]) seen.store(0, std::memory_order_release);
        order.versions[reader].fetch_add(1, std::memory_order_release);
    }
}

}
