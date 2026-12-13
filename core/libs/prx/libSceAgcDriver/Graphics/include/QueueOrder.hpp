#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_GRAPHICS_INCLUDE_QUEUEORDER_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_GRAPHICS_INCLUDE_QUEUEORDER_HPP

#include <cstddef>
#include <cstdint>

namespace AgcDriver::Graphics {

class QueueOrder {
public:
    static constexpr std::size_t Slots = 10;
    static constexpr std::uint8_t NoSlot = 0xffu;

    static bool Enabled();
    static void EnableForTest(bool enabled);
    static std::uint8_t SlotOf(std::uint32_t queue);
    static void NoteWrite(std::uint64_t note, std::uint8_t writer);
    static void Release(std::uint32_t queue, std::uint64_t address, std::size_t bytes);
    static void Acquire(std::uint32_t queue, std::uint64_t address, std::size_t bytes);
    static bool Unordered(std::uint8_t reader, std::uint8_t writer, std::uint64_t note);
    static std::uint64_t Version(std::uint8_t reader);
    static void ResetForTest();
};

}

#endif
