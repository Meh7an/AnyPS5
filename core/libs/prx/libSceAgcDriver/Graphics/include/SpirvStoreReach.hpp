#pragma once
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace AgcDriver::Graphics {

struct StoreTableNumber {
    std::uint32_t buffer = 0;
    std::uint32_t strideWord = 0;
    bool stridePushed = false;
    std::uint32_t offset = 0;
    std::uint32_t mask = 0;

    bool operator==(const StoreTableNumber&) const = default;
};

struct StoreTable {
    std::uint32_t buffer = 0;
    std::uint32_t offset = 0;
    std::vector<std::uint32_t> constants;
    std::vector<StoreTableNumber> numbers;

    bool operator==(const StoreTable&) const = default;
};

class SpirvStoreReach {
public:
    explicit SpirvStoreReach(std::span<const std::uint32_t> module);

    bool LeavesGuestMemory(std::uint32_t pointer) const;
    std::vector<StoreTable> Tables(std::span<const std::uint32_t> pointers) const;

private:
    struct Range {
        std::uint64_t low = 0;
        std::uint64_t high = std::numeric_limits<std::uint64_t>::max();
    };
    struct Entries {
        std::uint32_t forward = 0;
        std::uint32_t later = 0;
        std::uint32_t from = 0;
        std::uint32_t condition = 0;
        bool taken = false;
    };
    struct Clamp {
        std::uint32_t bound = 0;
        std::uint32_t value = 0;
        bool minimum = false;
    };
    struct Term {
        std::uint32_t id = 0;
        bool added = true;
    };
    struct Parameter {
        std::uint32_t function = 0;
        std::uint32_t index = 0;
    };
    struct BufferWord {
        std::uint32_t buffer = 0;
        std::uint32_t address = 0;
        std::uint32_t offset = 0;
    };
    struct ConstantWord {
        std::uint32_t index = 0;
        bool pushed = false;

        bool operator==(const ConstantWord&) const = default;
    };
    struct Component {
        std::uint32_t id = 0;
        std::uint32_t index = 0;
        std::uint32_t mask = 0;
        bool member = false;

        auto operator<=>(const Component&) const = default;
    };
    using Facts = std::unordered_map<std::uint32_t, bool>;

    void read();
    void enter(std::uint32_t target, std::uint32_t condition, bool taken);
    std::span<const std::uint32_t> instruction(std::uint32_t id) const;
    std::span<const std::uint32_t> instruction(std::uint32_t id, std::uint32_t opcode, std::size_t size) const;
    std::uint32_t width(std::uint32_t id) const;
    std::optional<std::uint64_t> constant(std::uint32_t id) const;
    std::span<const std::uint32_t> addressLookup(std::uint32_t pointer) const;
    void learn(Facts& facts, std::uint32_t condition, bool value, std::uint32_t depth) const;
    Facts factsIn(std::uint32_t block) const;
    std::optional<Clamp> clamp(std::uint32_t id, std::uint32_t depth) const;
    void sum(std::uint32_t id, bool added, std::uint32_t depth, std::vector<Term>& terms) const;
    std::optional<Range> median(std::uint32_t id) const;
    Range range(std::uint32_t id, const Facts& facts, std::uint32_t& budget) const;
    std::uint32_t plain(std::uint32_t id) const;
    std::span<const std::uint32_t> binary(std::uint32_t id, std::uint32_t opcode, std::uint32_t right) const;
    std::span<const std::uint32_t> bits(std::uint32_t id, std::uint32_t offset, std::uint32_t count) const;
    std::optional<ConstantWord> constantWord(std::uint32_t id) const;
    std::optional<BufferWord> bufferWord(std::uint32_t id) const;
    std::optional<StoreTableNumber> recordWord(const BufferWord& word) const;
    bool numbers(std::uint32_t id, StoreTable& table) const;
    std::optional<StoreTable> table(std::uint32_t call) const;
    bool insideStoreHelper(std::uint32_t function, std::uint32_t depth) const;

    std::span<const std::uint32_t> words;
    bool valid = true;
    std::uint32_t block = 0;
    std::vector<std::uint32_t> offsets;
    std::vector<std::uint32_t> blocks;
    std::vector<std::uint32_t> types;
    std::unordered_map<std::uint32_t, Entries> entries;
    std::unordered_map<std::uint32_t, std::uint32_t> headers;
    std::unordered_set<std::uint32_t> loops;
    std::unordered_map<std::uint32_t, Parameter> parameters;
    std::unordered_map<std::uint32_t, std::uint32_t> functions;
    std::unordered_set<std::uint32_t> storeHelpers;
    std::uint32_t buffers = 0;
    std::uint32_t constants = 0;
    std::uint32_t pushData = 0;
    std::unordered_map<std::uint32_t, std::vector<std::uint32_t>> calls;
};

}
