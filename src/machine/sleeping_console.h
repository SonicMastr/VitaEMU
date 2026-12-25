// A console that sleeps while the emulator is closed: what still has its power then, in a file.
// docs/hardware/board-power.md, "Between two runs".
#pragma once

#include <array>
#include <cstdint>
#include <filesystem>

#include "common/bytes.h"
#include "hw/devkit/cp.h"
#include "machine/cmep_machine.h"

namespace vitaemu {

struct SleepingConsole {
    KeptMemory memory;
    Bytes syscon;      // ErnieBoard::state()
    CpClock cp_clock;  // as it went to sleep for the PC
};

// What the memory of a sleeping system relies on: the storage as it left it, the console it is.
// Another one, and waking it would spoil the storage.
using SleepsOver = std::array<std::uint8_t, 32>;

// Only pages that hold something are written, through a file of another name first, so there is
// never half of one. It holds all the console's memory, with its secrets. std::runtime_error if
// it cannot be written.
void write_sleeping_console(const std::filesystem::path& path, const SleepingConsole& console, const SleepsOver& over);
// FormatError for something else, for a file that is cut off or damaged, and for one with
// another `over`.
SleepingConsole read_sleeping_console(const std::filesystem::path& path, const SleepsOver& over);

}  // namespace vitaemu
