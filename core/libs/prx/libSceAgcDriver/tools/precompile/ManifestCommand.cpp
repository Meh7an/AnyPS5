#include "Commands.hpp"
#include "ManifestBuilder.hpp"
#include "prx/libSceAgcDriver/Precompile/include/Manifest.hpp"
#include <algorithm>
#include <array>
#include <format>
#include <iostream>
#include <set>
#include <string>
#include <vector>

namespace AgcDriver::Precompile {

namespace {

constexpr std::string_view Usage =
        "usage: manifest build <file> --inventory <directory>... [--log <file>...]\n"
        "       manifest list|stats <file>";
constexpr std::array<std::string_view, 3> TierNames{"dispatched", "built", "unseen"};

struct BuildArguments {
    std::filesystem::path output;
    std::vector<std::filesystem::path> inventories;
    std::vector<std::filesystem::path> logs;
};

BuildArguments ParseBuildArguments(std::span<const std::string_view> arguments) {
    if (arguments.empty() || arguments.front().starts_with("--")) {
        throw UsageError(std::string(Usage));
    }
    BuildArguments parsed{PathFromUtf8(arguments.front()), {}, {}};
    std::vector<std::filesystem::path>* target = nullptr;
    for (const std::string_view argument : arguments.subspan(1)) {
        if (argument == "--inventory") {
            target = &parsed.inventories;
        } else if (argument == "--log") {
            target = &parsed.logs;
        } else if (target == nullptr || argument.starts_with("--")) {
            throw UsageError(std::string(Usage));
        } else {
            target->push_back(PathFromUtf8(argument));
        }
    }
    if (parsed.inventories.empty()) {
        throw UsageError(std::string(Usage));
    }
    return parsed;
}

struct TierTotals {
    std::set<std::uint64_t> programs;
    std::size_t entries = 0;
};

void WriteStats(std::ostream& output, const Manifest& manifest) {
    std::array<TierTotals, TierNames.size()> tiers{};
    std::array<std::size_t, 3> forms{};
    for (const ManifestEntry& entry : manifest.entries) {
        TierTotals& tier = tiers[static_cast<std::size_t>(entry.tier)];
        tier.programs.insert(entry.key.codeHash);
        ++tier.entries;
        ++forms[static_cast<std::size_t>(entry.key.form)];
    }
    std::size_t timed = 0;
    std::size_t dispatched = 0;
    std::uint32_t longest = 0;
    for (const ManifestProgram& program : manifest.programs) {
        timed += program.buildTimes.empty() ? 0 : 1;
        dispatched += program.dispatchedLogs == 0 ? 0 : 1;
        longest = std::max(longest, LongestBuildMilliseconds(program));
    }
    output << std::format("Manifest: {} entries for {} compute programs\n",
                          manifest.entries.size(), manifest.programs.size());
    output << std::format("  plain: {}, partial: {}, indirect threads: {}\n", forms[0], forms[1],
                          forms[2]);
    output << "Tiers:\n";
    for (std::size_t tier = 0; tier < tiers.size(); ++tier) {
        output << std::format("  {} {}: {} programs, {} entries\n", tier, TierNames[tier],
                              tiers[tier].programs.size(), tiers[tier].entries);
    }
    output << std::format("Logs read: {}\n", manifest.logCount);
    output << std::format("Programs a log shows dispatched: {}\n", dispatched);
    output << std::format("Programs with a build time: {}, the longest {:.1f} s\n", timed,
                          static_cast<double>(longest) / 1000.0);
}

void WriteList(std::ostream& output, const Manifest& manifest) {
    for (const ManifestEntry& entry : manifest.entries) {
        const ManifestProgram& program = *FindProgram(manifest, entry.key.codeHash);
        output << std::format(
                "{} tier {} flags {:#x}, {} dwords, dispatched in {} logs, longest build {} ms\n",
                EntryKeyName(entry.key), static_cast<std::uint32_t>(entry.tier), entry.formFlags,
                program.codeWords, program.dispatchedLogs, LongestBuildMilliseconds(program));
    }
}

void WriteBuildSummary(std::ostream& output, const ManifestBuild& build, std::size_t inventories) {
    const ManifestBuildSummary& summary = build.summary;
    output << std::format(
            "Read {} inventories: {} compute programs, {} other programs not listed, "
            "{} indirect forms ({} without a compute record)\n",
            inventories, build.manifest.programs.size(), summary.otherRecords, summary.forms,
            summary.formsWithoutProgram);
    output << std::format(
            "Read {} logs ({} repeated): {} program addresses matched, {} unmatched, "
            "{} ambiguous\n",
            build.manifest.logCount, summary.repeatedLogs, summary.matchedAddresses,
            summary.unmatchedAddresses, summary.ambiguousAddresses);
}

void Build(std::span<const std::string_view> arguments) {
    const BuildArguments parsed = ParseBuildArguments(arguments);
    ManifestBuilder builder;
    for (const auto& inventory : parsed.inventories) {
        builder.AddInventory(inventory);
    }
    for (const auto& log : parsed.logs) {
        builder.AddLogFile(log);
    }
    const ManifestBuild build = builder.Build();
    WriteManifest(parsed.output, build.manifest);
    WriteBuildSummary(std::cout, build, parsed.inventories.size());
    WriteStats(std::cout, build.manifest);
}

}

void RunManifest(std::span<const std::string_view> arguments) {
    if (!arguments.empty() && arguments.front() == "build") {
        Build(arguments.subspan(1));
        return;
    }
    if (arguments.size() != 2 || (arguments[0] != "list" && arguments[0] != "stats")) {
        throw UsageError(std::string(Usage));
    }
    const Manifest manifest = ReadManifest(PathFromUtf8(arguments[1]));
    if (arguments[0] == "list") {
        WriteList(std::cout, manifest);
    } else {
        WriteStats(std::cout, manifest);
    }
}

}
