#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_TESTS_PRECOMPILESHADERFIXTURE_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_TESTS_PRECOMPILESHADERFIXTURE_HPP

#include "SceShaders.hpp"
#include "prx/libSceAgcDriver/Precompile/include/Inventory.hpp"
#include "prx/libSceAgcDriver/Precompile/include/Manifest.hpp"
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace AgcDriver::Precompile::Testing {

constexpr std::array<std::uint32_t, 4> FixtureCode{0x7e000281u, 0xe0700000u, 0x80000000u,
                                                   0xbf810000u};

struct FixtureHeader {
    Shader shader{};
    std::array<ShaderRegister, 7> registers{};
    ShaderSpecialRegs specials{};
};

template<typename TValue>
TValue* GuestPointer(std::uint64_t address) {
    return reinterpret_cast<TValue*>(static_cast<std::uintptr_t>(address));
}

inline ShaderRecord Fixture(std::uint64_t codeAddress, std::uint64_t headerAddress) {
    FixtureHeader header;
    header.shader.file_header = 0x34333231u;
    header.shader.version = 0x18;
    header.shader.header_size = sizeof(FixtureHeader);
    header.shader.shader_size = sizeof(FixtureCode);
    header.shader.code = GuestPointer<void>(codeAddress);
    header.shader.sh_registers =
            GuestPointer<ShaderRegister>(headerAddress + offsetof(FixtureHeader, registers));
    header.shader.num_sh_registers = static_cast<std::uint8_t>(header.registers.size());
    header.shader.specials =
            GuestPointer<ShaderSpecialRegs>(headerAddress + offsetof(FixtureHeader, specials));
    header.specials.dispatch_modifier = 0x8000u;
    header.registers = {{{0x20c, static_cast<std::uint32_t>(codeAddress >> 8u)},
                         {0x20d, static_cast<std::uint32_t>(codeAddress >> 40u)},
                         {0x207, 64},
                         {0x208, 1},
                         {0x209, 1},
                         {0x212, 0},
                         {0x213, 4u << 1u}}};
    ShaderRecord record;
    record.code.assign(FixtureCode.begin(), FixtureCode.end());
    record.codeHash = CodeHash(record.code);
    record.codeAddress = codeAddress;
    record.headerAddress = headerAddress;
    record.header.resize(sizeof(FixtureHeader));
    std::memcpy(record.header.data(), &header, sizeof(FixtureHeader));
    return record;
}

inline std::vector<EntryKey> FixtureKeys(const ShaderRecord& record) {
    return {{record.codeHash, ProgramForm::Plain, 0},
            {record.codeHash, ProgramForm::PartialGroups, 0},
            {record.codeHash, ProgramForm::IndirectThreads, 32}};
}

}

#endif
