#ifndef CORE_LIBS_PRX_LIBC_INCLUDE_GUESTALLOCATIONS_HPP
#define CORE_LIBS_PRX_LIBC_INCLUDE_GUESTALLOCATIONS_HPP

#include <algorithm>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <memory>
#include <functional>
#include <mutex>
#include <span>
#include <utility>
#include <vector>

namespace GuestAllocations {

struct Range {
    std::uint64_t address;
    std::size_t bytes;
    bool readable;
    bool writable;
    std::uint64_t allocationAddress;
    std::size_t allocationBytes;
    bool releasable = true;
    bool gpu = false;
    std::uint64_t backingSerial = 0;
    bool gpuWritable = false;

    bool HostReadable() const noexcept { return readable || gpu; }
    bool HostWritable() const noexcept { return writable || gpuWritable; }
};

class RangeList {
public:
    using Element = std::shared_ptr<const Range>;
    using Block = std::vector<Element>;

    class const_iterator {
    public:
        using iterator_category = std::random_access_iterator_tag;
        using value_type = Element;
        using difference_type = std::ptrdiff_t;
        using pointer = const Element*;
        using reference = const Element&;

        const_iterator() = default;

        reference operator*() const { return *element; }
        pointer operator->() const { return element; }
        reference operator[](difference_type offset) const { return (*list)[static_cast<std::size_t>(position + offset)]; }
        const_iterator& operator++() {
            ++position;
            if (++element == last) seek();
            return *this;
        }
        const_iterator operator++(int) {
            auto before = *this;
            ++*this;
            return before;
        }
        const_iterator& operator--() {
            --position;
            if (element == first) seek();
            else --element;
            return *this;
        }
        const_iterator operator--(int) {
            auto before = *this;
            --*this;
            return before;
        }
        const_iterator& operator+=(difference_type offset) {
            position += offset;
            if (offset >= first - element && offset < last - element) element += offset;
            else seek();
            return *this;
        }
        const_iterator& operator-=(difference_type offset) { return *this += -offset; }
        friend const_iterator operator+(const_iterator from, difference_type offset) { return from += offset; }
        friend const_iterator operator+(difference_type offset, const_iterator from) { return from += offset; }
        friend const_iterator operator-(const_iterator from, difference_type offset) { return from -= offset; }
        friend difference_type operator-(const const_iterator& left, const const_iterator& right) { return left.position - right.position; }
        friend bool operator==(const const_iterator& left, const const_iterator& right) { return left.position == right.position; }
        friend std::strong_ordering operator<=>(const const_iterator& left, const const_iterator& right) { return left.position <=> right.position; }

    private:
        friend class RangeList;

        const_iterator(const RangeList* list, difference_type position) : list(list), position(position) { seek(); }

        void seek() {
            if (position < 0 || static_cast<std::size_t>(position) >= list->count) {
                element = first = last = nullptr;
                return;
            }
            const auto at = static_cast<std::size_t>(position);
            const auto block = list->blockOf(at);
            first = list->blocks[block]->data();
            last = first + list->blocks[block]->size();
            element = first + (at - list->starts[block]);
        }

        const RangeList* list = nullptr;
        difference_type position = 0;
        const Element* element = nullptr;
        const Element* first = nullptr;
        const Element* last = nullptr;
    };

    RangeList() = default;
    explicit RangeList(Block ranges) {
        if (!ranges.empty()) append(std::make_shared<const Block>(std::move(ranges)));
    }
    explicit RangeList(std::vector<std::shared_ptr<const Block>> parts) {
        blocks.reserve(parts.size());
        starts.reserve(parts.size());
        for (auto& part : parts) append(std::move(part));
    }

    const_iterator begin() const { return {this, 0}; }
    const_iterator end() const { return {this, static_cast<std::ptrdiff_t>(count)}; }
    std::size_t size() const { return count; }
    bool empty() const { return count == 0; }
    const Element& operator[](std::size_t index) const {
        const auto block = blockOf(index);
        return (*blocks[block])[index - starts[block]];
    }
    const Element& front() const { return blocks.front()->front(); }
    const Element& back() const { return blocks.back()->back(); }
    std::span<const std::shared_ptr<const Block>> Blocks() const { return blocks; }

private:
    void append(std::shared_ptr<const Block> block) {
        if (block == nullptr || block->empty()) return;
        starts.push_back(count);
        count += block->size();
        blocks.push_back(std::move(block));
    }

    std::size_t blockOf(std::size_t index) const {
        return static_cast<std::size_t>(std::upper_bound(starts.begin(), starts.end(), index) - starts.begin()) - 1;
    }

    std::vector<std::shared_ptr<const Block>> blocks;
    std::vector<std::size_t> starts;
    std::size_t count = 0;
};

class Lease {
public:
    using Ranges = std::vector<std::shared_ptr<const Range>>;
    using value_type = Ranges::value_type;
    using const_iterator = RangeList::const_iterator;
    using iterator = const_iterator;

    Lease() = default;
    explicit Lease(std::shared_ptr<const RangeList> ranges) : ranges(std::move(ranges)) {}

    const_iterator begin() const { return held().begin(); }
    const_iterator end() const { return held().end(); }
    std::size_t size() const { return held().size(); }
    bool empty() const { return held().empty(); }
    const value_type& operator[](std::size_t index) const { return held()[index]; }
    const value_type& front() const { return held().front(); }
    const value_type& back() const { return held().back(); }
    void clear() { ranges.reset(); }
    const std::shared_ptr<const RangeList>& Snapshot() const { return ranges; }

private:
    const RangeList& held() const {
        static const RangeList none;
        return ranges != nullptr ? *ranges : none;
    }

    std::shared_ptr<const RangeList> ranges;
};
using Mapped = std::vector<std::weak_ptr<const Range>>;

extern "C" {
void* GuestAllocationsBegin_nid_postfix();
void GuestAllocationsRegisterMainImage_nid_postfix(void* mutation);
void GuestAllocationsRegisterImage_nid_postfix(void* mutation, const void* image);
void GuestAllocationsUnregisterImage_nid_postfix(void* mutation, const void* image);
void GuestAllocationsEnd_nid_postfix(void* mutation) noexcept;
void GuestAllocationsAdd_nid_postfix(void* mutation, void* pointer, std::size_t bytes, bool readable, bool writable, bool gpu);
void GuestAllocationsAddGpu_nid_no_patch(void* mutation, void* pointer, std::size_t bytes, bool readable, bool writable, bool gpu, bool gpuWritable);
void GuestAllocationsRequireUnpinned_nid_postfix(void* mutation, const void* pointer, std::size_t bytes);
void GuestAllocationsRequireAvailable_nid_postfix(void* mutation, const void* pointer, std::size_t bytes);
bool GuestAllocationsCovers_nid_postfix(void* mutation, const void* pointer, std::size_t bytes);
void GuestAllocationsTrimToRegistered_nid_postfix(void* mutation, std::size_t page, const void** pointer, std::size_t* bytes);
void GuestAllocationsGuestPages_nid_postfix(std::uintptr_t address, std::size_t bytes, std::size_t page, std::uintptr_t* first, std::uintptr_t* end);
bool GuestAllocationsOverlaps_nid_postfix(void* mutation, const void* pointer, std::size_t bytes);
bool GuestAllocationsForRegistered_nid_postfix(void* mutation, const void* pointer, std::size_t bytes, const std::function<void(const void*, std::size_t)>& visit);
Range GuestAllocationsFind_nid_postfix(void* mutation, const void* pointer);
std::size_t GuestAllocationsUsableSize_nid_no_patch(const void* pointer);
void GuestAllocationsRemove_nid_postfix(void* mutation, const void* pointer);
void GuestAllocationsProtect_nid_postfix(void* mutation, const void* pointer, std::size_t bytes, bool readable, bool writable, bool gpu, const std::function<void()>& apply);
void GuestAllocationsProtectGpu_nid_no_patch(void* mutation, const void* pointer, std::size_t bytes, bool readable, bool writable, bool gpu, bool gpuWritable, const std::function<void()>& apply);
void GuestAllocationsUnmap_nid_postfix(void* mutation, const void* pointer, std::size_t bytes, const std::function<void(const void*, std::size_t, const void*, bool)>& apply);
Lease GuestAllocationsAcquire_nid_postfix();
Lease GuestAllocationsAcquireMapped_nid_no_patch(const Mapped& mapped);
Lease GuestAllocationsAcquireAll_nid_postfix();
Lease GuestAllocationsAcquireRegistered_nid_postfix();
std::uint64_t GuestAllocationsRegisteredReadableEnd_nid_postfix(std::uint64_t address, std::uint64_t bytes, std::vector<Range>* pieces);
std::shared_ptr<const Range> GuestAllocationsLookup_nid_postfix(std::uintptr_t address, bool next);
void GuestAllocationsLookupEach_nid_postfix(const std::uintptr_t* addresses, std::size_t count, std::shared_ptr<const Range>* ranges);
// Changes whenever a mutation ends, so callers can cache facts about guest mappings between changes.
std::uint64_t GuestAllocationsGeneration_nid_postfix();
std::uint64_t GuestAllocationsMapGeneration_nid_postfix();
// Precise invalidation for such caches: the callback runs, after the generation changed, for every
// range whose mapping or protection changed (registry mutations and guest heap decommits).
void GuestAllocationsSetInvalidator_nid_postfix(void (*callback)(std::uintptr_t address, std::size_t bytes));
void GuestAllocationsInvalidate_nid_postfix(std::uintptr_t address, std::size_t bytes);
bool GuestAllocationsChangesSince_nid_no_patch(std::uint64_t since, std::vector<std::pair<std::uint64_t, std::uint64_t>>& spans, std::uint64_t& current, std::vector<std::pair<std::uint64_t, std::uint64_t>>* retiring = nullptr);
// A mutation of a range that GPU work still leases waits for the lease (RequireUnpinned). The
// waiter, set by the GPU driver, is called on the mutating thread with the registry lock released
// and finishes the GPU work that holds leases; it returns whether it finished any (a round that found
// nothing to wait for counts against the same bound as a plain spin). Without one the mutation spins
// until the lease is dropped by another thread.
void GuestAllocationsSetPinWaiter_nid_postfix(bool (*callback)(std::uintptr_t address, std::size_t bytes));
void GuestAllocationsSetGpuMapObserver_nid_postfix(void (*callback)(const Mapped& ranges, std::uint64_t generation));
void GuestAllocationsSetUnmapObserver_nid_postfix(void (*callback)(std::uintptr_t address, std::size_t bytes));
bool GuestAllocationsUnmapObservedForTest_nid_postfix();
void GuestAllocationsNoteGpuMapping_nid_postfix(void* mutation, const void* pointer, std::size_t bytes);
}

class Mutation {
public:
    Mutation() : handle(GuestAllocationsBegin_nid_postfix()) {}
    ~Mutation() { GuestAllocationsEnd_nid_postfix(handle); }
    Mutation(const Mutation&) = delete;
    Mutation& operator=(const Mutation&) = delete;
    void RegisterMainImage() { GuestAllocationsRegisterMainImage_nid_postfix(handle); }
    void RegisterImage(const void* image) { GuestAllocationsRegisterImage_nid_postfix(handle, image); }
    void UnregisterImage(const void* image) { GuestAllocationsUnregisterImage_nid_postfix(handle, image); }
    void Add(void* pointer, std::size_t bytes, bool readable, bool writable, bool gpu) { GuestAllocationsAdd_nid_postfix(handle, pointer, bytes, readable, writable, gpu); }
    void Add(void* pointer, std::size_t bytes, bool readable, bool writable, bool gpu, bool gpuWritable) { GuestAllocationsAddGpu_nid_no_patch(handle, pointer, bytes, readable, writable, gpu, gpuWritable); }
    void RequireUnpinned(const void* pointer, std::size_t bytes) const { GuestAllocationsRequireUnpinned_nid_postfix(handle, pointer, bytes); }
    void RequireAvailable(const void* pointer, std::size_t bytes) const { GuestAllocationsRequireAvailable_nid_postfix(handle, pointer, bytes); }
    bool Covers(const void* pointer, std::size_t bytes) const { return GuestAllocationsCovers_nid_postfix(handle, pointer, bytes); }
    void TrimToRegistered(std::size_t page, const void*& pointer, std::size_t& bytes) const { GuestAllocationsTrimToRegistered_nid_postfix(handle, page, &pointer, &bytes); }
    bool Overlaps(const void* pointer, std::size_t bytes) const { return GuestAllocationsOverlaps_nid_postfix(handle, pointer, bytes); }
    bool ForRegistered(const void* pointer, std::size_t bytes, const std::function<void(const void*, std::size_t)>& visit) const { return GuestAllocationsForRegistered_nid_postfix(handle, pointer, bytes, visit); }
    Range Find(const void* pointer) const { return GuestAllocationsFind_nid_postfix(handle, pointer); }
    void Remove(const void* pointer) { GuestAllocationsRemove_nid_postfix(handle, pointer); }
    void Unmap(const void* pointer, std::size_t bytes, const std::function<void(const void*, std::size_t, const void*, bool)>& apply) { GuestAllocationsUnmap_nid_postfix(handle, pointer, bytes, apply); }
    void Protect(const void* pointer, std::size_t bytes, bool readable, bool writable, bool gpu, const std::function<void()>& apply) { GuestAllocationsProtect_nid_postfix(handle, pointer, bytes, readable, writable, gpu, apply); }
    void Protect(const void* pointer, std::size_t bytes, bool readable, bool writable, bool gpu, bool gpuWritable, const std::function<void()>& apply) { GuestAllocationsProtectGpu_nid_no_patch(handle, pointer, bytes, readable, writable, gpu, gpuWritable, apply); }
    void NoteGpuMapping(const void* pointer, std::size_t bytes) { GuestAllocationsNoteGpuMapping_nid_postfix(handle, pointer, bytes); }

private:
    void* handle;
};

}

#endif
