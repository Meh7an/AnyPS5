#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_GRAPHICS_INCLUDE_REFRESHEDRANGES_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_GRAPHICS_INCLUDE_REFRESHEDRANGES_HPP

#include "prx/libc/include/GuestAllocations.hpp"
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <utility>
#include <vector>

namespace AgcDriver::Graphics {

class RefreshedRanges {
public:
    using Span = std::pair<std::uint64_t, std::uint64_t>;

    std::vector<Span> Advance(const GuestAllocations::Lease& lease) {
        std::unordered_map<const void*, std::size_t> known;
        known.reserve(blocks.size());
        for (std::size_t index = 0; index < blocks.size(); ++index) known.emplace(blocks[index].identity, index);
        std::vector<std::uint8_t> kept(blocks.size(), 0u);
        std::vector<Block> next;
        std::vector<std::size_t> fresh;
        if (lease.Snapshot() != nullptr) {
            const auto held = lease.Snapshot()->Blocks();
            next.reserve(held.size());
            for (const auto& block : held) {
                const auto found = known.find(block.get());
                if (found != known.end() && kept[found->second] == 0u && SameOwner(blocks[found->second].owner, block)) {
                    kept[found->second] = 1u;
                    next.push_back(std::move(blocks[found->second]));
                    continue;
                }
                Block added{block, block.get(), {}};
                added.ranges.reserve(block->size());
                for (const auto& range : *block) added.ranges.push_back({range->address, range->bytes, range});
                fresh.push_back(next.size());
                next.push_back(std::move(added));
            }
        }
        std::vector<const Entry*> before;
        std::vector<const Entry*> after;
        for (std::size_t index = 0; index < blocks.size(); ++index) {
            if (kept[index] != 0u) continue;
            for (const auto& entry : blocks[index].ranges) before.push_back(&entry);
        }
        for (const auto index : fresh) {
            for (const auto& entry : next[index].ranges) after.push_back(&entry);
        }
        auto spans = Differences(before, after);
        blocks = std::move(next);
        return spans;
    }

    void Clear() { blocks.clear(); }

private:
    struct Entry {
        std::uint64_t address = 0;
        std::uint64_t bytes = 0;
        std::weak_ptr<const GuestAllocations::Range> range;
    };
    struct Block {
        std::weak_ptr<const GuestAllocations::RangeList::Block> owner;
        const void* identity = nullptr;
        std::vector<Entry> ranges;
    };

    template <typename Left, typename Right>
    static bool SameOwner(const Left& left, const Right& right) {
        return !left.owner_before(right) && !right.owner_before(left);
    }

    static std::vector<Span> Differences(const std::vector<const Entry*>& before, const std::vector<const Entry*>& after) {
        std::vector<Span> spans;
        const auto add = [&](const Entry& entry) {
            if (!spans.empty() && entry.address <= spans.back().second) spans.back().second = std::max(spans.back().second, entry.address + entry.bytes);
            else spans.emplace_back(entry.address, entry.address + entry.bytes);
        };
        std::size_t first = 0;
        std::size_t second = 0;
        while (first < before.size() || second < after.size()) {
            if (second == after.size() || (first < before.size() && before[first]->address < after[second]->address)) {
                add(*before[first++]);
            } else if (first == before.size() || after[second]->address < before[first]->address) {
                add(*after[second++]);
            } else {
                if (!SameOwner(before[first]->range, after[second]->range)) {
                    add(*before[first]);
                    add(*after[second]);
                }
                ++first;
                ++second;
            }
        }
        return spans;
    }

    std::vector<Block> blocks;
};

}

#endif
