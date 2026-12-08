#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_TOOLS_PRECOMPILE_TRANSLATIONFILES_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_TOOLS_PRECOMPILE_TRANSLATIONFILES_HPP

#include "Recompiler.hpp"
#include "prx/libSceAgcDriver/Precompile/include/Manifest.hpp"
#include "prx/libSceAgcDriver/Precompile/include/Store.hpp"
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace AgcDriver::Precompile {

enum class TranslationStatus : std::uint32_t { Translated, Refused, NoRegistrationResult, Failed };

struct TranslationStamps {
    std::uint64_t translatorVersion = 0;
    std::uint32_t formFlags = 0;
    std::uint32_t registrationWordLimit = 0;
    std::uint32_t vendorId = 0;
    std::uint32_t deviceId = 0;
    std::uint32_t driverVersion = 0;

    bool operator==(const TranslationStamps&) const = default;
};

struct TranslationEntry {
    EntryKey key;
    TranslationStatus status = TranslationStatus::Failed;
    ModuleIdentity module;
    std::uint32_t spirvWords = 0;
    std::uint32_t milliseconds = 0;
    std::string reason;

    bool operator==(const TranslationEntry&) const = default;
};

std::string_view TranslationStatusName(TranslationStatus status);
ModuleIdentity ResultIdentity(const ShaderRecompiler::RecompileResult& result);

std::vector<std::byte> Serialize(const TranslationStamps& stamps);
std::vector<std::byte> Serialize(const TranslationEntry& entry);
TranslationStamps ParseTranslationStamps(std::span<const std::byte> bytes);
TranslationEntry ParseTranslationEntry(std::span<const std::byte> bytes);
std::vector<std::byte> SerializeModule(const ShaderRecompiler::RecompileResult& result);
std::shared_ptr<ShaderRecompiler::RecompileResult> ParseModule(std::span<const std::byte> bytes);

class TranslationDirectory {
public:
    explicit TranslationDirectory(std::filesystem::path root);

    void Create() const;
    void RequireStamps(const TranslationStamps& stamps) const;
    [[nodiscard]] bool HasStamps() const;
    [[nodiscard]] TranslationStamps ReadStamps() const;
    [[nodiscard]] bool Holds(const EntryKey& key) const;
    void Write(const TranslationEntry& entry) const;
    void WriteModule(const ShaderRecompiler::RecompileResult& result) const;
    [[nodiscard]] TranslationEntry Read(const EntryKey& key) const;
    [[nodiscard]] std::vector<TranslationEntry> ReadAll() const;
    [[nodiscard]] std::shared_ptr<ShaderRecompiler::RecompileResult> ReadModule(
            const ModuleIdentity& identity) const;
    [[nodiscard]] std::filesystem::path EntryPath(const EntryKey& key) const;
    [[nodiscard]] std::filesystem::path ModulePath(const ModuleIdentity& identity) const;
    [[nodiscard]] std::filesystem::path InFlightDirectory() const;

private:
    std::filesystem::path root;
};

}

#endif
