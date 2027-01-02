#include "hw/radio/radio_chip.h"

#include <algorithm>
#include <map>
#include <optional>
#include <stdexcept>
#include <utility>

#include "hw/radio/access_point.h"
#include "hw/radio/bluetooth_link.h"
#include "hw/radio/bluetooth_radio.h"
#include "hw/radio/copy_engines.h"
#include "hw/radio/frame_cipher.h"
#include "hw/radio/radio_baseband.h"
#include "hw/radio/radio_clocks.h"
#include "hw/radio/radio_interrupts.h"
#include "hw/radio/radio_mac.h"
#include "hw/radio/radio_pins.h"
#include "hw/radio/radio_serial.h"
#include "hw/radio/radio_timers.h"
#include "hw/radio/radio_units.h"
#include "hw/radio/radio_wires.h"
#include "hw/radio/rom_patches.h"
#include "hw/radio/sdio_functions.h"
#include "hw/radio/slow_clock.h"
#include "hw/radio/wifi_radio.h"
#include "hw/register_list.h"

namespace vitaemu {

namespace {
constexpr Addr kProgram = 0, kRom = 0x03F0'0000, kData = 0x0400'0000, kPackets = 0xC000'0000;
constexpr Addr kRomAgain = 0xFFFF'0000;  // its beginning, where the processor begins
constexpr std::size_t kRomAgainSize = 0x1'0000;
constexpr std::size_t kProgramSize = 0x10'0000, kDataSize = 0x1'0000, kPacketsSize = 0x4'0000;

constexpr Picoseconds kTurn = 20'000'000;  // so long it may be behind the console, unless somebody looks at it

constexpr std::uint32_t kSeveral = 0x1000;  // an address that stands for several ports
constexpr std::size_t kBlock = 256;         // each of their packets begins at one

// What the chip wakes up for: the slow clock's countdown, and the kernel, which has one for each function
constexpr std::uint32_t kAwake = 1u << 5, kKernelWakes = 1u << 20;

std::shared_ptr<Ram> filled(ByteSpan data) {
    auto ram = std::make_shared<Ram>(data.size());
    std::ranges::copy(data, ram->bytes().begin());
    return ram;
}

// The ports that an address means: one, or those from one on that have a bit, where 0 comes again after 15.
std::vector<unsigned> ports_of(std::uint32_t at) {
    const unsigned first = at & 0xF;
    if (!(at & kSeveral))
        return {first};
    std::vector<unsigned> out;
    for (unsigned n = 0; n < 8; n++) {
        if (at >> (4 + n) & 1)
            out.push_back((first + n) & 0xF);
    }
    return out;
}

std::size_t whole_blocks(std::size_t size) { return (size + kBlock - 1) / kBlock * kBlock; }
}  // namespace

struct RadioChip::Chip {
    Diagnostics& diag;
    Scheduler scheduler;
    Bus bus;
    std::shared_ptr<Ram> program = std::make_shared<Ram>(kProgramSize);
    std::shared_ptr<Ram> rom;
    std::shared_ptr<Ram> data = std::make_shared<Ram>(kDataSize);
    std::shared_ptr<Ram> packets = std::make_shared<Ram>(kPacketsSize);
    Bytes rom_code;  // as the processor fetches it
    ArmV5 cpu;
    bool on = false;
    Picoseconds cycle = 0;  // the processor's, while it is in the middle of a run; 0 when it is not
    RadioWires wires;
    std::shared_ptr<RadioInterrupts> interrupts = std::make_shared<RadioInterrupts>();
    std::shared_ptr<RadioTimers> timers = std::make_shared<RadioTimers>(wires);
    std::shared_ptr<RomPatches> patches;
    std::shared_ptr<RadioClocks> clocks = std::make_shared<RadioClocks>(wires);
    std::shared_ptr<SlowClock> slow_clock = std::make_shared<SlowClock>(wires, [this] { clocks->raise(kAwake); });
    WifiRadio wifi{wires};
    AnalogPart analog{diag};
    BluetoothRadio bluetooth{wires};
    std::shared_ptr<RadioSerial> serial = std::make_shared<RadioSerial>(RadioSerial::Units{wifi, analog, bluetooth});
    std::optional<AccessPoint> access_point;
    std::shared_ptr<RadioMac> mac = std::make_shared<RadioMac>(
        wires, bus,
        RadioMac::Air{[this] { return wifi.megahertz(); },
                      [this](const AirFrame& frame) { return access_point && access_point->take(frame); }});
    std::shared_ptr<FrameCipher> cipher = std::make_shared<FrameCipher>(wires, bus);
    std::shared_ptr<RadioBaseband> baseband = std::make_shared<RadioBaseband>();
    std::shared_ptr<RadioPins> pins = std::make_shared<RadioPins>();
    std::shared_ptr<BluetoothLink> link = std::make_shared<BluetoothLink>(wires, bluetooth);
    std::shared_ptr<Ram> link_memory = std::make_shared<Ram>(BluetoothLink::kMemorySize);
    // Of this one only is known that the program sets bit 7 once, as it starts.
    std::shared_ptr<RegisterList> latch = std::make_shared<RegisterList>(
        "radio chip latch", std::map<Addr, RegisterList::Kind>{{0, RegisterList::Kind::ReadWrite}});
    std::shared_ptr<CopyEngines> copies = std::make_shared<CopyEngines>(bus, diag);
    std::shared_ptr<SdioFunctions> sdio = std::make_shared<SdioFunctions>(
        wires, bus, [this](unsigned function) { clocks->raise(kKernelWakes << function); });

    Chip(ByteSpan rom_file, Diagnostics& diagnostics, Picoseconds begin, NetLink* network, const std::string& password)
        : diag(diagnostics),
          scheduler(begin),
          rom(filled(rom_file)),
          rom_code(rom_file.begin(), rom_file.end()),
          cpu({{kProgram, program->bytes()},
               {kRom, rom->bytes(), false, rom_code},
               {kData, data->bytes()},
               {kPackets, packets->bytes()},
               {kRomAgain, rom->bytes().first(kRomAgainSize), false, ByteSpan(rom_code).first(kRomAgainSize)}},
              bus, diag, ArmV5::Vectors::High),
          wires{diag, scheduler, [this] { return scheduler.now() + cpu.cycles_so_far() * cycle; },
                [this](unsigned line, bool level) { interrupts->set_line(line, level); }, [this] { cpu.end_run(); }},
          patches(std::make_shared<RomPatches>(rom->bytes(), rom_code, [this] { return cpu.last_trap(); })) {
        bus.map_ram(kProgram, program, 0, kProgramSize, "radio chip program");
        bus.map_ram(kRom, rom, 0, kRomSize, "radio chip ROM");
        bus.map_ram(kData, data, 0, kDataSize, "radio chip data");
        bus.map_ram(kPackets, packets, 0, kPacketsSize, "radio chip packets");
        bus.map_device(0x8000'0000, SdioFunctions::kSize, sdio);
        bus.map_device(0x8000'2000, RadioClocks::kSize, clocks);
        bus.map_device(0x8000'2400, SlowClock::kSize, slow_clock);
        bus.map_device(0x8000'2800, 0x200, interrupts);
        bus.map_device(0x8000'3000, 0x100, timers);
        bus.map_device(0x8000'3800, 0x100, patches);
        bus.map_device(0x8000'A000, RadioMac::kSize, mac);
        bus.map_device(0x8000'E800, 0x100, copies);
        bus.map_device(0x9000'0000, RadioPins::kSize, pins);
        bus.map_device(0x9000'0800, RadioSerial::kSize, serial);
        bus.map_device(0x9000'0C70, 4, latch);
        bus.map_device(0x9000'2000, RadioBaseband::kSize, baseband);
        bus.map_device(0x9000'A000, FrameCipher::kSize, cipher);
        bus.map_device(0x9001'0000, BluetoothLink::kSize, link);
        bus.map_ram(0x9001'4000, link_memory, 0, BluetoothLink::kMemorySize, "radio chip Bluetooth link memory");
        bus.set_observer(&diag);
        interrupts->on_change = [this](bool irq, bool fiq) {
            cpu.set_irq(ArmV5::kIrq, irq);
            cpu.set_irq(ArmV5::kFiq, fiq);
        };
        if (network)
            access_point.emplace(wires, *network, password, [this](const AirFrame& frame) { return mac->hear(frame); });
    }

    void reset(bool powered) {
        on = powered;
        interrupts->reset();
        timers->reset();
        patches->reset();
        copies->reset();
        cipher->reset();
        sdio->reset();
        clocks->reset();
        slow_clock->reset();
        serial->reset();
        mac->reset();
        baseband->reset();
        pins->reset();
        link->reset();
        latch->reset();
        wifi.reset();
        analog.reset();
        bluetooth.reset();
        for (const auto& memory : {program, data, packets, link_memory})
            std::ranges::fill(memory->bytes(), std::uint8_t{0});
        cpu.reset();
    }

    bool sleeps() const { return !on || cpu.sleeping(); }

    void run_until(Picoseconds time) {
        while (!diag.stopped() && scheduler.now() < time) {
            const Picoseconds next = std::min(time - scheduler.now(), scheduler.until_next_event());
            if (sleeps() || !next) {
                scheduler.advance(next);
                continue;
            }
            cycle = clocks->cycle();
            const RunResult result = cpu.run((next + cycle - 1) / cycle);
            scheduler.advance(result.cycles * std::exchange(cycle, 0));
        }
    }
};

RadioChip::RadioChip(Bytes rom, Diagnostics& diagnostics, Console console, NetLink* network,
                     const std::string& password)
    : RadioCard(diagnostics), console_(std::move(console)) {
    if (rom.size() != kRomSize) {
        throw std::invalid_argument("the radio chip's ROM has " + std::to_string(kRomSize) + " bytes, and this file " +
                                    std::to_string(rom.size()));
    }
    chip_ = std::make_unique<Chip>(rom, diagnostics, console_.scheduler.now(), network, password);
}

RadioChip::~RadioChip() { console_.scheduler.cancel(turn_); }

std::uint64_t RadioChip::instructions() const { return chip_->cpu.instructions(); }
Bus& RadioChip::bus() { return chip_->bus; }
ArmV5& RadioChip::cpu() { return chip_->cpu; }

// ---------------------------------------------------------------- its time

void RadioChip::catch_up() {
    const unsigned processor = diag_.selected_processor();
    const std::uint32_t pc = diag_.pc();
    diag_.select_processor(console_.processor);
    chip_->run_until(console_.now());
    diag_.select_processor(processor);
    diag_.set_pc(pc);
    line();
}

// It comes by itself when it has something to do, and so an interrupt of its own reaches the console.
void RadioChip::plan_turn() {
    if (!powered())
        return;
    const Picoseconds wait = chip_->sleeps() ? chip_->scheduler.until_next_event() : kTurn;
    if (wait == UINT64_MAX)
        return;
    const Picoseconds due = console_.now() + wait;
    if (turn_ && due_ <= due)
        return;
    console_.scheduler.cancel(turn_);
    due_ = due;
    turn_ = console_.scheduler.schedule(due - console_.scheduler.now(), [this] { turn(); });
    console_.on_alarm_set();
}

void RadioChip::turn() {
    turn_ = 0;
    catch_up();
    plan_turn();
}

// ---------------------------------------------------------------- the card

void RadioChip::set_power(bool on) {
    catch_up();
    RadioCard::set_power(on);
    if (!on)
        console_.scheduler.cancel(std::exchange(turn_, 0));
}

bool RadioChip::command(unsigned index, std::uint32_t argument, Reply& reply) {
    catch_up();
    const bool answers = RadioCard::command(index, argument, reply);
    plan_turn();
    return answers;
}

void RadioChip::take(ByteSpan data) {
    catch_up();
    RadioCard::take(data);
    plan_turn();
}

void RadioChip::functions_reset() { chip_->reset(powered()); }

std::uint8_t RadioChip::describe(unsigned function, std::uint32_t at) const {
    return chip_->sdio->describes(function, at);
}

std::uint8_t RadioChip::read_register(unsigned function, std::uint32_t at) {
    return chip_->sdio->host_read(function - 1, at);
}

void RadioChip::write_register(unsigned function, std::uint32_t at, std::uint8_t value) {
    chip_->sdio->host_write(function - 1, at, value);
}

bool RadioChip::asks(unsigned function) const { return chip_->sdio->asks_host(function - 1); }

Bytes RadioChip::read_port(unsigned function, std::uint32_t at, std::size_t size) {
    if (!(at & kSeveral))
        return chip_->sdio->host_takes(function - 1, at & 0xF, size);
    Bytes out;
    for (const unsigned port : ports_of(at)) {
        const Bytes packet =
            chip_->sdio->host_takes(function - 1, port, whole_blocks(chip_->sdio->offered(function - 1, port)));
        out.insert(out.end(), packet.begin(), packet.end());
    }
    out.resize(size);
    return out;
}

void RadioChip::write_port(unsigned function, std::uint32_t at, ByteSpan data) {
    for (const unsigned port : ports_of(at)) {
        // A packet says how long it is; the kernel fills the block up.
        const std::size_t size =
            (at & kSeveral) && data.size() >= 2 ? std::min(data.size(), whole_blocks(rd16(data, 0))) : data.size();
        chip_->sdio->host_gives(function - 1, port, data.first(size));
        data = data.subspan(size);
    }
}

}  // namespace vitaemu
