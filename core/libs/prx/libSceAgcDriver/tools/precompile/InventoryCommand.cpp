#include "Commands.hpp"
#include "prx/libSceAgcDriver/Precompile/include/Inventory.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <format>
#include <iostream>
#include <map>
#include <set>
#include <string>
#include <string_view>

namespace AgcDriver::Precompile {

namespace {

constexpr std::array<std::uint32_t, 3> ComputeSizeBounds{1024, 4500, 16384};

std::string_view StageName(std::uint8_t type) {
    switch (type) {
        case 0: return "compute";
        case 1: return "pixel";
        case 2: return "vertex";
        default: return "other";
    }
}

std::string Utc(std::uint64_t milliseconds) {
    const std::chrono::sys_time<std::chrono::milliseconds> time{
            std::chrono::milliseconds(milliseconds)};
    return std::format("{:%Y-%m-%d %H:%M:%S}Z", std::chrono::floor<std::chrono::seconds>(time));
}

std::string FirstSeen(std::uint64_t runStartMs, std::uint64_t seenMs) {
    return std::format("first seen in run {} at +{:.3f} s", Utc(runStartMs),
                       static_cast<double>(seenMs - runStartMs) / 1000.0);
}

class Rejections {
public:
    template<typename TRead>
    void Try(const std::filesystem::path& file, TRead read) {
        try {
            read(file);
        } catch (const InventoryError& error) {
            std::cerr << "rejected " << Utf8Path(file.filename()) << ": " << error.what() << '\n';
            ++count;
        }
    }

    [[nodiscard]] std::size_t Count() const {
        return count;
    }

    void RequireNone() const {
        if (count != 0) {
            throw InventoryError(std::format("{} inventory files were rejected", count));
        }
    }

private:
    std::size_t count = 0;
};

void List(const std::filesystem::path& inventory) {
    Rejections rejections;
    for (const auto& file : ListShaderRecords(inventory)) {
        rejections.Try(file, [](const std::filesystem::path& path) {
            const ShaderRecord record = ReadShaderRecord(path);
            std::cout << std::format(
                    "{:016x} type {} {} {} dwords, header {} bytes, code at {:#x}, "
                    "header at {:#x}, {}\n",
                    record.codeHash, record.type, StageName(record.type), record.code.size(),
                    record.header.size(), record.codeAddress, record.headerAddress,
                    FirstSeen(record.runStartMs, record.seenMs));
        });
    }
    for (const auto& file : ListIndirectThreadsForms(inventory)) {
        rejections.Try(file, [](const std::filesystem::path& path) {
            const IndirectThreadsForm form = ReadIndirectThreadsForm(path);
            std::cout << std::format("{:016x} indirect dispatch counted in threads, wave {}, {}\n",
                                     form.codeHash, form.waveSize,
                                     FirstSeen(form.runStartMs, form.seenMs));
        });
    }
    rejections.RequireNone();
}

struct TypeTotals {
    std::size_t programs = 0;
    std::uint64_t codeWords = 0;
};

struct Totals {
    std::map<std::uint8_t, TypeTotals> types;
    std::array<std::size_t, ComputeSizeBounds.size() + 1> computeSizes{};
    std::set<std::uint64_t> programs;
    std::set<std::uint64_t> runs;
    std::size_t forms = 0;
    std::set<std::uint64_t> formPrograms;
    std::set<std::uint64_t> formProgramsWithoutRecord;
};

void Add(Totals& totals, const ShaderRecord& record) {
    TypeTotals& type = totals.types[record.type];
    ++type.programs;
    type.codeWords += record.code.size();
    totals.programs.insert(record.codeHash);
    totals.runs.insert(record.runStartMs);
    if (record.type == 0) {
        const auto bound = std::ranges::upper_bound(ComputeSizeBounds, record.code.size());
        ++totals.computeSizes[static_cast<std::size_t>(bound - ComputeSizeBounds.begin())];
    }
}

void Add(Totals& totals, const IndirectThreadsForm& form) {
    ++totals.forms;
    totals.formPrograms.insert(form.codeHash);
    totals.runs.insert(form.runStartMs);
    if (!totals.programs.contains(form.codeHash)) {
        totals.formProgramsWithoutRecord.insert(form.codeHash);
    }
}

double MiB(std::uint64_t words) {
    return static_cast<double>(words * sizeof(std::uint32_t)) / (1024.0 * 1024.0);
}

void Write(std::ostream& output, const Totals& totals, std::size_t rejected) {
    std::uint64_t words = 0;
    for (const auto& [type, entry] : totals.types) {
        words += entry.codeWords;
    }
    output << std::format("Programs: {}, {:.1f} MiB of code\n", totals.programs.size(),
                          MiB(words));
    for (const auto& [type, entry] : totals.types) {
        output << std::format("  type {} ({}): {} programs, {:.1f} MiB\n", type, StageName(type),
                              entry.programs, MiB(entry.codeWords));
    }
    output << std::format(
            "Compute programs by code dwords: under {}: {}, {} to {}: {}, {} to {}: {}, "
            "{} and over: {}\n",
            ComputeSizeBounds[0], totals.computeSizes[0], ComputeSizeBounds[0],
            ComputeSizeBounds[1] - 1, totals.computeSizes[1], ComputeSizeBounds[1],
            ComputeSizeBounds[2] - 1, totals.computeSizes[2], ComputeSizeBounds[2],
            totals.computeSizes[3]);
    output << std::format(
            "Indirect-thread forms: {} for {} programs, {} of them without a record\n",
            totals.forms, totals.formPrograms.size(), totals.formProgramsWithoutRecord.size());
    output << std::format("Recording runs: {}\n", totals.runs.size());
    for (const std::uint64_t run : totals.runs) {
        output << std::format("  {}\n", Utc(run));
    }
    output << std::format("Rejected files: {}\n", rejected);
}

void Stats(const std::filesystem::path& inventory) {
    Totals totals;
    Rejections rejections;
    for (const auto& file : ListShaderRecords(inventory)) {
        rejections.Try(file, [&](const std::filesystem::path& path) {
            Add(totals, ReadShaderRecord(path));
        });
    }
    for (const auto& file : ListIndirectThreadsForms(inventory)) {
        rejections.Try(file, [&](const std::filesystem::path& path) {
            Add(totals, ReadIndirectThreadsForm(path));
        });
    }
    Write(std::cout, totals, rejections.Count());
    rejections.RequireNone();
}

}

void RunInventory(std::span<const std::string_view> arguments) {
    if (arguments.size() != 2 || (arguments[0] != "list" && arguments[0] != "stats")) {
        throw UsageError("usage: inventory list|stats <directory>");
    }
    const std::filesystem::path inventory = PathFromUtf8(arguments[1]);
    if (arguments[0] == "list") {
        List(inventory);
    } else {
        Stats(inventory);
    }
}

}
