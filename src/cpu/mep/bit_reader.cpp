#include "cpu/mep/bit_reader.h"

#include <algorithm>

namespace vitaemu {
namespace {
constexpr std::uint16_t kPeek = 0x1000, kSkip = 0x2000, kPush = 0x3000, kRead = 0x8010, kWrite = 0x9010;
constexpr std::uint32_t kDropEscapes = 1, kFindStarts = 2;  // control
// Status: what the last bytes were. Bit 2 is the program's: there is nothing more to push.
constexpr std::uint32_t kStart = 0, kOther = 1, kZero = 2, kZeros = 3, kLast = 3;

constexpr std::uint32_t shift_left(std::uint32_t value, std::uint32_t by) { return by < 32 ? value << by : 0; }
}  // namespace

bool BitReader::execute(std::uint16_t code, std::uint32_t& rn, std::uint32_t rm) {
    switch (code) {
    case kPeek:
        if (rm > 32)
            return false;
        rn = rm ? reg_[kWord] >> (32 - rm) : 0;
        return true;
    case kSkip: {
        // As many bits as there are beyond the word move into it; the rest is asked for.
        // 33 for a code of 32 zeros, in damaged streams.
        if (rn > 33)
            return false;
        const std::uint32_t have = std::min(rn, reg_[kExtraCount]), left = reg_[kExtraCount] - have;
        reg_[kWord] = shift_left(reg_[kWord], have) | reg_[kExtra] >> left;
        reg_[kExtra] &= (1u << left) - 1;
        reg_[kExtraCount] = left;
        reg_[kPosition] += have;
        rn -= have + left;
        return true;
    }
    case kPush:
        if (rn == 0 || rn > 33 || reg_[kExtraCount] != 0)
            return false;
        push(rn, static_cast<std::uint8_t>(rm));
        return true;
    default:
        break;
    }
    const unsigned which = code & 0xF;
    if (which >= kRegisters)
        return false;
    if ((code & 0xFFF0) == kRead) {
        rn = reg_[which];
        return true;
    }
    if ((code & 0xFFF0) == kWrite && (which != kExtraCount || rn < 8)) {
        reg_[which] = rn;
        return true;
    }
    return false;
}

void BitReader::push(std::uint32_t& wanted, std::uint8_t byte) {
    const std::uint32_t before = reg_[kStatus] & kLast;
    std::uint32_t now = byte ? kOther : before == kZero || before == kZeros ? kZeros : kZero;
    if (before == kZeros && byte == 1 && (reg_[kControl] & kFindStarts))
        now = kStart;
    reg_[kStatus] = (reg_[kStatus] & ~kLast) | now;
    if (before == kZeros && byte == 3 && (reg_[kControl] & kDropEscapes))
        return;  // an emulation prevention byte: as if it had not been there
    const std::uint32_t taken = std::min(wanted, 8u), left = 8 - taken;
    reg_[kWord] = reg_[kWord] << taken | byte >> left;
    reg_[kExtra] = byte & ((1u << left) - 1);
    reg_[kExtraCount] = left;
    reg_[kPosition] += taken;
    wanted -= 8;
}

}  // namespace vitaemu
