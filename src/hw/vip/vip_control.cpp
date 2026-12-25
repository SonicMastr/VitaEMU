#include "hw/vip/vip_control.h"

#include <algorithm>
#include <bit>
#include <utility>

namespace vitaemu {
namespace {
constexpr std::uint32_t kPending = 1;
constexpr std::uint32_t kDmaStart = 0x1000, kDmaTells = 0x1001, kDmaFirst = 0x1002;
constexpr std::uint32_t kTimerEnable = 0x4000, kTimerRun = 0x4002, kTimerCount = 0x4004, kTimerTells = 0x4005, kTimerRest = 0x4007, kDisplayField = 0x4030;
// Kept, and nothing more: the cache's control, the timer's mode and reload, the stream unit
// and a spare, the units' clocks.
constexpr std::uint32_t kOnlyKept[] = {0x800, kTimerEnable, 0x4001, kTimerRun, 0x4003, kTimerRest, 0x6000, 0x6010, 0x6800, 0x6801, 0x8000};
constexpr unsigned kDmaInterrupt = 0, kTimerInterrupt = 4;

// How the engine moves. The source can be in pieces that lie a step apart, and so can the
// destination; a step of 0 is how it fills.
constexpr std::uint32_t kToLocal = 1, kInBank1 = 2, kBetweenBanks = 4, kDestinationSteps = 0x100, kSourceSteps = 0x200, kList = 0x800,
                        kWorkMemory = 0x3'1000;
constexpr std::uint32_t kKnown = kToLocal | kInBank1 | kBetweenBanks | kDestinationSteps | kSourceSteps | kList | kWorkMemory;
constexpr std::uint32_t kUnit = 8;
}  // namespace

VipControl::VipControl(unsigned core, Bus& bus, Ram& bank0, Ram& bank1, std::array<Addr, 2> work)
    : core_(core), bus_(bus), bank_{bank0.bytes(), bank1.bytes()}, work_(work) {
    for (const std::uint32_t reg : kOnlyKept)
        kept_[reg] = 0;
    kept_[kEdges] = 0;
}

void VipControl::raise(unsigned interrupt) {
    pending_ |= 1u << interrupt;
    update();
}

void VipControl::set_line(unsigned interrupt, bool level) {
    const std::uint32_t bit = 1u << interrupt;
    sources_ |= bit;
    if (level && (kept_.at(kEdges) & bit))
        pending_ |= bit;
    held_ = level ? held_ | bit : held_ & ~bit;
    update();
}

void VipControl::update() {
    const std::uint32_t now = asking();
    for (std::uint32_t changed = std::exchange(told_, now) ^ now; changed && on_interrupt; changed &= changed - 1) {
        const auto n = static_cast<unsigned>(std::countr_zero(changed));
        on_interrupt(n, now >> n & 1);
    }
}

bool VipControl::timer_runs() const { return (kept_.at(kTimerEnable) & 1) && (kept_.at(kTimerRun) & 1); }

void VipControl::tick(std::uint64_t now) {
    if (due_ && now >= *due_) {
        due_.reset();
        raise(kTimerInterrupt);
    }
}

std::uint32_t VipControl::timer() const {
    return timer_runs() ? count_ - static_cast<std::uint32_t>(clock() - counts_from_) : count_;
}

bool VipControl::read(std::uint32_t reg, std::uint32_t& value) {
    if (reg == kPending)
        value = asking();
    else if (reg == kDmaStart)
        value = 0;
    else if (reg == kDmaTells)
        value = dma_tells_;
    else if (reg >= kDmaFirst && reg < kDmaFirst + kDmaRegisters)
        value = dma_[reg - kDmaFirst];
    else if (reg == kTimerCount)
        value = timer();
    else if (reg == kTimerTells)
        value = due_.has_value();
    else if (reg == kDisplayField)
        value = 0;
    else if (const auto it = kept_.find(reg); it != kept_.end())
        value = it->second;
    else
        return units && units->read(reg, value);
    return true;
}

bool VipControl::write(std::uint32_t reg, std::uint32_t value) {
    if (reg == kPending) {  // zeros end them
        pending_ &= value;
        update();
        return true;
    }
    if (reg == kEdges) {
        kept_[reg] = value;
        pending_ &= value | ~sources_;
        update();
        return true;
    }
    if (reg == kDmaStart)
        return value == 0 || (value == 1 && transfer());  // 0 stops it, and it is never under way
    if (reg == kDmaTells) {
        dma_tells_ = value & 1;
        return value <= 1;
    }
    if (reg >= kDmaFirst && reg < kDmaFirst + kDmaRegisters) {
        dma_[reg - kDmaFirst] = value;
        return true;
    }
    if (reg == kTimerTells) {
        if (value > 1 || (value && !timer_runs()))
            return false;
        due_.reset();
        if (value)
            due_ = clock() + kept_.at(kTimerRest);
        if (on_due)
            on_due();
        return true;
    }
    if (reg == kTimerCount || reg == kTimerEnable || reg == kTimerRun) {
        count_ = reg == kTimerCount ? value : timer();
        counts_from_ = clock ? clock() : 0;
        if (reg != kTimerCount)
            kept_[reg] = value;
        return true;
    }
    if (const auto it = kept_.find(reg); it != kept_.end()) {
        it->second = value;
        return true;
    }
    return units && units->write(reg, value);
}

std::uint8_t* VipControl::external_at(std::uint32_t at, bool& turned) {
    if ((dma_[kFlags] & kWorkMemory) && !(dma_[kFlags] & kBetweenBanks)) {
        if (at >> 30)
            return nullptr;
        return bus_.ram(work_[at >> 29] + linear(at), kUnit);
    }
    if (std::uint32_t local = at - kBank1; in_view(local)) {
        turned = true;
        at = kBank1 + local;
    }
    return bus_.ram(at, kUnit);
}

bool VipControl::in_view(std::uint32_t& at) const {
    if (core_ != 0 || at < kTurnedView || at >= kTurnedView + kTurnedSize)
        return false;
    at -= kTurnedView - kTurned;
    return true;
}

std::uint8_t* VipControl::local_at(std::uint32_t at, bool bank1, bool& turned) {
    if (bank1 && in_view(at))
        turned = !turned;
    const auto& bank = bank_[bank1];
    return at + kUnit <= bank.size() ? bank.data() + at : nullptr;
}

// One request, or one of its list. All is done at once.
bool VipControl::move(std::uint32_t external, std::uint32_t local, std::uint32_t length) {
    const std::uint32_t flags = dma_[kFlags];
    const bool banks = flags & kBetweenBanks, from_external = banks || (flags & kToLocal);
    const bool bank1 = banks ? !(flags & kToLocal) : (flags & kInBank1) != 0;
    const bool steps = flags & (kDestinationSteps | kSourceSteps);
    const std::uint32_t piece = steps ? dma_[kPiece] : length, pieces = steps ? length : 1, columns = dma_[kStep] >> 16;
    const bool external_steps = steps && ((flags & kSourceSteps) != 0) == from_external;
    if ((external | local | piece) % kUnit || (dma_[kStep] & 0xFFFF) || (steps && piece == 0))
        return false;
    // Only columns of the work memory have been seen to be stepped over.
    if (steps && columns && !(external_steps && (flags & kWorkMemory)))
        return false;
    if (units && !from_external && bank1)
        units->before_sending(external, local);
    for (std::uint32_t n = 0; n < pieces; n++) {
        const std::uint32_t e = external_steps ? external + n * (columns << 19) : external + n * piece;
        const std::uint32_t l = steps && !external_steps ? local : local + n * piece;
        for (std::uint32_t i = 0; i < piece; i += kUnit) {
            bool turned = false;
            std::uint8_t *a = external_at(e + i, turned), *b = local_at(l + i, bank1, turned);
            if (!a || !b)
                return false;
            if (!from_external)
                std::swap(a, b);
            if (turned)
                std::reverse_copy(a, a + kUnit, b);
            else
                std::copy(a, a + kUnit, b);
        }
    }
    return true;
}

bool VipControl::transfer() {
    const std::uint32_t flags = dma_[kFlags], local = dma_[kLocal] >> 16, length = dma_[kLocal] & 0xFFFF;
    if ((flags & ~kKnown) || ((flags & kWorkMemory) && (flags & kWorkMemory) != kWorkMemory) || (flags & (kDestinationSteps | kSourceSteps)) == (kDestinationSteps | kSourceSteps))
        return false;
    if (flags & kList) {
        if (length % kUnit || local % kUnit)
            return false;
        for (std::uint32_t at = 0; at < length; at += kUnit) {
            bool turned = false;
            const std::uint8_t* entry = local_at(local + at, false, turned);
            if (!entry)
                return false;
            // As a core reads two words: the first is in the upper half.
            const auto word = [&](unsigned i) { return entry[i] | entry[i + 1] << 8 | entry[i + 2] << 16 | static_cast<std::uint32_t>(entry[i + 3]) << 24; };
            if (const std::uint32_t second = word(0); !move(word(4), second >> 16, second & 0xFFFF))
                return false;
        }
    } else if (!move(dma_[kExternal], local, length)) {
        return false;
    }
    if (dma_tells_)
        raise(kDmaInterrupt);
    return true;
}

}  // namespace vitaemu
