#include "prx/libSceAgcDriver/Graphics/include/QueueOrder.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Driver.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Execution/include/VulkanDevice.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Recorder.hpp"
#include "VulkanTestDevice.hpp"
#include <array>
#include <cstdint>
#include <iostream>
#include <mutex>
#include <span>

namespace AgcDriver::DriverDetail {

struct DriverTestAccess {
    static ShaderMemory::PendingWrite QueryPendingWrite(std::uint64_t address, std::size_t bytes) { return Driver::queryPendingWrite(address, bytes, {}); }
};

}

namespace {

using AgcDriver::Graphics::QueueOrder;
using AgcDriver::Graphics::Recorder;
using AgcDriver::Graphics::Require;
using Policy = AgcDriver::ShaderMemory::PendingWrite;

constexpr std::uint32_t Main = 0;
constexpr std::uint32_t First = 0x20;
constexpr std::uint32_t Second = 0x28;
constexpr std::uint32_t Third = 0x30;
constexpr std::uint64_t Label = 0x10000;
constexpr std::uint64_t OtherLabel = 0x10100;

void Labels() {
    const auto first = QueueOrder::SlotOf(First);
    const auto second = QueueOrder::SlotOf(Second);
    const auto third = QueueOrder::SlotOf(Third);
    const auto main = QueueOrder::SlotOf(Main);
    Require(first != second && second != third && first != main, "two queues share an ordering slot");
    Require(QueueOrder::SlotOf(0x1000) == QueueOrder::NoSlot && QueueOrder::SlotOf(0xffffffffu) == QueueOrder::NoSlot, "an unknown queue has an ordering slot");

    QueueOrder::ResetForTest();
    QueueOrder::NoteWrite(1, first);
    Require(QueueOrder::Unordered(second, first, 1), "a write no label follows is ordered before another queue");
    Require(!QueueOrder::Unordered(first, first, 1), "a queue's own write is unordered to it");
    Require(!QueueOrder::Unordered(QueueOrder::NoSlot, first, 1) && !QueueOrder::Unordered(second, QueueOrder::NoSlot, 1), "a write or a reader without a queue is unordered");
    Require(!QueueOrder::Unordered(second, main, 1), "a write of queue 0 is unordered to another queue");

    QueueOrder::Release(First, Label, 4);
    Require(QueueOrder::Unordered(second, first, 1), "a label orders a queue that has not waited for it");
    const auto before = QueueOrder::Version(second);
    QueueOrder::Acquire(Second, Label, 4);
    Require(!QueueOrder::Unordered(second, first, 1), "a write before a label is unordered after the wait");
    Require(QueueOrder::Version(second) != before, "a wait that orders a write leaves the version");
    Require(QueueOrder::Unordered(third, first, 1), "a wait orders another queue");

    const auto known = QueueOrder::Version(second);
    QueueOrder::NoteWrite(2, first);
    Require(QueueOrder::Version(second) == known, "another queue's write changes the version");
    Require(QueueOrder::Unordered(second, first, 2), "a write after the label is ordered");
    QueueOrder::NoteWrite(3, second);
    Require(QueueOrder::Version(second) != known, "a queue's own write leaves the version");

    QueueOrder::Release(Second, OtherLabel, 8);
    QueueOrder::Acquire(Third, OtherLabel + 4, 4);
    Require(!QueueOrder::Unordered(third, first, 1), "an order through two labels is lost");
    Require(!QueueOrder::Unordered(third, second, 3), "a write before the second label is unordered");
    Require(QueueOrder::Unordered(third, first, 2), "a write neither label follows is ordered");

    QueueOrder::NoteWrite(4, first);
    QueueOrder::Release(First, Label, 4);
    QueueOrder::Release(Second, Label, 4);
    QueueOrder::Acquire(Main, Label, 4);
    Require(!QueueOrder::Unordered(main, first, 4), "a later label at the same address drops the first one's order");

    QueueOrder::NoteWrite(5, first);
    QueueOrder::Release(First, Label, 4096);
    QueueOrder::Acquire(Third, Label, 4);
    Require(!QueueOrder::Unordered(third, first, 5), "a wait for an unknown label leaves a write unordered");
}

void PendingWrites(Recorder& recorder, std::span<std::uint32_t> words) {
    const auto base = reinterpret_cast<std::uint64_t>(words.data());
    constexpr std::size_t Bytes = 256;
    const auto second = QueueOrder::SlotOf(Second);
    const std::array firstRange{std::pair{base, base + Bytes}};
    QueueOrder::ResetForTest();
    {
        const Recorder::QueueWrites written(recorder, First);
        recorder.NotePendingWrites(firstRange);
    }
    Require(recorder.PendingWritesUnordered(base, 4, second), "a pending write of another queue is ordered without a label");
    Require(!recorder.PendingWritesUnordered(base, 4, QueueOrder::SlotOf(First)), "a queue's own pending write is unordered to it");
    const std::array plainRange{std::pair{base + Bytes, base + 2 * Bytes}};
    recorder.NotePendingWrites(plainRange);
    Require(!recorder.PendingWritesUnordered(base + Bytes, 4, second), "a pending write outside a dispatch is unordered");
    Require(!recorder.PendingWritesUnordered(base + Bytes - 4, 8, second), "a range over an ordered and an unordered write is unordered");
    Require(recorder.PendingWritesUnordered(base + Bytes - 4, 4, second), "an ordered write next to the range orders it");
    QueueOrder::Release(First, Label, 4);
    QueueOrder::Acquire(Second, Label, 4);
    Require(!recorder.PendingWritesUnordered(base, 4, second), "a pending write before a label is unordered after the wait");
}

void Policies(Recorder& recorder, std::span<std::uint32_t> words) {
    const auto base = reinterpret_cast<std::uint64_t>(words.data());
    const std::array range{std::pair{base, base + 4096}};
    {
        std::lock_guard gpu(AgcDriver::GuestMemory::GpuMutex());
        const Recorder::QueueWrites written(recorder, First);
        recorder.NotePendingWrites(range);
    }
    const auto query = [&](std::uint32_t queue) {
        AgcDriver::GuestMemory::SetCurrentPacket(0x15, queue);
        return AgcDriver::DriverDetail::DriverTestAccess::QueryPendingWrite(base + 64, 4);
    };
    Require(query(Second) == Policy::Raw, "a capture waits for another queue's write that no label ordered");
    Require(query(First) == Policy::Sync, "a capture does not wait for its own queue's write");
    QueueOrder::Release(First, Label + 64, 4);
    QueueOrder::Acquire(Second, Label + 64, 4);
    Require(query(Second) == Policy::Sync, "a capture does not wait for a write a label ordered before it");
    Require(query(Third) == Policy::Raw, "a wait of one queue orders another queue's capture");
    QueueOrder::EnableForTest(false);
    Require(query(Third) == Policy::Sync, "a capture skips the wait with the ordering turned off");
    QueueOrder::EnableForTest(true);
}

}

int main() {
    try {
        QueueOrder::EnableForTest(true);
        Labels();
        const auto device = OpenVulkanTestDevice();
        if (!device) return VulkanTestSkipped;
        alignas(4096) static std::array<std::uint32_t, 4096> words{};
        AgcDriver::Graphics::Recorder* recorder = nullptr;
        {
            std::lock_guard gpu(AgcDriver::GuestMemory::GpuMutex());
            recorder = Recorder::Active();
            Require(recorder != nullptr, "the device has no recorder");
            PendingWrites(*recorder, std::span(words).first(1024));
        }
        Policies(*recorder, std::span(words).subspan(2048));
        {
            std::lock_guard gpu(AgcDriver::GuestMemory::GpuMutex());
            device->WaitIdle();
        }
        std::cout << "queue order tests passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
