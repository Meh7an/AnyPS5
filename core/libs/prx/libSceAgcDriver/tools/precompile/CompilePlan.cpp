#include "CompilePlan.hpp"
#include <algorithm>
#include <format>
#include <map>
#include <stdexcept>
#include <tuple>

namespace AgcDriver::Precompile {

namespace {

constexpr std::uint64_t MicrosecondsPerWord = 30;
constexpr std::uint64_t BaselinePeakBytes = 300ull << 20u;
constexpr std::uint64_t PeakBytesPerWord = 1500;

std::uint32_t RecordedMilliseconds(const Manifest& manifest, const TranslationEntry& entry) {
    const ManifestProgram* program = FindProgram(manifest, entry.key.codeHash);
    if (program == nullptr) {
        return 0;
    }
    const auto same = std::ranges::find(program->buildTimes, entry.spirvWords,
                                        &BuildTime::spirvWords);
    return same != program->buildTimes.end() ? same->milliseconds
                                             : LongestBuildMilliseconds(*program);
}

void AddEntry(CompileJob& job, const ManifestEntry& entry, const TranslationEntry& translated,
              std::uint32_t recorded) {
    job.module = translated.module;
    job.tier = std::min(job.tier, entry.tier);
    job.spirvWords = translated.spirvWords;
    if (recorded != 0) {
        job.expectedMilliseconds = std::max<std::uint64_t>(
                job.timeRecorded ? job.expectedMilliseconds : 0, recorded);
        job.timeRecorded = true;
    }
}

}

std::uint64_t EstimatedMilliseconds(std::uint32_t spirvWords) {
    return std::uint64_t{spirvWords} * MicrosecondsPerWord / 1000u;
}

std::uint64_t EstimatedPeakBytes(std::uint32_t spirvWords) {
    return BaselinePeakBytes + std::uint64_t{spirvWords} * PeakBytesPerWord;
}

std::vector<CompileJob> PlanJobs(const Manifest& manifest,
                                 std::span<const TranslationEntry> translated,
                                 const std::set<std::uint64_t>& programs) {
    std::map<EntryKey, const TranslationEntry*> entries;
    for (const TranslationEntry& entry : translated) {
        entries.emplace(entry.key, &entry);
    }
    std::map<ModuleIdentity, CompileJob> modules;
    std::size_t missing = 0;
    for (const ManifestEntry& entry : manifest.entries) {
        if (!programs.empty() && !programs.contains(entry.key.codeHash)) {
            continue;
        }
        const auto found = entries.find(entry.key);
        if (found == entries.end()) {
            ++missing;
            continue;
        }
        const TranslationEntry& result = *found->second;
        if (result.status == TranslationStatus::Translated) {
            AddEntry(modules[result.module], entry, result,
                     RecordedMilliseconds(manifest, result));
        }
    }
    if (missing != 0) {
        throw std::runtime_error(std::format(
                "{} manifest entries have no translation; run translate first", missing));
    }
    std::vector<CompileJob> jobs;
    jobs.reserve(modules.size());
    for (auto& [module, job] : modules) {
        if (!job.timeRecorded) {
            job.expectedMilliseconds = EstimatedMilliseconds(job.spirvWords);
        }
        job.estimatedPeakBytes = EstimatedPeakBytes(job.spirvWords);
        jobs.push_back(job);
    }
    std::ranges::stable_sort(jobs, [](const CompileJob& left, const CompileJob& right) {
        return std::tie(left.tier, right.expectedMilliseconds, right.spirvWords)
               < std::tie(right.tier, left.expectedMilliseconds, left.spirvWords);
    });
    return jobs;
}

}
