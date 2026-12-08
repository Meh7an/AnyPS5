#include "CompileState.hpp"
#include "prx/libSceAgcDriver/Precompile/include/RecordCodec.hpp"
#include <algorithm>
#include <format>
#include <span>

namespace AgcDriver::Precompile {

namespace {

constexpr RecordMagic StateMagic{'A', 'P', 'S', '5', 'C', 'S', 'T', 'A'};
constexpr std::uint32_t FormatVersion = 1;
constexpr std::size_t RecordMinimumBytes = 3 * sizeof(std::uint64_t) + 3 * sizeof(std::uint32_t);

void Encode(RecordEncoder& encoder, const ModuleRecord& record) {
    encoder.Value(record.module.low);
    encoder.Value(record.module.high);
    encoder.Value(static_cast<std::uint32_t>(record.outcome));
    encoder.Value(record.strikes);
    encoder.Value(record.peakBytes);
    encoder.Value(FieldCount(record.reason.size()));
    encoder.Bytes(std::as_bytes(std::span(record.reason)));
}

ModuleRecord Decode(RecordDecoder& decoder) {
    ModuleRecord record;
    record.module.low = decoder.Value<std::uint64_t>();
    record.module.high = decoder.Value<std::uint64_t>();
    record.outcome = static_cast<ModuleOutcome>(decoder.Value<std::uint32_t>());
    record.strikes = decoder.Value<std::uint32_t>();
    record.peakBytes = decoder.Value<std::uint64_t>();
    const auto reason = decoder.Bytes(decoder.Value<std::uint32_t>());
    record.reason.assign(reinterpret_cast<const char*>(reason.data()), reason.size());
    if (record.outcome > ModuleOutcome::TimedOut) {
        throw RecordError("a module record has an unknown outcome");
    }
    return record;
}

}

std::string_view ModuleOutcomeName(ModuleOutcome outcome) {
    switch (outcome) {
        case ModuleOutcome::Skipped: return "skipped";
        case ModuleOutcome::Failed: return "failed";
        case ModuleOutcome::Crashed: return "crashed";
        case ModuleOutcome::TimedOut: return "timed-out";
    }
    throw RecordError("a module record has an unknown outcome");
}

bool IsBanned(const ModuleRecord& record) {
    return record.strikes >= StrikesBeforeBan;
}

CompileState::CompileState(std::filesystem::path file, const DeviceStamps& device)
        : file(std::move(file)), stamps(Serialize(StoreHeader{device, {}})) {
    load();
}

void CompileState::load() {
    if (!std::filesystem::exists(file)) {
        return;
    }
    try {
        const std::vector<std::byte> bytes = ReadFileBytes(file);
        RecordDecoder decoder(bytes, StateMagic, FormatVersion);
        const auto written = decoder.Bytes(decoder.Value<std::uint32_t>());
        if (!std::ranges::equal(written, stamps)) {
            return;
        }
        const auto count = decoder.Value<std::uint32_t>();
        decoder.RequireRoom(count, RecordMinimumBytes);
        for (std::uint32_t index = 0; index < count; ++index) {
            const ModuleRecord record = Decode(decoder);
            records.insert_or_assign(record.module, record);
        }
        decoder.RequireEnd();
    } catch (const RecordError& error) {
        throw RecordError(std::format("{}: {}; move or delete it to start over", Utf8Path(file),
                                      error.what()));
    }
}

void CompileState::save() const {
    RecordEncoder encoder(StateMagic, FormatVersion);
    encoder.Value(FieldCount(stamps.size()));
    encoder.Bytes(stamps);
    encoder.Value(FieldCount(records.size()));
    for (const auto& [module, record] : records) {
        Encode(encoder, record);
    }
    std::filesystem::create_directories(file.parent_path());
    auto temporary = file;
    temporary += ".tmp";
    WriteThenRename(temporary, file, encoder.Finish());
}

const ModuleRecord* CompileState::Find(const ModuleIdentity& module) const {
    const auto found = records.find(module);
    return found == records.end() ? nullptr : &found->second;
}

std::vector<ModuleRecord> CompileState::Records() const {
    std::vector<ModuleRecord> all;
    all.reserve(records.size());
    for (const auto& [module, record] : records) {
        all.push_back(record);
    }
    return all;
}

void CompileState::Skip(const ModuleIdentity& module, std::string reason) {
    records.insert_or_assign(
            module, ModuleRecord{module, ModuleOutcome::Skipped, 0, 0, std::move(reason)});
    save();
}

std::uint32_t CompileState::Strike(const ModuleIdentity& module, ModuleOutcome outcome,
                                   std::uint64_t peakBytes, std::string reason) {
    ModuleRecord& record = records[module];
    record.module = module;
    record.outcome = outcome;
    ++record.strikes;
    record.peakBytes = std::max(record.peakBytes, peakBytes);
    record.reason = std::move(reason);
    save();
    return record.strikes;
}

void CompileState::Clear(const ModuleIdentity& module) {
    if (records.erase(module) != 0) {
        save();
    }
}

void CompileState::ForgiveBanned() {
    if (std::erase_if(records, [](const auto& entry) { return IsBanned(entry.second); }) != 0) {
        save();
    }
}

}
