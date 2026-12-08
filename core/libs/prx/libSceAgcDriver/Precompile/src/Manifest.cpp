#include "prx/libSceAgcDriver/Precompile/include/Manifest.hpp"
#include <algorithm>
#include <chrono>
#include <format>
#include <functional>

namespace AgcDriver::Precompile {

namespace {

constexpr RecordMagic ManifestMagic{'A', 'P', 'S', '5', 'M', 'N', 'F', 'T'};
constexpr std::uint32_t FormatVersion = 1;
constexpr std::size_t ProgramMinimumBytes = sizeof(std::uint64_t) + 3 * sizeof(std::uint32_t);
constexpr std::size_t BuildTimeBytes = 2 * sizeof(std::uint32_t);
constexpr std::size_t EntryBytes = sizeof(std::uint64_t) + 4 * sizeof(std::uint32_t);

ManifestProgram DecodeProgram(RecordDecoder& decoder) {
    ManifestProgram program;
    program.codeHash = decoder.Value<std::uint64_t>();
    program.codeWords = decoder.Value<std::uint32_t>();
    program.dispatchedLogs = decoder.Value<std::uint32_t>();
    const auto buildTimes = decoder.Value<std::uint32_t>();
    decoder.RequireRoom(buildTimes, BuildTimeBytes);
    program.buildTimes.resize(buildTimes);
    for (BuildTime& build : program.buildTimes) {
        build.spirvWords = decoder.Value<std::uint32_t>();
        build.milliseconds = decoder.Value<std::uint32_t>();
    }
    return program;
}

ManifestEntry DecodeEntry(RecordDecoder& decoder) {
    ManifestEntry entry;
    entry.key.codeHash = decoder.Value<std::uint64_t>();
    entry.key.form = static_cast<ProgramForm>(decoder.Value<std::uint32_t>());
    entry.key.waveSize = decoder.Value<std::uint32_t>();
    entry.formFlags = decoder.Value<std::uint32_t>();
    entry.tier = static_cast<Tier>(decoder.Value<std::uint32_t>());
    return entry;
}

bool StrictlyAscending(const auto& values, auto projection) {
    return std::ranges::adjacent_find(values, std::ranges::greater_equal{}, projection)
           == values.end();
}

void RequirePrograms(const Manifest& manifest) {
    if (!StrictlyAscending(manifest.programs, &ManifestProgram::codeHash)) {
        throw RecordError("the programs are not in ascending order");
    }
    for (const ManifestProgram& program : manifest.programs) {
        if (program.dispatchedLogs > manifest.logCount) {
            throw RecordError("a program was seen in more logs than were read");
        }
        if (!StrictlyAscending(program.buildTimes, &BuildTime::spirvWords)) {
            throw RecordError("the build times of a program are not in ascending order");
        }
    }
}

void RequireEntry(const Manifest& manifest, const ManifestEntry& entry) {
    const EntryKey& key = entry.key;
    if (key.form > ProgramForm::IndirectThreads || entry.tier > Tier::Unseen) {
        throw RecordError("an entry has an unknown form or tier");
    }
    if ((entry.formFlags & ~KnownFormFlags) != 0) {
        throw RecordError("an entry has unknown form flags");
    }
    const bool waveFits = key.form == ProgramForm::IndirectThreads
                                  ? key.waveSize == 32 || key.waveSize == 64
                                  : key.waveSize == 0;
    if (!waveFits) {
        throw RecordError("the wave size of an entry does not fit its form");
    }
    if (FindProgram(manifest, key.codeHash) == nullptr) {
        throw RecordError("an entry names a program the manifest does not list");
    }
}

void RequireConsistent(const Manifest& manifest) {
    RequirePrograms(manifest);
    std::vector<EntryKey> keys;
    keys.reserve(manifest.entries.size());
    for (const ManifestEntry& entry : manifest.entries) {
        RequireEntry(manifest, entry);
        keys.push_back(entry.key);
    }
    std::ranges::sort(keys);
    if (std::ranges::adjacent_find(keys) != keys.end()) {
        throw RecordError("two entries have the same key");
    }
}

}

const ManifestProgram* FindProgram(const Manifest& manifest, std::uint64_t codeHash) {
    const auto found = std::ranges::lower_bound(manifest.programs, codeHash, {},
                                                &ManifestProgram::codeHash);
    return found != manifest.programs.end() && found->codeHash == codeHash ? &*found : nullptr;
}

std::uint32_t LongestBuildMilliseconds(const ManifestProgram& program) {
    std::uint32_t longest = 0;
    for (const BuildTime& build : program.buildTimes) {
        longest = std::max(longest, build.milliseconds);
    }
    return longest;
}

std::string EntryKeyName(const EntryKey& key) {
    switch (key.form) {
        case ProgramForm::Plain: return std::format("{:016x} plain", key.codeHash);
        case ProgramForm::PartialGroups: return std::format("{:016x} partial", key.codeHash);
        case ProgramForm::IndirectThreads:
            return std::format("{:016x} threads-w{}", key.codeHash, key.waveSize);
    }
    throw RecordError("an entry has an unknown form");
}

std::vector<std::byte> Serialize(const Manifest& manifest) {
    RecordEncoder encoder(ManifestMagic, FormatVersion);
    encoder.Value(manifest.logCount);
    encoder.Value(FieldCount(manifest.programs.size()));
    encoder.Value(FieldCount(manifest.entries.size()));
    for (const ManifestProgram& program : manifest.programs) {
        encoder.Value(program.codeHash);
        encoder.Value(program.codeWords);
        encoder.Value(program.dispatchedLogs);
        encoder.Value(FieldCount(program.buildTimes.size()));
        for (const BuildTime& build : program.buildTimes) {
            encoder.Value(build.spirvWords);
            encoder.Value(build.milliseconds);
        }
    }
    for (const ManifestEntry& entry : manifest.entries) {
        encoder.Value(entry.key.codeHash);
        encoder.Value(static_cast<std::uint32_t>(entry.key.form));
        encoder.Value(entry.key.waveSize);
        encoder.Value(entry.formFlags);
        encoder.Value(static_cast<std::uint32_t>(entry.tier));
    }
    return encoder.Finish();
}

Manifest ParseManifest(std::span<const std::byte> bytes) {
    RecordDecoder decoder(bytes, ManifestMagic, FormatVersion);
    Manifest manifest;
    manifest.logCount = decoder.Value<std::uint32_t>();
    const auto programs = decoder.Value<std::uint32_t>();
    const auto entries = decoder.Value<std::uint32_t>();
    decoder.RequireRoom(programs, ProgramMinimumBytes);
    manifest.programs.reserve(programs);
    for (std::uint32_t index = 0; index < programs; ++index) {
        manifest.programs.push_back(DecodeProgram(decoder));
    }
    decoder.RequireRoom(entries, EntryBytes);
    manifest.entries.reserve(entries);
    for (std::uint32_t index = 0; index < entries; ++index) {
        manifest.entries.push_back(DecodeEntry(decoder));
    }
    decoder.RequireEnd();
    RequireConsistent(manifest);
    return manifest;
}

Manifest ReadManifest(const std::filesystem::path& file) {
    try {
        return ParseManifest(ReadFileBytes(file));
    } catch (const RecordError& error) {
        throw RecordError(std::format("{}: {}", Utf8Path(file), error.what()));
    }
}

void WriteManifest(const std::filesystem::path& file, const Manifest& manifest) {
    auto temporary = file;
    temporary += std::format(".{:x}.tmp",
                             std::chrono::steady_clock::now().time_since_epoch().count());
    WriteThenRename(temporary, file, Serialize(manifest));
}

}
