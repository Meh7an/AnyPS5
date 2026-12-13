#define SPV_ENABLE_UTILITY_CODE
#include <spirv/unified1/spirv.hpp>
#include "prx/libSceAgcDriver/Graphics/include/SpirvStoreReach.hpp"
#include <algorithm>
#include <array>
#include <set>
#include <string_view>

namespace AgcDriver::Graphics {

namespace {

constexpr std::uint64_t GuestAddressEnd = std::uint64_t{1} << 48u;
constexpr std::uint32_t RangeBudget = 4096;
constexpr std::uint32_t ConditionDepth = 64;
constexpr std::uint32_t SumDepth = 4;
constexpr std::uint32_t ClampDepth = 2;
constexpr std::uint32_t CallDepth = 8;
constexpr std::uint32_t MissingWord = 0xfffffffeu;
constexpr std::string_view StoreHelperName = "store_formatted_gpu_buffer_x";

std::uint64_t widest(std::uint32_t width) {
    return width >= 64u ? std::numeric_limits<std::uint64_t>::max() : (std::uint64_t{1} << width) - 1u;
}

}

SpirvStoreReach::SpirvStoreReach(std::span<const std::uint32_t> module) : words(module) {
    if (words.size() < 5 || words[0] != spv::MagicNumber || words[3] > words.size()) {
        valid = false;
        return;
    }
    offsets.resize(words[3]);
    blocks.resize(words[3]);
    types.resize(words[3]);
    read();
}

void SpirvStoreReach::enter(std::uint32_t target, std::uint32_t condition, bool taken) {
    if (target >= offsets.size()) {
        valid = false;
        return;
    }
    auto& entry = entries[target];
    if (offsets[target] != 0) {
        ++entry.later;
        return;
    }
    ++entry.forward;
    entry.from = block;
    entry.condition = condition;
    entry.taken = taken;
}

void SpirvStoreReach::read() {
    std::uint32_t function = 0;
    std::uint32_t parameter = 0;
    for (std::size_t at = 5; at < words.size() && valid;) {
        const auto count = words[at] >> 16u;
        const auto opcode = words[at] & 0xffffu;
        if (count == 0 || at + count > words.size()) {
            valid = false;
            return;
        }
        const auto operands = words.subspan(at, count);
        if (opcode == spv::OpName && count > 2) {
            const std::string_view text(reinterpret_cast<const char*>(operands.data() + 2), (count - 2u) * sizeof(std::uint32_t));
            const auto name = text.substr(0, text.find('\0'));
            if (name.starts_with(StoreHelperName)) storeHelpers.insert(operands[1]);
            if (name == "buffers") buffers = buffers == 0 ? operands[1] : ~0u;
            if (name == "flattened_srt") constants = constants == 0 ? operands[1] : ~0u;
            if (name == "vsharp") pushData = pushData == 0 ? operands[1] : ~0u;
        }
        bool hasResult = false;
        bool hasType = false;
        spv::HasResultAndType(static_cast<spv::Op>(opcode), &hasResult, &hasType);
        const std::size_t resultAt = hasType ? 2u : 1u;
        if (hasResult) {
            if (count <= resultAt || operands[resultAt] >= offsets.size()) {
                valid = false;
                return;
            }
            const auto id = operands[resultAt];
            if (opcode == spv::OpLabel) {
                block = id;
                functions[id] = function;
            }
            offsets[id] = static_cast<std::uint32_t>(at);
            blocks[id] = block;
            if (hasType) types[id] = operands[1];
            if (opcode == spv::OpFunction) {
                function = id;
                parameter = 0;
                block = 0;
            }
            if (opcode == spv::OpFunctionParameter) parameters[id] = {function, parameter++};
            if (opcode == spv::OpFunctionCall && count > 3) calls[operands[3]].push_back(id);
        }
        if ((opcode == spv::OpSelectionMerge || opcode == spv::OpLoopMerge) && count > 1) headers[operands[1]] = block;
        if (opcode == spv::OpLoopMerge) loops.insert(block);
        if (opcode == spv::OpBranch && count == 2) enter(operands[1], 0, false);
        if (opcode == spv::OpBranchConditional && count >= 4) {
            enter(operands[2], operands[1], true);
            enter(operands[3], operands[1], false);
        }
        if (opcode == spv::OpSwitch && count > 2) {
            enter(operands[2], 0, false);
            const auto selector = operands[1] < types.size() ? width(operands[1]) : 0u;
            const std::size_t literal = selector > 32u ? 2u : 1u;
            for (std::size_t target = 3u + literal; target < count; target += literal + 1u) enter(operands[target], 0, false);
        }
        at += count;
    }
}

std::span<const std::uint32_t> SpirvStoreReach::instruction(std::uint32_t id) const {
    if (id >= offsets.size() || offsets[id] == 0) return {};
    return words.subspan(offsets[id], words[offsets[id]] >> 16u);
}

std::span<const std::uint32_t> SpirvStoreReach::instruction(std::uint32_t id, std::uint32_t opcode, std::size_t size) const {
    const auto found = instruction(id);
    if (found.size() != size || (found[0] & 0xffffu) != opcode) return {};
    return found;
}

std::uint32_t SpirvStoreReach::width(std::uint32_t id) const {
    const auto type = id < types.size() ? instruction(types[id], spv::OpTypeInt, 4u) : std::span<const std::uint32_t>{};
    return type.empty() ? 64u : type[2];
}

std::optional<std::uint64_t> SpirvStoreReach::constant(std::uint32_t id) const {
    const auto found = instruction(id);
    if (found.size() < 4 || (found[0] & 0xffffu) != spv::OpConstant || instruction(types[id], spv::OpTypeInt, 4u).empty()) return std::nullopt;
    const auto bits = width(id);
    if (bits == 32u && found.size() == 4) return found[3];
    if (bits == 64u && found.size() == 5) return found[3] | static_cast<std::uint64_t>(found[4]) << 32u;
    return std::nullopt;
}

std::span<const std::uint32_t> SpirvStoreReach::addressLookup(std::uint32_t pointer) const {
    const auto converted = instruction(pointer, spv::OpConvertUToPtr, 4u);
    if (converted.empty()) return {};
    const auto lookup = [&](std::uint32_t id) -> std::span<const std::uint32_t> {
        const auto call = instruction(id, spv::OpFunctionCall, 7u);
        if (call.empty() || width(id) != 64u || width(call[4]) != 64u || width(call[5]) != 32u || width(call[6]) != 32u) return {};
        return call;
    };
    if (const auto call = lookup(converted[3]); !call.empty()) return call;
    const auto offset = instruction(converted[3], spv::OpIAdd, 5u);
    if (offset.empty()) return {};
    if (constant(offset[4])) return lookup(offset[3]);
    return constant(offset[3]) ? lookup(offset[4]) : std::span<const std::uint32_t>{};
}

void SpirvStoreReach::learn(Facts& facts, std::uint32_t condition, bool value, std::uint32_t depth) const {
    if (condition == 0 || depth == 0 || !facts.emplace(condition, value).second) return;
    if (const auto inverted = instruction(condition, spv::OpLogicalNot, 4u); !inverted.empty()) learn(facts, inverted[3], !value, depth - 1u);
    const auto joined = instruction(condition, value ? spv::OpLogicalAnd : spv::OpLogicalOr, 5u);
    if (joined.empty()) return;
    learn(facts, joined[3], value, depth - 1u);
    learn(facts, joined[4], value, depth - 1u);
}

SpirvStoreReach::Facts SpirvStoreReach::factsIn(std::uint32_t inside) const {
    Facts facts;
    for (auto current = inside; current != 0;) {
        std::uint32_t before = 0;
        if (const auto header = headers.find(current); header != headers.end()) {
            before = header->second;
        } else {
            const auto entry = entries.find(current);
            if (entry == entries.end() || entry->second.forward != 1 || (entry->second.later != 0 && !loops.contains(current))) break;
            learn(facts, entry->second.condition, entry->second.taken, ConditionDepth);
            before = entry->second.from;
        }
        if (before == 0 || offsets[before] >= offsets[current]) break;
        current = before;
    }
    return facts;
}

std::optional<SpirvStoreReach::Clamp> SpirvStoreReach::clamp(std::uint32_t id, std::uint32_t depth) const {
    const auto selected = instruction(id, spv::OpSelect, 6u);
    if (depth == 0 || selected.empty() || width(id) != 32u) return std::nullopt;
    const auto compared = instruction(selected[3]);
    if (compared.size() != 5 || compared[3] != selected[4] || compared[4] != selected[5]) return std::nullopt;
    const auto opcode = compared[0] & 0xffffu;
    if (opcode != spv::OpULessThan && opcode != spv::OpUGreaterThan) return std::nullopt;
    const auto first = constant(selected[4]);
    const auto bound = first ? first : constant(selected[5]);
    if (!bound) return std::nullopt;
    const bool minimum = opcode == spv::OpULessThan;
    Clamp found{static_cast<std::uint32_t>(*bound), first ? selected[5] : selected[4], minimum};
    if (const auto inner = clamp(found.value, depth - 1u); inner && inner->minimum == minimum) {
        found.bound = minimum ? std::min(found.bound, inner->bound) : std::max(found.bound, inner->bound);
        found.value = inner->value;
    }
    return found;
}

void SpirvStoreReach::sum(std::uint32_t id, bool added, std::uint32_t depth, std::vector<Term>& terms) const {
    const auto plus = instruction(id, spv::OpIAdd, 5u);
    const auto minus = instruction(id, spv::OpISub, 5u);
    if (depth == 0 || (plus.empty() && minus.empty())) {
        terms.push_back({id, added});
        return;
    }
    const auto operands = plus.empty() ? minus : plus;
    sum(operands[3], added, depth - 1u, terms);
    sum(operands[4], plus.empty() ? !added : added, depth - 1u, terms);
}

std::optional<SpirvStoreReach::Range> SpirvStoreReach::median(std::uint32_t id) const {
    if (width(id) != 32u) return std::nullopt;
    std::vector<Term> terms;
    sum(id, true, SumDepth, terms);
    std::uint32_t bounds = 0;
    std::uint32_t value = 0;
    std::optional<Clamp> minimum;
    std::optional<Clamp> maximum;
    for (const auto& term : terms) {
        if (const auto known = constant(term.id)) {
            bounds += term.added ? static_cast<std::uint32_t>(*known) : 0u - static_cast<std::uint32_t>(*known);
            continue;
        }
        if (term.added) {
            if (value != 0) return std::nullopt;
            value = term.id;
            continue;
        }
        const auto clamped = clamp(term.id, ClampDepth);
        if (!clamped) return std::nullopt;
        auto& side = clamped->minimum ? minimum : maximum;
        if (side) return std::nullopt;
        side = clamped;
    }
    if (value == 0 || !minimum || !maximum || minimum->value != value || maximum->value != value) return std::nullopt;
    if (minimum->bound > maximum->bound || bounds != minimum->bound + maximum->bound) return std::nullopt;
    return Range{minimum->bound, maximum->bound};
}

SpirvStoreReach::Range SpirvStoreReach::range(std::uint32_t id, const Facts& facts, std::uint32_t& budget) const {
    const Range any{0, widest(width(id))};
    const auto found = instruction(id);
    if (budget == 0 || found.empty()) return any;
    --budget;
    if (const auto known = constant(id)) return {*known, *known};
    switch (found[0] & 0xffffu) {
        case spv::OpUConvert: {
            const auto source = range(found[3], facts, budget);
            return source.high <= any.high ? source : any;
        }
        case spv::OpSelect: {
            if (const auto fact = facts.find(found[3]); fact != facts.end()) return range(found[fact->second ? 4 : 5], facts, budget);
            const auto first = range(found[4], facts, budget);
            const auto second = range(found[5], facts, budget);
            return {std::min(first.low, second.low), std::max(first.high, second.high)};
        }
        case spv::OpISub: return median(id).value_or(any);
        case spv::OpIAdd: {
            if (const auto between = median(id)) return *between;
            const auto first = range(found[3], facts, budget);
            const auto second = range(found[4], facts, budget);
            return first.high <= any.high - second.high ? Range{first.low + second.low, first.high + second.high} : any;
        }
        case spv::OpShiftLeftLogical: {
            const auto shift = constant(found[4]);
            if (!shift || *shift >= width(id)) return any;
            const auto source = range(found[3], facts, budget);
            return source.high <= any.high >> *shift ? Range{source.low << *shift, source.high << *shift} : any;
        }
        case spv::OpBitwiseOr: {
            const auto first = range(found[3], facts, budget);
            const auto second = range(found[4], facts, budget);
            const auto disjoint = [&](std::uint32_t shifted, const Range& below) {
                const auto high = instruction(shifted, spv::OpShiftLeftLogical, 5u);
                const auto shift = high.empty() ? std::nullopt : constant(high[4]);
                return shift && *shift < 64u && below.high >> *shift == 0;
            };
            if ((disjoint(found[3], second) || disjoint(found[4], first)) && first.high <= any.high - second.high) return {first.low + second.low, first.high + second.high};
            return {std::max(first.low, second.low), any.high};
        }
        case spv::OpFunctionParameter: {
            const auto parameter = parameters.find(id);
            const auto callers = parameter == parameters.end() ? calls.end() : calls.find(parameter->second.function);
            if (callers == calls.end()) return any;
            Range passed{any.high, 0};
            for (const auto call : callers->second) {
                const auto arguments = instruction(call);
                if (arguments.size() <= 4u + parameter->second.index) return any;
                const auto argument = range(arguments[4u + parameter->second.index], factsIn(blocks[call]), budget);
                passed = {std::min(passed.low, argument.low), std::max(passed.high, argument.high)};
            }
            return passed;
        }
        default: return any;
    }
}

std::uint32_t SpirvStoreReach::plain(std::uint32_t id) const {
    for (;;) {
        std::span<const std::uint32_t> same;
        if (same.empty()) same = binary(id, spv::OpBitwiseOr, 0u);
        if (same.empty()) same = binary(id, spv::OpShiftRightLogical, 0u);
        if (same.empty()) same = binary(id, spv::OpIAdd, 0u);
        if (same.empty()) same = binary(id, spv::OpBitwiseAnd, ~0u);
        if (same.empty()) return id;
        id = same[3];
    }
}

std::span<const std::uint32_t> SpirvStoreReach::binary(std::uint32_t id, std::uint32_t opcode, std::uint32_t right) const {
    const auto found = instruction(id, opcode, 5u);
    return !found.empty() && width(id) == 32u && constant(found[4]) == right ? found : std::span<const std::uint32_t>{};
}

std::span<const std::uint32_t> SpirvStoreReach::bits(std::uint32_t id, std::uint32_t offset, std::uint32_t count) const {
    const auto found = instruction(id, spv::OpBitFieldUExtract, 6u);
    return !found.empty() && constant(found[4]) == offset && constant(found[5]) == count ? found : std::span<const std::uint32_t>{};
}

std::optional<SpirvStoreReach::ConstantWord> SpirvStoreReach::constantWord(std::uint32_t id) const {
    const auto load = instruction(plain(id));
    if (load.size() < 4 || (load[0] & 0xffffu) != spv::OpLoad) return std::nullopt;
    const auto chain = instruction(load[3], spv::OpAccessChain, 6u);
    if (chain.empty() || constant(chain[4]) != 0u || (chain[3] != constants && chain[3] != pushData)) return std::nullopt;
    const auto index = constant(chain[5]);
    return index ? std::optional(ConstantWord{static_cast<std::uint32_t>(*index), chain[3] == pushData}) : std::nullopt;
}

std::optional<SpirvStoreReach::BufferWord> SpirvStoreReach::bufferWord(std::uint32_t id) const {
    const auto load = instruction(plain(id));
    if (load.size() < 4 || (load[0] & 0xffffu) != spv::OpLoad) return std::nullopt;
    const auto chain = instruction(load[3], spv::OpAccessChain, 6u);
    if (chain.empty() || constant(chain[4]) != 0u) return std::nullopt;
    const auto block = instruction(chain[3], spv::OpAccessChain, 5u);
    if (block.empty() || buffers == 0 || block[3] != buffers) return std::nullopt;
    const auto buffer = constant(block[4]);
    const auto chosen = instruction(chain[5], spv::OpSelect, 6u);
    if (!buffer || chosen.empty() || constant(chosen[5]) != MissingWord) return std::nullopt;
    const auto index = instruction(chosen[4], spv::OpIAdd, 5u);
    if (index.empty()) return std::nullopt;
    const auto bytes = binary(index[3], spv::OpShiftRightLogical, 2u);
    if (bytes.empty() || binary(index[4], spv::OpShiftRightLogical, 2u).empty()) return std::nullopt;
    BufferWord word{static_cast<std::uint32_t>(*buffer), bytes[3], 0u};
    for (;;) {
        word.address = plain(word.address);
        if (const auto aligned = binary(word.address, spv::OpBitwiseAnd, ~3u); !aligned.empty()) {
            word.address = aligned[3];
            continue;
        }
        const auto sum = instruction(word.address, spv::OpIAdd, 5u);
        const auto added = sum.empty() ? std::nullopt : constant(sum[4]);
        if (!added) return word;
        word.offset += static_cast<std::uint32_t>(*added);
        word.address = sum[3];
    }
}

std::optional<StoreTableNumber> SpirvStoreReach::recordWord(const BufferWord& word) const {
    StoreTableNumber number{word.buffer, 0u, false, word.offset, 0u};
    auto address = word.address;
    const auto chosen = instruction(address, spv::OpSelect, 6u);
    if (chosen.empty()) return std::nullopt;
    const auto swizzled = instruction(chosen[3], spv::OpLogicalAnd, 5u);
    if (swizzled.empty()) return std::nullopt;
    const auto fieldSet = [&](std::uint32_t id, std::uint32_t offset, std::uint32_t count) -> std::optional<ConstantWord> {
        const auto compared = instruction(id, spv::OpINotEqual, 5u);
        if (compared.empty() || constant(compared[4]) != 0u) return std::nullopt;
        const auto field = bits(compared[3], offset, count);
        return field.empty() ? std::nullopt : constantWord(field[3]);
    };
    const auto stride = fieldSet(swizzled[3], 16u, 14u);
    if (!stride || fieldSet(swizzled[4], 31u, 1u) != stride) return std::nullopt;
    number.strideWord = stride->index;
    number.stridePushed = stride->pushed;
    address = plain(chosen[5]);
    if (const auto sum = instruction(address, spv::OpIAdd, 5u); !sum.empty()) {
        const auto added = constant(sum[4]);
        if (!added) return std::nullopt;
        number.offset += static_cast<std::uint32_t>(*added);
        address = plain(sum[3]);
    }
    const auto product = instruction(address, spv::OpIMul, 5u);
    if (product.empty()) return std::nullopt;
    const auto size = bits(product[4], 16u, 14u);
    return !size.empty() && constantWord(size[3]) == stride ? std::optional(number) : std::nullopt;
}

bool SpirvStoreReach::numbers(std::uint32_t id, StoreTable& table) const {
    std::set<Component> seen;
    std::vector<Component> open{{id, 0u, ~0u, false}};
    while (!open.empty()) {
        auto value = open.back();
        open.pop_back();
        if (!value.member) value.id = plain(value.id);
        if (!seen.insert(value).second) continue;
        if (seen.size() > RangeBudget) return false;
        const auto found = instruction(value.id);
        if (found.empty()) return false;
        const auto next = [&](std::uint32_t source) { open.push_back({source, value.index, value.mask, value.member}); };
        switch (found[0] & 0xffffu) {
            case spv::OpConstantNull: table.constants.push_back(0u); continue;
            case spv::OpConstant: {
                const auto known = constant(value.id);
                if (!known || value.member) return false;
                table.constants.push_back(static_cast<std::uint32_t>(*known) & value.mask);
                continue;
            }
            case spv::OpPhi:
                for (std::size_t at = 3; at + 1 < found.size(); at += 2) next(found[at]);
                continue;
            case spv::OpSelect:
                next(found[4]);
                next(found[5]);
                continue;
            case spv::OpGroupNonUniformShuffle:
            case spv::OpGroupNonUniformBroadcast:
            case spv::OpGroupNonUniformBroadcastFirst:
                if (found.size() < 5) return false;
                next(found[4]);
                continue;
            case spv::OpCompositeExtract:
                if (found.size() != 5 || value.member) return false;
                open.push_back({found[3], found[4], value.mask, true});
                continue;
            case spv::OpCompositeConstruct:
            case spv::OpConstantComposite:
                if (!value.member || found.size() <= 3u + value.index) return false;
                open.push_back({found[3u + value.index], 0u, value.mask, false});
                continue;
            case spv::OpBitwiseAnd: {
                const auto left = constant(found[3]);
                const auto mask = left ? left : constant(found[4]);
                if (!mask || value.member) return false;
                open.push_back({found[left ? 4 : 3], 0u, value.mask & static_cast<std::uint32_t>(*mask), false});
                continue;
            }
            case spv::OpLoad: {
                const auto word = value.member ? std::nullopt : bufferWord(value.id);
                auto record = word ? recordWord(*word) : std::nullopt;
                if (!record) return false;
                record->mask = value.mask;
                if (std::ranges::find(table.numbers, *record) == table.numbers.end()) table.numbers.push_back(*record);
                continue;
            }
            default: return false;
        }
    }
    std::ranges::sort(table.constants);
    table.constants.erase(std::ranges::unique(table.constants).begin(), table.constants.end());
    return true;
}

std::optional<StoreTable> SpirvStoreReach::table(std::uint32_t call) const {
    const auto found = instruction(call, spv::OpFunctionCall, 15u);
    if (found.empty()) return std::nullopt;
    const auto base = instruction(found[4], spv::OpBitwiseOr, 5u);
    if (base.empty()) return std::nullopt;
    const auto low = instruction(base[3], spv::OpUConvert, 4u);
    const auto shifted = instruction(base[4], spv::OpShiftLeftLogical, 5u);
    if (low.empty() || shifted.empty() || constant(shifted[4]) != 32u) return std::nullopt;
    const auto high = instruction(shifted[3], spv::OpUConvert, 4u);
    const auto address = high.empty() ? std::span<const std::uint32_t>{} : bits(high[3], 0u, 16u);
    const auto stride = bits(found[6], 16u, 14u);
    const auto offset = constant(found[11]);
    const auto added = constant(found[12]);
    if (address.empty() || stride.empty() || plain(address[3]) != plain(stride[3]) || !offset || !added) return std::nullopt;
    const std::array parts{low[3], address[3], found[5], found[7]};
    std::array<BufferWord, 4> descriptor{};
    for (std::uint32_t index = 0; index < parts.size(); ++index) {
        const auto word = bufferWord(parts[index]);
        if (!word) return std::nullopt;
        descriptor[index] = *word;
        if (word->buffer != descriptor[0].buffer || word->address != descriptor[0].address || word->offset != descriptor[0].offset + index * 4u) return std::nullopt;
    }
    const auto number = binary(descriptor[0].address, spv::OpShiftLeftLogical, 4u);
    if (number.empty() || descriptor[0].offset != 0u) return std::nullopt;
    StoreTable result{descriptor[0].buffer, static_cast<std::uint32_t>(*offset + *added), {}, {}};
    return numbers(number[3], result) ? std::optional(std::move(result)) : std::nullopt;
}

bool SpirvStoreReach::insideStoreHelper(std::uint32_t function, std::uint32_t depth) const {
    if (storeHelpers.contains(function)) return true;
    const auto callers = calls.find(function);
    if (depth == 0 || callers == calls.end()) return false;
    return std::ranges::all_of(callers->second, [&](std::uint32_t call) {
        const auto from = functions.find(blocks[call]);
        return from != functions.end() && insideStoreHelper(from->second, depth - 1u);
    });
}

std::vector<StoreTable> SpirvStoreReach::Tables(std::span<const std::uint32_t> pointers) const {
    if (!valid || storeHelpers.empty() || pointers.empty()) return {};
    const bool helpersOnly = std::ranges::all_of(pointers, [&](std::uint32_t pointer) {
        const auto function = pointer < blocks.size() ? functions.find(blocks[pointer]) : functions.end();
        return function != functions.end() && insideStoreHelper(function->second, CallDepth);
    });
    if (!helpersOnly) return {};
    std::vector<StoreTable> tables;
    for (const auto helper : storeHelpers) {
        const auto callers = calls.find(helper);
        if (callers == calls.end()) continue;
        for (const auto call : callers->second) {
            auto found = table(call);
            if (!found) return {};
            if (std::ranges::find(tables, *found) == tables.end()) tables.push_back(std::move(*found));
        }
    }
    return tables;
}

bool SpirvStoreReach::LeavesGuestMemory(std::uint32_t pointer) const {
    if (!valid) return false;
    const auto lookup = addressLookup(pointer);
    if (lookup.empty()) return false;
    auto budget = RangeBudget;
    return range(lookup[4], factsIn(blocks[lookup[2]]), budget).low >= GuestAddressEnd;
}

}
