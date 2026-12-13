#include "VulkanTestDevice.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver.hpp"
#include "prx/libSceAgcDriver/Submit/include/Acb.hpp"
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <initializer_list>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

void Require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

alignas(256) std::array<std::uint32_t, 8> CounterCode{0xf4080200u, 0xfa000000u, 0xbf8cc07fu, 0x7e0002ffu, 0u, 0xe0c80000u, 0x80020000u, 0xbf810000u};


alignas(256) std::array<std::uint32_t, 4> Counter{};
alignas(256) std::array<std::uint32_t, 4> CounterDescriptor{};
alignas(256) volatile std::uint32_t Done = 0;

std::uint32_t Low(const volatile void* pointer) {
    return static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(pointer));
}

std::uint32_t High(const volatile void* pointer) {
    return static_cast<std::uint32_t>(static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(pointer)) >> 32u);
}

std::array<std::uint32_t, 4> Descriptor(const void* pointer, std::uint32_t bytes) {
    return {Low(pointer), High(pointer) & 0xffffu, bytes, 0x31016facu};
}

void SetShaderRegister(std::vector<std::uint32_t>& words, std::uint32_t offset, std::uint32_t value) {
    words.insert(words.end(), {0xc0017600u, offset, value});
}

void Program(std::vector<std::uint32_t>& words, const void* code, std::initializer_list<std::uint32_t> userData) {
    const auto address = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(code));
    SetShaderRegister(words, 0x20c, static_cast<std::uint32_t>(address >> 8u));
    SetShaderRegister(words, 0x20d, static_cast<std::uint32_t>(address >> 40u) & 0xffu);
    for (const std::uint32_t offset : {0x207u, 0x208u, 0x209u}) SetShaderRegister(words, offset, 1);
    SetShaderRegister(words, 0x212, 0);
    SetShaderRegister(words, 0x213, static_cast<std::uint32_t>(userData.size()) << 1u);
    std::uint32_t offset = 0x240;
    for (const auto value : userData) SetShaderRegister(words, offset++, value);
}


void Submit(std::vector<std::uint32_t>& words) {
    Done = 0;
    words.insert(words.end(), {0xc0033700u, 0x00100200u, Low(&Done), High(&Done), 1u});
    Packet packet{words.data(), static_cast<std::uint32_t>(words.size()), 0, {}};
    Require(sceAgcDriverSubmitAcb(0x20, &packet) == 0, "compute submit failed");
    AgcDriverWaitIdle_nid_postfix();
    Require(Done == 1, "the submission did not finish");
}

}

int main(int argc, char** argv) {
    try {
        auto device = OpenVulkanTestDevice();
        if (!device) return VulkanTestSkipped;
        device.reset();
        const bool collecting = argc > 1 && std::string(argv[1]) == "--collect";
        Require(collecting == (std::getenv("APS5_COLLECT_PIPELINES") != nullptr), "--collect needs APS5_COLLECT_PIPELINES, and only it");
        const auto added = static_cast<std::uint32_t>(std::chrono::system_clock::now().time_since_epoch().count() / 1000 % 100000000) + 1u;
        CounterCode[4] = added;
        CounterDescriptor = Descriptor(Counter.data(), sizeof(Counter));
        for (std::uint32_t round = 1; round <= 3; ++round) {
            std::vector<std::uint32_t> words;
            Program(words, CounterCode.data(), {Low(CounterDescriptor.data()), High(CounterDescriptor.data())});
            words.insert(words.end(), {0xc0031500u, 2, 3, 1, 0x8041u});
            Submit(words);
            const auto expected = collecting ? 0u : round * 6u * added;
            Require(Counter[0] == expected, "round " + std::to_string(round) + " left " + std::to_string(Counter[0]) + ", expected " + std::to_string(expected));
        }
        std::cout << "collected pipelines test passed\n";
        AgcDriverShutdown_nid_postfix();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        try {
            AgcDriverShutdown_nid_postfix();
        } catch (const std::exception& shutdownError) {
            std::cerr << shutdownError.what() << '\n';
        }
        return 1;
    }
}
