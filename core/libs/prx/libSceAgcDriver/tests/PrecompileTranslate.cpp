#include "prx/libSceAgcDriver/Execution/include/VulkanDevice.hpp"
#include "prx/libSceAgcDriver/tests/PrecompileShaderFixture.hpp"
#include "prx/libSceAgcDriver/tests/PrecompileTestSupport.hpp"
#include "prx/libSceAgcDriver/tools/precompile/ChildProcess.hpp"
#include "prx/libSceAgcDriver/tools/precompile/TranslationFiles.hpp"
#include "prx/libSceAgcDriver/tools/precompile/Translator.hpp"
#include <cstddef>
#include <cstdint>
#include <exception>
#include <format>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace AgcDriver::Precompile::Testing {

namespace {

constexpr std::uint64_t CodeAddress = 0x1000000000ull;
constexpr std::uint64_t HeaderAddress = 0x2000000000ull;
constexpr std::uint64_t MovedCodeAddress = 0x3000012300ull;
constexpr std::uint64_t MovedHeaderAddress = 0x4000045600ull;

std::vector<Translation> TranslateFixture(const ShaderRecord& record, const VulkanDevice& device) {
    std::vector<Translation> translations =
            TranslateProgram(record, FixtureKeys(record), device);
    require(translations.size() == 3, "a form was lost");
    for (const Translation& translation : translations) {
        require(translation.entry.status == TranslationStatus::Translated,
                std::format("{} was not translated: {} {}",
                            EntryKeyName(translation.entry.key),
                            TranslationStatusName(translation.entry.status),
                            translation.entry.reason));
        require(translation.result != nullptr && translation.entry.spirvWords != 0,
                "a translated form has no module");
    }
    return translations;
}

std::string Identities(std::span<const Translation> translations) {
    std::string text;
    for (const Translation& translation : translations) {
        text += std::format("{:016x}:{:016x}\n", translation.entry.module.low,
                            translation.entry.module.high);
    }
    return text;
}

void PrintIdentities(const std::filesystem::path& file) {
    const VulkanDevice device(VulkanDevice::CompileOnly{});
    std::ofstream(file, std::ios::binary)
            << Identities(TranslateFixture(Fixture(CodeAddress, HeaderAddress), device));
}

std::string IdentitiesFromAnotherProcess(const std::filesystem::path& directory) {
    const std::filesystem::path file = directory / "identities.txt";
    const std::vector<std::string> arguments{"identities", Utf8Path(file)};
    require(RunProcess(ExecutablePath(), arguments) == 0, "the second process failed");
    const std::vector<std::byte> bytes = ReadFileBytes(file);
    return std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size());
}

void TestStableIdentities(const VulkanDevice& device, const std::filesystem::path& directory) {
    const auto first = TranslateFixture(Fixture(CodeAddress, HeaderAddress), device);
    require(first[0].entry.module != first[1].entry.module,
            "the partial form has the plain module");
    const auto moved = TranslateFixture(Fixture(MovedCodeAddress, MovedHeaderAddress), device);
    require(Identities(first) == Identities(moved),
            "the module depends on where the title loaded the program");
    require(Identities(first) == IdentitiesFromAnotherProcess(directory),
            "another process translates to another module");
    std::cout << "fixture identities:\n" << Identities(first);
}

void TestRefusals(const VulkanDevice& device) {
    ShaderRecord broken = Fixture(CodeAddress, HeaderAddress);
    broken.header.resize(sizeof(Shader));
    const auto translations = TranslateProgram(broken, FixtureKeys(broken), device);
    for (const Translation& translation : translations) {
        require(translation.entry.status == TranslationStatus::Failed
                        && translation.result == nullptr && !translation.entry.reason.empty(),
                "a record with a truncated header was not reported as failed");
    }
}

void TestFiles(const VulkanDevice& device, const std::filesystem::path& root) {
    const auto translations = TranslateFixture(Fixture(CodeAddress, HeaderAddress), device);
    const TranslationDirectory directory(root);
    directory.Create();
    const TranslationStamps stamps{1, 7, 8000000, 0x10de, 0x1e07, 3};
    directory.RequireStamps(stamps);
    directory.RequireStamps(stamps);
    TranslationStamps other = stamps;
    other.driverVersion = 4;
    require(rejects([&] { directory.RequireStamps(other); }), "other stamps were accepted");
    for (const Translation& translation : translations) {
        require(!directory.Holds(translation.entry.key), "an entry exists before it was written");
        directory.WriteModule(*translation.result);
        directory.WriteModule(*translation.result);
        directory.Write(translation.entry);
        require(directory.Read(translation.entry.key) == translation.entry,
                "an entry does not read back");
        const auto module = directory.ReadModule(translation.entry.module);
        require(ResultIdentity(*module) == translation.entry.module
                        && module->spirv.size() == translation.entry.spirvWords,
                "a module does not read back");
    }
    require(directory.ReadAll().size() == translations.size(), "an entry is missing");
    requireDamageRejected(Serialize(translations.front().entry),
                          [](std::span<const std::byte> bytes) {
                              static_cast<void>(ParseTranslationEntry(bytes));
                          });
    requireNoTemporaryFiles(root);
}

void Run() {
    const TemporaryDirectory temporary("precompile-translate");
    const VulkanDevice device(VulkanDevice::CompileOnly{});
    TestStableIdentities(device, temporary.path);
    TestRefusals(device);
    TestFiles(device, temporary.path / "translation");
}

}

}

int main(int argc, char** argv) {
    namespace Testing = AgcDriver::Precompile::Testing;
    try {
        if (argc == 3 && std::string_view(argv[1]) == "identities") {
            Testing::PrintIdentities(argv[2]);
            return 0;
        }
        Testing::Run();
        std::cout << "precompile translate tests passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAILED: " << error.what() << '\n';
        return 1;
    }
}
