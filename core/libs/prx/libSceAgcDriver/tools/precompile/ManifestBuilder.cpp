#include "ManifestBuilder.hpp"
#include "prx/libSceAgcDriver/Precompile/include/Inventory.hpp"
#include <algorithm>
#include <format>
#include <optional>
#include <span>
#include <tuple>

namespace AgcDriver::Precompile {

namespace {

constexpr std::uint8_t ComputeShaderType = 0;
constexpr std::uint32_t VersionOneFormFlags =
        RegistrationFormFlag | RuntimeBufferFormatsFlag | RuntimeImageStateFlag;

template<typename TRead>
auto ReadChecked(const std::filesystem::path& file, TRead read) {
    try {
        return read(file);
    } catch (const RecordError& error) {
        throw RecordError(std::format("rejected {}: {}", Utf8Path(file), error.what()));
    }
}

class AddressResolver {
public:
    explicit AddressResolver(std::set<std::uint64_t> listed) : listed(std::move(listed)) {}

    void Map(std::uint64_t address, std::uint64_t codeHash) {
        hashes[address].insert(codeHash);
    }

    std::optional<std::uint64_t> Resolve(std::uint64_t address) {
        const auto found = hashes.find(address);
        if (found != hashes.end() && found->second.size() > 1) {
            ambiguous.insert(address);
            return std::nullopt;
        }
        if (found == hashes.end() || !listed.contains(*found->second.begin())) {
            unmatched.insert(address);
            return std::nullopt;
        }
        matched.insert(address);
        return *found->second.begin();
    }

    void Count(ManifestBuildSummary& summary) const {
        summary.matchedAddresses = matched.size();
        summary.unmatchedAddresses = unmatched.size();
        summary.ambiguousAddresses = ambiguous.size();
    }

private:
    std::set<std::uint64_t> listed;
    std::map<std::uint64_t, std::set<std::uint64_t>> hashes;
    std::set<std::uint64_t> matched;
    std::set<std::uint64_t> unmatched;
    std::set<std::uint64_t> ambiguous;
};

struct Observations {
    std::map<std::uint64_t, std::uint32_t> dispatchedLogs;
    std::map<std::uint64_t, std::map<std::uint32_t, std::uint32_t>> longestBuilds;
};

Observations Observe(std::span<const LogEvidence> logs, AddressResolver& resolver) {
    Observations observations;
    for (const LogEvidence& log : logs) {
        std::set<std::uint64_t> dispatched;
        for (const std::uint64_t address : log.dispatched) {
            if (const auto codeHash = resolver.Resolve(address)) {
                dispatched.insert(*codeHash);
            }
        }
        for (const std::uint64_t codeHash : dispatched) {
            ++observations.dispatchedLogs[codeHash];
        }
        for (const LoggedBuild& build : log.builds) {
            if (const auto codeHash = resolver.Resolve(build.address)) {
                auto& longest = observations.longestBuilds[*codeHash][build.spirvWords];
                longest = std::max(longest, build.milliseconds);
            }
        }
    }
    return observations;
}

Tier ProgramTier(const ManifestProgram& program, bool hasIndirectForm) {
    if (program.dispatchedLogs != 0 || hasIndirectForm) {
        return Tier::Dispatched;
    }
    return program.buildTimes.empty() ? Tier::Unseen : Tier::Built;
}

void SortForCompiling(Manifest& manifest) {
    const auto rank = [&](const ManifestEntry& entry) {
        const ManifestProgram& program = *FindProgram(manifest, entry.key.codeHash);
        return std::tuple(entry.tier, -std::int64_t{LongestBuildMilliseconds(program)},
                          -std::int64_t{program.codeWords}, entry.key);
    };
    std::ranges::sort(manifest.entries, {}, rank);
}

}

void ManifestBuilder::AddInventory(const std::filesystem::path& inventory) {
    for (const auto& file : ListShaderRecords(inventory)) {
        const ShaderRecord record = ReadChecked(file, ReadShaderRecord);
        if (record.type != ComputeShaderType) {
            otherPrograms.insert(record.codeHash);
            continue;
        }
        Program& program = computePrograms[record.codeHash];
        program.codeWords = FieldCount(record.code.size());
        program.addresses.insert(record.codeAddress);
    }
    for (const auto& file : ListIndirectThreadsForms(inventory)) {
        const IndirectThreadsForm form = ReadChecked(file, ReadIndirectThreadsForm);
        if (form.waveSize != 32 && form.waveSize != 64) {
            throw RecordError(std::format("rejected {}: wave size {}", Utf8Path(file),
                                          form.waveSize));
        }
        forms.emplace(form.codeHash, form.waveSize);
    }
}

void ManifestBuilder::AddLog(std::string_view text) {
    const auto bytes = std::as_bytes(std::span(text.data(), text.size()));
    if (!logHashes.insert(Fnv1a(bytes)).second) {
        ++repeatedLogs;
        return;
    }
    logs.push_back(ReadLogEvidence(text));
}

void ManifestBuilder::AddLogFile(const std::filesystem::path& file) {
    const auto bytes = ReadChecked(file, ReadFileBytes);
    AddLog({reinterpret_cast<const char*>(bytes.data()), bytes.size()});
}

ManifestBuild ManifestBuilder::Build() const {
    std::set<std::uint64_t> listed;
    for (const auto& [codeHash, program] : computePrograms) {
        listed.insert(codeHash);
    }
    AddressResolver resolver(std::move(listed));
    for (const auto& [codeHash, program] : computePrograms) {
        for (const std::uint64_t address : program.addresses) {
            resolver.Map(address, codeHash);
        }
    }
    for (const LogEvidence& log : logs) {
        for (const auto& [address, codeHash] : log.registrations) {
            resolver.Map(address, codeHash);
        }
    }
    Observations observations = Observe(logs, resolver);

    ManifestBuild build;
    Manifest& manifest = build.manifest;
    manifest.logCount = FieldCount(logs.size());
    std::set<std::uint64_t> indirectPrograms;
    for (const auto& [codeHash, waveSize] : forms) {
        indirectPrograms.insert(codeHash);
    }
    for (const auto& [codeHash, recorded] : computePrograms) {
        ManifestProgram program{codeHash, recorded.codeWords,
                                observations.dispatchedLogs[codeHash], {}};
        for (const auto& [words, milliseconds] : observations.longestBuilds[codeHash]) {
            program.buildTimes.push_back({words, milliseconds});
        }
        const Tier tier = ProgramTier(program, indirectPrograms.contains(codeHash));
        for (const ProgramForm form : {ProgramForm::Plain, ProgramForm::PartialGroups}) {
            manifest.entries.push_back({{codeHash, form, 0}, VersionOneFormFlags, tier});
        }
        manifest.programs.push_back(std::move(program));
    }
    for (const auto& [codeHash, waveSize] : forms) {
        if (!computePrograms.contains(codeHash)) {
            ++build.summary.formsWithoutProgram;
            continue;
        }
        manifest.entries.push_back({{codeHash, ProgramForm::IndirectThreads, waveSize},
                                    VersionOneFormFlags, Tier::Dispatched});
    }
    SortForCompiling(manifest);

    build.summary.forms = forms.size();
    build.summary.repeatedLogs = repeatedLogs;
    build.summary.otherRecords = static_cast<std::size_t>(std::ranges::count_if(
            otherPrograms,
            [&](std::uint64_t codeHash) { return !computePrograms.contains(codeHash); }));
    resolver.Count(build.summary);
    return build;
}

}
