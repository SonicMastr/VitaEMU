// The syscon by itself: its processor with flash, RAM and registers, the pins that matter,
// the power button, and time. It runs the real firmware. docs/hardware/ernie.md.
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>

#include "common/bytes.h"
#include "core/diagnostics.h"
#include "core/scheduler.h"
#include "hw/board/battery.h"
#include "hw/board/controls.h"
#include "hw/board/touch_panel.h"

namespace vitaemu {

struct ErnieConfig {
    Bytes flash;       // 256 KiB: the firmware, and the NVS journal (hw/syscon/nvs_journal.h)
    Bytes scratchpad;  // 0x100 bytes, which the chip keeps over a reset
    // A PS TV's: a short press at 1.2 s, which it goes on after.
    bool power_button = true;  // held from the start (with a clock: from 1.2 s on) until 20 ms after the link opens;
                               // false: never pressed
    Battery battery{};         // as the power chips see it (ErnieBoard::set_battery)
    std::optional<unsigned> battery_percent;  // in its place one that empties and charges (BatteryCell)
    std::optional<std::uint32_t> clock;  // kept like the scratchpad: half seconds; none: the chip is new to its battery
    // The chip's clocks, its divider and its converter take their time, and so does an address in a
    // register that was just written (docs/hardware/k0r.md, "With --device-times").
    bool device_times = false;
    Picoseconds from = 0;  // where its time begins
};

class ErnieBoard {
public:
    // Throws FormatError for a wrong size, or if the journal's area is neither erased nor a
    // journal: the firmware would format it, and the settings would be gone. `diagnostics`
    // must outlive the board. The addresses of its registers are the syscon's own.
    ErnieBoard(ErnieConfig config, Diagnostics& diagnostics);
    ~ErnieBoard();
    ErnieBoard(const ErnieBoard&) = delete;
    ErnieBoard& operator=(const ErnieBoard&) = delete;
    ErnieBoard(ErnieBoard&&) = delete;
    ErnieBoard& operator=(ErnieBoard&&) = delete;

    // Asleep, with the SoC off and nothing held or plugged in: all that the chip holds, for a board
    // of the next run. NotAtRest while it is not so, or while something is under way: it may be
    // in a moment. It has the storage and RAM in it, which hold secrets.
    Bytes state();
    // The board that this was. `config` gives the flash but not its storage, and if it says how
    // full the battery is, that counts. FormatError for bytes that are no such state.
    ErnieBoard(ErnieConfig config, ByteSpan state, Diagnostics& diagnostics);
    // Its clock goes on by so many half seconds at once: those between two runs. An alarm that was
    // due in them comes now, and one that comes while the SoC is off switches it on.
    void time_passes(std::uint32_t half_seconds);
    // The same chip after a reset of its own, at the same time: it has its flash, the scratchpad, the clock and what
    // is plugged in and held. `button`: and it is switched on. Throws what the constructor does.
    std::unique_ptr<ErnieBoard> anew(bool button) const;
    // Somebody holds the power button until 20 ms after the link is open.
    void press_power();

    // One instruction or interrupt entry; or, asleep with nothing to do, the way to the
    // next event. False once the run has stopped.
    bool step();
    // Steps until this time, asleep to the moment itself. The last instruction may end a
    // little later.
    // It ends early where the SoC goes into reset: the time of what is there stops.
    bool run_until(Picoseconds time);
    Picoseconds now() const;
    std::uint64_t instructions() const;
    bool sleeping() const;

    bool drives_high(unsigned port, unsigned bit) const;  // an output whose latch is 1
    bool board_power() const { return drives_high(9, 5); }
    bool link_open() const { return drives_high(5, 6); }
    bool soc_on() const { return drives_high(1, 7); }  // the SoC's reset is let go
    // The SoC's memory has had its power since the SoC last went into reset: it is asleep, or
    // was. The firmware drives P9.1 high for that (docs/hardware/board-power.md).
    bool memory_kept() const;

    // The link to the SoC. The SoC raises its request line to ask for a frame; the syscon
    // then clocks it byte by byte: `other_end` takes the byte it sends and gives the one it
    // receives. P5.7 is low during a frame and high at its end.
    void request(bool level);
    void on_byte(std::function<std::uint8_t(std::uint8_t from_syscon)> other_end);
    void on_frame_done(std::function<void(bool level)> line);
    void on_soc(std::function<void(bool on)> line);  // P1.7
    // The motion sensor chip's supply (bit 7 of the power controller's register 0xA2) and
    // its reset (P6.3, low). At the syscon's own time.
    void on_motion(std::function<void(bool power, bool reset)> lines);
    bool motion_power() const;
    bool motion_reset() const { return !drives_high(6, 3); }

    // The memory card slot's supply (bit 15 of the power controller's register 0xAA), which
    // the SoC orders with command 0x089B.
    void on_card_power(std::function<void(bool on)> line);
    bool card_power() const;
    // The chip for Wi-Fi and Bluetooth has its supply (P14.0, which a kit's board drives low for it and the others
    // high) and is out of reset (P13.1). Both end when the console sleeps, and for half a second whenever the kernel
    // begins anew with it.
    void on_wifi_power(std::function<void(bool on)> line);
    bool wifi_power() const;

    TouchPanel& touch(unsigned panel);  // 0 the front, 1 the back
    // What the user holds from now on. The button that switched the console on is let go by
    // itself (ErnieConfig::power_button), whatever this says before then.
    void set_controls(const Controls& controls);
    // The battery and the charger from now on, and they stay that way. The firmware looks at
    // them when it next does. A battery that empties and charges (BatteryCell) takes its place with
    // ErnieConfig::battery_percent, or as Controls name a charge or the charger; the USB cable
    // counts only then.
    void set_battery(const Battery& battery);
    const Battery& battery() const;
    bool charging_light() const;

    // What outlives a run: the storage (kNvsStoreSize bytes), the scratchpad and the clock.
    // Throws what read_nvs_journal does.
    struct Memory {
        Bytes nvs, scratchpad;
        std::uint32_t clock = 0;
    };
    Memory memory() const;

    ByteSpan flash() const;
    ByteSpan ram() const;  // from K0rCpu::kRamBase. Both hold secrets.

private:
    struct Parts;
    std::unique_ptr<Parts> parts_;
};

}  // namespace vitaemu
