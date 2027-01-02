#include "cpu/arm/arm_step.h"

#include <bit>

namespace vitaemu {
namespace {

using K = ArmKind;

constexpr std::uint32_t bits(std::uint32_t v, unsigned high, unsigned low) {
    return v >> low & ((1u << (high - low + 1)) - 1);
}
constexpr std::uint32_t bit(std::uint32_t v, unsigned n) { return v >> n & 1; }
constexpr std::uint32_t r(unsigned n) { return n < 15 ? 1u << n : 0; }
constexpr std::uint32_t list(std::uint32_t registers) { return registers & 0x7FFF; }
constexpr std::int32_t extended(std::uint32_t v, unsigned width) {
    return static_cast<std::int32_t>(v << (32 - width)) >> (32 - width);
}

constexpr std::uint64_t single(unsigned n) { return 1ull << n; }
constexpr std::uint64_t doubles(unsigned n, unsigned count = 1) {
    return count >= 32 ? ~0ull : ((1ull << 2 * count) - 1) << 2 * (n & 31);
}

ArmPlace at(unsigned base, unsigned bytes, std::int32_t offset, std::int32_t moves = 0) {
    return {static_cast<std::uint8_t>(base), static_cast<std::uint8_t>(bytes), offset, moves};
}

void jump(ArmStep& s) {
    s.kind = K::Jump;
    s.ends = true;
}

void go(ArmStep& s, K kind, std::uint32_t to, bool thumb) {
    s.kind = kind;
    s.next = s.to = to;
    s.goes = true;
    s.thumb = thumb;
}

// A conditional branch is taken as going back to the start of a loop, and not as leaving one.
void go_if(ArmStep& s, std::uint32_t address, std::uint32_t to) {
    s.kind = K::BranchIf;
    s.to = to;
    if (to <= address) {
        s.next = to;
        s.goes = true;
    }
}

// A result in the program counter.
void written(ArmStep& s, unsigned rd) {
    s.writes |= r(rd);
    if (rd == 15)
        jump(s);
}

// The coprocessors 10 and 11, as ARM code has them.
void vfp(ArmStep& s, std::uint32_t c) {
    const bool wide = bit(c, 8);
    const unsigned d = wide ? bit(c, 22) << 4 | bits(c, 15, 12) : bits(c, 15, 12) << 1 | bit(c, 22);
    const unsigned n = wide ? bit(c, 7) << 4 | bits(c, 19, 16) : bits(c, 19, 16) << 1 | bit(c, 7);
    const unsigned m = wide ? bit(c, 5) << 4 | bits(c, 3, 0) : bits(c, 3, 0) << 1 | bit(c, 5);
    const auto f = [wide](unsigned x) { return wide ? doubles(x) : single(x & 31); };
    const unsigned gpr_n = bits(c, 19, 16);
    const unsigned rt = bits(c, 15, 12);

    if ((c & 0x0E00'0000) == 0x0C00'0000) {
        if ((c & 0x0FE0'0000) == 0x0C40'0000) {  // two registers
            const std::uint64_t both = wide ? doubles(m) : single(m & 31) | single((m + 1) & 31);
            if (bit(c, 20)) {
                s.kind = K::FromFloat;
                s.reads_f = both;
                s.writes |= r(rt) | r(gpr_n);
            } else {
                s.kind = K::ToFloat;
                s.writes_f = both;
                s.reads |= r(rt) | r(gpr_n);
            }
            return;
        }
        s.reads |= r(gpr_n);
        const bool load = bit(c, 20);
        const auto distance = static_cast<std::int32_t>(bits(c, 7, 0) * 4);
        if (bit(c, 24) && !bit(c, 21)) {
            s.kind = load ? K::FloatLoad : K::FloatStore;
            s.place = at(gpr_n, wide ? 8 : 4, bit(c, 23) ? distance : -distance);
            (load ? s.writes_f : s.late_f) |= f(d);
            return;
        }
        const unsigned words = bits(c, 7, 0);
        s.place = at(gpr_n, 4 * words, bit(c, 24) ? -distance : 0);
        s.kind = load ? K::FloatLoadMany : K::FloatStoreMany;
        s.registers = static_cast<std::uint8_t>(words);
        std::uint64_t all = 0;
        if (wide) {
            all = doubles(d, words / 2);
        } else {
            for (unsigned i = 0; i < words && d + i < 32; i++)
                all |= single(d + i);
        }
        (load ? s.writes_f : s.late_f) |= all;
        if (bit(c, 21)) {
            s.base |= r(gpr_n);
            s.place.moves = bit(c, 24) ? -distance : distance;
        }
        return;
    }
    if (bit(c, 4)) {  // between one register and another
        const bool from = bit(c, 20);
        if (!wide && bits(c, 23, 21) == 7) {  // vmrs, vmsr
            s.kind = K::FlagsFromFloat;
            if (from) {
                s.writes |= rt == 15 ? ArmStep::kFlags : r(rt);
            } else {
                s.reads |= r(rt);
            }
            return;
        }
        s.kind = from ? K::FromFloat : K::ToFloat;
        const auto moved = [&] {
            if (!wide)
                return single(n & 31);
            return bit(c, 23) && !from ? doubles(n, bit(c, 21) ? 2 : 1) : doubles(n);
        };
        const std::uint64_t it = moved();
        if (from) {
            s.reads_f = it;
            s.writes |= r(rt);
        } else {
            s.writes_f = it;
            s.reads |= r(rt);
        }
        return;
    }
    const unsigned op = bits(c, 23, 20) & 0xB;
    s.reads_f = f(n) | f(m);
    s.writes_f = f(d);
    switch (op) {
    case 0:
    case 1:
        s.kind = wide ? K::DoubleMultiplyAdd : K::FloatMultiplyAdd;
        s.late_f = f(d);
        return;
    case 2: s.kind = wide ? K::DoubleMultiply : K::FloatMultiply; return;
    case 3: s.kind = wide ? K::DoubleAdd : K::FloatAdd; return;
    case 8: s.kind = wide ? K::DoubleDivide : K::FloatDivide; return;
    default: break;
    }
    s.reads_f = f(m);
    s.kind = K::FloatMove;
    if (!bit(c, 6)) {  // a constant
        s.reads_f = 0;
        return;
    }
    const std::uint64_t d_single = single(bits(c, 15, 12) << 1 | bit(c, 22));
    const std::uint64_t m_single = single(bits(c, 3, 0) << 1 | bit(c, 5));
    const K convert = wide ? K::DoubleConvert : K::FloatConvert;
    switch (gpr_n) {
    case 0: return;  // vmov, vabs
    case 1:
        if (bit(c, 7))
            s.kind = wide ? K::DoubleRoot : K::FloatRoot;
        return;
    case 4:
    case 5:
        s.kind = K::FloatCompare;
        s.reads_f |= f(d);
        s.writes_f = 0;
        s.writes |= ArmStep::kFlags;  // vmrs only brings them over
        return;
    case 7:  // between the two sizes
        s.kind = K::DoubleConvert;
        s.writes_f = wide ? d_single : doubles(bit(c, 22) << 4 | bits(c, 15, 12));
        return;
    case 8:
        s.kind = convert;
        s.reads_f = m_single;
        return;
    case 12:
    case 13:
        s.kind = convert;
        s.writes_f = d_single;
        return;
    default:
        s.kind = convert;
        if (gpr_n >= 10)  // fixed point, in place
            s.reads_f = f(d);
        return;
    }
}

// Vectors, as ARM code has them: calculations at 0xF2000000 and 0xF3000000,
void vector(ArmStep& s, std::uint32_t c) {
    const bool u = bit(c, 24);
    const bool q = bit(c, 6);
    const unsigned d = bit(c, 22) << 4 | bits(c, 15, 12);
    const unsigned n = bit(c, 7) << 4 | bits(c, 19, 16);
    const unsigned m = bit(c, 5) << 4 | bits(c, 3, 0);
    const unsigned size = bits(c, 21, 20);
    const unsigned op = bits(c, 11, 8);
    const unsigned each = q ? 2 : 1;
    const auto pick = [&s, q](K narrow, K wide) { s.kind = q ? wide : narrow; };
    pick(K::Vector, K::VectorQ);
    if (!bit(c, 23)) {
        s.reads_f = doubles(n, each) | doubles(m, each);
        s.writes_f = doubles(d, each);
        const bool b = bit(c, 4);
        if (op == 9) {
            if (size == 2 && (!b || !u)) {
                pick(K::VectorMultiplyWords, K::VectorMultiplyWordsQ);
            } else {
                pick(K::VectorMultiply, K::VectorMultiplyQ);
            }
            if (!b)
                s.late_f = s.writes_f;
        } else if (op == 11 && !b) {
            if (size == 2) {
                pick(K::VectorMultiplyWords, K::VectorMultiplyWordsQ);
            } else {
                pick(K::VectorMultiply, K::VectorMultiplyQ);
            }
        } else if (op == 13) {
            if (b && u) {
                pick(K::VectorFloatMultiply, K::VectorFloatMultiplyQ);
            } else if (b) {
                pick(K::VectorFloatMultiplyAdd, K::VectorFloatMultiplyAddQ);
                s.late_f = s.writes_f;
            } else {
                pick(K::VectorFloatAdd, K::VectorFloatAddQ);
            }
        } else if (op == 14 || (op == 15 && !b)) {
            pick(K::VectorFloatAdd, K::VectorFloatAddQ);
        } else if (op == 15) {
            pick(K::VectorFloatMultiplyAdd, K::VectorFloatMultiplyAddQ);
        } else if (op != 1 && (op != 8 || b)) {
            s.kind = K::VectorShift;
            if (op == 7 && b)
                s.late_f = s.writes_f;  // vaba
        } else if (op == 1 && b && u && size) {
            s.late_f = s.writes_f;  // vbsl, vbit, vbif
        }
        return;
    }
    if (bit(c, 4)) {
        if (!bit(c, 7) && bits(c, 21, 19) == 0) {  // a constant
            s.writes_f = doubles(d, each);
            if (op < 12 && bit(op, 0))
                s.late_f = s.writes_f;
            return;
        }
        s.kind = K::VectorShift;
        s.reads_f = doubles(m, each);
        s.writes_f = doubles(d, each);
        if (op == 8 || op == 9) {  // to half the size
            s.reads_f = doubles(m, 2);
            s.writes_f = doubles(d);
        } else if (op == 10) {  // to twice the size
            s.reads_f = doubles(m);
            s.writes_f = doubles(d, 2);
        } else if (op == 1 || op == 3 || op == 4 || (op == 5 && u)) {
            s.late_f = s.writes_f;
        } else if (op >= 14) {
            pick(K::VectorFloatAdd, K::VectorFloatAddQ);
        }
        return;
    }
    if (size == 3) {
        s.reads_f = doubles(m, each);
        s.writes_f = doubles(d, each);
        if (!u) {  // vext
            pick(K::VectorPermute, K::VectorPermuteQ);
            s.reads_f |= doubles(n, each);
        } else if (!bit(c, 11)) {
            const unsigned group = bits(c, 17, 16);
            const unsigned which = bits(c, 10, 7);
            if (group == 2) {
                s.kind = K::VectorPermute;
                if (which <= 3) {  // two registers change places
                    s.reads_f |= s.writes_f;
                    s.writes_f |= doubles(m, each);
                } else if (which == 4 || which == 5) {
                    s.kind = K::VectorShift;
                    s.reads_f = doubles(m, 2);
                    s.writes_f = doubles(d);
                } else if (which == 6) {
                    s.kind = K::VectorShift;
                    s.reads_f = doubles(m);
                    s.writes_f = doubles(d, 2);
                }
            } else if (group == 3 || (group == 1 && bit(c, 10))) {
                pick(K::VectorFloatAdd, K::VectorFloatAddQ);
            }
        } else if (bits(c, 11, 10) == 2) {  // vtbl, vtbx
            s.kind = K::VectorPermute;
            s.reads_f = doubles(m) | doubles(n, bits(c, 9, 8) + 1);
            s.writes_f = doubles(d);
            if (q)
                s.reads_f |= s.writes_f;
        } else {  // vdup
            s.kind = K::VectorPermute;
            s.reads_f = doubles(m);
        }
        return;
    }
    if (q) {  // by one lane
        const bool both = u;
        const bool wide = op == 2 || op == 3 || op == 6 || op == 7 || op == 10 || op == 11;
        const std::uint64_t lane = size == 1 ? doubles(m & 7) : doubles(m & 15);
        s.reads_f = lane | doubles(n, !wide && both ? 2 : 1);
        s.writes_f = doubles(d, wide || both ? 2 : 1);
        const bool two = !wide && both;
        if (op == 1 || op == 5) {
            s.kind = two ? K::VectorFloatMultiplyAddQ : K::VectorFloatMultiplyAdd;
        } else if (op == 9) {
            s.kind = two ? K::VectorFloatMultiplyQ : K::VectorFloatMultiply;
        } else if (size == 2) {
            s.kind = two ? K::VectorMultiplyWordsQ : K::VectorMultiplyWords;
        } else {
            s.kind = two ? K::VectorMultiplyQ : K::VectorMultiply;
        }
        if (op < 8)
            s.late_f = s.writes_f;
        return;
    }
    // Of different sizes.
    s.kind = K::Vector;
    s.reads_f = doubles(n) | doubles(m);
    s.writes_f = doubles(d, 2);
    if (op == 1 || op == 3) {
        s.reads_f = doubles(n, 2) | doubles(m);
    } else if (op == 4 || op == 6) {
        s.reads_f = doubles(n, 2) | doubles(m, 2);
        s.writes_f = doubles(d);
    } else if (op >= 8) {
        s.kind = size == 2 ? K::VectorMultiplyWords : K::VectorMultiply;
        if (op < 12)
            s.late_f = s.writes_f;
    } else if (op == 5) {
        s.late_f = s.writes_f;
    }
}

// and loads and stores at 0xF4000000.
void vector_memory(ArmStep& s, std::uint32_t c) {
    const bool load = bit(c, 21);
    const unsigned d = bit(c, 22) << 4 | bits(c, 15, 12);
    const unsigned rn = bits(c, 19, 16);
    const unsigned rm = bits(c, 3, 0);
    const unsigned type = bits(c, 11, 8);
    unsigned count = 1;
    unsigned apart = 1;
    bool lane = bit(c, 23);
    std::uint64_t all = 0;
    if (!lane) {
        constexpr std::uint8_t kCount[16] = {4, 4, 4, 2, 3, 3, 3, 1, 2, 2, 2, 1, 1, 1, 1, 1};
        constexpr std::uint8_t kApart[16] = {4, 4, 1, 2, 3, 3, 1, 1, 2, 2, 1, 1, 1, 1, 1, 1};
        count = kCount[type];
        apart = kApart[type];
        if (type == 1 || type == 5 || type == 9) {
            for (unsigned i = 0; i < count; i++)
                all |= doubles(d + 2 * i);
        } else {
            all = doubles(d, count);
        }
    } else {
        count = bits(c, 9, 8) + 1;
        const bool every = bits(c, 11, 10) == 3;
        const unsigned size = every ? bits(c, 7, 6) : bits(c, 11, 10);
        const bool two_apart = every ? count > 1 && bit(c, 5) : (size == 1 && bit(c, 5)) || (size == 2 && bit(c, 6));
        for (unsigned i = 0; i < count; i++)
            all |= doubles(d + i * (two_apart ? 2 : 1));
        if (!every && load)
            s.late_f = all;
    }
    if (apart > 2) {
        s.kind = load ? K::VectorLoadApart : K::VectorStoreApart;
    } else {
        s.kind = load ? K::VectorLoad : K::VectorStore;
    }
    s.registers = static_cast<std::uint8_t>(count);
    s.reads |= r(rn);
    (load ? s.writes_f : s.late_f) |= all;
    if (!lane)
        s.place = at(rn, 8 * count, 0, rm == 13 ? static_cast<std::int32_t>(8 * count) : 0);
    if (rm != 15) {
        s.base |= r(rn);
        if (rm != 13) {
            s.reads |= r(rm);
            s.place = {};
        }
    }
}

void coprocessor(ArmStep& s, std::uint32_t c) {
    if ((bits(c, 11, 8) & 0xE) == 10 && (c & 0x0F00'0000) != 0x0F00'0000) {
        vfp(s, c);
        return;
    }
    s.kind = K::Coprocessor;
    if ((c & 0x0F00'0010) == 0x0E00'0010) {
        if (bit(c, 20)) {
            s.writes |= bits(c, 15, 12) == 15 ? ArmStep::kFlags : r(bits(c, 15, 12));
        } else {
            s.reads |= r(bits(c, 15, 12));
        }
    }
}

void multiply(ArmStep& s, std::uint32_t c) {
    const unsigned op = bits(c, 23, 20);
    const unsigned hi = bits(c, 19, 16);
    const unsigned lo = bits(c, 15, 12);
    s.reads |= r(bits(c, 11, 8)) | r(bits(c, 3, 0));
    s.writes |= r(hi);
    if (bit(c, 20))
        s.writes |= ArmStep::kFlags;
    s.kind = K::Multiply;
    if (op == 2 || op == 3 || op == 6) {
        s.late |= r(lo);
    } else if (op >= 4) {
        s.kind = K::MultiplyLong;
        s.writes |= r(lo);
        if (op == 4 || bit(op, 1))
            s.late |= r(lo) | r(hi);
    }
}

void memory(ArmStep& s, bool load, bool extends, unsigned rt, unsigned rn, std::uint32_t offset, bool back) {
    s.reads |= r(rn) | offset;
    if (back)
        s.base |= r(rn);
    if (load) {
        s.kind = extends ? K::LoadSigned : K::Load;
        written(s, rt);
    } else {
        s.kind = K::Store;
        s.late |= r(rt);
    }
}

// `down`: below the address that the register has, not from there on.
void many(ArmStep& s, bool load, unsigned rn, std::uint32_t registers, bool back, bool down) {
    s.reads |= r(rn);
    const int bytes = 4 * std::popcount(registers);
    const int way = down ? -bytes : bytes;
    s.place = at(rn, bytes, down ? way : 0, back ? way : 0);
    s.registers = static_cast<std::uint8_t>(std::popcount(registers));
    s.kind = load ? K::LoadMany : K::StoreMany;
    (load ? s.writes : s.late) |= list(registers);
    if (back)
        s.base |= r(rn);
    if (load && registers >> 15 & 1)
        jump(s);
}

// The sixteen calculations of ARM code.
void calculate(ArmStep& s, unsigned op, bool flags, unsigned rd, unsigned rn, std::uint32_t second) {
    s.reads |= second;
    if (op != 13 && op != 15)
        s.reads |= r(rn);
    if ((op >= 5 && op <= 7))
        s.reads |= ArmStep::kFlags;
    if (flags)
        s.writes |= ArmStep::kFlags;
    if (op < 8 || op > 11)
        written(s, rd);
}

void media(ArmStep& s, std::uint32_t c) {
    const unsigned op = bits(c, 24, 20);
    const unsigned sub = bits(c, 7, 5);
    const unsigned rn = bits(c, 19, 16);
    const unsigned rd = bits(c, 15, 12);
    const std::uint32_t rm = r(bits(c, 3, 0));
    s.reads |= rm;
    if (op >= 0x10 && op < 0x18) {  // two products, or the upper half of one
        s.kind = (op & 7) == 4 ? K::MultiplyLong : K::Multiply;
        s.reads |= r(bits(c, 11, 8));
        s.writes |= r(rn);
        if ((op & 7) == 4) {
            s.writes |= r(rd);
            s.late |= r(rd) | r(rn);
        } else {
            s.late |= r(rd);
        }
        return;
    }
    if (op == 0x18) {  // usad8, usada8
        s.kind = K::Multiply;
        s.reads |= r(bits(c, 11, 8));
        s.late |= r(rd);
        s.writes |= r(rn);
        return;
    }
    s.writes |= r(rd);
    s.kind = K::Alu;
    const bool saturates = op >= 0xA && op < 0x10 && op % 4 >= 2 && !(sub & 1);
    if (op < 8) {  // of bytes and halves: with saturation, or halved
        s.reads |= r(rn);
        if ((op & 3) != 1)
            s.shifted = s.reads;
    } else if (op >= 0x1A) {
        s.shifted = rm;
        if (op >= 0x1C && op < 0x1E)
            s.reads |= r(rd);  // bfi, bfc
    } else if (sub == 3) {
        s.shifted = rm;
        s.reads |= r(rn);
    } else if (op == 8) {
        s.reads |= r(rn);  // pkh, sel
        if (sub == 5) {
            s.reads |= ArmStep::kFlags;
        } else if (bits(c, 11, 7) != 0) {
            s.shifted = rm;
        }
    } else if (saturates || (sub == 1 && (op & 3) == 2)) {
        s.kind = K::Saturate;
        if (saturates && bits(c, 11, 7) != 0)
            s.shifted = rm;
    } else {
        s.shifted = rm;  // rev, rbit
    }
}

// A constant beside the register: added before or afterwards (bit 24), or taken away (bit 23), for good or not (21).
void one_place(ArmStep& s, std::uint32_t c, std::uint32_t constant, unsigned bytes) {
    const auto distance = static_cast<std::int32_t>(bit(c, 23) ? constant : 0 - constant);
    const bool before = bit(c, 24);
    s.place = at(bits(c, 19, 16), bytes, before ? distance : 0, !before || bit(c, 21) ? distance : 0);
}

ArmStep arm(std::uint32_t c, std::uint32_t address) {
    ArmStep s;
    s.next = address + 4;
    const unsigned rn = bits(c, 19, 16);
    const unsigned rd = bits(c, 15, 12);
    const unsigned rm = bits(c, 3, 0);
    if (c >> 28 == 15) {
        if ((c & 0xFE00'0000) == 0xF200'0000) {
            vector(s, c);
        } else if ((c & 0xFF10'0000) == 0xF400'0000) {
            vector_memory(s, c);
        } else if ((c & 0xFE00'0000) == 0xFA00'0000) {
            go(s, K::Call,
               address + 8 + static_cast<std::uint32_t>(extended(c & 0xFF'FFFF, 24) * 4) + (bit(c, 24) ? 2 : 0), true);
            s.writes = r(14);
        } else if ((c & 0xFFF0'0000) == 0xF570'0000) {
            s.kind = K::Barrier;
        } else if ((c & 0xFC30'0000) == 0xF410'0000) {
            s.kind = K::Preload;
            s.reads = r(rn);
        } else {
            s.kind = K::System;
        }
        return s;
    }
    if (c >> 28 != 14)
        s.reads = ArmStep::kFlags;
    switch (bits(c, 27, 25)) {
    case 0:
        if ((c & 0x90) == 0x90) {
            if ((c & 0xF0) == 0x90) {
                if (bit(c, 24)) {
                    s.kind = K::Exclusive;
                    s.reads |= r(rn);
                    if (!bit(c, 20))
                        s.reads |= r(rm);
                    s.writes |= r(rd);
                } else {
                    multiply(s, c);
                }
                return s;
            }
            const std::uint32_t offset = bit(c, 22) ? 0 : r(rm);
            const bool back = !bit(c, 24) || bit(c, 21);
            if (!bit(c, 20) && bit(c, 6)) {  // two registers
                const bool load = !bit(c, 5);
                memory(s, load, false, rd, rn, offset, back);
                s.kind = load ? K::LoadTwo : K::StoreTwo;
                (load ? s.writes : s.late) |= r(rd | 1);
            } else {
                memory(s, bit(c, 20), bit(c, 6), rd, rn, offset, back);
            }
            if (bit(c, 22)) {
                unsigned bytes = bits(c, 6, 5) == 2 ? 1 : 2;
                if (s.kind == K::LoadTwo || s.kind == K::StoreTwo)
                    bytes = 8;
                one_place(s, c, bits(c, 11, 8) << 4 | bits(c, 3, 0), bytes);
            }
            return s;
        }
        if ((c & 0x0190'0000) == 0x0100'0000) {
            const unsigned op = bits(c, 7, 4);
            const unsigned which = bits(c, 22, 21);
            if (op == 1 && which == 1) {
                s.reads |= r(rm);
                jump(s);
            } else if (op == 3 || op == 2) {
                s.reads |= r(rm);
                jump(s);
                if (op == 3)
                    s.writes |= r(14);
            } else if (op == 1) {
                s.kind = K::Alu;  // clz
                s.reads |= s.shifted = r(rm);
                s.writes |= r(rd);
            } else if (op == 5) {
                s.kind = K::Saturate;
                s.reads |= s.shifted = r(rm) | r(rn);
                s.writes |= r(rd);
            } else if (op >= 8) {
                s.kind = which == 2 ? K::MultiplyLong : K::MultiplyHalves;
                s.reads |= r(rm) | r(bits(c, 11, 8));
                s.writes |= r(rn);
                if (which == 0 || (which == 1 && !bit(op, 1)))
                    s.late |= r(rd);
                if (which == 2) {
                    s.writes |= r(rd);
                    s.late |= r(rd) | r(rn);
                }
            } else {
                s.kind = K::System;
                if (op == 0 && !bit(c, 21)) {
                    s.reads |= ArmStep::kFlags;
                    s.writes |= r(rd);
                } else if (op == 0) {
                    s.reads |= r(rm);
                    s.writes |= ArmStep::kFlags;
                }
            }
            return s;
        }
        s.kind = K::Alu;
        calculate(s, bits(c, 24, 21), bit(c, 20), rd, rn, r(rm) | (bit(c, 4) ? r(bits(c, 11, 8)) : 0));
        if (bit(c, 4)) {
            s.shifted = r(rm) | r(bits(c, 11, 8));
        } else if (bits(c, 11, 5) != 0 && bits(c, 24, 21) != 13) {  // a shift by itself takes no longer
            s.shifted = r(rm);
        }
        return s;
    case 1:
        s.kind = K::Alu;
        if ((c & 0x0190'0000) == 0x0100'0000) {
            if (bit(c, 21)) {
                if ((c & 0x000F'FF00) == 0xF000 && !bit(c, 22)) {
                    s.kind = K::Nothing;
                } else {
                    s.kind = K::System;
                    s.writes |= ArmStep::kFlags;
                }
            } else {
                s.writes |= r(rd);
                if (bit(c, 22))
                    s.reads |= r(rd);
            }
            return s;
        }
        calculate(s, bits(c, 24, 21), bit(c, 20), rd, rn, 0);
        return s;
    case 3:
        if (bit(c, 4)) {
            media(s, c);
            return s;
        }
        [[fallthrough]];
    case 2:
        memory(s, bit(c, 20), false, rd, rn, bit(c, 25) ? r(rm) : 0, !bit(c, 24) || bit(c, 21));
        if (bit(c, 25) && (!bit(c, 23) || (bits(c, 11, 5) != 0 && bits(c, 11, 5) != 2 << 2)))
            s.shifted = r(rm);
        if (!bit(c, 25))
            one_place(s, c, bits(c, 11, 0), bit(c, 22) ? 1 : 4);
        return s;
    case 4:
        many(s, bit(c, 20), rn, c & 0xFFFF, bit(c, 21), !bit(c, 23));
        if (bit(c, 24) == bit(c, 23))  // ib and da begin a word higher
            s.place.offset += 4;
        return s;
    case 5: {
        const std::uint32_t to = address + 8 + static_cast<std::uint32_t>(extended(c & 0xFF'FFFF, 24) * 4);
        if (bit(c, 24)) {
            go(s, K::Call, to, false);
            s.writes |= r(14);
        } else if (c >> 28 == 14) {
            go(s, K::Branch, to, false);
        } else {
            go_if(s, address, to);
        }
        return s;
    }
    default:
        if (bits(c, 27, 24) == 15) {
            jump(s);
            s.kind = K::System;
        } else {
            coprocessor(s, c);
        }
        return s;
    }
}

ArmStep thumb_16(std::uint32_t c, std::uint32_t address) {
    ArmStep s;
    s.size = 2;
    s.thumb = true;
    s.next = address + 2;
    s.kind = K::Alu;
    const unsigned low = bits(c, 2, 0);
    const unsigned mid = bits(c, 5, 3);
    const unsigned high = bits(c, 8, 6);
    const unsigned wide = bits(c, 10, 8);
    switch (c >> 12) {
    case 0:
    case 1:
        s.reads = r(mid);
        s.writes = r(low) | ArmStep::kFlags;
        if (bits(c, 12, 11) == 3 && !bit(c, 10))
            s.reads |= r(high);
        return s;
    case 2:
    case 3:
        s.writes = ArmStep::kFlags;
        if (bits(c, 12, 11) != 0)
            s.reads = r(wide);
        if (bits(c, 12, 11) != 1)
            s.writes |= r(wide);
        return s;
    case 4:
        if (bit(c, 11)) {
            memory(s, true, false, wide, 15, 0, false);
        } else if (bit(c, 10)) {
            const unsigned rd = bit(c, 7) << 3 | low;
            const unsigned rm = bits(c, 6, 3);
            const unsigned op = bits(c, 9, 8);
            s.reads = r(rm);
            if (op == 3) {
                jump(s);
                if (bit(c, 7))
                    s.writes = r(14);
                return s;
            }
            if (op != 2)
                s.reads |= r(rd);
            if (op == 1) {
                s.writes = ArmStep::kFlags;
            } else {
                written(s, rd);
            }
        } else {
            const unsigned op = bits(c, 9, 6);
            s.reads = r(mid) | (op == 9 || op == 15 ? 0 : r(low));
            s.writes = ArmStep::kFlags | (op == 8 || op == 10 || op == 11 ? 0 : r(low));
            if (op == 5 || op == 6)
                s.reads |= ArmStep::kFlags;
            if (op == 2 || op == 3 || op == 4 || op == 7) {
                s.shifted = s.reads;
            } else if (op == 13) {
                s.kind = K::Multiply;
            }
        }
        return s;
    case 5: {
        const unsigned op = bits(c, 11, 9);
        memory(s, op >= 3, op == 3 || op == 7, low, mid, r(high), false);
        return s;
    }
    case 6:
    case 7:
        memory(s, bit(c, 11), false, low, mid, 0, false);
        s.place = at(mid, c >> 12 == 7 ? 1 : 4, static_cast<std::int32_t>(bits(c, 10, 6) * (c >> 12 == 7 ? 1 : 4)));
        return s;
    case 8:
        memory(s, bit(c, 11), false, low, mid, 0, false);
        s.place = at(mid, 2, static_cast<std::int32_t>(bits(c, 10, 6) * 2));
        return s;
    case 9:
        memory(s, bit(c, 11), false, wide, 13, 0, false);
        s.place = at(13, 4, static_cast<std::int32_t>(bits(c, 7, 0) * 4));
        return s;
    case 10:
        s.reads = bit(c, 11) ? r(13) : 0;
        s.writes = r(wide);
        return s;
    case 11:
        if ((c & 0x0F00) == 0) {
            s.reads = s.writes = r(13);
        } else if ((c & 0x0500) == 0x0100) {  // cbz, cbnz
            s.reads = r(low);
            go_if(s, address, address + 4 + (bit(c, 9) << 6 | bits(c, 7, 3) << 1));
        } else if ((c & 0x0F00) == 0x0200 || (c & 0x0F00) == 0x0A00) {
            s.reads = s.shifted = r(mid);
            s.writes = r(low);
        } else if ((c & 0x0E00) == 0x0400) {
            many(s, false, 13, (c & 0xFF) | bit(c, 8) << 14, true, true);
        } else if ((c & 0x0E00) == 0x0C00) {
            many(s, true, 13, (c & 0xFF) | bit(c, 8) << 15, true, false);
        } else if ((c & 0x0F00) == 0x0F00) {
            s.kind = K::Nothing;
        } else {
            s.kind = K::System;
        }
        return s;
    case 12: many(s, bit(c, 11), wide, c & 0xFF, !bit(c, 11) || !bit(c, wide), false); return s;
    case 13:
        if (bits(c, 11, 8) >= 14) {
            jump(s);
            s.kind = K::System;
        } else {
            s.reads = ArmStep::kFlags;
            go_if(s, address, address + 4 + static_cast<std::uint32_t>(extended(c & 0xFF, 8) * 2));
        }
        return s;
    default: go(s, K::Branch, address + 4 + static_cast<std::uint32_t>(extended(c & 0x7FF, 11) * 2), true); return s;
    }
}

ArmStep thumb_32(std::uint32_t c, std::uint32_t address) {
    ArmStep s;
    s.thumb = true;
    s.next = address + 4;
    s.kind = K::Alu;
    const unsigned rn = bits(c, 19, 16);
    const unsigned rt = bits(c, 15, 12);
    const unsigned rd = bits(c, 11, 8);
    const unsigned rm = bits(c, 3, 0);
    // The calculations with a constant or a shifted register have the same numbers.
    const auto data = [&](std::uint32_t second) {
        const unsigned op = bits(c, 24, 21);
        s.reads |= second;
        if (!((op == 2 || op == 3) && rn == 15))
            s.reads |= r(rn);
        if (op == 10 || op == 11)
            s.reads |= ArmStep::kFlags;
        if (bit(c, 20))
            s.writes |= ArmStep::kFlags;
        s.writes |= r(rd);
    };
    if ((c & 0xEF00'0000) == 0xEF00'0000) {
        vector(s, 0xF200'0000 | bit(c, 28) << 24 | (c & 0xFF'FFFF));
        return s;
    }
    if ((c & 0xFF10'0000) == 0xF900'0000) {
        vector_memory(s, 0xF400'0000 | (c & 0xFF'FFFF));
        return s;
    }
    if ((c & 0xEC00'0000) == 0xEC00'0000) {
        coprocessor(s, (c & 0x0FFF'FFFF) | 0xE000'0000);
        return s;
    }
    if ((c & 0xFE00'0000) == 0xE800'0000) {
        const bool load = bit(c, 20);
        if (!bit(c, 22)) {
            if (bits(c, 24, 23) == 0 || bits(c, 24, 23) == 3) {
                s.kind = K::System;
            } else {
                many(s, load, rn, c & 0xFFFF, bit(c, 21), bit(c, 24));
            }
        } else if (bit(c, 24) || bit(c, 21)) {
            memory(s, load, false, rt, rn, 0, bit(c, 21));
            one_place(s, c, bits(c, 7, 0) * 4, 8);
            s.kind = load ? K::LoadTwo : K::StoreTwo;
            (load ? s.writes : s.late) |= r(rd);
        } else if (bit(c, 23) && load && (c & 0xE0) == 0) {  // tbb, tbh
            s.reads = r(rn) | r(rm);
            jump(s);
        } else {
            s.kind = K::Exclusive;
            s.reads = r(rn) | (load ? 0 : r(rt));
            s.writes = load ? r(rt) : r(bit(c, 23) ? rm : rd);
        }
        return s;
    }
    if ((c & 0xFE00'0000) == 0xEA00'0000) {
        const unsigned amount = bits(c, 14, 12) << 2 | bits(c, 7, 6);
        if ((amount || bits(c, 5, 4) != 0) && !(bits(c, 24, 21) == 2 && rn == 15))  // not a shift by itself
            s.shifted = r(rm);
        data(r(rm));
        return s;
    }
    if ((c & 0xF800'0000) == 0xF000'0000) {
        if (!bit(c, 15)) {
            if (!bit(c, 25)) {
                data(0);
                return s;
            }
            const unsigned op = bits(c, 24, 20);
            s.writes = r(rd);
            if (op == 4)
                return s;  // movw
            s.reads = op == 12 ? r(rd) : r(rn);
            if (op == 16 || op == 18 || op == 24 || op == 26) {
                s.kind = K::Saturate;
                if (bits(c, 14, 12) != 0 || bits(c, 7, 6) != 0)
                    s.shifted = r(rn);
            } else if (op == 20 || op == 22 || op == 28) {
                s.shifted = r(rn);
                if (op == 22)
                    s.reads |= r(rd);  // bfi, bfc
            }
            return s;
        }
        const std::uint32_t sign = bit(c, 26);
        const std::uint32_t low = bits(c, 10, 0) << 1;
        if (bit(c, 14) || bit(c, 12)) {  // b, bl, blx
            const std::uint32_t i1 = !(bit(c, 13) ^ sign);
            const std::uint32_t i2 = !(bit(c, 11) ^ sign);
            std::uint32_t to = address + 4 +
                               static_cast<std::uint32_t>(
                                   extended(sign << 24 | i1 << 23 | i2 << 22 | bits(c, 25, 16) << 12 | low, 25));
            if (bit(c, 14)) {
                const bool stays = bit(c, 12);
                go(s, K::Call, stays ? to : to & ~3u, stays);
                s.writes = r(14);
            } else {
                go(s, K::Branch, to, true);
            }
        } else if (bits(c, 25, 22) < 14) {
            s.reads = ArmStep::kFlags;
            go_if(s, address,
                  address + 4 +
                      static_cast<std::uint32_t>(extended(
                          sign << 20 | bit(c, 11) << 19 | bit(c, 13) << 18 | bits(c, 21, 16) << 12 | low, 21)));
        } else if ((c & 0xFFF0'0000) == 0xF3B0'0000) {
            s.kind = K::Barrier;
        } else if ((c & 0xFFF0'FF00) == 0xF3A0'8000) {
            s.kind = K::Nothing;
        } else {
            s.kind = K::System;
            if ((c & 0xFFE0'0000) == 0xF3E0'0000) {
                s.reads = ArmStep::kFlags;
                s.writes = r(rd);
            } else if ((c & 0xFFE0'0000) == 0xF380'0000) {
                s.reads = r(rn);
                s.writes = ArmStep::kFlags;
            }
        }
        return s;
    }
    if ((c & 0xFE00'0000) == 0xF800'0000) {
        const bool load = bit(c, 20);
        const unsigned size = bits(c, 22, 21);
        const bool far = bit(c, 23) || (load && rn == 15);
        if (load && rt == 15 && size != 2) {
            s.kind = K::Preload;
            s.reads = r(rn);
            return s;
        }
        memory(s, load, bit(c, 24), rt, rn, !far && !bit(c, 11) ? r(rm) : 0, !far && bit(c, 11) && bit(c, 8));
        if (bit(c, 23)) {
            s.place = at(rn, 1u << size, static_cast<std::int32_t>(bits(c, 11, 0)));
        } else if (!far && bit(c, 11)) {  // the same bits as in ARM's, in other places
            one_place(s, rn << 16 | bit(c, 10) << 24 | bit(c, 9) << 23 | bit(c, 8) << 21, bits(c, 7, 0), 1u << size);
        }
        return s;
    }
    if ((c & 0xFF00'0000) == 0xFA00'0000) {
        s.reads = r(rm) | r(rn);
        s.writes = r(rd);
        if (bit(c, 7) && bit(c, 23) && !bit(c, 6)) {
            const unsigned op = bits(c, 22, 20);
            if (op == 0) {
                s.kind = K::Saturate;
                s.shifted = s.reads;
            } else if (op == 2) {
                s.reads |= ArmStep::kFlags;  // sel
            } else {
                s.reads = s.shifted = r(rm);  // rev, rbit, clz
            }
        } else if (!bit(c, 23)) {  // a shift by a register, or what extends
            s.shifted = bit(c, 7) ? r(rm) : s.reads;
            if (!bit(c, 7) && bit(c, 20))
                s.writes |= ArmStep::kFlags;
        } else if (bits(c, 5, 4) != 0) {  // of bytes and halves: with saturation, or halved
            s.shifted = s.reads;
        }
        return s;
    }
    const unsigned op = bits(c, 22, 20);  // products
    s.reads = r(rn) | r(rm);
    if (bit(c, 23)) {
        s.kind = K::MultiplyLong;
        s.writes = r(rt) | r(rd);
        if (op >= 4)
            s.late = s.writes;
    } else {
        s.kind = K::Multiply;
        s.writes = r(rd);
        s.late = r(rt);
        if (op == 1)
            s.kind = K::MultiplyHalves;
    }
    return s;
}

}  // namespace

ArmBranch arm_branch(const ArmStep& s) {
    switch (s.kind) {
    case K::Branch: return ArmBranch::Direct;
    case K::BranchIf: return ArmBranch::If;
    case K::Call: return ArmBranch::Call;
    case K::Jump:
        if (s.writes & r(14))
            return ArmBranch::CallIndirect;
        return s.reads & (r(13) | r(14)) ? ArmBranch::Return : ArmBranch::Indirect;
    default: return ArmBranch::None;
    }
}

ArmStep arm_step(std::uint32_t code, ArmCode written, std::uint32_t address) {
    ArmStep s;
    if (written == ArmCode::Thumb16) {
        s = thumb_16(code, address);
    } else if (written == ArmCode::Thumb32) {
        s = thumb_32(code, address);
    } else {
        s = arm(code, address);
        if (code >> 28 < 14) {
            s.conditional = true;
            s.reads |= s.writes & 0x7FFF;  // what was there stays if the condition fails
        }
    }
    s.address = address;
    return s;
}

ArmWay arm_way(std::uint32_t code, ArmCode written, std::uint32_t address) {
    const ArmStep s = arm_step(code, written, address);
    const bool arm = written == ArmCode::Arm;
    const bool half = written == ArmCode::Thumb16;
    const auto coded = [code](std::uint32_t mask, std::uint32_t value) { return (code & mask) == value; };
    ArmWay way;
    switch (s.kind) {
    case K::Branch:
    case K::BranchIf:
    case K::Call:
        way.kind = ArmWay::Kind::Branch;
        way.link = s.kind == K::Call;
        way.to = s.to | (s.thumb ? 1 : 0);
        break;
    case K::Jump:
        way.kind = ArmWay::Kind::Indirect;
        way.link = arm ? coded(0x0FFF'FFF0, 0x012F'FF30) : half && coded(0xFF87, 0x4780);  // blx to a register
        break;
    case K::Barrier:
        if (bits(code, 7, 4) >= 4)  // and not clrex
            way.kind = ArmWay::Kind::Barrier;
        break;
    case K::Coprocessor:  // isb, dsb and dmb as ARMv6 had them
        if (code >> 28 != 15 &&
            (coded(0x0FFF'0FFF, 0x0E07'0F95) || coded(0x0FFF'0FFF, 0x0E07'0F9A) || coded(0x0FFF'0FFF, 0x0E07'0FBA)))
            way.kind = ArmWay::Kind::Barrier;
        break;
    case K::System:  // rfe; and in Thumb: subs pc, lr, and bxj
        if (arm ? coded(0xFE50'FFFF, 0xF810'0A00)
                : !half && (coded(0xFFD0'FFFF, 0xE810'C000) || coded(0xFFD0'FFFF, 0xE990'C000) ||
                            coded(0xFFFF'FF00, 0xF3DE'8F00) || coded(0xFFF0'FFFF, 0xF3C0'8F00)))
            way.kind = ArmWay::Kind::Indirect;
        break;
    default: break;
    }
    way.wide = written == ArmCode::Thumb32 && way.kind != ArmWay::Kind::None;
    return way;
}

}  // namespace vitaemu
