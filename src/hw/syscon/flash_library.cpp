#include "hw/syscon/flash_library.h"

#include <algorithm>

namespace vitaemu {
namespace {

constexpr std::uint32_t kPfcmd = 0xFFFC0, kFlpmc = 0xFFFC4;
constexpr std::uint32_t kAddress = 0xF0800, kAddressHigh = 0xF0802, kCount = 0xF0803, kPointer = 0xF0804;
constexpr std::uint8_t kNormal = 0x0C, kProgramming = 0x1D;
constexpr unsigned kBank3 = 0x28;  // the two bank bits of PSW

}  // namespace

FlashLibrary::FlashLibrary(std::span<std::uint8_t> flash, std::span<const std::uint8_t> ram, K0rRegisters& registers, K0rCpu& cpu, Diagnostics& diagnostics)
    : flash_(flash), ram_(ram), registers_(registers), cpu_(cpu), diag_(diagnostics) {
    registers_.add(0xFFFBE, {.name = "BECTL"});
    registers_.add(kPfcmd, {.name = "PFCMD", .write = [this](std::uint16_t value, std::uint16_t) {
                                unlocked_ = 1;
                                if (value != 0xA5)
                                    registers_.unsupported(kPfcmd, "it takes only the value that unlocks FLPMC");
                            }, .readable = false});
    registers_.add(kFlpmc, {.name = "FLPMC", .reset = kNormal, .write = [this](std::uint16_t value, std::uint16_t old) { mode(value, old); }});
    registers_.add(kAddress, {.name = "FSLADDR", .size = 2});
    registers_.add(kAddressHigh, {.name = "FSLADDRH"});
    registers_.add(kCount, {.name = "FSLCNT"});
    registers_.add(kPointer, {.name = "FSLPTR", .size = 2});
    registers_.add(0xF0806, {.name = "FSLPTRH"});
    cpu_.set_rom_call(kEntry, [this] { call(); });
}

void FlashLibrary::mode(std::uint16_t value, std::uint16_t old) {
    registers_.set(kFlpmc, old);
    const unsigned step = unlocked_;
    unlocked_ = 0;
    if (step == 0)
        return registers_.unsupported(kFlpmc, "written without PFCMD before it");
    if (step == 1)
        asked_ = static_cast<std::uint8_t>(value);
    else if (value != (step == 2 ? asked_ ^ 0xFF : asked_))
        return registers_.unsupported(kFlpmc, "its three writes do not agree");
    if (step == 3)
        registers_.set(kFlpmc, asked_);
    else
        unlocked_ = step + 1;
}

void FlashLibrary::refuse(const std::string& why) { diag_.stop("unsupported flash call", why); }

void FlashLibrary::call() {
    if (registers_.value(kFlpmc) != kProgramming)
        return refuse("the flash is not in its programming mode");
    if ((cpu_.psw() & kBank3) != kBank3)
        return refuse("register bank 3 is not selected");
    cpu_.set_reg(3, run(cpu_.reg(2)));
}

std::uint8_t FlashLibrary::run(unsigned command) {
    if (command == 0 || command == 2)
        return 0;
    if (command == 0x17) {
        write();
        return 0;
    }
    if (command != 3 && command != 6 && command != 8) {
        refuse("command " + std::to_string(command));
        return 0;
    }
    const unsigned block = registers_.value(kCount) + (registers_.value(kPointer) & 0xFFu) * 0x100;
    if (block < kFirstBlock || block > kLastBlock) {
        refuse("command " + std::to_string(command) + " for block " + std::to_string(block));
        return 0;
    }
    const auto bytes = flash_.subspan(block * kBlockSize, kBlockSize);
    if (command == 8)
        return std::all_of(bytes.begin(), bytes.end(), [](std::uint8_t b) { return b == 0xFF; }) ? 0 : 0x1B;
    if (command == 3) {
        std::fill(bytes.begin(), bytes.end(), std::uint8_t{0xFF});
        diag_.event(Channel::Syscon, "flash: block " + std::to_string(block) + " erased");
    }
    return 0;
}

void FlashLibrary::write() {
    const std::uint32_t to = registers_.value(kAddress) | static_cast<std::uint32_t>(registers_.value(kAddressHigh)) << 16;
    const std::uint32_t from = 0xF0000u + registers_.value(kPointer), words = registers_.value(kCount), size = 4 * words;
    if (words < 1 || words > 64)
        return refuse("a write of " + std::to_string(words) + " words");
    if (to % 4 || to < kFirstBlock * kBlockSize || to + size > (kLastBlock + 1) * kBlockSize)
        return refuse("a write to where nothing may be written, block " + std::to_string(to / kBlockSize));
    if (from < K0rCpu::kRamBase || from + size > K0rCpu::kRamBase + ram_.size())
        return refuse("a write whose data is not in RAM");
    const auto target = flash_.subspan(to, size);
    if (std::any_of(target.begin(), target.end(), [](std::uint8_t b) { return b != 0xFF; }))
        return refuse("a write to flash that is not erased, block " + std::to_string(to / kBlockSize));
    const auto source = ram_.subspan(from - K0rCpu::kRamBase, size);
    std::copy(source.begin(), source.end(), target.begin());
    diag_.event(Channel::Syscon, "flash: " + std::to_string(size) + " bytes written in block " + std::to_string(to / kBlockSize));
}

void FlashLibrary::state(State& s) {
    s.value(unlocked_);
    s.value(asked_);
}

}  // namespace vitaemu
