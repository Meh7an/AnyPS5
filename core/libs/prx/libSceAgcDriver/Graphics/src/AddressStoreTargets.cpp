#include "prx/libSceAgcDriver/Graphics/include/AddressStoreTargets.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Execution/include/ProfileOutput.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Resources.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Texture.hpp"
#include "prx/libSceAgcDriver/Graphics/include/UnitShadow.hpp"
#include "BdaAbi.hpp"
#include "Optimization/ShaderStageInputInfo.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <list>
#include <sstream>

namespace AgcDriver::Graphics {

namespace {

constexpr std::size_t DescriptorBytes = 16;
constexpr std::size_t ListEntries = 16;
constexpr std::size_t TargetEntries = 32;
constexpr std::uint64_t ListLimit = 64ull << 20u;
constexpr std::uint64_t OffsetSpan = std::uint64_t{1} << 32u;
constexpr std::uint64_t WidestElement = 16;
constexpr std::uint64_t PageBytes = std::uint64_t{1} << ShaderRecompiler::BdaAbi::WrittenPageShift;

using Numbers = std::vector<std::uint32_t>;

struct ListKey {
    std::uint64_t address = 0;
    std::uint64_t bytes = 0;
    std::uint32_t stride = 0;
    std::uint32_t offset = 0;
    std::uint32_t mask = 0;

    bool operator==(const ListKey&) const = default;
};

struct ListEntry {
    ListKey key;
    std::uint64_t generation = 0;
    std::shared_ptr<const Numbers> numbers;
};

struct TargetKey {
    std::uint64_t table = 0;
    std::uint64_t bytes = 0;
    std::uint32_t offset = 0;
    std::vector<std::shared_ptr<const Numbers>> lists;
    Numbers constants;

    bool operator==(const TargetKey&) const = default;
};

struct TargetEntry {
    TargetKey key;
    Numbers numbers;
    std::vector<std::array<std::uint32_t, 4>> descriptors;
    std::shared_ptr<const Recorder::ReadList> ranges;
};

struct Memory {
    std::list<ListEntry> lists;
    std::list<TargetEntry> targets;
};

struct Counters {
    std::atomic<std::uint64_t> exact{0}, kept{0}, pending{0}, refused{0}, ranges{0}, lists{0}, nanoseconds{0};
    std::chrono::steady_clock::time_point lastReport = std::chrono::steady_clock::now();
};

Memory& Remembered() {
    static Memory memory;
    return memory;
}

Counters& Counted() {
    static Counters counters;
    return counters;
}

const ShaderRecompiler::DescriptorBinding* bindingOf(const ShaderRecompiler::RecompileResult& program, ShaderRecompiler::DescriptorRole role) {
    const ShaderRecompiler::DescriptorBinding* found = nullptr;
    for (const auto& binding : program.bindings) {
        if (binding.role != role) continue;
        if (found != nullptr) return nullptr;
        found = &binding;
    }
    return found;
}

std::optional<ShaderRecompiler::ShaderBufferResource> bufferAt(const ShaderRecompiler::DescriptorBinding& buffers, std::uint32_t element) {
    if (buffers.guestDescriptor.size() < (static_cast<std::size_t>(element) + 1u) * 4u) return std::nullopt;
    const auto words = std::span<const std::uint32_t>(buffers.guestDescriptor).subspan(static_cast<std::size_t>(element) * 4u, 4u);
    const ShaderRecompiler::ShaderBufferResource buffer{{words[0], words[1], words[2], words[3]}};
    if (buffer.Type() != 0 || buffer.OutOfBounds() > 1u || buffer.AddTid() || (buffer.Stride() != 0 && buffer.SwizzleEnabled())) return std::nullopt;
    return buffer;
}

std::optional<std::uint32_t> constantWord(const ShaderRecompiler::DescriptorBinding* constants, std::uint32_t index) {
    if (constants == nullptr || constants->guestDescriptor.size() <= index) return std::nullopt;
    return constants->guestDescriptor[index];
}

std::optional<std::uint32_t> pushedWord(const ShaderRecompiler::RecompileResult& program, std::uint32_t index) {
    if (program.pushConstants.size() / sizeof(std::uint32_t) <= index) return std::nullopt;
    std::uint32_t word = 0;
    std::memcpy(&word, program.pushConstants.data() + index * sizeof(word), sizeof(word));
    return word;
}

bool settled(const Recorder& recorder, std::uint64_t address, std::uint64_t bytes) {
    const auto size = static_cast<std::size_t>(bytes);
    const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> range{{{address, address + bytes}}};
    return !recorder.PendingWriteOverlaps(address, size) && !StorageTexture::AnyPendingOverlaps(range) && !AnyShadowedOverlaps(address, size);
}

std::uint32_t wordAt(std::uint64_t address) {
    std::uint32_t word = 0;
    std::memcpy(&word, reinterpret_cast<const void*>(address), sizeof(word));
    return word;
}

std::shared_ptr<const Numbers> listed(const ListKey& key) {
    auto& lists = Remembered().lists;
    const auto size = static_cast<std::size_t>(key.bytes);
    const auto known = std::ranges::find(lists, key, &ListEntry::key);
    if (known != lists.end() && known->generation != 0 && GuestMemory::UnchangedSince(key.address, size, known->generation)) {
        lists.splice(lists.begin(), lists, known);
        return lists.front().numbers;
    }
    if (!GuestMemory::Accessible(reinterpret_cast<const void*>(key.address), size)) return nullptr;
    Counted().lists.fetch_add(1, std::memory_order_relaxed);
    const auto generation = GuestMemory::CollectWrites(key.address, size);
    Numbers found;
    const auto step = key.stride == 0 ? key.bytes : key.stride;
    for (std::uint64_t record = 0; record + key.offset + sizeof(std::uint32_t) <= key.bytes; record += step) {
        const auto number = wordAt(key.address + record + key.offset) & key.mask;
        if (found.empty() || found.back() != number) found.push_back(number);
    }
    std::ranges::sort(found);
    found.erase(std::ranges::unique(found).begin(), found.end());
    auto numbers = known != lists.end() && *known->numbers == found ? known->numbers : std::make_shared<const Numbers>(std::move(found));
    if (known != lists.end()) lists.erase(known);
    lists.push_front({key, generation, numbers});
    if (lists.size() > ListEntries) lists.pop_back();
    return numbers;
}

void readDescriptors(const TargetKey& key, const Numbers& numbers, std::vector<std::array<std::uint32_t, 4>>& descriptors) {
    descriptors.resize(numbers.size());
    for (std::size_t index = 0; index < numbers.size(); ++index) {
        std::memcpy(descriptors[index].data(), reinterpret_cast<const void*>(key.table + std::uint64_t{numbers[index]} * DescriptorBytes), DescriptorBytes);
    }
}

std::shared_ptr<const Recorder::ReadList> targetsOf(const TargetKey& key) {
    auto& targets = Remembered().targets;
    const auto known = std::ranges::find(targets, key, &TargetEntry::key);
    if (known != targets.end()) {
        std::vector<std::array<std::uint32_t, 4>> current;
        readDescriptors(key, known->numbers, current);
        targets.splice(targets.begin(), targets, known);
        if (current == targets.front().descriptors) {
            Counted().kept.fetch_add(1, std::memory_order_relaxed);
            return targets.front().ranges;
        }
        targets.pop_front();
    }
    TargetEntry entry{key, key.constants, {}, nullptr};
    for (const auto& list : key.lists) entry.numbers.insert(entry.numbers.end(), list->begin(), list->end());
    std::ranges::sort(entry.numbers);
    entry.numbers.erase(std::ranges::unique(entry.numbers).begin(), entry.numbers.end());
    const auto entries = key.bytes / DescriptorBytes;
    entry.numbers.erase(std::ranges::lower_bound(entry.numbers, entries), entry.numbers.end());
    readDescriptors(key, entry.numbers, entry.descriptors);
    Recorder::ReadList ranges;
    for (const auto& descriptor : entry.descriptors) {
        const auto extent = BufferStoreExtent(descriptor, key.offset);
        if (!extent) return nullptr;
        const auto base = ShaderRecompiler::ShaderBufferResource{descriptor}.Base48();
        if (*extent != 0) ranges.emplace_back(base, base + *extent);
    }
    std::ranges::sort(ranges);
    std::size_t merged = 0;
    for (const auto& [begin, end] : ranges) {
        if (merged != 0 && begin <= ranges[merged - 1].second) ranges[merged - 1].second = std::max(ranges[merged - 1].second, end);
        else ranges[merged++] = {begin, end};
    }
    ranges.resize(merged);
    entry.ranges = std::make_shared<const Recorder::ReadList>(std::move(ranges));
    targets.push_front(std::move(entry));
    if (targets.size() > TargetEntries) targets.pop_back();
    return targets.front().ranges;
}

void report(Counters& counters) {
    static const bool profile = std::getenv("APS5_PROFILE_DRAW") != nullptr;
    const auto now = std::chrono::steady_clock::now();
    if (!profile || now - counters.lastReport < std::chrono::seconds(10)) return;
    counters.lastReport = now;
    const auto take = [](std::atomic<std::uint64_t>& counter) { return static_cast<unsigned long long>(counter.exchange(0, std::memory_order_relaxed)); };
    const auto exact = take(counters.exact);
    AgcDriver::ProfilePrint_nid_no_patch("[store-targets] (10 s) dispatches storing through descriptor tables: %llu bounded by their tables (%llu by remembered targets), %.1f ranges each; %llu left unbounded while a table or list had pending GPU writes, %llu by a table, list or V# the bound does not cover; %llu lists read; %.1f ms\n", exact, take(counters.kept), exact != 0 ? static_cast<double>(take(counters.ranges)) / static_cast<double>(exact) : 0.0, take(counters.pending), take(counters.refused), take(counters.lists), static_cast<double>(take(counters.nanoseconds)) / 1e6);
}

enum class Answer { Bounded, Pending, Refused };

Answer collect(const Recorder& recorder, const ShaderRecompiler::RecompileResult& program, std::span<const StoreTable> tables, std::vector<std::shared_ptr<const Recorder::ReadList>>& found) {
    const auto* buffers = bindingOf(program, ShaderRecompiler::DescriptorRole::GuestBuffers);
    const auto* constants = bindingOf(program, ShaderRecompiler::DescriptorRole::FlattenedSrt);
    if (buffers == nullptr) return Answer::Refused;
    for (const auto& table : tables) {
        const auto descriptors = bufferAt(*buffers, table.buffer);
        if (!descriptors || descriptors->Base48() == 0 || descriptors->Base48() % 4u != 0 || (descriptors->Stride() != 0 && descriptors->Stride() != DescriptorBytes)) return Answer::Refused;
        TargetKey key{descriptors->Base48(), descriptors->GetSize(), table.offset, {}, table.constants};
        if (key.bytes > ListLimit) return Answer::Refused;
        if (!settled(recorder, key.table, key.bytes)) return Answer::Pending;
        if (!GuestMemory::Accessible(reinterpret_cast<const void*>(key.table), static_cast<std::size_t>(key.bytes))) return Answer::Refused;
        for (const auto& number : table.numbers) {
            const auto list = bufferAt(*buffers, number.buffer);
            const auto word = number.stridePushed ? pushedWord(program, number.strideWord) : constantWord(constants, number.strideWord);
            if (!list || !word) return Answer::Refused;
            const auto stride = (*word >> 16u) & 0x3fffu;
            if (stride != list->Stride() || list->GetSize() > ListLimit || (list->Base48() + number.offset) % 4u != 0 || stride % 4u != 0) return Answer::Refused;
            if (list->GetSize() == 0 || list->Base48() == 0) continue;
            if (!settled(recorder, list->Base48(), list->GetSize())) return Answer::Pending;
            auto numbers = listed({list->Base48(), list->GetSize(), stride, number.offset, number.mask});
            if (numbers == nullptr) return Answer::Refused;
            key.lists.push_back(std::move(numbers));
        }
        auto ranges = targetsOf(key);
        if (ranges == nullptr) return Answer::Refused;
        found.push_back(std::move(ranges));
    }
    return Answer::Bounded;
}

}

bool AddressStoreTargetsEnabled() {
    static const bool enabled = std::getenv("APS5_NO_ADDRESS_STORE_TARGETS") == nullptr;
    return enabled;
}

bool VerifyAddressStoreTargets() {
    static const bool verify = std::getenv("APS5_VERIFY_ADDRESS_STORE_TARGETS") != nullptr;
    return verify;
}

std::optional<std::uint64_t> BufferStoreExtent(const std::array<std::uint32_t, 4>& descriptor, std::uint32_t offset) {
    const ShaderRecompiler::ShaderBufferResource buffer{descriptor};
    if (buffer.Type() != 0 || buffer.RawFormat() == 0 || buffer.NumRecords() == 0 || buffer.Base48() == 0) return 0;
    if (buffer.OutOfBounds() == 2u) return std::nullopt;
    const bool swizzled = buffer.Stride() != 0 && buffer.SwizzleEnabled();
    const auto records = std::uint64_t{buffer.NumRecords()};
    const auto lanes = std::uint64_t{8} << buffer.IndexStride();
    auto extent = buffer.OutOfBounds() == 3u && !swizzled ? records : records * std::max<std::uint64_t>(buffer.Stride(), 1u);
    if (swizzled) extent += lanes * (std::uint64_t{buffer.Stride()} + 4u);
    return std::min(extent + offset, OffsetSpan) + WidestElement;
}

std::shared_ptr<const Recorder::ReadList> AddressStoreTargets(const Recorder& recorder, const ShaderRecompiler::RecompileResult& program) {
    if (!AddressStoreTargetsEnabled()) return nullptr;
    GuestMemory::AssertGpuLockHeld("AddressStoreTargets");
    const auto tables = ProgramStoreTables(program);
    if (tables == nullptr || tables->empty()) return nullptr;
    const auto started = std::chrono::steady_clock::now();
    auto& counters = Counted();
    std::vector<std::shared_ptr<const Recorder::ReadList>> found;
    const auto answer = collect(recorder, program, *tables, found);
    std::shared_ptr<const Recorder::ReadList> targets;
    if (answer == Answer::Bounded && found.size() == 1) {
        targets = std::move(found.front());
    } else if (answer == Answer::Bounded) {
        auto joined = std::make_shared<Recorder::ReadList>();
        for (const auto& part : found) joined->insert(joined->end(), part->begin(), part->end());
        std::ranges::sort(*joined);
        targets = std::move(joined);
    }
    if (targets != nullptr) {
        counters.exact.fetch_add(1, std::memory_order_relaxed);
        counters.ranges.fetch_add(targets->size(), std::memory_order_relaxed);
    }
    if (answer == Answer::Pending) counters.pending.fetch_add(1, std::memory_order_relaxed);
    if (answer == Answer::Refused) counters.refused.fetch_add(1, std::memory_order_relaxed);
    counters.nanoseconds.fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - started).count()), std::memory_order_relaxed);
    report(counters);
    return targets;
}

void RequireStoresInTargets(std::span<const std::pair<std::uint64_t, std::uint64_t>> pages, std::span<const std::shared_ptr<const Recorder::ReadList>> targets) {
    for (const auto& [begin, end] : pages) {
        for (auto page = begin; page < end; page += PageBytes) {
            const auto last = std::min<std::uint64_t>(end, page + PageBytes);
            const bool named = std::ranges::any_of(targets, [&](const auto& list) { return std::ranges::any_of(*list, [&](const auto& range) { return range.first < last && page < range.second; }); });
            if (named) continue;
            std::ostringstream message;
            message << "a dispatch stored into the page at 0x" << std::hex << page << ", outside the buffers its descriptor tables name";
            Require(false, message.str());
        }
    }
}

AddressStoreTargetCounts CountedAddressStoreTargets() {
    const auto& counters = Counted();
    return {counters.exact.load(), counters.kept.load(), counters.pending.load(), counters.refused.load(), counters.ranges.load(), counters.lists.load(), counters.nanoseconds.load()};
}

}
