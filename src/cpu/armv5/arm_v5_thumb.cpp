#include "cpu/armv5/arm_v5_thumb.h"

#include <array>

namespace vitaemu::armv5 {
namespace {

constexpr std::uint32_t kAlways = 0xE000'0000, kSetsFlags = 1u << 20, kImmediate = 1u << 25;
constexpr std::uint32_t kSp = 13, kLr = 14, kPc = 15;

enum Operation : std::uint32_t {
    kAnd = 0,
    kEor = 1,
    kSub = 2,
    kRsb = 3,
    kAdd = 4,
    kAdc = 5,
    kSbc = 6,
    kTst = 8,
    kCmp = 10,
    kCmn = 11,
    kOrr = 12,
    kMov = 13,
    kBic = 14,
    kMvn = 15,
};

constexpr std::uint32_t data(Operation op, bool flags, std::uint32_t rd, std::uint32_t rn, std::uint32_t operand) {
    return kAlways | std::uint32_t{op} << 21 | (flags ? kSetsFlags : 0) | rn << 16 | rd << 12 | operand;
}
// Eight bits, turned right by twice `turned`.
constexpr std::uint32_t immediate(std::uint32_t value, std::uint32_t turned = 0) {
    return kImmediate | turned << 8 | value;
}
constexpr std::uint32_t kTimesFour = 15;  // `turned` for it
// The register rm shifted by the register rs.
constexpr std::uint32_t by_register(std::uint32_t rm, std::uint32_t kind, std::uint32_t rs) {
    return rs << 8 | kind << 5 | 0x10 | rm;
}

constexpr std::uint32_t kLoad = 1u << 20, kByte = 1u << 22, kBase = 0x0580'0000;  // at [rn, #offset], upwards
constexpr std::uint32_t word_or_byte(std::uint32_t bits, std::uint32_t rd, std::uint32_t rn, std::uint32_t offset) {
    return kAlways | kBase | bits | rn << 16 | rd << 12 | offset;
}
constexpr std::uint32_t half_at(std::uint32_t load, std::uint32_t rd, std::uint32_t rn, std::uint32_t offset) {
    return kAlways | 0x01C0'00B0 | load | rn << 16 | rd << 12 | (offset & 0xF0) << 4 | (offset & 0x0F);
}

// 010000: sixteen operations of two registers.
constexpr std::uint32_t two_registers(std::uint32_t op, std::uint32_t rd, std::uint32_t rm) {
    switch (op) {
    case 0: return data(kAnd, true, rd, rd, rm);
    case 1: return data(kEor, true, rd, rd, rm);
    case 2: return data(kMov, true, rd, 0, by_register(rd, 0, rm));
    case 3: return data(kMov, true, rd, 0, by_register(rd, 1, rm));
    case 4: return data(kMov, true, rd, 0, by_register(rd, 2, rm));
    case 5: return data(kAdc, true, rd, rd, rm);
    case 6: return data(kSbc, true, rd, rd, rm);
    case 7: return data(kMov, true, rd, 0, by_register(rd, 3, rm));
    case 8: return data(kTst, true, 0, rd, rm);
    case 9: return data(kRsb, true, rd, rm, immediate(0));
    case 10: return data(kCmp, true, 0, rd, rm);
    case 11: return data(kCmn, true, 0, rd, rm);
    case 12: return data(kOrr, true, rd, rd, rm);
    case 13: return kAlways | kSetsFlags | rd << 16 | rd << 8 | 0x90 | rm;  // MUL
    case 14: return data(kBic, true, rd, rd, rm);
    default: return data(kMvn, true, rd, 0, rm);
    }
}

// 0101: loads and stores at [rn, rm].
constexpr std::uint32_t by_two_registers(std::uint32_t op, std::uint32_t rd, std::uint32_t rn, std::uint32_t rm) {
    const std::uint32_t where = kAlways | rn << 16 | rd << 12 | rm;
    switch (op) {
    case 0: return where | 0x0780'0000;          // STR
    case 1: return where | 0x0180'00B0;          // STRH
    case 2: return where | 0x07C0'0000;          // STRB
    case 3: return where | 0x0190'00D0;          // LDRSB
    case 4: return where | 0x0780'0000 | kLoad;  // LDR
    case 5: return where | 0x0180'00B0 | kLoad;  // LDRH
    case 6: return where | 0x07C0'0000 | kLoad;  // LDRB
    default: return where | 0x0190'00F0;         // LDRSH
    }
}

constexpr std::uint32_t translate(std::uint32_t i) {
    const std::uint32_t low = i & 7;
    const std::uint32_t middle = i >> 3 & 7;
    const std::uint32_t high = i >> 6 & 7;
    const std::uint32_t wide = i >> 8 & 7;
    const std::uint32_t five = i >> 6 & 31;
    const std::uint32_t eight = i & 0xFF;
    const std::uint32_t load = i >> 11 & 1 ? kLoad : 0;
    switch (i >> 12) {
    case 0x0:
    case 0x1:
        if ((i >> 11 & 3) != 3)  // LSL, LSR, ASR; also ARM's code says 32 with 0
            return data(kMov, true, low, 0, five << 7 | (i >> 11 & 3) << 5 | middle);
        return data(i >> 9 & 1 ? kSub : kAdd, true, low, middle, i >> 10 & 1 ? immediate(high) : high);
    case 0x2:
        return i >> 11 & 1 ? data(kCmp, true, 0, wide, immediate(eight)) : data(kMov, true, wide, 0, immediate(eight));
    case 0x3: return data(i >> 11 & 1 ? kSub : kAdd, true, wide, wide, immediate(eight));
    case 0x4: {
        if (i >> 11 & 1)
            return word_or_byte(kLoad, wide, kPc, eight * 4);
        if (!(i >> 10 & 1))
            return two_registers(i >> 6 & 15, low, middle);
        const std::uint32_t rd = low | (i >> 4 & 8);
        const std::uint32_t rm = i >> 3 & 15;
        switch (i >> 8 & 3) {
        case 0: return data(kAdd, false, rd, rd, rm);
        case 1: return data(kCmp, true, 0, rd, rm);
        case 2: return data(kMov, false, rd, 0, rm);
        default: return kNotAnInstruction;  // BX and BLX
        }
    }
    case 0x5: return by_two_registers(i >> 9 & 7, low, middle, high);
    case 0x6: return word_or_byte(load, low, middle, five * 4);
    case 0x7: return word_or_byte(load | kByte, low, middle, five);
    case 0x8: return half_at(load, low, middle, five * 2);
    case 0x9: return word_or_byte(load, wide, kSp, eight * 4);
    case 0xA: return data(kAdd, false, wide, i >> 11 & 1 ? kSp : kPc, immediate(eight, kTimesFour));
    case 0xB:
        if ((i >> 8 & 15) == 0)
            return data(i >> 7 & 1 ? kSub : kAdd, false, kSp, kSp, immediate(i & 0x7F, kTimesFour));
        if ((i >> 9 & 3) == 2) {
            const std::uint32_t list = eight | (i >> 8 & 1) << (load ? kPc : kLr);
            return kAlways | (load ? 0x08B0'0000 : 0x0920'0000) | kSp << 16 | list;  // POP, PUSH
        }
        if ((i >> 8 & 15) == 14)
            return 0xE120'0070 | (eight & 0xF0) << 4 | (eight & 0x0F);  // BKPT
        return kNotAnInstruction;
    case 0xC: return kAlways | 0x08A0'0000 | load | wide << 16 | eight;
    case 0xD: return (i >> 8 & 15) == 15 ? kAlways | 0x0F00'0000 | eight : kNotAnInstruction;  // SWI
    default: return kNotAnInstruction;
    }
}

const std::array<std::uint32_t, 0x1'0000> kTranslated = [] {
    std::array<std::uint32_t, 0x1'0000> all{};
    for (std::uint32_t i = 0; i < all.size(); i++)
        all[i] = translate(i);
    return all;
}();

}  // namespace

std::uint32_t arm_for(std::uint16_t thumb) { return kTranslated[thumb]; }

}  // namespace vitaemu::armv5
