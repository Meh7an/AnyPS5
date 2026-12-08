#include "Translator.hpp"
#include "Optimization/ResourceProgram.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Shaders/ShaderRegistry.hpp"
#include "prx/libSceAgcDriver/Execution/include/VulkanDevice.hpp"
#include <chrono>
#include <exception>
#include <string>
#include <string_view>

namespace AgcDriver::Precompile {

namespace {

constexpr std::uint32_t AllThreads = ~0u;

std::string FirstLine(std::string_view text) {
    return std::string(text.substr(0, text.find('\n')));
}

ShaderRecompiler::RecompileRequest RequestFor(const ShaderRecompiler::RecompileRequest& planned,
                                              const EntryKey& key, const VulkanDevice& device) {
    ShaderRecompiler::RecompileRequest request = planned;
    if (key.form == ProgramForm::Plain) {
        return request;
    }
    auto& compute = request.context.compute.value();
    if (key.form == ProgramForm::PartialGroups) {
        compute.partialThreads = {1, 1, 1};
        return request;
    }
    compute.partialThreads = {AllThreads, AllThreads, AllThreads};
    request.layout.pushConstantSizeBytes = 0;
    request.context.waveSize = key.waveSize;
    request.target = device.ComputeTarget(key.waveSize);
    return request;
}

std::shared_ptr<const ShaderRecompiler::RecompileResult> RegistrationModule(
        const ShaderRecompiler::RecompileRequest& request,
        ShaderRecompiler::ShaderPreparationContext& context) {
    for (bool retried = false;; retried = true) {
        try {
            const auto handle = ShaderRecompiler::PrepareShader(request, &context);
            auto result = ShaderRecompiler::RegistrationResult(request, *handle);
            ShaderRecompiler::ReleaseUndrawnResourcePlan(*handle);
            return result;
        } catch (const ShaderRecompiler::NanSpeculationRetry&) {
            if (retried) {
                throw;
            }
        }
    }
}

void Translate(Translation& translation, const ShaderRecompiler::RecompileRequest& request,
               ShaderRecompiler::ShaderPreparationContext& context) {
    TranslationEntry& entry = translation.entry;
    translation.result = RegistrationModule(request, context);
    if (translation.result == nullptr) {
        entry.status = TranslationStatus::NoRegistrationResult;
        return;
    }
    entry.status = TranslationStatus::Translated;
    entry.module = ResultIdentity(*translation.result);
    entry.spirvWords = static_cast<std::uint32_t>(translation.result->spirv.size());
}

std::shared_ptr<ShaderRecompiler::RecompileRequest> Plan(const ShaderRecord& record,
                                                         const VulkanDevice& device) {
    auto snapshot = std::make_shared<DriverDetail::ShaderSnapshot>(
            record.codeAddress, record.headerAddress, record.type,
            DriverDetail::SharedCode(record.code), record.header);
    return DriverDetail::PlanRegisteredCompute(std::move(snapshot), device);
}

std::vector<Translation> Unplanned(std::vector<Translation> translations,
                                   TranslationStatus status, const std::string& reason) {
    for (Translation& translation : translations) {
        translation.entry.status = status;
        translation.entry.reason = reason;
    }
    return translations;
}

}

std::vector<Translation> TranslateProgram(const ShaderRecord& record,
                                          std::span<const EntryKey> keys,
                                          const VulkanDevice& device) {
    std::vector<Translation> translations;
    translations.reserve(keys.size());
    for (const EntryKey& key : keys) {
        translations.push_back({{key, TranslationStatus::Failed, {}, 0, 0, {}}, nullptr});
    }
    std::shared_ptr<ShaderRecompiler::RecompileRequest> planned;
    try {
        planned = Plan(record, device);
    } catch (const std::exception& error) {
        return Unplanned(std::move(translations), TranslationStatus::Failed,
                         FirstLine(error.what()));
    }
    if (planned == nullptr) {
        return Unplanned(std::move(translations), TranslationStatus::Refused,
                         "the registration planner refused the program");
    }
    ShaderRecompiler::ShaderPreparationContext registration;
    for (Translation& translation : translations) {
        const auto started = std::chrono::steady_clock::now();
        try {
            const auto request = RequestFor(*planned, translation.entry.key, device);
            if (translation.entry.key.form == ProgramForm::IndirectThreads) {
                ShaderRecompiler::ShaderPreparationContext atUse;
                Translate(translation, request, atUse);
            } else {
                Translate(translation, request, registration);
            }
        } catch (const std::exception& error) {
            translation.entry.status = TranslationStatus::Failed;
            translation.entry.reason = FirstLine(error.what());
        }
        translation.entry.milliseconds = static_cast<std::uint32_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - started)
                        .count());
    }
    return translations;
}

}
