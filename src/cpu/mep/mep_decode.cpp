// The instruction handlers and the decoder built from mep_insn.inc.
#include <array>
#include <bit>
#include <climits>
#include <cstdint>
#include <vector>

#include "cpu/mep/mep.h"

namespace vitaemu {
namespace {

constexpr std::uint32_t sext(std::uint32_t value, unsigned bits) {
    const std::uint32_t sign = 1u << (bits - 1);
    value &= (sign << 1) - 1;
    return (value ^ sign) - sign;
}
constexpr std::uint32_t sra(std::uint32_t value, unsigned amount) {
    return static_cast<std::uint32_t>(static_cast<std::int64_t>(static_cast<std::int32_t>(value)) >> amount);
}
constexpr std::uint32_t clz32(std::uint32_t value) { return static_cast<std::uint32_t>(std::countl_zero(value)); }
constexpr std::uint64_t smul(std::uint32_t a, std::uint32_t b) {
    return static_cast<std::uint64_t>(static_cast<std::int64_t>(static_cast<std::int32_t>(a)) * static_cast<std::int32_t>(b));
}
constexpr std::uint64_t umul(std::uint32_t a, std::uint32_t b) { return static_cast<std::uint64_t>(a) * b; }
constexpr std::uint32_t saturate(std::int64_t value) {
    return static_cast<std::uint32_t>(value > INT32_MAX ? INT32_MAX : value < INT32_MIN ? INT32_MIN : value);
}

// Pattern strings: 16 bits, '_' ignored, anything but 0 and 1 is an operand bit.
constexpr std::uint32_t pattern_bits(const char* p) {
    std::uint32_t n = 0;
    for (; *p; ++p)
        n += *p != '_';
    return n;
}
constexpr std::uint32_t pattern_value(const char* p, bool mask) {
    std::uint32_t v = 0;
    for (; *p; ++p) {
        if (*p == '_')
            continue;
        v <<= 1;
        if (*p == '0' || *p == '1')
            v |= mask ? 1u : static_cast<std::uint32_t>(*p == '1');
    }
    return v;
}

}  // namespace

#define RN c.gpr[(op >> 8) & 15]
#define RM c.gpr[(op >> 4) & 15]
#define RL c.gpr[op & 15]
#define RN3 c.gpr[(op >> 8) & 7]
#define EXT_RL c.gpr[(ext >> 8) & 15]
#define R0 c.gpr[0]
#define SP c.gpr[15]
#define TP c.gpr[13]
#define CR(name) c.ctrl[mepreg::name]
#define PC c.pc_
#define NEXT c.next_pc_
#define SIMM16 sext(ext, 16)
#define IMM5 ((op >> 3) & 31)
#define IMM4 ((op >> 4) & 15)
#define BIT3 (1u << ((op >> 8) & 7))
#define DISP17 sext(ext << 1, 17)
#define TARGET24 (ext << 8 | ((op >> 4) & 0x7F) << 1)
// The upper two of the ten bits are inverted when bit 7 is set, so that the eight bits of
// older cores mean the same.
#define DISP10 sext(ext & 0x80 ? ext ^ 0x300 : ext, 10)
#define DISP12 sext(ext, 12)
#define VN c.vector.reg[(op >> 8) & 15]
#define VFLAGS c.vector.control[Ivc2::kCc]
#define VECTOR(first, second)                 \
    if (!c.media_core) {                      \
        c.reserved_instruction(first, second); \
        return;                               \
    }
// A vector access whose address is stepped after it.
#define STEPPED(first, second, access)                \
    VECTOR(first, second);                            \
    std::uint32_t after = RM;                         \
    if (!step_address(c, second, after)) {            \
        c.reserved_instruction(first, second);        \
        return;                                       \
    }                                                 \
    access;                                           \
    RM = after
#define CSRN (((op & 1) << 4) | ((op >> 4) & 15))

struct MepOps {
    static std::uint64_t hi_lo(MepCpu& c) { return static_cast<std::uint64_t>(CR(hi)) << 32 | CR(lo); }
    static void set_hi_lo(MepCpu& c, std::uint64_t value) {
        CR(hi) = static_cast<std::uint32_t>(value >> 32);
        CR(lo) = static_cast<std::uint32_t>(value);
    }
    // The lowest bits of an address that is not a multiple of the size are ignored.
    static void store_vector(MepCpu& c, std::uint32_t addr, unsigned size, std::uint64_t value) {
        addr &= ~(size - 1);
        const std::uint32_t low = static_cast<std::uint32_t>(value);
        c.store(addr, size == 8 ? 4 : size, size == 1 ? low & 0xFF : size == 2 ? low & 0xFFFF : low);
        if (size == 8)
            c.store(addr + 4, 4, static_cast<std::uint32_t>(value >> 32));
    }
    static std::uint64_t load_vector(MepCpu& c, std::uint32_t addr, unsigned size) {
        addr &= ~(size - 1);
        const std::uint32_t low = c.load(addr, size == 8 ? 4 : size);
        if (size == 8)
            return static_cast<std::uint64_t>(c.load(addr + 4, 4)) << 32 | low;
        return static_cast<std::uint64_t>(static_cast<std::int64_t>(static_cast<std::int32_t>(sext(low, 8 * size))));
    }
    // Where an address goes after its access: on by the displacement, or, in a ring, from the last
    // element back to the first, whatever the displacement. The registers hold the lower halves of
    // both places, and only the bits up to the highest one in either are looked at and replaced.
    // False: bits without a meaning, or a ring that nobody has set.
    static bool step_address(const MepCpu& c, std::uint32_t ext, std::uint32_t& address) {
        const unsigned which = ext >> 10 & 3;
        if (which != 0) {
            const std::uint32_t begin = which == 2 ? CR(mb0) : CR(mb1), end = which == 2 ? CR(me0) : CR(me1);
            if (which == 1 || (begin | end) == 0)
                return false;
            const std::uint32_t mask = 0xFFFFFFFFu >> std::countl_zero(begin | end);
            if ((address & mask) == end) {
                address = (address & ~mask) | begin;
                return true;
            }
        }
        address += DISP10;
        return true;
    }
    static void compare_and_swap(MepCpu& c, std::uint32_t addr, unsigned size, std::uint32_t& rl, std::uint32_t rn) {
        const std::uint32_t expected = rl;
        const std::uint32_t current = c.load(addr, size);
        rl = current;
        // The description writes memory either way: the new value, or what was there.
        c.store(addr, size, expected == current ? rn : current);
    }

#define MEP_INSN(name, p0, p1, ...)                                             \
    static void op_##name(MepCpu& c, std::uint32_t op, std::uint32_t ext) {     \
        (void)c;                                                                \
        (void)op;                                                               \
        (void)ext;                                                              \
        __VA_ARGS__                                                             \
    }
#include "cpu/mep/mep_insn.inc"
#undef MEP_INSN
};

namespace {

#define MEP_INSN(name, p0, p1, ...) \
    static_assert(pattern_bits(p0) == 16 && (pattern_bits(p1) == 0 || pattern_bits(p1) == 16), #name);
#include "cpu/mep/mep_insn.inc"
#undef MEP_INSN

#define MEP_ROW(name, p0, p1, touches)                                          \
    MepInsn{pattern_value(p0, true) | pattern_value(p1, true) << 16,            \
            pattern_value(p0, false) | pattern_value(p1, false) << 16,          \
            static_cast<std::uint8_t>(pattern_bits(p1) ? 4 : 2), touches, #name, &MepOps::op_##name},
#define MEP_INSN(name, p0, p1, ...) MEP_ROW(name, p0, p1, MepTouches::Anything)
#define MEP_ON(name, p0, p1, ...) MEP_ROW(name, p0, p1, MepTouches::Memory)
#define MEP_PLAIN(name, p0, p1, ...) MEP_ROW(name, p0, p1, MepTouches::Registers)
const MepInsn kTable[] = {
#include "cpu/mep/mep_insn.inc"
};
#undef MEP_INSN

constexpr std::int16_t kReserved = -1, kSecondWord = -2;

// For every first halfword: the table row, or one of the two markers above.
struct FirstWordIndex {
    std::array<std::int16_t, 0x10000> row{};
    FirstWordIndex() {
        for (std::uint32_t first = 0; first < 0x10000; first++) {
            std::int16_t found = kReserved;
            int best = -1;
            for (std::size_t i = 0; i < std::size(kTable); i++) {
                const MepInsn& insn = kTable[i];
                if ((first & insn.mask & 0xFFFF) != (insn.match & 0xFFFF))
                    continue;
                if (insn.mask >> 16) {
                    found = kSecondWord;
                    break;
                }
                const int specific = std::popcount(insn.mask);
                if (specific > best) {
                    best = specific;
                    found = static_cast<std::int16_t>(i);
                }
            }
            row[first] = found;
        }
    }
};

// The rows that a first halfword's highest and lowest four bits leave, in the table's order: the
// whole table is too long to go through for every instruction of two halfwords.
struct RowsByGroup {
    std::array<std::vector<const MepInsn*>, 256> rows;
    static unsigned group(std::uint32_t first) { return (first >> 8 & 0xF0) | (first & 0xF); }
    RowsByGroup() {
        for (std::uint32_t g = 0; g < rows.size(); g++) {
            const std::uint32_t first = (g & 0xF0) << 8 | (g & 0xF);
            for (const MepInsn& insn : kTable)
                if (((first ^ insn.match) & insn.mask & 0xF00F) == 0)
                    rows[g].push_back(&insn);
        }
    }
};

const RowsByGroup& groups() {
    static const RowsByGroup built;
    return built;
}

const FirstWordIndex& index() {
    static const FirstWordIndex built;
    return built;
}

}  // namespace

std::span<const MepInsn> mep_table() { return kTable; }

const std::int16_t* mep_first_word_rows() { return index().row.data(); }

int mep_first_word_index(std::uint16_t first) { return index().row[first]; }

bool mep_needs_second_word(std::uint16_t first) { return index().row[first] == kSecondWord; }

const MepInsn* mep_decode(std::uint16_t first, std::uint16_t second) {
    const std::int16_t row = index().row[first];
    if (row >= 0)
        return &kTable[row];
    if (row == kReserved)
        return nullptr;
    const std::uint32_t raw = first | static_cast<std::uint32_t>(second) << 16;
    const MepInsn* found = nullptr;
    int best = -1;
    for (const MepInsn* insn : groups().rows[RowsByGroup::group(first)]) {
        if ((raw & insn->mask) != insn->match)
            continue;
        const int specific = std::popcount(insn->mask);
        if (specific > best) {
            best = specific;
            found = insn;
        }
    }
    return found;
}

}  // namespace vitaemu
