#include "hw/syscon/ernie_board.h"

#include <algorithm>
#include <format>
#include <string>

#include "core/bus.h"
#include "cpu/rl78/k0r.h"
#include "firmware/syscon_update.h"
#include "hw/syscon/flash_library.h"
#include "hw/syscon/k0r_adc.h"
#include "hw/syscon/k0r_host_link.h"
#include "hw/syscon/k0r_i2c.h"
#include "hw/syscon/k0r_interrupt_unit.h"
#include "hw/syscon/k0r_multiplier.h"
#include "hw/syscon/k0r_registers.h"
#include "hw/syscon/k0r_serial.h"
#include "hw/syscon/k0r_timers.h"
#include "hw/syscon/nvs_journal.h"
#include "hw/syscon/power_chips.h"

namespace vitaemu {
namespace {

constexpr std::uint32_t kPort = 0xFFF00, kMode = 0xFFF20;
constexpr unsigned kNoPort = 10, kPorts = 16;
constexpr unsigned kRequestPort = 1, kRequestBit = 6, kRequestPin = 5;  // P1.6 is INTP5
constexpr unsigned kButtonPort = 4, kButtonBit = 6, kButtonPin = 1;     // P4.6 is INTP1 too
constexpr unsigned kPsPin = 13;                                         // P11.5 is INTP13
// The 3G modem's status line. No modem is powered, so it is low; high, the firmware waits
// 9 s at a switch-off for it to drop. docs/hardware/board-power.md.
constexpr unsigned kModemPort = 12, kModemBit = 6;
constexpr Picoseconds kHeldAfterLink = 20'000'000'000;       // 20 ms
constexpr Picoseconds kPressedWhenKept = 1'200'000'000'000;  // 1.2 s: it listens from 0.9 s on
// A PS TV goes on when the button is let go, a handheld while it is held.
constexpr Picoseconds kShortPress = 100'000'000'000;  // 100 ms
constexpr std::uint32_t kCsc = 0xFFFA1, kOsts = 0xFFFA3, kCkc = 0xFFFA4, kOsmc = 0xF00F3, kWdte = 0xFFFAB;
constexpr unsigned kStable[] = {8,  9,  10, 11,
                                13, 15, 17, 18};  // OSTC's bits from 7 down: after 2 to so many clocks of X1
constexpr std::uint32_t kRomSize = 0xEFFD0;       // 4 x the number of blocks, in the mask ROM

constexpr struct {
    std::uint32_t button;
    unsigned port, bit;  // low: pressed
} kButtons[] = {
    {button::up, 8, 0},         {button::right, 8, 1},
    {button::down, 8, 2},       {button::left, 8, 3},
    {button::triangle, 8, 4},   {button::circle, 8, 5},
    {button::cross, 8, 6},      {button::square, 8, 7},
    {button::select, 5, 0},     {button::l, 5, 1},
    {button::r, 5, 2},          {button::start, 5, 3},
    {button::volume_up, 11, 2}, {button::volume_down, 11, 3},
    {button::ps, 11, 5},        {button::power, kButtonPort, kButtonBit},
};
// The multi connector: a level that says what is in it, and a pin that a network adapter ties
// to ground. docs/STANDINS.md 218.
constexpr unsigned kConnectorPort = 2, kConnectorBit = 0, kConnector = 11, kNothingIn = 0x3FF, kAdapterIn = 0;
// The headphones' socket ties its pin to ground when there is a plug in it.
constexpr unsigned kJackPort = 14, kJackBit = 2;
// The battery that empties: the gauge measures once a second, and the console takes this many mA.
constexpr Picoseconds kGaugeSecond = 1'000'000'000'000;
constexpr unsigned kLoadOn = 250, kLoadAsleep = 5, kLoadOff = 1;
// The sticks sit turned in the case: their x is on ANI14 and ANI12, their y on ANI15 and ANI13, and two of the
// four fall as the stick goes right or down. The chip's program turns them back (analogReport's answer).
constexpr struct {
    unsigned channel;
    bool falls;
} kSticks[] = {{14, true}, {15, false}, {12, false}, {13, true}};  // left x and y, right x and y
std::uint16_t stick_level(unsigned axis, std::uint8_t at) {
    return static_cast<std::uint16_t>(
        std::min(0x3FF, (kSticks[axis].falls ? 0x100 - at : at) * 4));  // 0x200 in the middle
}

bool all_erased(ByteSpan data) {
    return std::ranges::all_of(data, [](std::uint8_t b) { return b == 0xFF; });
}

struct RomSize : Device {
    const char* name() const override { return "syscon mask ROM"; }
    std::uint32_t read(Addr offset, unsigned size) override {
        if (offset + size > 2)
            throw UnmappedOffset(name(), offset);
        return 4 * K0rCpu::kFlashSize / FlashLibrary::kBlockSize >> 8 * offset & (size == 1 ? 0xFF : 0xFFFF);
    }
    void write(Addr offset, unsigned /*size*/, std::uint32_t /*value*/) override {
        throw UnmappedOffset(name(), offset);
    }
};

struct Stored {
    std::uint32_t address;
    const char* name;
    unsigned size;
    std::uint16_t reset;
};

// Settings that nothing in the model follows. docs/STANDINS.md rows 85 and 88.
constexpr Stored kStored[] = {
    {0xF0035, "PU5", 1, 0},   {0xF0038, "PU8", 1, 0},   {0xF0039, "PU9", 1, 0},   {0xF003B, "PU11", 1, 0},
    {0xF0017, "ADPC", 1, 0},  {0xF0060, "NFEN0", 1, 0}, {0xFFFA5, "CKS0", 1, 0},  {0xFFFA0, "CMC", 1, 0},
    {kOsts, "OSTS", 1, 7},    {0xF00F0, "PER0", 1, 0},  {0xF00F1, "PER1", 1, 0},  {0xF0128, "SO0", 2, 0},
    {0xF012A, "SOE0", 2, 0},  {0xF016A, "SOE1", 2, 0},  {0xF0204, "SIR20", 2, 0}, {0xF0206, "SIR21", 2, 0},
    {0xF0208, "SMR20", 2, 0}, {0xF020A, "SMR21", 2, 0}, {0xF020C, "SCR20", 2, 0}, {0xF020E, "SCR21", 2, 0},
    {0xF0216, "SPS2", 2, 0},  {0xF0218, "SO2", 2, 0},   {0xF021A, "SOE2", 2, 0},  {0xF0220, "SOL2", 2, 0},
};
constexpr Stored kReadZero[] = {{0xF0164, "ST1", 2, 0}, {0xF0212, "SS2", 2, 0}, {0xF0214, "ST2", 2, 0}};
constexpr Stored kSerialData[] = {{0xFFF4C, "SDR20", 2, 0}, {0xFFF4E, "SDR21", 2, 0}};
constexpr const char* kPortNames[kPorts] = {"P0", "P1", "P2", "P3",  "P4",  "P5",  "P6",  "P7",
                                            "P8", "P9", "",   "P11", "P12", "P13", "P14", "P15"};
constexpr const char* kModeNames[kPorts] = {"PM0", "PM1", "PM2", "PM3",  "PM4",  "PM5",  "PM6",  "PM7",
                                            "PM8", "PM9", "",    "PM11", "PM12", "PM13", "PM14", "PM15"};

ErnieConfig checked(ErnieConfig config) {
    if (config.flash.size() != K0rCpu::kFlashSize)
        throw FormatError("the syscon's flash has " + std::to_string(config.flash.size()) + " bytes, not 262144");
    const ByteSpan journal = sub(config.flash, kNvsJournalBase, kNvsJournalSize);
    if (!all_erased(journal))
        static_cast<void>(read_nvs_journal(journal, nvs_layout_of(config.flash)));
    static_cast<void>(make_kept_ram(config.scratchpad));
    return config;
}

}  // namespace

struct ErnieBoard::Parts {
    Diagnostics& diag;
    ErnieConfig config;
    Bytes ram = Bytes(K0rCpu::kRamSize);
    Scheduler scheduler{config.from};
    K0rRegisters registers{diag};
    Bus bus;
    K0rCpu cpu{config.flash, ram, bus, diag};
    K0rInterruptUnit interrupts{registers, [this] { cpu.hold_interrupts(); }};
    K0rTimers timers{registers, interrupts, scheduler, diag};
    K0rRtc rtc{registers, interrupts, scheduler, diag};
    K0rI2c i2c{registers, interrupts, scheduler, diag};
    PowerController power_controller;
    BatteryChip battery_chip;
    BatteryChipPart charger_part{battery_chip, 0xA0}, gauge_part{battery_chip, 0};  // of a handheld's board
    Thermometer thermometer;                                                        // of a PS TV's
    const std::uint32_t board = rd32(config.flash, 0xF00);
    const bool television = board == kTelevisionSysconBoard;
    std::optional<BatteryCell> cell;  // none: the battery stays as it was set
    std::uint64_t next_second = 0;
    Picoseconds began = 0;                              // the processor's run
    Picoseconds clock = kK0rClock, turn_clock = clock;  // the processor's now, and that of the run
    Picoseconds stands = 0;                             // it stands still so long after this run
    Picoseconds x1_on = 0;
    bool light = false;
    K0rHostLink host{ram, registers, interrupts, scheduler, diag};
    K0rSerial touch_link{registers, interrupts, scheduler, diag};
    K0rAdc adc{registers, interrupts, scheduler};
    K0rMultiplier multiplier{registers, interrupts, scheduler};
    TouchPanel touch[2]{{0, diag}, {1, diag}};
    FlashLibrary library{config.flash, ram, registers, cpu, diag};
    std::uint8_t pins[kPorts]{};  // what an input reads
    bool power = false, link = false, soc = false, held = false, early = false, done = false, memory_kept = false;
    std::function<void(bool)> on_done, on_soc;
    std::function<void(bool, bool)> on_motion;
    bool motion_power = false, motion_reset = true;
    std::function<void(bool)> on_card_power;
    bool card_power = false;
    std::function<void(bool)> on_wifi_power;
    bool wifi_power = false;
    Controls controls;

    Parts(ErnieConfig c, Diagnostics& d) : diag(d), config(checked(std::move(c))) {
        std::ranges::fill(pins, std::uint8_t{0xFF});
        const Bytes kept = make_kept_ram(config.scratchpad, config.clock);
        std::ranges::copy(kept, ram.begin() + (kKeptRamBase - K0rCpu::kRamBase));
        add_ports();
        add_clock();
        for (const Stored& s : kStored)
            registers.add(s.address, {.name = s.name, .size = s.size, .reset = s.reset});
        for (const Stored& s : kReadZero)
            registers.add(s.address, {.name = s.name, .size = s.size, .read = [] { return std::uint16_t{0}; }});
        for (const Stored& s : kSerialData) {
            registers.add(s.address, {.name = s.name, .size = s.size, .whole = true});
            diag.mask_range(s.address, s.size);
        }
        diag.mask_range(0xFFF50, 1);
        adc.set_level(kConnector, kNothingIn);
        for (unsigned axis = 0; axis < controls.sticks.size(); axis++)
            adc.set_level(kSticks[axis].channel, stick_level(axis, controls.sticks[axis]));
        cpu.set_interrupts(&interrupts);
        cpu.set_clock([this](std::uint64_t clocks) {  // no event is due yet: the run would have ended
            if (const Picoseconds more = began + clocks * turn_clock - scheduler.now())
                scheduler.advance(more);
        });
        if (config.device_times) {
            cpu.wait_for_registers(true);
            adc.take_time();
            multiplier.take_time();
            library.take_time(clock);
            clock = 2 * kK0rClock;  // CKC as it is after a reset
        }
        battery_chip.set_battery(config.battery);
        if (config.battery_percent)
            use_cell(*config.battery_percent);
        power_controller.on_change = [this] {
            motion_changed();
            if (std::exchange(card_power, power_controller.value(0xAA) >> 15) != card_power && on_card_power)
                on_card_power(card_power);
        };
        battery_chip.on_change = [this] { light_changed(); };
        i2c.attach(0xD0, power_controller);
        if (television) {
            i2c.attach(0x98, thermometer);
        } else if (board == kRetailSysconBoard) {
            i2c.attach(0xA8, charger_part);
            i2c.attach(0xAA, gauge_part);
        } else {
            i2c.attach(0xA4, battery_chip);
        }
        // The RTC has a crystal of its own, and the pins need no clock: those wake it.
        // Timers stand still until then; what else runs on the clock ends the run.
        cpu.set_clock_users([this]() -> const char* {
            if (adc.converting())
                return "the A/D converter";
            if (i2c.busy())
                return "a transfer on the I2C bus";
            if (host.busy())
                return "a byte to the SoC";
            if (touch_link.busy())
                return "a byte to a touch panel";
            if (multiplier.busy())
                return "a division";
            if (!interrupts.pending())  // with a request it is over at once
                timers.stand_still();
            return nullptr;
        });
        host.on_channel2 = [this](bool on) { touch_link.enable(on); };
        touch_link.on_byte = [this](std::uint8_t sent) {
            if (television)  // it has no panels
                return std::uint8_t{0xFF};
            const std::uint8_t a = touch[0].exchange(sent);
            const std::uint8_t b = touch[1].exchange(sent);
            return static_cast<std::uint8_t>(a & b);  // one that is not selected leaves the line high
        };
        registers.map(bus);
        bus.map_device(kRomSize, 2, std::make_shared<RomSize>());
        bus.set_observer(&diag);
        pins[kRequestPort] &= ~(1u << kRequestBit);  // no frame is asked for
        pins[kModemPort] &= ~(1u << kModemBit);
        if (config.power_button) {
            held = true;
            if (config.clock || television) {
                // A chip that never lost its supply was running: it is off until it sees the button go down.
                // A PS TV's is off so after a power-on too.
                early = true;
                scheduler.schedule(kPressedWhenKept, [this] {
                    early = false;
                    press_now();
                });
            } else {
                press();
            }
        }
    }

    // Goes through everything the board holds. Not the wires to the rest of the machine, which
    // whoever takes the board attaches again, nor `controls`: nothing is held.
    void state(State& s) {
        s.rest(!soc, "the SoC is on");
        s.rest(!motion_power, "the motion chip has power");
        s.rest(!held && !early, "the power button is still held from the start");
        s.rest(controls == Controls{.battery = controls.battery}, "something is held or plugged in");
        s.scheduler(scheduler);
        cpu.state(s);
        s.bytes(ram);
        s.bytes(std::span(config.flash).subspan(kNvsJournalBase, kNvsJournalSize));
        registers.state(s);
        timers.state(s);
        rtc.state(s);
        i2c.state(s);
        power_controller.state(s);
        battery_chip.state(s);
        if (television)
            thermometer.state(s);
        bool has_cell = cell.has_value();
        s.value(has_cell);
        if (has_cell) {
            if (!cell)
                cell.emplace(0);
            cell->state(s);
        }
        s.event(scheduler, next_second, [this] { battery_second(); });
        host.state(s);
        touch_link.state(s);
        adc.state(s);
        multiplier.state(s);
        s.rest(!stands, "the syscon changes its clock");
        if (config.device_times)
            clock = cpu_clock(registers.value(kCkc));
        for (TouchPanel& panel : touch)
            panel.state(s);
        library.state(s);
        for (std::uint8_t& port : pins)
            s.value(port);
        for (bool* flag : {&light, &power, &link, &soc, &done, &memory_kept, &motion_power, &motion_reset, &card_power})
            s.value(*flag);
        s.end(scheduler);
    }

    void press() {
        pins[kButtonPort] &= ~(1u << kButtonBit);
        say("power button pressed");
    }

    // While the chip listens.
    void press_now() {
        press();
        interrupts.pin_edge(kButtonPin, false);
        if (television)
            scheduler.schedule(kShortPress, [this] { let_go(); });
    }

    void let_go() {
        if (!std::exchange(held, false) || controls.buttons & button::power)
            return;  // somebody holds it on
        pins[kButtonPort] |= 1u << kButtonBit;
        say("power button released");
        interrupts.pin_edge(kButtonPin, true);
    }

    void say(const char* what) {
        diag.event(Channel::Syscon, std::format("{} at {} us", what, scheduler.now() / 1'000'000));
    }

    // Asked for the SoC's reset with every step, so not by the registers' addresses.
    const std::uint16_t *ports[kPorts] = {}, *modes[kPorts] = {};
    bool drives_high(unsigned port, unsigned bit) const { return *ports[port] & ~*modes[port] & 1u << bit; }
    bool drives_low(unsigned port, unsigned bit) const { return ~*ports[port] & ~*modes[port] & 1u << bit; }
    // With the chip on, a development kit's board has P14.0 low.
    bool wifi_runs() const {
        return (board == kSysconBoard ? drives_low(14, 0) : drives_high(14, 0)) && drives_high(13, 1);
    }

    void add_ports() {
        const auto changed = [this](std::uint16_t, std::uint16_t) { outputs_changed(); };
        for (unsigned n = 0; n < kPorts; ++n) {
            if (n == kNoPort)
                continue;
            registers.add(kPort + n, {.name = kPortNames[n],
                                      .read =
                                          [this, n] {
                                              const unsigned mode = registers.value(kMode + n);
                                              return static_cast<std::uint16_t>((registers.value(kPort + n) & ~mode) |
                                                                                (pins[n] & mode));
                                          },
                                      .write = changed});
            registers.add(kMode + n, {.name = kModeNames[n], .reset = 0xFF, .write = changed});
            ports[n] = &registers.stored(kPort + n);
            modes[n] = &registers.stored(kMode + n);
        }
    }

    void motion_changed() {
        const bool power_now = power_controller.value(0xA2) & 0x80;
        const bool reset_now = !drives_high(6, 3);
        if (power_now == motion_power && reset_now == motion_reset)
            return;
        motion_power = power_now;
        motion_reset = reset_now;
        if (on_motion)
            on_motion(motion_power, motion_reset);
    }

    void outputs_changed() {
        motion_changed();
        if (std::exchange(wifi_power, wifi_runs()) != wifi_power && on_wifi_power)
            on_wifi_power(wifi_power);
        for (unsigned n = 0; n < 2; n++)  // P0.1 the front one, P0.0 the back one, low
            touch[n].select(!(registers.value(kMode) & 2u >> n) && !(registers.value(kPort) & 2u >> n));
        if (drives_high(9, 5) != power) {
            power = !power;
            say(power ? "board power on" : "board power off");
        }
        const bool holds_memory = drives_high(9, 1);
        if (!holds_memory && !power && memory_kept) {
            memory_kept = false;
            say("the memories lose their power");
        }
        if (drives_high(1, 7) != soc) {
            soc = !soc;
            if (!soc)
                memory_kept = holds_memory;
            say(soc ? "SoC let go" : "SoC in reset");
            if (on_soc)
                on_soc(soc);
        }
        if (drives_high(5, 7) != done) {
            done = !done;
            if (on_done)
                on_done(done);
        }
        if (drives_high(5, 6) != link) {
            link = !link;
            say(link ? "link open" : "link closed");
            if (link && held) {
                scheduler.schedule(kHeldAfterLink, [this] { let_go(); });
            }
        }
    }

    void set_controls(const Controls& next) {
        for (const auto& b : kButtons) {
            if ((next.buttons ^ controls.buttons) & b.button) {
                if (early && b.button == button::power)
                    continue;  // it goes down when the board says so
                const bool up = !(next.buttons & b.button);
                const auto bit = static_cast<std::uint8_t>(1u << b.bit);
                if (((pins[b.port] & bit) != 0) == up)
                    continue;  // the power button may be held still from the start
                pins[b.port] ^= bit;
                if (b.button == button::power)
                    interrupts.pin_edge(kButtonPin, up);
                if (b.button == button::ps)
                    interrupts.pin_edge(kPsPin, up);
            }
        }
        for (unsigned axis = 0; axis < next.sticks.size(); axis++) {
            if (next.sticks[axis] != controls.sticks[axis])
                adc.set_level(kSticks[axis].channel, stick_level(axis, next.sticks[axis]));
        }
        const auto fingers = [](TouchPanel& panel, const auto& now, const auto& before, unsigned top, unsigned bottom) {
            for (unsigned id = 0; id < now.size(); id++) {
                if (const Controls::Finger& f = now[id]; f != before[id]) {
                    if (f.down) {
                        panel.down(id, {.x = f.x, .y = std::clamp<unsigned>(f.y, top, bottom) - top});
                    } else {
                        panel.up(id);
                    }
                }
            }
        };
        fingers(touch[0], next.front, controls.front, 0, 1087);
        fingers(touch[1], next.back, controls.back, Controls::kBackTop, Controls::kBackBottom);
        if (next.network_adapter != controls.network_adapter) {
            pins[kConnectorPort] ^= 1u << kConnectorBit;
            adc.set_level(kConnector, next.network_adapter ? kAdapterIn : kNothingIn);
        }
        if ((next.jack == Jack::empty) != (controls.jack == Jack::empty))
            pins[kJackPort] ^= 1u << kJackBit;
        const bool charged = next.battery.turn != controls.battery.turn;
        if (!cell && (charged || next.charger != controls.charger)) {
            use_cell(charged ? next.battery.percent : config.battery.percent);
        } else if (charged) {
            cell->set_percent(next.battery.percent);
        }
        controls = next;
        show_cell();
    }

    void use_cell(unsigned percent) {
        cell.emplace(percent);
        show_cell();
        next_second = scheduler.schedule(kGaugeSecond, [this] { battery_second(); });
    }

    // Tells the battery's chip what the cell, if there is one, has to say.
    void show_cell() {
        if (!cell)
            return;
        cell->set_supply(controls.charger, controls.usb_cable);
        battery_chip.set_battery(cell->reading(), true);
        light_changed();
    }

    // What the board draws from the cell, in mA.
    unsigned load_ma() const {
        if (power)
            return kLoadOn;
        return memory_kept ? kLoadAsleep : kLoadOff;
    }

    void battery_second() {
        if (!cell)  // the seconds are counted only while there is one
            return;
        cell->second(load_ma(), battery_chip.limits());
        show_cell();
        next_second = scheduler.schedule(kGaugeSecond, [this] { battery_second(); });
    }

    void light_changed() {
        if (battery_chip.light() == light)
            return;
        light = !light;
        say(light ? "charging light on" : "charging light off");
    }

    void request(bool level) {
        const std::uint8_t bit = 1u << kRequestBit;
        if (((pins[kRequestPort] & bit) != 0) == level)
            return;
        pins[kRequestPort] ^= bit;
        interrupts.pin_edge(kRequestPin, level);
    }

    static Picoseconds cpu_clock(unsigned ckc) { return kK0rClock << (ckc & 7); }

    void add_clock() {
        registers.add(kCsc, {.name = "CSC", .reset = 0xC0, .write = [this](std::uint16_t value, std::uint16_t old) {
                                 if (old & ~value & 0x80)
                                     x1_on = scheduler.now();
                             }});
        registers.add(0xFFFA2, {.name = "OSTC",
                                .read =
                                    [this] {
                                        unsigned steps = (registers.value(kOsts) & 7) + 1;
                                        if (config.device_times) {
                                            const std::uint64_t passed = (scheduler.now() - x1_on) / kK0rClock;
                                            while (steps && passed >> kStable[steps - 1] == 0)
                                                --steps;
                                        }
                                        return static_cast<std::uint16_t>(
                                            registers.value(kCsc) & 0x80 ? 0 : 0xFF00 >> steps & 0xFF);
                                    },
                                .write =
                                    [this](std::uint16_t, std::uint16_t) {
                                        registers.unsupported(0xFFFA2, "it is a status and cannot be written");
                                    }});
        // Bits 7 and 5 say which clock runs, 6 and 4 which one was asked for.
        registers.add(kCkc, {.name = "CKC",
                             .reset = 9,
                             .read =
                                 [this] {
                                     const unsigned v = registers.value(kCkc);
                                     return static_cast<std::uint16_t>((v & ~0xA0u) | (v & 0x50) << 1);
                                 },
                             .write =
                                 [this](std::uint16_t value, std::uint16_t) {
                                     if (!config.device_times)
                                         return;
                                     if (value & 0x40 || (value & 7) > 5) {
                                         registers.unsupported(kCkc, "a clock whose speed is not modelled");
                                         return;
                                     }
                                     clock = cpu_clock(value);
                                 }});
        registers.add(kOsmc, {.name = "OSMC", .write = [this](std::uint16_t value, std::uint16_t old) {
                                  if (config.device_times && value & ~old & 1)
                                      stands = 281 * clock / 2;  // 140.5 clocks
                              }});
        // The watchdog. 0xAC starts its time anew, anything else resets the chip. Its time does not run out here.
        registers.add(kWdte, {.name = "WDTE", .reset = 0x9A, .write = [this](std::uint16_t value, std::uint16_t) {
                                  registers.set(kWdte, 0x9A);
                                  if (value != 0xAC)
                                      registers.unsupported(kWdte, "the program resets itself through its watchdog");
                              }});
        registers.add(0xFFFA8, {.name = "RESF", .write = [this](std::uint16_t, std::uint16_t) {
                                    registers.unsupported(0xFFFA8, "it is a status and cannot be written");
                                }});
    }

    // One instruction, or a sleep. With a `limit` as many instructions as there is time for until then,
    // or until something may happen that they do not do themselves: an event, or an access to a register.
    bool step(Picoseconds limit = UINT64_MAX) {
        if (diag.stopped())
            return false;
        if (cpu.sleeping() && !interrupts.pending()) {
            const Picoseconds next = scheduler.until_next_event();
            if (limit != UINT64_MAX && (next == UINT64_MAX || limit - scheduler.now() < next)) {
                scheduler.advance(limit - scheduler.now());
                return true;
            }
            if (next == UINT64_MAX) {
                diag.stop("syscon asleep", cpu.pc(), "it halted, and nothing is left that could wake it");
                return false;
            }
            scheduler.advance(next);
            return !diag.stopped();
        }
        timers.go_on();
        began = scheduler.now();
        turn_clock = clock;
        const Picoseconds time = limit == UINT64_MAX ? 0 : std::min(scheduler.until_next_event(), limit - began);
        const RunResult result = cpu.run(time / turn_clock + (time % turn_clock != 0));
        const Picoseconds more = began + result.cycles * turn_clock - scheduler.now() + std::exchange(stands, 0);
        if (result.reason == StopReason::Requested) {
            const std::uint32_t block = cpu.pc() / FlashLibrary::kBlockSize;
            const bool blank =
                all_erased(sub(config.flash, block * FlashLibrary::kBlockSize, FlashLibrary::kBlockSize));
            diag.stop(blank ? "erased flash executed" : "syscon reset", cpu.pc(), "in block " + std::to_string(block));
        }
        if (diag.stopped()) {
            if (more < scheduler.until_next_event())
                scheduler.advance(more);
            return false;
        }
        scheduler.advance(more);
        return !diag.stopped();
    }
};

ErnieBoard::ErnieBoard(ErnieConfig config, Diagnostics& diagnostics)
    : parts_(std::make_unique<Parts>(std::move(config), diagnostics)) {}
ErnieBoard::ErnieBoard(ErnieConfig config, ByteSpan state, Diagnostics& diagnostics) {
    const std::optional<unsigned> percent = std::exchange(config.battery_percent, std::nullopt);
    config.power_button = false;
    parts_ = std::make_unique<Parts>(std::move(config), diagnostics);
    State from(state);
    parts_->state(from);
    if (std::optional<BatteryCell>& cell = parts_->cell; percent && cell) {
        cell->set_percent(*percent);
        parts_->show_cell();
    } else if (percent) {
        parts_->use_cell(*percent);
    }
}
ErnieBoard::~ErnieBoard() = default;

std::unique_ptr<ErnieBoard> ErnieBoard::anew(bool button) const {
    const Memory kept = memory();
    ErnieConfig config = parts_->config;
    config.scratchpad = kept.scratchpad;
    config.clock = kept.clock;
    config.power_button = button;
    config.battery_percent.reset();
    if (parts_->cell) {
        config.battery_percent = battery().percent;
    } else {
        config.battery = battery();
    }
    config.from = now();
    auto board = std::make_unique<ErnieBoard>(std::move(config), parts_->diag);
    board->set_controls(parts_->controls);
    return board;
}

Bytes ErnieBoard::state() {
    State s;
    parts_->state(s);
    return s.take();
}

void ErnieBoard::time_passes(std::uint32_t half_seconds) {
    constexpr std::size_t kClock = kKeptRamBase - K0rCpu::kRamBase + kKeptClock;
    wr32(parts_->ram, kClock, rd32(parts_->ram, kClock) + half_seconds);
}

void ErnieBoard::press_power() {
    parts_->held = true;
    parts_->press_now();
}

bool ErnieBoard::step() { return parts_->step(); }
bool ErnieBoard::run_until(Picoseconds time) {
    while (now() < time) {
        const bool on = soc_on();
        if (!parts_->step(time))
            return false;
        if (on && !soc_on())
            break;
    }
    return !parts_->diag.stopped();
}
Picoseconds ErnieBoard::now() const { return parts_->scheduler.now(); }
std::uint64_t ErnieBoard::instructions() const { return parts_->cpu.instructions(); }
bool ErnieBoard::sleeping() const { return parts_->cpu.sleeping(); }
bool ErnieBoard::memory_kept() const { return parts_->memory_kept; }

bool ErnieBoard::drives_high(unsigned port, unsigned bit) const { return parts_->drives_high(port, bit); }
bool ErnieBoard::wifi_power() const { return parts_->wifi_runs(); }
void ErnieBoard::on_byte(std::function<std::uint8_t(std::uint8_t)> other_end) {
    parts_->host.on_byte = std::move(other_end);
}
void ErnieBoard::on_frame_done(std::function<void(bool)> line) { parts_->on_done = std::move(line); }
void ErnieBoard::on_soc(std::function<void(bool)> line) { parts_->on_soc = std::move(line); }
void ErnieBoard::on_motion(std::function<void(bool, bool)> lines) { parts_->on_motion = std::move(lines); }
bool ErnieBoard::motion_power() const { return parts_->motion_power; }
void ErnieBoard::on_card_power(std::function<void(bool)> line) { parts_->on_card_power = std::move(line); }
bool ErnieBoard::card_power() const { return parts_->card_power; }
void ErnieBoard::on_wifi_power(std::function<void(bool)> line) { parts_->on_wifi_power = std::move(line); }
void ErnieBoard::request(bool level) { parts_->request(level); }
void ErnieBoard::set_controls(const Controls& controls) { parts_->set_controls(controls); }
void ErnieBoard::set_battery(const Battery& battery) {
    if (parts_->cell)
        parts_->scheduler.cancel(parts_->next_second);
    parts_->cell.reset();
    parts_->battery_chip.set_battery(battery);
    parts_->light_changed();
}
const Battery& ErnieBoard::battery() const { return parts_->battery_chip.battery(); }
bool ErnieBoard::charging_light() const { return parts_->battery_chip.light(); }
TouchPanel& ErnieBoard::touch(unsigned panel) { return parts_->touch[panel]; }
ErnieBoard::Memory ErnieBoard::memory() const {
    const ByteSpan kept = sub(parts_->ram, kKeptRamBase - K0rCpu::kRamBase, kKeptRamSize);
    const ByteSpan pad = kept.subspan(kKeptScratchpad);
    return {read_nvs_journal(sub(parts_->config.flash, kNvsJournalBase, kNvsJournalSize),
                             nvs_layout_of(parts_->config.flash)),
            Bytes(pad.begin(), pad.end()), rd32(kept, kKeptClock)};
}
ByteSpan ErnieBoard::flash() const { return parts_->config.flash; }
ByteSpan ErnieBoard::ram() const { return parts_->ram; }

}  // namespace vitaemu
