#include "cpu/mep/mep_control_bus.h"

#include <bit>

namespace vitaemu {

void MepControlBus::reset() {
    const std::uint32_t lines = lines_;  // the lines belong to the devices driving them
    *this = MepControlBus{};
    lines_ = lines;
    evaluate();
}

unsigned MepControlBus::level_of(unsigned channel) const {
    return (levels_[channel / 8] >> (4 * (channel % 8))) & 0xF;
}

void MepControlBus::evaluate() {
    const unsigned mask_level = (vector_ >> 8) & 0xF;
    int best = -1;
    unsigned best_level = mask_level;
    for (std::uint32_t candidates = lines_ & enable_; candidates; candidates &= candidates - 1) {
        const auto channel = static_cast<unsigned>(std::countr_zero(candidates));
        const unsigned level = level_of(channel);
        if (level > best_level) {  // strictly above the mask, and above any earlier channel
            best = static_cast<int>(channel);
            best_level = level;
        }
    }
    request_ = best;
}

void MepControlBus::set_line(unsigned line, bool level) {
    if (line >= 32)
        return;
    if (level)
        lines_ |= 1u << line;
    else
        lines_ &= ~(1u << line);
    evaluate();
}

void MepControlBus::accept(unsigned channel) {
    vector_ = (vector_ & 0x0F00) | level_of(channel) << 12 | channel << 3;
}

bool MepControlBus::read(std::uint32_t reg, std::uint32_t& value) const {
    switch (reg) {
    case 0: value = vector_; return true;
    case 2: value = enable_; return true;
    case 3: value = 0; return true;  // every channel level-triggered
    case 4: case 5: case 6: case 7: value = levels_[reg - 4]; return true;
    case 0x400: value = timer_count_; return true;
    case 0x401: value = timer_compare_; return true;
    case 0x402: value = timer_enable_; return true;
    case 0x403: value = 0; return true;
    case 0x404: value = timer_status_; return true;
    case 0x405: value = timer_divider_; return true;
    default: return false;
    }
}

bool MepControlBus::write(std::uint32_t reg, std::uint32_t value) {
    switch (reg) {
    case 0:
        // The mask level is kept; the channel and level of the interrupt being served
        // are forgotten.
        vector_ = value & 0x0F00;
        break;
    case 2: enable_ = value; break;
    case 3:
        if (value != 0)
            return false;  // edge-triggered channels are not modelled
        break;
    case 4: case 5: case 6: case 7: levels_[reg - 4] = value; break;
    case 0x400: timer_count_ = value; timer_prescale_ = 0; return true;
    case 0x401: timer_compare_ = value; return true;
    case 0x402: timer_enable_ = value & 1; timer_prescale_ = 0; return true;
    case 0x403:
        if (value != 0)
            return false;  // timer interrupt, watchdog and auto-reload are not modelled
        return true;
    case 0x404: timer_status_ &= value & 1; return true;  // written with 0 to clear
    case 0x405: timer_divider_ = value & 7; return true;
    default: return false;
    }
    evaluate();
    return true;
}

void MepControlBus::count() {
    timer_prescale_ = 0;
    // At or past the compare value: a compare the counter has already passed ends the
    // wait at once instead of after a full turn of the counter.
    if (++timer_count_ >= timer_compare_) {
        timer_status_ |= 1;
        timer_enable_ = 0;
    }
}

}  // namespace vitaemu
