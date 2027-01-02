// Tests of the Cmep machine and of stage 0 in its machine form.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <filesystem>
#include <format>

#include "../tools/vitaemu/button_bar.h"
#include "../tools/vitaemu/gamepads.h"
#include "../tools/vitaemu/mac_keys.h"
#include "../tools/vitaemu/mouse_fingers.h"
#include "../tools/vitaemu/pc_keys.h"
#include "../tools/vitaemu/run_rates.h"
#include "../tools/vitaemu/screenshot.h"
#include "../tools/vitaemu/typed_keys.h"
#include "boot/install.h"
#include "boot/loader_image.h"
#include "common/io.h"
#include "firmware/installer.h"
#include "firmware/keys.h"
#include "firmware/keys_page.h"
#include "firmware/sce.h"
#include "firmware/slb2.h"
#include "host/debug/gdb_port.h"
#include "host/net/net_socket.h"
#include "machine/cmep_machine.h"
#include "machine/input_script.h"
#include "machine/pace.h"
#include "machine/plugs.h"
#include "machine/run_command.h"
#include "machine/sleeping_console.h"
#include "machine/stage0.h"
#include "machine/vita_machine.h"
#include "mep_asm.h"
#include "psp_programs.h"
#include "storage/block_device.h"
#include "storage/emmc_layout.h"
#include "test_firmware.h"
#include "test_util.h"

namespace vitaemu {

using namespace mepasm;
using fs_path = std::filesystem::path;

namespace {

Bytes ramp(std::size_t n, std::uint8_t first) {
    Bytes b(n);
    for (std::size_t i = 0; i < n; i++)
        b[i] = static_cast<std::uint8_t>(first + i);
    return b;
}
Bytes own(ByteSpan s) { return {s.begin(), s.end()}; }
Bytes padded(ByteSpan s) {
    Bytes b(s.begin(), s.end());
    b.resize(32, 0);
    return b;
}
Bytes reversed(ByteSpan s) { return {s.rbegin(), s.rend()}; }
Bytes mixed(std::size_t n, unsigned seed) {  // no repeats a search could trip on
    Bytes b(n);
    std::uint32_t x = seed * 2654435761u + 1;
    for (std::size_t i = 0; i < n; i++) {
        x = x * 1664525u + 1013904223u;
        b[i] = static_cast<std::uint8_t>(x >> 24);
    }
    return b;
}
std::string lower(std::string s) {
    std::ranges::transform(s, s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}
Bytes whole_blocks(Bytes code) {  // a loader body is encrypted in 16-byte blocks; zero is nop
    code.resize((code.size() + 15) & ~std::size_t{15}, 0);
    return code;
}

MachineOptions small() {
    MachineOptions o;
    o.dram_bytes = 0x100000;
    return o;
}

Bytes mem(CmepMachine& m, Addr addr, std::size_t n) {
    Bytes out(n);
    CHECK(m.bus.read_block(addr, out));
    return out;
}

void start(CmepMachine& m, const Asm& code) {
    CHECK(m.bus.write_block(cmepmap::sram, code.bytes()));
    m.cpu.reset();
    m.cpu.set_pc(cmepmap::sram);
}

// ---------------------------------------------------------------- mailbox and interrupt 8

// An interrupt guest: vectors at 0x800000 of which only `channel`'s goes anywhere, to
// `handler` at 0x800300; `program` at 0x801000 starts with interrupts on, but no channel
// enabled.
void load_interrupt_guest(CmepMachine& m, unsigned channel, const Asm& handler, const Asm& program) {
    Asm v(0x800000);
    for (std::uint32_t offset = 0; offset < 0xB0; offset += 4) {
        if (offset == 0x30 + 4 * channel) {
            v.jmp24(0x800300);
        } else {
            v.reti();
            v.nop();
        }
    }
    CHECK(m.bus.write_block(0x800000, v.bytes()));
    CHECK(m.bus.write_block(0x800300, handler.bytes()));
    CHECK(m.bus.write_block(0x801000, program.bytes()));
    m.cpu.reset();
    for (std::uint32_t reg : {3u, 6u, 7u})
        m.cpu.control_bus_write(reg, 0);
    m.cpu.control_bus_write(4, 0x07777777);
    m.cpu.control_bus_write(5, 0x777F);
    m.cpu.control_bus_write(0, 0x600);
    m.cpu.control_bus_write(2, 0);
    m.cpu.ctrl[mepreg::cfg] = 0x08;  // one vector per interrupt channel
    m.cpu.ctrl[mepreg::psw] = meppsw::iec | meppsw::hie;
    m.cpu.set_pc(0x801000);
}

// A guest with a handler for channel 8 that takes the ARM's word (into r5), clears it and
// counts (r9). Its main program sleeps in a loop.
void load_int8_guest(CmepMachine& m, bool enable) {
    Asm h(0x800300);
    h.li(r11, cmepmap::mailbox);
    h.lw16(r5, 0x10, r11);
    h.movi8(r8, -1);
    h.sw16(r8, 0x10, r11);
    h.addi(r9, 1);
    h.reti();
    Asm a(0x801000);
    a.label("again");
    a.sleep();
    a.addi(r1, 1);
    a.bra("again");
    load_interrupt_guest(m, 8, h, a);
    m.cpu.control_bus_write(2, enable ? 0x100 : 0);
}

TEST(machine_int8_wakes_sleeper) {
    CmepMachine m(small());
    m.power_on();
    load_int8_guest(m, true);
    // Asleep, but the ARM can wake it.
    CHECK(m.run(1000) == CmepMachine::End::Waiting && m.cpu.gpr[9] == 0 && m.cpu.gpr[1] == 0);
    CHECK(m.run(1000) == CmepMachine::End::Waiting && m.cpu.instructions() == 1);  // it stays asleep
    m.mailbox().arm_post(0x00080901);
    CHECK(m.run(1000) == CmepMachine::End::Waiting);
    CHECK(m.cpu.gpr[9] == 1 && m.cpu.gpr[5] == 0x00080901 && m.cpu.gpr[1] == 1);  // delivered once; the program went on
    CHECK(m.mailbox().from_arm() == 0);
    // A second request is a second delivery.
    m.mailbox().arm_post(0x00000101);
    CHECK(m.run(1000) == CmepMachine::End::Waiting && m.cpu.gpr[9] == 2 && m.cpu.gpr[5] == 0x101);
    // A word without the valid bit wakes nobody.
    m.mailbox().arm_post(0x40100000);
    CHECK(m.run(1000) == CmepMachine::End::Waiting && m.cpu.gpr[9] == 2 && m.mailbox().from_arm() == 0x40100000);
    CHECK(!m.diag.stopped());
    // A request posted while the guest is in its handler's shadow (interrupts off) waits.
    CmepMachine off(small());
    off.power_on();
    load_int8_guest(off, true);
    off.cpu.ctrl[mepreg::psw] = meppsw::hie;  // not enabled yet
    off.mailbox().arm_post(0x00000501);
    Asm spin(0x801000);
    spin.label("s");
    spin.addi(r1, 1);
    spin.bra("s");
    CHECK(off.bus.write_block(0x801000, spin.bytes()));
    CHECK(off.run(50) == CmepMachine::End::Budget && off.cpu.gpr[9] == 0 && off.mailbox().from_arm() == 0x501);
    off.cpu.ctrl[mepreg::psw] = meppsw::iec | meppsw::hie;
    CHECK(off.run(50) == CmepMachine::End::Budget && off.cpu.gpr[9] == 1 && off.cpu.gpr[5] == 0x501);
    // Power-on forgets a pending request.
    off.mailbox().arm_post(0x00000501);
    off.power_on();
    load_int8_guest(off, true);
    CHECK(off.run(1000) == CmepMachine::End::Waiting && off.cpu.gpr[9] == 0);
}

// Asleep with no interrupt channel enabled is the end; with one enabled it is a wait.
TEST(machine_idle_vs_waiting) {
    CmepMachine m(small());
    m.power_on();
    load_int8_guest(m, false);
    CHECK(m.run(1000) == CmepMachine::End::Idle);
    m.mailbox().arm_post(0x00000101);  // nobody is listening
    CHECK(m.run(1000) == CmepMachine::End::Idle && m.cpu.gpr[9] == 0);
    // Enabled in the controller but interrupts off in the processor: nothing can wake it.
    CmepMachine deaf(small());
    deaf.power_on();
    load_int8_guest(deaf, true);
    deaf.cpu.ctrl[mepreg::psw] = meppsw::hie;
    // A request still ends its sleep (docs/hardware/mep.md), though no handler runs:
    // so it is waiting, not idle.
    CHECK(deaf.run(1000) == CmepMachine::End::Waiting && deaf.cpu.instructions() == 1);
    deaf.mailbox().arm_post(0x101);
    CHECK(deaf.run(50) == CmepMachine::End::Budget && deaf.cpu.gpr[1] > 0 && deaf.cpu.gpr[9] == 0);
}

// A Cmep reset is not a power-on: the processor and the Cmep's own blocks start again,
// memory, key contents and the rest of the system stay.
TEST(machine_cmep_reset) {
    CmepMachine m(small());
    m.power_on();
    // A machine that has been running.
    CHECK(m.bus.write_block(cmepmap::sram + 0x100, ramp(32, 3)));
    CHECK(m.bus.write_block(cmepmap::dram + 0x500, ramp(32, 5)));
    CHECK(m.bus.write_block(cmepmap::secure_ram0 + 0x100, ramp(32, 7)));
    m.keyring.load(0x206, ramp(32, 9));
    m.keyring.load(0x501, ramp(32, 11));
    m.keyring.command(0x1C1F0206);
    m.keyring.command(0x08000501);
    CHECK(m.keyring.flags(0x206) != (Keyring::initial_flags(0x206) | keyflag::has_value));
    m.bus.write(cmepmap::mailbox, 4, 0x605);
    m.mailbox().arm_post(0x1F850000);
    m.boot_status().set(5);
    m.status_block().write(0x00, 4, 0x0002000F);
    m.emmc_engine().write(0x08, 4, 0x020E020F);
    m.emmc_engine().write(0x00, 4, 1);
    m.emmc_engine().write(0x14, 4, 3);
    m.pervasive().poke(0x3040, 0x10004);
    m.bus.write(cmepmap::uart0 + 0x70, 4, 'x');  // an event from before the reset
    m.bus.write(cmepmap::uart0 + 0x70, 4, '\n');
    load_int8_guest(m, true);
    m.cpu.gpr[3] = 0x1234;
    CHECK(m.run(10) == CmepMachine::End::Waiting);
    const std::size_t events_before = m.events().size();

    m.cmep_reset();

    // The processor starts again: awake, registers zero, its interrupt controller off.
    CHECK(!m.cpu.sleeping() && m.cpu.gpr[3] == 0 && !m.cpu.can_wake());
    CHECK(m.cpu.control_bus_read(2) == 0);
    // The keyring: flags as at power-on, contents kept, and slot 0x501 shows there was a reset.
    CHECK(m.keyring.flags(0x206) == (Keyring::initial_flags(0x206) | keyflag::has_value));
    CHECK(Bytes(m.keyring.value(0x206).begin(), m.keyring.value(0x206).end()) == ramp(32, 9));
    CHECK(Bytes(m.keyring.value(0x501).begin(), m.keyring.value(0x501).end()) == ramp(32, 11));
    CHECK((m.keyring.flags(0x501) & 4) != 0);
    // The Cmep's words: its own side of the mailbox empty with no history, the ARM's kept.
    CHECK(m.mailbox().to_arm() == 0 && m.mailbox().writes().empty() && !m.mailbox().wrote_release());
    CHECK(m.mailbox().from_arm() == 0x1F850000);
    CHECK(m.boot_status().read(4, 4) == 0);
    CHECK(m.status_block().read(0x00, 4) == 0);
    // Memory and the rest of the system: untouched.
    CHECK(mem(m, cmepmap::sram + 0x100, 32) == ramp(32, 3));
    CHECK(mem(m, cmepmap::dram + 0x500, 32) == ramp(32, 5));
    CHECK(mem(m, cmepmap::secure_ram0 + 0x100, 32) == ramp(32, 7));
    CHECK(m.pervasive().peek(0x3040) == 0x10004);
    CHECK(m.emmc_engine().control() == 1 && m.emmc_engine().key_slots() == 0x020E020F && m.emmc_engine().mode() == 3);
    // It is recorded, after what came before.
    CHECK(m.events().size() == events_before + 1 && m.events().back().kind == "cmep reset");
    CHECK(!m.diag.stopped());
    // A pending request from the ARM, its bits added to what is there, is still pending
    // for whoever runs next.
    m.mailbox().arm_post(0x101);
    m.cmep_reset();
    load_int8_guest(m, true);
    CHECK(m.run(100) == CmepMachine::End::Waiting && m.cpu.gpr[9] == 1 && m.cpu.gpr[5] == 0x1F850101);
}

// ---------------------------------------------------------------- key policy

TEST(key_policy_commands_order) {
    Bytes policy(0x90, 0);
    wr32(policy, 0, (1u << 0) | (1u << 23) | (1u << 24));  // bank 2: only bits 0-23 count
    wr32(policy, 4, (1u << 7) | (1u << 8));                // bank 6: only bits 0-7
    policy[0x10 + 1] = 0x0C;                               // bank 0: slots 10 (never) and 11
    policy[0x30 + 31] = 0x80;                              // bank 3: slot 0x3FF
    policy[0x70 + 0] = 0x01;                               // bank 7: slot 0x700
    const std::uint8_t records[] = {0x10, 0x05, 0xFF,      // slot 0x510 keeps everything
                                    0x0A, 0x00, 0x00,      // slot 0xA: skipped
                                    0x12, 0x02, 0x81,      // slot 0x212 keeps "read by Cmep" and "encrypt"
                                    0xFF, 0xFF, 0x00,      // end
                                    0x13, 0x02, 0x00};     // after the end: ignored
    policy.insert(policy.end(), std::begin(records), std::end(records));
    const std::vector<std::uint32_t> expect = {0x1C1F0200, 0x1C1F0217, 0x1C1F0607, 0x1C1F000B,
                                               0x1C1F0700, 0x1C1F03FF, 0x00000510, 0x0C1E0212};
    CHECK(key_policy_commands(policy) == expect);
    // Banks 1, 4 and 5 interleave with bank 0, slot by slot.
    Bytes banks(0x90, 0);
    banks[0x10] = 0x03;  // bank 0: slots 0, 1
    banks[0x20] = 0x01;  // bank 1: slot 0x100
    banks[0x50] = 0x02;  // bank 4: slot 0x401
    banks[0x60] = 0x01;  // bank 5: slot 0x500
    CHECK(key_policy_commands(banks) ==
          (std::vector<std::uint32_t>{0x1C1F0000, 0x1C1F0100, 0x1C1F0500, 0x1C1F0001, 0x1C1F0401}));
    // No records, and a record cut short at the end: nothing more.
    CHECK(key_policy_commands(Bytes(0x90, 0)).empty());
    Bytes cut(0x90, 0);
    cut.push_back(0x12);
    cut.push_back(0x02);
    CHECK(key_policy_commands(cut).empty());
    cut.push_back(0x00);  // complete: locks slot 0x212
    cut.push_back(0x13);
    CHECK(key_policy_commands(cut) == (std::vector<std::uint32_t>{0x1C1F0212}));
    CHECK(throws<FormatError>([&] { key_policy_commands(Bytes(0x8F, 0)); }));
}

// ---------------------------------------------------------------- SMI modulus

TEST(swap_smi_modulus_cases) {
    const Bytes from = mixed(256, 1);
    const Bytes to = mixed(256, 2);
    const Bytes filler = mixed(0x900, 3);
    const auto image_with = [&](std::initializer_list<std::pair<std::size_t, Bytes>> parts) {
        Bytes image = filler;
        for (const auto& [at, bytes] : parts)
            std::ranges::copy(bytes, image.data() + at);
        return image;
    };
    {
        Bytes image = image_with({{0x123, from}});
        CHECK(!swap_smi_modulus(image, from, to));
        CHECK(image == image_with({{0x123, to}}));
    }
    {
        Bytes image = image_with({{0x7FF, reversed(from)}});  // at the very end
        CHECK(swap_smi_modulus(image, from, to));
        CHECK(image == image_with({{0x7FF, reversed(to)}}));
    }
    const auto refused = [&](Bytes image) {
        const Bytes before = image;
        std::string what;
        try {
            swap_smi_modulus(image, from, to);
        } catch (const FormatError& e) {
            what = lower(e.what());
        }
        CHECK(!what.empty() && image == before);
        for (const Bytes& secret : {from, to, reversed(from), reversed(to)})
            CHECK(what.find(hex_text(ByteSpan(secret).first(4))) == std::string::npos);
        return what;
    };
    CHECK(refused(filler).find("not found") != std::string::npos);
    CHECK(refused(image_with({{0x100, from}, {0x300, from}})).find("2 times") != std::string::npos);
    CHECK(refused(image_with({{0x100, from}, {0x300, reversed(from)}})).find("2 times") != std::string::npos);
    CHECK(refused(Bytes(100, 0)).find("not found") != std::string::npos);  // shorter than a modulus
    // Which way round a modulus is stored shows at its ends.
    Bytes be = mixed(256, 5);
    be.front() = 0xC2;  // top bit set, even
    be.back() = 0x41;   // odd, top bit clear
    CHECK(modulus_big_endian(be) == be && modulus_big_endian(reversed(be)) == be);
    Bytes either = be;
    either.front() = 0xC3;
    either.back() = 0xC1;
    Bytes neither = be;
    neither.back() = 0x40;
    CHECK(throws<FormatError>([&] { modulus_big_endian(either); }));
    CHECK(throws<FormatError>([&] { modulus_big_endian(neither); }));
    CHECK(throws<FormatError>([&] { modulus_big_endian(ByteSpan(be).first(128)); }));
    Bytes image = filler;
    CHECK(throws<std::invalid_argument>([&] { swap_smi_modulus(image, ByteSpan(from).first(255), to); }));
    CHECK(throws<std::invalid_argument>([&] { swap_smi_modulus(image, from, ByteSpan(to).first(128)); }));
}

// ---------------------------------------------------------------- machine

TEST(machine_memory_map) {
    {
        CmepMachine m(small());
        // One SRAM, seen at two addresses.
        CHECK(m.bus.write_block(cmepmap::sram + 0x1FFF0, ramp(16, 1)));
        CHECK(mem(m, cmepmap::sram_cached + 0x1FFF0, 16) == ramp(16, 1));
        for (Addr a : {cmepmap::cache_tags, cmepmap::cache_tags + 0xFFF0, cmepmap::secure_ram0 + 0x7FF0,
                       cmepmap::secure_ram1 + 0x1FFF0, cmepmap::dram, cmepmap::dram + 0xFFFF0}) {
            CHECK(m.bus.write_block(a, ramp(16, 7)));
            CHECK(mem(m, a, 16) == ramp(16, 7));
        }
        for (Addr a : {Addr{0}, Addr{0x100000}, cmepmap::sram + 0x20000, cmepmap::secure_ram0 + 0x8000,
                       cmepmap::dram + 0x100000, Addr{0xE0FF0000}, Addr{0xE0080000}}) {
            std::uint32_t v = 0;
            CHECK(!m.bus.read(a, 4, v));
        }
        // Every device answers at its address.
        std::uint32_t v = 0;
        CHECK(m.bus.read(cmepmap::pervasive, 4, v) && v == 0x42);
        CHECK(m.bus.read(cmepmap::keyring + 0x2C, 4, v) && v == Keyring::initial_flags(0));
        CHECK(m.bus.read(cmepmap::bigmac + 0x24, 4, v) && v == 0);
        CHECK(m.bus.read(cmepmap::mailbox, 4, v) && m.bus.read(cmepmap::boot_status + 4, 4, v));
        CHECK(m.bus.read(cmepmap::status_block, 4, v) && m.bus.read(cmepmap::emmc_engine, 4, v));
        CHECK(m.bus.read(cmepmap::gpio0, 4, v) && m.bus.read(cmepmap::gpio1, 4, v));
        CHECK(m.bus.read(cmepmap::sdif0 + 0x24, 4, v) && v == 0x00020000);  // no card in an unattached machine
        CHECK(m.bus.read(cmepmap::uart0 + 0x28, 4, v) && m.bus.read(cmepmap::uart0 + 0x60000 + 0x28, 4, v));
        CHECK(m.bus.read(cmepmap::keyring_readout + (0x500 - 0x400) * 0x20, 4, v));
    }
    const auto run_load = [](Addr target) {
        CmepMachine m(small());
        Asm a(cmepmap::sram);
        a.li(r1, target);
        a.lw(r2, r1);
        a.sleep();
        start(m, a);
        CHECK(m.run(1000) == CmepMachine::End::Stopped);
        CHECK(m.diag.report().kind == "unmapped access" && m.diag.report().pc == cmepmap::sram + 8);
        return lower(m.diag.report().detail);
    };
    CHECK(run_load(0x00100000).find("00100000") != std::string::npos);  // the boot ROM is not there
    CHECK(run_load(0xE0FF002C).find("e0ff002c") != std::string::npos);
    CHECK(run_load(cmepmap::pervasive + 0x4018).find("e3104018") != std::string::npos);  // a register nobody modelled
    {
        // Asleep with nothing that could wake it.
        CmepMachine m(small());
        Asm a(cmepmap::sram);
        a.nop();
        a.label("again");
        a.sleep();
        a.bra("again");
        start(m, a);
        CHECK(m.run(1000) == CmepMachine::End::Idle && !m.diag.stopped());
        CHECK(m.cpu.instructions() < 10);
    }
    {
        CmepMachine m(small());
        Asm a(cmepmap::sram);
        a.label("spin");
        a.addi(r1, 1);
        a.bra("spin");
        start(m, a);
        CHECK(m.run(1000) == CmepMachine::End::Budget && m.cpu.instructions() == 1000);
    }
    {
        // The guest changes its clock through pervasive.
        CmepMachine m(small());
        Asm a(cmepmap::sram);
        a.li(r1, cmepmap::pervasive + 0x3040);
        a.li(r2, 0x10006);
        a.sw(r2, r1);
        a.sleep();
        start(m, a);
        CHECK(m.cpu.clock_hz() == 56'000'000);
        CHECK(m.run(100) == CmepMachine::End::Idle && m.cpu.clock_hz() == 111'000'000);
    }
}

// The loader's first moves, by hand: random word, a Bigmac fill polled to its end,
// the GPIO gate and reset, GPIO 0 pin 7, a keyring commit, a character on a UART.
TEST(machine_guest_sequence) {
    CmepMachine m(small());
    std::vector<std::string> seen;
    m.on_event = [&](const MachineEvent& e) { seen.push_back(e.kind + " " + e.text); };
    Asm a(cmepmap::sram);
    a.li(r1, cmepmap::bigmac);
    a.lw16(r2, 0x3C, r1);
    a.li(r3, cmepmap::dram + 0x1000);
    a.sw16(r3, 0x04, r1);
    a.movu16(r3, 0x100);
    a.sw16(r3, 0x08, r1);
    a.movi8(r3, 0x0C);
    a.sw16(r3, 0x0C, r1);
    a.movi8(r3, 0x5A);
    a.sw16(r3, 0x34, r1);
    a.movi8(r3, 1);
    a.sw16(r3, 0x1C, r1);
    a.label("poll");
    a.lw16(r3, 0x24, r1);
    a.and3(r4, r3, 1);
    a.bnez(r4, "poll");
    a.mov(r9, r3);  // what the status was once the busy bit cleared
    a.li(r1, cmepmap::pervasive);
    a.movi8(r3, 1);
    a.sw16(r3, 0x2100, r1);
    a.label("gate");
    a.lw16(r4, 0x2100, r1);
    a.beqz(r4, "gate");
    a.movi8(r3, 0);
    a.sw16(r3, 0x1100, r1);
    a.label("reset");
    a.lw16(r4, 0x1100, r1);
    a.bnez(r4, "reset");
    a.li(r1, cmepmap::gpio0);
    a.lw(r3, r1);
    a.or3(r3, r3, 0x80);
    a.sw(r3, r1);
    a.movu16(r3, 0x80);
    a.sw16(r3, 0x08, r1);
    a.lw16(r10, 0x34, r1);
    a.li(r1, cmepmap::keyring);
    for (int i = 0; i < 8; i++) {
        a.movi8(r3, 0x11 * (i + 1) & 0x7F);
        a.sw16(r3, 4 * i, r1);
    }
    a.movu16(r3, 0x516);
    a.sw16(r3, 0x20, r1);
    // A Bigmac operation the keyring does not allow: the guest sees a failure, and so does the user.
    a.li(r1, cmepmap::bigmac);
    a.li(r3, cmepmap::dram);
    a.sw16(r3, 0x00, r1);
    a.sw16(r3, 0x04, r1);
    a.movi8(r3, 16);
    a.sw16(r3, 0x08, r1);
    a.movu16(r3, 0x102);
    a.sw16(r3, 0x0C, r1);
    a.movu16(r3, 0x300);
    a.sw16(r3, 0x10, r1);
    a.movi8(r3, 1);
    a.sw16(r3, 0x1C, r1);
    a.lw16(r11, 0x24, r1);
    a.li(r1, cmepmap::uart0 + 0x10000);
    a.movi8(r3, 'K');
    a.sw16(r3, 0x70, r1);
    a.movi8(r3, '\n');
    a.sw16(r3, 0x70, r1);
    a.sleep();
    start(m, a);
    CHECK(m.run(10000) == CmepMachine::End::Idle);
    CHECK(!m.diag.stopped());
    CHECK(mem(m, cmepmap::dram + 0x1000, 0x100) == Bytes(0x100, 0x5A));
    CHECK(mem(m, cmepmap::dram + 0x1100, 4) == Bytes(4, 0) && m.cpu.gpr[r9] == 0);
    CHECK(m.pervasive().peek(0x2100) == 1 && m.pervasive().peek(0x1100) == 0);
    CHECK(m.gpio(0).is_output(7) && m.gpio(0).level(7) && m.cpu.gpr[r10] == 0x80);
    Bytes slot(32, 0);
    for (int i = 0; i < 8; i++)
        slot[4 * i] = static_cast<std::uint8_t>(0x11 * (i + 1) & 0x7F);
    CHECK(own(m.keyring.value(0x516)) == slot && (m.keyring.flags(0x516) & keyflag::has_value));
    CHECK(m.uart(1).text() == "K\n" && m.uart(0).text().empty());
    CHECK(m.cpu.gpr[r11] == 2 && seen.size() == 2 && seen[0].find("bigmac refused the key slot is empty") == 0);
    CHECK(seen[1] == "uart K");
    CHECK(m.events().size() == 2 && m.events()[1].kind == "uart" && m.events()[1].instruction > 40);
    // Two machines with one seed draw the same random word; another seed, another word.
    const auto first_word = [&](std::uint64_t seed) {
        MachineOptions o = small();
        o.seed = seed;
        CmepMachine other(o);
        start(other, a);
        CHECK(other.run(10000) == CmepMachine::End::Idle);
        return other.cpu.gpr[r2];
    };
    CHECK(first_word(0) == m.cpu.gpr[r2] && first_word(1) != m.cpu.gpr[r2]);
}

TEST(machine_trace_masked) {
    CmepMachine m(small());
    std::vector<std::string> lines;
    m.diag.set_sink([&](const std::string& line) { lines.push_back(lower(line)); });
    m.diag.enable(Channel::Mmio, true);
    Asm a(cmepmap::sram);
    a.li(r1, cmepmap::keyring);
    a.li(r3, 0xCAFEF00D);
    a.sw(r3, r1);
    a.movu16(r3, 0x516);
    a.sw16(r3, 0x20, r1);
    a.li(r1, cmepmap::keyring_readout + (0x516 - 0x400) * 0x20);
    a.lw(r5, r1);
    a.lbu16(r6, 1, r1);
    a.li(r1, cmepmap::bigmac);
    a.li(r3, 0xFEEDFACE);
    a.sw16(r3, 0x200, r1);
    a.sw16(r3, 0x2BC, r1);
    a.lw16(r7, 0x3C, r1);
    a.lw16(r8, 0xBC, r1);
    a.li(r1, cmepmap::status_block);
    a.li(r3, 0xBADC0DE5);
    a.sw16(r3, 0x100, r1);
    a.sw16(r3, 0x13C, r1);
    a.sleep();
    start(m, a);
    CHECK(m.run(1000) == CmepMachine::End::Idle);
    CHECK(m.cpu.gpr[r5] == 0xCAFEF00D && m.cpu.gpr[r6] == 0xF0);  // the guest did see them
    std::size_t masked = 0;
    for (const std::string& line : lines) {
        for (const std::string& secret : {std::string("cafef00d"), std::string("feedface"), std::string("badc0de5"),
                                          std::format("{:08x}", m.cpu.gpr[r7]), std::format("{:08x}", m.cpu.gpr[r8])})
            CHECK(line.find(secret) == std::string::npos);
        masked += line.find("<masked>") != std::string::npos;
    }
    CHECK(lines.size() == 10 && masked == 9);  // only the commit's slot number is shown
}

// ---------------------------------------------------------------- stage 0

struct Installed {
    testfw::Firmware fw;
    Console console = testfw::console_a();
    std::shared_ptr<MemoryBlockDevice> dev;
    explicit Installed(const Bytes* second_loader = nullptr) : fw(testfw::firmware(second_loader)) {
        adopt_firmware(console, fw.pup, testfw::smi_keys(), testfw::console_seeds(), testfw::loader_keys());
        dev = std::make_shared<MemoryBlockDevice>(required_sectors(fw.pup));
        write_firmware(fw.pup, console, testfw::loader_keys(), *dev);
    }
};

MachineKeys fake_machine_keys() {
    return MachineKeys{
        testfw::loader_keys(), {ramp(32, 0xA0), ramp(32, 0xA1), ramp(32, 0xA2)}, ramp(32, 0xB0), mixed(256, 77)};
}

// first_loader's boot parameters for an ordinary start from the eMMC: word 0 is 0 (a
// failed external-boot probe would leave 1, which second_loader refuses), word 7 holds
// the key revision. The loader reads them through the read-out window.
TEST(stage0_boot_parameters_normal_boot) {
    const MachineKeys keys = fake_machine_keys();
    const Installed in;
    const LoadedLoader sk = run_stage0(*in.dev, in.console, keys.loader, LoaderName::SecureKernel);
    CmepMachine m(small());
    machine_stage0(m, Stage0Inputs{in.console, keys, sk, false});
    const Addr window = cmepmap::keyring_readout + (0x501 - 0x400) * 0x20;
    std::uint32_t word0 = 0xFFFFFFFF;
    std::uint32_t word7 = 0;
    CHECK(m.bus.read(window, 4, word0) && m.bus.read(window + 28, 4, word7));
    CHECK((word0 & 7) == 0 && word0 == 0);
    CHECK(word7 == static_cast<std::uint32_t>(sk.key_revision) << 28 && sk.key_revision == 2);
    for (Addr o = 4; o < 28; o += 4) {
        std::uint32_t w = 1;
        CHECK(m.bus.read(window + o, 4, w) && w == 0);
    }
}

// The personalised secure_kernel.enp as it lies in the eMMC's active boot partition.
Bytes kernel_on_disk(BlockDevice& dev) {
    const MasterBlock mb = MasterBlock::parse(dev.read_bytes(0, 512));
    const Partition boot = *mb.find(PartCode::Slb2, true);
    return slb2_read(dev.read_bytes(std::uint64_t{boot.offset} * 512, std::uint64_t{boot.size} * 512),
                     "secure_kernel.enp");
}

// A slot's status as a program reads it: the query register, then the status register.
std::uint32_t slot_status(CmepMachine& m, std::uint32_t slot) {
    std::uint32_t status = 0;
    CHECK(m.bus.write(cmepmap::keyring + 0x28, 4, slot) && m.bus.read(cmepmap::keyring + 0x2C, 4, status));
    return status;
}

// first_loader's second load: after a Cmep reset, the image the ARM posted is checked
// and placed, and the boot parameters say it is a second start.
TEST(machine_stage0_reload_synthetic) {
    const MachineKeys keys = fake_machine_keys();
    const Installed in;
    const LoadedLoader sl = run_stage0(*in.dev, in.console, keys.loader);
    const LoadedLoader sk = run_stage0(*in.dev, in.console, keys.loader, LoaderName::SecureKernel);
    const Bytes enp = kernel_on_disk(*in.dev);
    const Addr at = cmepmap::dram + 0x1000;

    // The made-up firmware's two loaders are made for different sets of common keys,
    // which no real console's are: the first start here is of the kernel image too,
    // so the keyring holds the set the second load needs. (The refusals test has the
    // other case.)
    CHECK(sl.slot208_set != sk.slot208_set);
    CmepMachine m(small());
    machine_stage0(m, Stage0Inputs{in.console, keys, sk, false});
    CHECK(m.bus.write_block(cmepmap::sram, Bytes(0x1C000, 0xDD)));  // whatever ran first
    CHECK(m.bus.write_block(at, enp));
    CHECK(m.bus.write_block(0x5C000, Bytes(0x100, 0xEE)));
    m.cpu.gpr[4] = 77;
    // Boot parameters with something in every word, as if the first start had left them:
    // the second load keeps them all but bit 2 of word 0 and the top four bits of word 7.
    Bytes first(32, 0);
    for (std::size_t o = 4; o < 28; o += 4)
        wr32(first, o, 0x11110000 + static_cast<std::uint32_t>(o));
    wr32(first, 0, 0x8);
    wr32(first, 28, 0x5ABCDEF0);
    m.keyring.load(0x501, first);
    m.cmep_reset();
    m.mailbox().arm_post(at | 1);
    machine_stage0_reload(m, keys);

    // The kernel is where a loader goes, the rest of its space cleared, nothing beyond touched.
    const std::size_t n = sk.body.size();
    CHECK(sk.body == in.fw.secure_kernel && mem(m, cmepmap::sram, n) == sk.body);
    CHECK(mem(m, cmepmap::sram + static_cast<Addr>(n), 0x1C000 - n) == Bytes(0x1C000 - n, 0));
    CHECK(mem(m, 0x5C000, 0x100) == Bytes(0x100, 0xEE));
    CHECK(mem(m, at, enp.size()) == enp);  // the posted image is only read
    CHECK(m.cpu.pc() == 0x40000 && !m.cpu.sleeping() && m.cpu.gpr[4] == 0);
    // first_loader's word, the status of a second start, and the ARM's word still there
    // for the kernel to take.
    CHECK(m.mailbox().to_arm() == 1 && m.boot_status().read(4, 4) == 0x80000005);
    CHECK(m.mailbox().from_arm() == (at | 1));
    // The boot parameters: kept, bit 2 of word 0 set, the key revision in word 7.
    CHECK(rd32(m.keyring.value(0x501), 0) == 0xC && rd32(m.keyring.value(0x501), 28) == 0x2ABCDEF0);
    for (std::size_t o = 4; o < 28; o += 4)
        CHECK(rd32(m.keyring.value(0x501), o) == 0x11110000 + o);
    CHECK(slot_status(m, 0x501) == 0x10000007);
    // Every other slot is as a first start with this image would leave it.
    CmepMachine direct(small());
    machine_stage0(direct, Stage0Inputs{in.console, keys, sk, false});
    for (std::uint32_t slot = 0; slot < Keyring::kSlots; slot++) {
        if (slot == 0x501)
            continue;
        CHECK(m.keyring.flags(slot) == direct.keyring.flags(slot));
        if (Keyring::initial_flags(slot))
            CHECK(own(m.keyring.value(slot)) == own(direct.keyring.value(slot)));
    }
    CHECK((slot_status(direct, 0x501) & 4) == 0);  // only a reset sets that bit
    CHECK(m.emmc_engine().key_slots() == 0x020E020F && m.emmc_engine().control() == 1);
    CHECK(!m.diag.stopped());
    // Bits 1:0 of the posted word are not part of the address.
    m.cmep_reset();
    m.mailbox().arm_post(at | 3);
    machine_stage0_reload(m, keys);
    CHECK(mem(m, cmepmap::sram, n) == sk.body);
}

TEST(machine_stage0_reload_refusals) {
    const MachineKeys keys = fake_machine_keys();
    const Installed in;
    const LoadedLoader sl = run_stage0(*in.dev, in.console, keys.loader);
    const LoadedLoader sk = run_stage0(*in.dev, in.console, keys.loader, LoaderName::SecureKernel);
    const Bytes enp = kernel_on_disk(*in.dev);
    const Addr at = cmepmap::dram + 0x1000;
    // Before any first start there are no boot parameters: first_loader would go to the eMMC.
    {
        CmepMachine m(small());
        m.power_on();
        CHECK(m.bus.write_block(at, enp));
        m.mailbox().arm_post(at | 1);
        CHECK(throws<FormatError>([&] { machine_stage0_reload(m, keys); }));
    }
    const Bytes slot8 = derive_slot8(in.console.slot(0x206), keys.loader);
    const Bytes other =
        personalise(depersonalise(enp, slot8), derive_slot8(testfw::console_b().slot(0x206), keys.loader));
    Bytes damaged = enp;
    damaged[damaged.size() - 40] ^= 1;
    struct Case {
        const char* what;
        Bytes image;
        std::uint32_t posted;
        int step;  // the Stage0Step that refuses, or 0 for a FormatError
        bool first_start_other_keys = false;
    };
    const Case cases[] = {
        {"no posted address", enp, 0, 0},
        {"a word without the valid bit", enp, at, 0},
        {"an address that is not memory", enp, 0x30000001, 0},
        {"nothing there", Bytes(0x9000, 0), at | 1, 2},
        {"noise there", mixed(0x9000, 5), at | 1, 2},
        {"a damaged image", damaged, at | 1, 6},
        {"an image for another console", other, at | 1, 4},
        {"an image that runs off the end of memory", enp, (cmepmap::dram + 0x100000 - 0x40) | 1, 0},
        {"an image made for common keys this console does not hold", enp, at | 1, 5, true},
    };
    for (const Case& c : cases) {
        CmepMachine m(small());
        machine_stage0(m, Stage0Inputs{in.console, keys, c.first_start_other_keys ? sl : sk, false});
        CHECK(m.bus.write_block(at, c.image));
        CHECK(m.bus.write_block(cmepmap::dram + 0x100000 - 0x40, ByteSpan(enp).first(0x40)));
        m.cmep_reset();
        if (c.posted)
            m.mailbox().arm_post(c.posted);
        const Bytes before = mem(m, cmepmap::sram, 0x400);
        int step = -1;
        try {
            machine_stage0_reload(m, keys);
        } catch (const Stage0Error& e) {
            step = static_cast<int>(e.step);
        } catch (const FormatError&) {
            step = 0;
        }
        if (step != c.step)
            std::printf("  case: %s: step %d\n", c.what, step);
        CHECK(step == c.step);
        // first_loader's first act, locking the eMMC keys, did not happen either.
        CHECK(m.keyring.flags(0x20E) == (Keyring::initial_flags(0x20E) | keyflag::has_value));
        // Nothing was done: the old program still in place, no word for the ARM, no
        // status, the keyring as the reset left it.
        CHECK(mem(m, cmepmap::sram, 0x400) == before && m.cpu.pc() != 0x40000);
        CHECK(m.mailbox().to_arm() == 0 && m.boot_status().read(4, 4) == 0);
        CHECK(m.keyring.flags(8) == (Keyring::initial_flags(8) | keyflag::has_value));
        CHECK(rd32(m.keyring.value(0x501), 0) == 0 && !m.diag.stopped());
    }
    // Without a Cmep reset there is no second load: the keyring is still locked as the
    // first start left it.
    {
        CmepMachine m(small());
        machine_stage0(m, Stage0Inputs{in.console, keys, sk, false});
        CHECK(m.bus.write_block(at, enp));
        CHECK(m.bus.write_block(cmepmap::sram, Bytes(0x100, 0xDD)));
        m.mailbox().arm_post(at | 1);
        m.mailbox().set_to_arm(0);
        CHECK(throws<FormatError>([&] { machine_stage0_reload(m, keys); }));
        CHECK(mem(m, cmepmap::sram, 0x100) == Bytes(0x100, 0xDD) && m.mailbox().to_arm() == 0);
        CHECK(m.boot_status().read(4, 4) == 5 && rd32(m.keyring.value(0x501), 0) == 0);
    }
    // Boot parameters that say the first start was not from the eMMC loader: the slot 9
    // path, which is not modelled.
    {
        CmepMachine m(small());
        machine_stage0(m, Stage0Inputs{in.console, keys, sk, false});
        CHECK(m.bus.write_block(at, enp));
        Bytes params(32, 0);
        params[0] = 1;
        m.keyring.load(0x501, params);
        m.cmep_reset();
        m.mailbox().arm_post(at | 1);
        CHECK(throws<FormatError>([&] { machine_stage0_reload(m, keys); }));
        CHECK(m.mailbox().to_arm() == 0);
    }
    // A keyring without the console's key, or without the common keys: the slot is
    // named, not left to fail a check as if the image were at fault.
    for (bool with_206 : {false, true}) {
        CmepMachine m(small());
        m.power_on();
        CHECK(m.bus.write_block(at, enp));
        m.keyring.load(0x501, Bytes(32, 0));
        if (with_206)
            m.keyring.load(0x206, in.console.slot(0x206));
        m.cmep_reset();
        m.mailbox().arm_post(at | 1);
        std::string said;
        try {
            machine_stage0_reload(m, keys);
        } catch (const FormatError& e) {
            said = e.what();
        } catch (const Stage0Error&) {
            said = "a loader check";
        }
        CHECK(said.find(with_206 ? "keyring slot 0x208 holds no value" : "keyring slot 0x206 holds no value") == 0);
        CHECK(m.mailbox().to_arm() == 0 && m.cpu.pc() != 0x40000);
    }
}

// The syscon's link as the machine wires it: SPI 0, the request line on GPIO 0 pin 3,
// "answer ready" on pin 4.
TEST(machine_syscon_over_spi) {
    const auto inputs = [] {
        SysconInputs in;
        in.nvs = Bytes(0xB60, 0x5A);
        in.scratchpad = Bytes(0x100, 0xA5);
        return in;
    };
    const auto w = [](CmepMachine& m, Addr a, std::uint32_t v) { return m.bus.write(a, 4, v); };
    const auto r = [](CmepMachine& m, Addr a) {
        std::uint32_t v = 0xDEAD;
        CHECK(m.bus.read(a, 4, v));
        return v;
    };
    // One packet the way second_loader sends it: version query.
    const auto send_version = [&](CmepMachine& m) {
        CHECK(w(m, cmepmap::gpio0 + 0x0C, 1u << 3) && w(m, cmepmap::gpio0 + 0x00, 1u << 3));
        CHECK(w(m, cmepmap::gpio0 + 0x14, 3u << 8));
        CHECK(w(m, cmepmap::pervasive + 0x2104, 1) && r(m, cmepmap::pervasive + 0x2104) == 1);
        CHECK(w(m, cmepmap::pervasive + 0x1104, 0) && r(m, cmepmap::pervasive + 0x1104) == 0);
        CHECK(w(m, cmepmap::spi0 + 0x20, 0) && w(m, cmepmap::spi0 + 0x24, 0x600));
        CHECK(w(m, cmepmap::spi0 + 0x04, 0x0001) && w(m, cmepmap::spi0 + 0x04, 0xFD01));
        CHECK(w(m, cmepmap::spi0 + 0x08, 0) && w(m, cmepmap::spi0 + 0x10, 1));
        return w(m, cmepmap::gpio0 + 0x08, 1u << 3);
    };
    {
        CmepMachine m;
        m.power_on();
        m.attach_syscon(inputs());
        std::vector<std::string> lines;
        m.diag.set_sink([&](const std::string& line) { lines.push_back(line); });
        m.diag.enable(Channel::Mmio, true);
        CHECK(send_version(m));
        CHECK(!m.diag.stopped() && m.spi().transfers() == 1);
        CHECK(r(m, cmepmap::gpio0 + 0x38) & 0x10);
        CHECK(r(m, cmepmap::spi0 + 0x28) == 5 && r(m, cmepmap::spi0 + 0x2C) == 0);
        CHECK(r(m, cmepmap::spi0 + 0x00) == 0x0000);
        CHECK(r(m, cmepmap::spi0 + 0x00) == 0x0006);  // length 6, result 0
        CHECK(r(m, cmepmap::spi0 + 0x00) == 0x0306);
        CHECK(r(m, cmepmap::spi0 + 0x00) == 0x0100);
        // What crossed the FIFOs is never shown: not in the trace, not in a stop report.
        for (const std::string& line : lines) {
            const bool fifo = line.find("e0a00000") != std::string::npos || line.find("e0a00004") != std::string::npos;
            if (fifo)
                CHECK(line.find("fd01") == std::string::npos && line.find("0306") == std::string::npos);
        }
        CHECK(m.diag.masked(cmepmap::spi0) && m.diag.masked(cmepmap::spi0 + 4) && !m.diag.masked(cmepmap::spi0 + 0x28));
        // Power-on again: the port is empty and the syscon has forgotten the conversation.
        m.power_on();
        CHECK(r(m, cmepmap::spi0 + 0x28) == 0 && r(m, cmepmap::spi0 + 0x10) == 0 && m.syscon() != nullptr);
        CHECK(send_version(m) && m.spi().transfers() == 2 && !m.diag.stopped());
        CHECK(r(m, cmepmap::gpio0 + 0x38) & 0x10);  // the ready line rose again: it did not stay high across power-on
    }
    {
        // Nobody on the other end: the run stops rather than reading silence.
        CmepMachine m;
        m.power_on();
        send_version(m);
        CHECK(m.diag.stopped() && m.diag.report().kind == "syscon");
    }
    {
        // Rail voltages asked of the syscon are kept for whoever checks the boot.
        CmepMachine m;
        m.power_on();
        m.attach_syscon(inputs());
        const Bytes request = SysconModel::packet(0x088E, Bytes{0x01, 0x22});
        CHECK(!m.syscon()->exchange(request).empty());
        CHECK(m.voltages() == (std::vector<std::pair<unsigned, unsigned>>{{1, 0x22}}));
        m.power_on();
        CHECK(m.voltages().empty());
    }
}

TEST(machine_stage0_synthetic) {
    const MachineKeys keys = fake_machine_keys();
    const Installed in;
    const LoadedLoader sl = run_stage0(*in.dev, in.console, keys.loader);
    const LoadedLoader sk = run_stage0(*in.dev, in.console, keys.loader, LoaderName::SecureKernel);
    CHECK(sl.body == in.fw.second_loader && sk.body == in.fw.secure_kernel && sk.key_revision == 2);

    CmepMachine m(small());
    CHECK(m.bus.write_block(cmepmap::sram, Bytes(cmepmap::sram_size, 0xFF)));
    machine_stage0(m, Stage0Inputs{in.console, keys, sl, false});

    // Memory: the body, zeros up to 0x5C000, and nothing beyond touched.
    const std::size_t n = sl.body.size();
    CHECK(mem(m, cmepmap::sram, n) == sl.body && mem(m, cmepmap::sram_cached, n) == sl.body);
    CHECK(mem(m, cmepmap::sram + static_cast<Addr>(n), 0x1C000 - n) == Bytes(0x1C000 - n, 0));
    CHECK(mem(m, 0x5C000, 0x4000) == Bytes(0x4000, 0xFF));
    // The processor: reset, at the loader's first instruction.
    CHECK(m.cpu.pc() == 0x40000 && !m.cpu.sleeping());
    for (std::uint32_t r : m.cpu.gpr)
        CHECK(r == 0);
    CHECK(m.cpu.ctrl[mepreg::psw] == 0 && m.cpu.clock_hz() == 56'000'000);

    // The keyring. What the console owns:
    for (std::uint32_t slot : Console::owned_slots())
        CHECK(own(m.keyring.value(slot)) == own(in.console.slot(slot)));
    // what every console has:
    for (std::uint32_t i = 0; i < 6; i++)
        CHECK(own(m.keyring.value(0x208 + i)) == keys.loader.slot_208[sl.slot208_set][i]);
    CHECK(own(m.keyring.value(0x300)) == ramp(32, 0xA0) && own(m.keyring.value(0x302)) == ramp(32, 0xA2));
    CHECK(own(m.keyring.value(0x303)) == Bytes(32, 0));  // not known: left empty
    CHECK(own(m.keyring.value(0x605)) == ramp(32, 0xB0));
    for (std::uint32_t key = 0; key < keys.loader.rsa_moduli.size(); key++) {
        for (std::uint32_t part = 0; part < 8; part++) {
            CHECK(own(m.keyring.value(0x700 + 8 * key + part)) ==
                  own(ByteSpan(keys.loader.rsa_moduli[key]).subspan(32 * part, 32)));
        }
    }
    CHECK(rd32(m.keyring.value(0x603), 0) == 0x0000FFFF && own(m.keyring.value(0x604)) == Bytes(32, 0));
    // what first_loader derived, and locked:
    for (const auto& [slot, entry] : sl.keyring)
        CHECK(own(m.keyring.value(slot)) == padded(entry.value));
    CHECK(sl.keyring.contains(8) && sl.keyring.contains(0x20) && sl.keyring.contains(0xA));
    // (the made-up key policy also locks slot 8 completely; first_loader alone leaves 0x00810003)
    CHECK(m.keyring.flags(0x008) == 0x00800003 && m.keyring.flags(0x020) == 0x02000003);
    CHECK(m.keyring.flags(0x00A) == 0x00800003);
    CHECK(m.keyring.flags(0x206) == 0x00A00003 && m.keyring.flags(0x208) == 0x00A00003);
    // (likewise 0x20E and 0x20F, which first_loader alone leaves at 0x00100003)
    CHECK(m.keyring.flags(0x20E) == 0x00000003 && m.keyring.flags(0x20F) == 0x00000003);
    CHECK(m.keyring.flags(0x300) == 0x00020003 && m.keyring.flags(0x700) == 0x00000003);
    CHECK(m.keyring.flags(0x344) == 0x02200001);  // a ROM slot the key file does not have: locked, and empty
    // the image's key policy (the made-up one sets bits 17, 22 and 23 of its first word):
    CHECK(m.keyring.flags(0x216) == 0x00000003 && m.keyring.flags(0x211) == 0x00000003);
    CHECK(m.keyring.flags(0x212) == 0x001F0003);
    Keyring expect;
    for (std::uint32_t slot = 0; slot < Keyring::kSlots; slot++) {
        if (m.keyring.flags(slot) & keyflag::has_value)
            expect.load(slot, m.keyring.value(slot));
    }
    for (std::uint32_t word : {0x1C0F020Eu, 0x1C0F020Fu})
        expect.command(word);
    for (const auto* list : {&sl.protect_commands, &sl.protect_after_policy}) {
        for (std::uint32_t word : *list)
            expect.command(word);
    }
    for (std::uint32_t word : key_policy_commands(sl.key_policy))
        expect.command(word);
    expect.command(0x08000501);
    for (std::uint32_t slot = 0; slot < Keyring::kSlots; slot++)
        CHECK(m.keyring.flags(slot) == expect.flags(slot));
    // the boot parameters:
    CHECK(m.keyring.flags(0x501) == 0x10000003);
    CHECK(own(m.keyring.value(0x501)) == Bytes(32, 0));  // key revision 0 here; see stage0_boot_parameters_normal_boot

    // The devices.
    CHECK(m.mailbox().to_arm() == 1 && m.boot_status().read(4, 4) == 5);
    CHECK(m.pervasive().peek(0x1000) == 0x0001000F && m.pervasive().peek(0x3040) == 0x10004);
    CHECK(m.pervasive().peek(0x3050) == 1 && m.pervasive().peek(0x20A0) == 1 && m.pervasive().peek(0x10A0) == 0);
    CHECK(m.pervasive().peek(0x124) == 1);
    CHECK(m.emmc_engine().key_slots() == 0x020E020F && m.emmc_engine().control() == 1);
    CHECK(m.events().empty() && !m.diag.stopped());

    // secure_kernel: its own set of common keys and its key revision in the parameters.
    {
        CmepMachine k(small());
        machine_stage0(k, Stage0Inputs{in.console, keys, sk, false});
        CHECK(mem(k, cmepmap::sram, sk.body.size()) == sk.body);
        CHECK(own(k.keyring.value(0x208)) == keys.loader.slot_208[1][0]);
        CHECK(rd32(k.keyring.value(0x501), 28) == 0x20000000 && rd32(k.keyring.value(0x501), 0) == 0);
    }
    // Another console does not get as far as a machine.
    CHECK(throws<Stage0Error>([&] { run_stage0(*in.dev, testfw::console_b(), keys.loader); }));

    // A loader too large for its place, and the SMI modulus missing: refused, machine untouched.
    for (int which = 0; which < 2; which++) {
        CmepMachine fresh(small());
        CHECK(fresh.bus.write_block(cmepmap::sram, Bytes(0x100, 0xEE)));
        LoadedLoader bad = sl;
        if (which == 0)
            bad.body.resize(0x1C001, 0);
        CHECK(throws<FormatError>([&] { machine_stage0(fresh, Stage0Inputs{in.console, keys, bad, which == 1}); }));
        CHECK(mem(fresh, cmepmap::sram, 0x100) == Bytes(0x100, 0xEE) && fresh.cpu.pc() != 0x40000);
        CHECK(!(fresh.keyring.flags(0x206) & keyflag::has_value) && fresh.mailbox().to_arm() == 0);
    }
    // A loader checked for one console is not placed in another's machine.
    {
        CmepMachine fresh(small());
        CHECK(throws<FormatError>([&] { machine_stage0(fresh, Stage0Inputs{testfw::console_b(), keys, sl, false}); }));
        CHECK(fresh.cpu.pc() != 0x40000 && !(fresh.keyring.flags(0x206) & keyflag::has_value));
        RunRequest request;
        request.machine = small();
        request.swap_smi_modulus = false;
        std::vector<std::string> lines;
        request.out = [&](const std::string& line) { lines.push_back(line); };
        try {
            run_second_loader(*in.dev, testfw::console_b(), keys, request);
            CHECK(false);
        } catch (const Stage0Error& e) {
            CHECK(e.step == Stage0Step::Signature);
        }
        CHECK(lines.empty());
    }
}

TEST(machine_stage0_smi_swap) {
    const MachineKeys keys = fake_machine_keys();
    Bytes body = mixed(0x1200, 9);
    const Bytes stored = reversed(keys.smi_modulus);  // as a little-endian program holds it
    std::ranges::copy(stored, body.begin() + 0x345);
    const Installed in(&body);
    const LoadedLoader sl = run_stage0(*in.dev, in.console, keys.loader);
    CHECK(sl.body == body);
    CmepMachine m(small());
    machine_stage0(m, Stage0Inputs{in.console, keys, sl, true});
    Bytes expect = body;
    const Bytes mine = reversed(in.console.smi_key().pub.modulus);
    std::ranges::copy(mine, expect.begin() + 0x345);
    CHECK(mem(m, cmepmap::sram, body.size()) == expect);
    // Without the swap the image goes in as it is.
    CmepMachine plain(small());
    machine_stage0(plain, Stage0Inputs{in.console, keys, sl, false});
    CHECK(mem(plain, cmepmap::sram, body.size()) == body);
}

// ---------------------------------------------------------------- Sony's second_loader

void print_stop(CmepMachine& m) {
    const StopReport& r = m.diag.report();
    std::printf("  stop: %s at pc %08x: %s\n", r.kind.c_str(), r.pc, r.detail.c_str());
    for (const MmioRecord& rec : r.recent)
        std::printf("    %s\n", Diagnostics::format(rec).c_str());
    // Serial text is the firmware's own output: its length goes to the log, not the text.
    for (const MachineEvent& e : m.events()) {
        std::printf("  event @%llu: %s %s\n", static_cast<unsigned long long>(e.instruction), e.kind.c_str(),
                    e.kind == "uart" ? ("(" + std::to_string(e.text.size()) + " characters)").c_str() : e.text.c_str());
    }
}

using testfw::RealFirmware;

// Serial text is the firmware's own output, so it appears here as its SHA-256.
std::vector<std::string> event_texts(CmepMachine& m) {
    std::vector<std::string> texts;
    for (const MachineEvent& e : m.events()) {
        texts.push_back(e.kind + " " + (e.kind == "uart" ? hex_text(sha256(bytes_in(e.text))) : e.text));
    }
    return texts;
}

// The state secure_kernel checks before it will run, after the real second_loader, a
// Cmep reset and the second load (psp2 security/secure_kernel: mem_region.c,
// setupKeyringAccessPermissions; dmac_rng.c, checkHardwareBootStateAndSocVersion).
TEST(secure_kernel_handover_state) {
    const fs_path fw = env_or_skip("VITAEMU_FW_365");
    const fs_path key_dir = env_or_skip("VITAEMU_KEYS");
    RealFirmware real(fw, key_dir);
    CmepMachine m;
    const LoadedLoader sl = run_stage0(real.dev, real.console, real.keys.loader);
    machine_stage0(m, Stage0Inputs{real.console, real.keys, sl, true});
    m.attach_emmc(real.dev);
    m.attach_syscon(syscon_inputs_for(real.console, real.keys));
    CHECK(m.run(60'000'000) == CmepMachine::End::Idle && m.mailbox().wrote_release());
    // second_loader tells the ARM where the kernel image is through the KBL parameters.
    std::uint32_t address = 0;
    std::uint32_t size = 0;
    CHECK(m.bus.read(0x1F000180, 4, address) && m.bus.read(0x1F000184, 4, size));
    CHECK(address == 0x1F850000 && size == 33792);

    m.cmep_reset();
    m.mailbox().arm_post(address | 1);
    machine_stage0_reload(m, real.keys);

    CHECK(slot_status(m, 0x501) == 0x10000007);
    for (std::uint32_t slot = 0x502; slot <= 0x515; slot++) {
        if (slot == 0x505 || slot == 0x511 || slot == 0x512)
            continue;
        if (slot_status(m, slot) != 0x18000003) {
            std::printf("  slot 0x%X reads status 0x%08X\n", static_cast<unsigned>(slot),
                        static_cast<unsigned>(slot_status(m, slot)));
        }
        CHECK(slot_status(m, slot) == 0x18000003);
    }
    const Addr window = cmepmap::keyring_readout;
    std::uint32_t word = 0;
    CHECK(m.bus.read(window + (0x501 - 0x400) * 0x20, 4, word) && (word & ~0xBu) == 4);
    CHECK(m.bus.read(window + (0x50E - 0x400) * 0x20, 4, word) && word == 0x03650000);
    CHECK(m.bus.read(cmepmap::boot_status + 4, 4, word) && word == 0x80000005);
    CHECK(m.bus.read(cmepmap::status_block + 4, 4, word) && (word & ~0x10u) == 0);
    // Slot 0x50E can still be written and is not yet marked by a reset-side lock: the
    // kernel locks it itself (lockKeyringSlot50eIfReady).
    CHECK((slot_status(m, 0x50E) & 2) && !(slot_status(m, 0x50E) & 4));
    CHECK(m.cpu.pc() == 0x40000 && !m.diag.stopped());
}

// ---------------------------------------------------------------- a made-up secure_kernel

// A made-up secure_kernel that follows the real one's protocol (docs/boot/secure-kernel.md):
// vectors at 0x800000, start at 0x800100, the request handler on interrupt channel 8.
Bytes fake_kernel() {
    Asm k(0x800000);
    const auto send = [&](std::uint32_t code, const std::string& label) {
        k.li(r1, code);
        k.sw(r1, r11);
        k.label(label);
        k.lw(r1, r11);
        k.and3(r1, r1, 0xFFFF);
        k.bnez(r1, label);
    };
    k.jmp24(0x800100);
    for (std::uint32_t offset = 4; offset < 0xB0; offset += 4) {
        if (offset == 0x50) {
            k.jmp24(0x800300);
        } else {
            k.reti();
            k.nop();
        }
    }
    k.org(0x800100);
    k.li(r11, cmepmap::mailbox);
    k.movi8(r8, -1);
    k.sw16(r8, 0x10, r11);  // the image address has been used
    k.label("first");
    k.lw(r1, r11);  // until the ARM has taken first_loader's word
    k.bnez(r1, "first");
    send(0x101, "sent_101");
    k.label("buffer");
    k.lw16(r6, 0x10, r11);  // until the ARM posts the shared buffer
    k.and3(r2, r6, 1);
    k.beqz(r2, "buffer");
    k.sw16(r8, 0x10, r11);
    k.srli(r6, 2);
    k.slli(r6, 2);
    k.movi8(r1, 0);
    k.stcb(r1, 3);
    k.stcb(r1, 6);
    k.stcb(r1, 7);
    k.li(r1, 0x07777777);
    k.stcb(r1, 4);
    k.li(r1, 0x777F);
    k.stcb(r1, 5);
    k.li(r1, 0x600);
    k.stcb(r1, 0);
    k.li(r1, 0x100);
    k.stcb(r1, 2);
    k.ldc(r1, c_cfg);
    k.or3(r1, r1, 8);
    k.stc(r1, c_cfg);
    k.ldc(r1, c_psw);
    k.or3(r1, r1, 0x100);
    k.stc(r1, c_psw);
    send(0x102, "sent_102");
    k.ei();
    k.label("idle");
    k.sleep();
    k.bra("idle");

    k.org(0x800300);
    k.lw16(r5, 0x10, r11);
    k.sw16(r8, 0x10, r11);
    k.li(r4, 0x00080901);
    k.bne(r5, r4, "bad");
    k.lw(r2, r6);  // the buffer's address must be word-aligned
    k.and3(r3, r2, 3);
    k.bnez(r3, "bad");
    k.lw16(r7, 4, r6);  // and its size is kept
    k.li(r1, 1);
    k.bra("reply");
    k.label("bad");
    k.li(r1, 0x8016);
    k.label("reply");
    k.sw(r1, r11);
    k.label("replied");
    k.lw(r2, r11);
    k.and3(r2, r2, 0xFFFF);
    k.bnez(r2, "replied");
    k.addi(r9, 1);
    k.reti();
    Bytes body = k.bytes();
    body.resize((body.size() + 15) / 16 * 16, 0);
    return body;
}

constexpr Addr kFakeImageAt = 0x40400;  // where the made-up second loader carries the kernel image

// A made-up second loader that does what the real one does for the ARM: leaves the
// kernel image's address and size in the KBL parameters and releases the ARM. The
// image (for console A) rides inside the loader itself.
Bytes loader_with_kernel(const Bytes& kernel, const MachineKeys& keys) {
    const Bytes enp =
        personalise(testfw::signed_loader(kernel), derive_slot8(testfw::console_a().slot(0x206), keys.loader));
    Asm a(cmepmap::sram);
    a.li(r1, 0x1F000180);
    a.li(r2, kFakeImageAt);
    a.sw(r2, r1);
    a.li(r2, static_cast<std::uint32_t>(enp.size()));
    a.sw16(r2, 4, r1);
    a.li(r1, cmepmap::mailbox);
    a.li(r2, 0x605);
    a.sw(r2, r1);
    a.sleep();
    Bytes body = a.bytes();
    body.resize(kFakeImageAt - cmepmap::sram, 0);
    body.insert(body.end(), enp.begin(), enp.end());
    return whole_blocks(body);
}

// ---------------------------------------------------------------- the real secure_kernel's refusals

// The ARM's side by hand, for a kernel that is not going to get far: takes each code the
// Cmep sends and, after 0x101, posts the shared buffer. Returns the codes, at most three.
std::vector<std::uint32_t> first_codes(CmepMachine& m) {
    std::vector<std::uint32_t> seen;
    for (int i = 0; i < 2000 && seen.size() < 3 && !m.diag.stopped(); i++) {
        const std::uint32_t word = m.mailbox().to_arm() & 0xFFFF;
        if (word) {
            seen.push_back(word);
            m.mailbox().arm_clear(0xFFFF);
            if (word == 0x101)
                m.mailbox().arm_post(0x40100001);
        }
        m.run(2000);
    }
    return seen;
}

// The real kernel's own checks are live: with a firmware-version slot that does not say
// 3.65, it reports an error in place of "ready" and never enables its interrupt.
TEST(secure_kernel_refuses_wrong_state) {
    const fs_path fw = env_or_skip("VITAEMU_FW_365");
    const fs_path key_dir = env_or_skip("VITAEMU_KEYS");
    RealFirmware real(fw, key_dir);
    CmepMachine m;
    const LoadedLoader sl = run_stage0(real.dev, real.console, real.keys.loader);
    machine_stage0(m, Stage0Inputs{real.console, real.keys, sl, true});
    m.attach_emmc(real.dev);
    m.attach_syscon(syscon_inputs_for(real.console, real.keys));
    CHECK(m.run(60'000'000) == CmepMachine::End::Idle && m.mailbox().wrote_release());
    CHECK(rd32(m.keyring.value(0x50E), 0) == 0x03650000);
    Bytes other(32, 0);
    wr32(other, 0, 0x03600000);
    m.keyring.load(0x50E, other);  // contents survive the Cmep reset
    m.cmep_reset();
    m.mailbox().arm_post(0x1F850001);
    machine_stage0_reload(m, real.keys);
    CHECK(first_codes(m) == (std::vector<std::uint32_t>{1, 0x101, 0x802F}) && !m.diag.stopped());
    CHECK(m.cpu.control_bus_read(2) == 0);
}

// The same for a keyring slot whose flags are not what a Cmep reset leaves: here slot
// 0x502 with its write permission already gone, by hand, after the second load. The
// flags the kernel accepts in the acceptance test are therefore the reset rule's.
TEST(secure_kernel_refuses_wrong_flags) {
    const fs_path fw = env_or_skip("VITAEMU_FW_365");
    const fs_path key_dir = env_or_skip("VITAEMU_KEYS");
    RealFirmware real(fw, key_dir);
    CmepMachine m;
    const LoadedLoader sl = run_stage0(real.dev, real.console, real.keys.loader);
    machine_stage0(m, Stage0Inputs{real.console, real.keys, sl, true});
    m.attach_emmc(real.dev);
    m.attach_syscon(syscon_inputs_for(real.console, real.keys));
    CHECK(m.run(60'000'000) == CmepMachine::End::Idle && m.mailbox().wrote_release());
    m.cmep_reset();
    m.mailbox().arm_post(0x1F850001);
    machine_stage0_reload(m, real.keys);
    CHECK(slot_status(m, 0x502) == 0x18000003);
    m.keyring.command(0x08000502);
    CHECK(slot_status(m, 0x502) == 0x10000003);
    CHECK(first_codes(m) == (std::vector<std::uint32_t>{1, 0x101, 0x802F}) && !m.diag.stopped());
    CHECK(m.cpu.control_bus_read(2) == 0);
}

// The 3.65 second_loader, unmodified, from stage 0 to its success exit: the kernel
// boot loader authenticated, decrypted and in memory, the ARM released from reset.
TEST(second_loader_reaches_success) {
    const fs_path fw = env_or_skip("VITAEMU_FW_365");
    const fs_path key_dir = env_or_skip("VITAEMU_KEYS");
    RealFirmware real(fw, key_dir);
    const MachineKeys& keys = real.keys;
    Console& console = real.console;
    const LoadedLoader sl = run_stage0(real.dev, console, keys.loader);
    {
        Bytes copy = sl.body;
        const bool little = swap_smi_modulus(copy, keys.smi_modulus, console.smi_key().pub.modulus);
        std::printf("  the image holds SCE's SMI modulus once, %s-endian\n", little ? "little" : "big");
    }
    CmepMachine m;
    machine_stage0(m, Stage0Inputs{console, keys, sl, true});
    m.attach_emmc(real.dev);
    m.attach_syscon(syscon_inputs_for(console, keys));
    // The image's key policy, as decoded, leaves the loader the slots it uses later
    // (docs/boot/second-loader.md): a wrong decoding would show here, not as a puzzling
    // refusal further into the boot.
    CHECK((m.keyring.flags(0x204) & keyflag::encrypt) && (m.keyring.flags(0x212) & keyflag::cmac));
    CHECK((m.keyring.flags(0x216) & keyflag::encrypt) && (m.keyring.flags(0x213) & 0x000F0000));
    CHECK((m.keyring.flags(0x508) & keyflag::cmep_write) && (m.keyring.flags(0x51B) & keyflag::cmep_write));
    CHECK((m.keyring.flags(0x601) & keyflag::cmep_read) && (m.keyring.flags(0x602) & keyflag::cmep_read));
    CHECK(m.keyring.flags(0x20E) == 0x00100003 && m.keyring.flags(0x20F) == 0x00100003);

    // The syscon trace carries command numbers, lengths and results only.
    std::map<std::string, int> answered;
    m.diag.set_sink([&](const std::string& line) {
        const std::size_t at = line.find("command ");
        if (at == std::string::npos)
            return;
        if (line.find("result 00") != std::string::npos) {
            answered[line.substr(at + 8, 4)]++;
        } else if (line.find("result 80") == std::string::npos) {  // 0x80: first phase accepted
            answered["refused " + line.substr(at + 8, 4)]++;
        }
    });
    m.diag.enable(Channel::Syscon, true);
    const CmepMachine::End end = m.run(200'000'000);
    std::printf("  ended %d after %llu instructions\n", static_cast<int>(end),
                static_cast<unsigned long long>(m.cpu.instructions()));
    print_stop(m);
    for (const auto& [command, count] : answered)
        std::printf("  syscon command %s answered %d times\n", command.c_str(), count);
    std::printf("  eMMC commands %llu, syscon transfers %llu, bignum operations %llu\n",
                static_cast<unsigned long long>(m.sdif().commands_run()),
                static_cast<unsigned long long>(m.spi().transfers()),
                static_cast<unsigned long long>(m.bignum().operations()));
    for (std::uint32_t w : m.mailbox().writes())
        std::printf("  mailbox write %08x\n", w);
    // It ends asleep with nothing able to wake it, and nothing stopped the run.
    CHECK(end == CmepMachine::End::Idle && !m.diag.stopped() && m.cpu.sleeping());

    // Progress on the POST port, in order, ending '@'. The one UART line is the
    // loader's own warning that the voltage calibration words are empty (step '_').
    const std::vector<std::string> expected = {
        "progress 0x41",        "progress 0x43",
        "progress 0x44",        "progress 0x45",
        "progress 0x54",        "progress 0x55",
        "progress 0x5f",        "uart 55fe130d15d915a262809f2fc31aa8120e7d60d3d5ba4f6d1f6c90cb2d10d4fb",
        "progress 0x56",        "progress 0x4d",
        "progress 0x51",        "progress 0x57",
        "progress 0x58",        "progress 0x46",
        "progress 0x47",        "progress 0x49",
        "progress 0x59",        "progress 0x4e",
        "progress 0x5e",        "progress 0x5a",
        "progress 0x60",        "progress 0x4c",
        "arm reset 0x0001000f", "progress 0x50",
        "progress 0x40",        "arm reset 0x00000000"};
    CHECK(event_texts(m) == expected);
    // The mailbox: the success word, with nothing after it.
    const std::vector<std::uint32_t>& box = m.mailbox().writes();
    CHECK(!box.empty() && box.back() == 0x700 && m.mailbox().to_arm() == 0x700);
    for (std::uint32_t w : box)
        CHECK((w & 0x608) != 0x608);         // never the failure pattern
    CHECK(m.pervasive().peek(0x1000) == 0);  // the ARM is out of reset

    // The kernel boot loader is in memory, decrypted, where its program headers say.
    const Bytes& slb2 = real.pup.images.at("boot_slb2");
    const Bytes self = slb2_read(slb2, "kernel_boot_loader.self");
    const std::vector<SceSegment> segments = sce_decrypt(self, KeyStore::load_sceutils_dir(key_dir));
    const auto elf_at = static_cast<std::size_t>(rd64(self, 0x40));
    const auto phdr_at = static_cast<std::size_t>(rd64(self, 0x48));
    const unsigned phnum = rd16(self, elf_at + 0x2C);
    std::size_t loaded = 0;
    for (unsigned i = 0; i < phnum; i++) {
        const std::size_t ph = phdr_at + 32 * i;
        const std::uint32_t type = rd32(self, ph);
        const std::uint32_t paddr = rd32(self, ph + 12);
        const std::uint32_t filesz = rd32(self, ph + 16);
        if (type != 1)
            continue;  // the ELF's own headers
        const SceSegment* seg = nullptr;
        for (const SceSegment& s : segments) {
            if (s.data.size() == filesz)
                seg = &s;
        }
        // A load below 0x8000 goes to the scratch buffer: the ARM's vector page, which
        // it sees at address 0 (docs/boot/kernel-boot-loader.md).
        const std::uint32_t at = paddr < 0x8000 ? 0x1F000000 + paddr : paddr;
        std::printf("  KBL: %u bytes for %08x, at %08x%s\n", filesz, paddr, at,
                    seg ? "" : " (no such segment in the SELF)");
        CHECK(seg != nullptr);
        CHECK(mem(m, at, filesz) == seg->data);
        loaded += filesz;
    }
    CHECK(loaded == 192 + 226304 + 224 + 97804);  // all four loaded segments were compared
    // secure_kernel waits, still encrypted, where the second load will find it: the
    // copy on the eMMC, which the installer personalised for this console (so it is
    // not the update file's .enp, whose body is under another key).
    const MasterBlock mb = MasterBlock::parse(real.dev.read_bytes(0, 512));
    const Partition boot = *mb.find(PartCode::Slb2, true);
    const Bytes on_disk = real.dev.read_bytes(std::uint64_t{boot.offset} * 512, std::uint64_t{boot.size} * 512);
    const Bytes sk = slb2_read(on_disk, "secure_kernel.enp");
    CHECK(sk.size() == 33792 && sk != slb2_read(slb2, "secure_kernel.enp"));
    CHECK(mem(m, 0x1F850000, sk.size()) == sk);
    // The other boot modules follow in DRAM from 0x40000500, each on a 512-byte
    // boundary; 3.65 has no context_auth_sm, so kprx_auth_sm is first.
    const Bytes kprx = slb2_read(on_disk, "kprx_auth_sm.self");
    const Bytes rvk = slb2_read(on_disk, "prog_rvk.srvk");
    CHECK(mem(m, 0x40000500, kprx.size()) == kprx);
    CHECK(mem(m, 0x40000500 + ((static_cast<std::uint32_t>(kprx.size()) + 0x1FF) & ~0x1FFu), rvk.size()) == rvk);

    // What the loader used on the way.
    // Two RSA checks (the SMI leaf and the boot loader's header), both handshakes and the sealed reads.
    CHECK(m.sdif().commands_run() == 72 && m.bignum().operations() == 2 && m.spi().transfers() == 45);
    for (unsigned ch = 0; ch < 4; ch++)
        CHECK(m.ddrc().channel_state(ch) == 1 && m.ddrc().mode_register(ch, 2) == 3);
    CHECK(m.voltages().empty());  // uncalibrated: the loader leaves the rails alone
    // Both handshakes ran to the end (two answers for keyset 0xB, three for 0xF), and
    // sealed storage was read through the session, not around it. Nothing was refused.
    CHECK(answered["00a0"] == 2 && answered["00d0"] == 3 && answered["00d2"] == 2);
    // The one refusal is the model's answer to command 6 (no second hardware info on this board).
    std::size_t refused = 0;
    for (const auto& [command, count] : answered)
        refused += command.starts_with("refused") ? count : 0;
    CHECK(refused == 1 && answered["refused 0006"] == 1);
    // The session keys and boot secrets are locked away from whatever runs next.
    std::size_t open_slots = 0;
    for (std::uint32_t slot = 0x502; slot <= 0x57F; slot++)
        open_slots += (m.keyring.flags(slot) & (keyflag::cmep_read | keyflag::cmep_write)) != 0;
    std::printf("  slots 0x502-0x57F still readable or writable: %zu\n", open_slots);
    CHECK(open_slots == 0);

    // The command a person runs agrees.
    RunRequest request;
    std::vector<std::string> lines;
    request.out = [&](const std::string& line) { lines.push_back(line); };
    // It goes on into the ARM, whose boot loader gets to the last code this build knows.
    request.max_instructions = 200'000'000;  // about eight times what it takes
    const int status = run_second_loader(real.dev, console, keys, request);
    // The report holds the boot loader's serial text, which is not for a test log.
    std::printf("  the command's report has %zu lines\n", lines.size());
    const std::string code = std::format("0x{:02x}", kLastKnownProgress);
    CHECK(status == 0 && !lines.empty() && lines.back().find(std::string("reached ") + code) == 0);
    CHECK(
        std::ranges::find(lines, "second_loader reported success: the ARM is released to run the kernel boot loader") !=
        lines.end());
    CHECK(std::ranges::find(lines, "cmep: progress: 0x40") != lines.end());
    CHECK(std::ranges::find(lines, std::string("arm0: progress: ") + code) != lines.end());
}

// The update installed for console A does not start on console B: the loader on the
// eMMC is under A's keys, and stage 0 says which check failed.
TEST(second_loader_fails_on_other_console) {
    const fs_path fw = env_or_skip("VITAEMU_FW_365");
    const fs_path key_dir = env_or_skip("VITAEMU_KEYS");
    RealFirmware real(fw, key_dir);
    const Console& other = testfw::console_b();
    Stage0Step step{};
    bool refused = false;
    try {
        (void)run_stage0(real.dev, other, real.keys.loader);
    } catch (const Stage0Error& e) {
        refused = true;
        step = e.step;
        std::printf("  stage 0 refused at step %s\n", step_name(e.step));
    }
    CHECK(refused && step == Stage0Step::Signature);
    RunRequest request;
    std::vector<std::string> lines;
    request.out = [&](const std::string& line) { lines.push_back(line); };
    CHECK(throws<Stage0Error>([&] { run_second_loader(real.dev, other, real.keys, request); }));
    CHECK(lines.empty());  // nothing ran
}

// A console whose sealed storage was not written for it: the loader's own failure
// path runs. It holds the ARM in reset, says so on the UART, and the command exits 1.
TEST(second_loader_rejects_unsealed_console) {
    const fs_path fw = env_or_skip("VITAEMU_FW_365");
    const fs_path key_dir = env_or_skip("VITAEMU_KEYS");
    RealFirmware real(fw, key_dir);
    real.console.nvs()[0x20 * 0 + 9] ^= 0x01;  // one bit of the management sector
    const LoadedLoader sl = run_stage0(real.dev, real.console, real.keys.loader);
    CmepMachine m;
    machine_stage0(m, Stage0Inputs{real.console, real.keys, sl, true});
    m.attach_emmc(real.dev);
    m.attach_syscon(syscon_inputs_for(real.console, real.keys));
    const CmepMachine::End end = m.run(200'000'000);
    std::printf("  ended %d after %llu instructions; syscon powered off: %d\n", static_cast<int>(end),
                static_cast<unsigned long long>(m.cpu.instructions()), m.syscon()->powered_off() ? 1 : 0);
    print_stop(m);
    for (std::uint32_t w : m.mailbox().writes())
        std::printf("  mailbox write %08x\n", w);
    const std::vector<std::uint32_t>& box = m.mailbox().writes();
    CHECK(!box.empty() && (box.back() & 0x60C) == 0x608);
    for (std::uint32_t w : box)
        CHECK((w & 0x604) != 0x604);  // the ARM is never released
    const std::vector<std::string> texts = event_texts(m);
    CHECK(std::ranges::find(texts, "progress 0x40") == texts.end());
    CHECK(std::ranges::find(texts, "arm reset 0x00000000") == texts.end());
    // The kernel boot loader is not in memory.
    CHECK(mem(m, 0x40020000, 64) == Bytes(64, 0));

    RunRequest request;
    std::vector<std::string> lines;
    request.out = [&](const std::string& line) { lines.push_back(line); };
    CHECK(run_second_loader(real.dev, real.console, real.keys, request) == 1);
    bool said = false;
    for (const std::string& line : lines)
        said = said || line == "the loader reported failure";
    CHECK(said);
}

// The "SD mode" bit of the management data (bit 1), by itself, as the real loader takes it: one bit of
// the KBL parameters, which the kernel's SD card driver has a use for, and nothing else. It is not
// manufacturing mode (bit 0), and only that makes the kernel take an SD card in the game card slot
// (docs/hardware/sdif-emmc.md, "The game card slot").
TEST(second_loader_sd_mode_is_one_bit) {
    const fs_path fw = env_or_skip("VITAEMU_FW_365");
    const fs_path key_dir = env_or_skip("VITAEMU_KEYS");
    RealFirmware real(fw, key_dir);
    struct Seen {
        Bytes parameters;
        std::vector<std::string> events;
        std::uint64_t syscon = 0, sd = 0;
    };
    const auto boot = [&](std::uint32_t flags) {
        const Bytes sealed = seal_snvs_management(
            flags, 0, derive_console_keys(real.console, console_seeds_for(real.pup, real.console, real.keys.loader)));
        std::ranges::copy(sealed, real.console.nvs().begin());
        CmepMachine m;
        const LoadedLoader sl = run_stage0(real.dev, real.console, real.keys.loader);
        machine_stage0(m, Stage0Inputs{real.console, real.keys, sl, true});
        m.attach_emmc(real.dev);
        m.attach_syscon(syscon_inputs_for(real.console, real.keys));
        CHECK(m.run(200'000'000) == CmepMachine::End::Idle && m.mailbox().wrote_release() && !m.diag.stopped());
        return Seen{mem(m, 0x1F000100, 0x100), event_texts(m), m.spi().transfers(), m.sdif().commands_run()};
    };
    const Seen plain = boot(0);
    const Seen sd = boot(2);
    CHECK(rd32(plain.parameters, 0x6C) == 0 && rd32(sd.parameters, 0x6C) == 0x00080000);
    for (std::size_t at = 0; at < plain.parameters.size(); at++) {
        if (at != 0x6E && plain.parameters[at] != sd.parameters[at]) {
            std::printf("  the parameters differ at 0x%zx\n", at);
            CHECK(false);
        }
    }
    CHECK(plain.events == sd.events && plain.syscon == sd.syscon && plain.sd == sd.sd);
}

// The Keys page's syscon keysets are the ones this loader build holds, laid out in the
// order the syscon model assumes (key A, key B, master, closing data). Equality only.
TEST(syscon_keyset_matches_image) {
    const fs_path fw = env_or_skip("VITAEMU_FW_365");
    const fs_path key_dir = env_or_skip("VITAEMU_KEYS");
    RealFirmware real(fw, key_dir);
    const LoadedLoader sl = run_stage0(real.dev, real.console, real.keys.loader);
    const auto found = [&](const Bytes& what) { return !what.empty() && !std::ranges::search(sl.body, what).empty(); };
    const auto joined = [](std::initializer_list<const Bytes*> parts) {
        Bytes all;
        for (const Bytes* p : parts)
            all.insert(all.end(), p->begin(), p->end());
        return all;
    };
    const SysconKeyset& b = real.keys.syscon_b;
    const SysconKeyset& f = real.keys.syscon_f;
    CHECK(b.key_a.size() == 16 && b.key_b.size() == 16 && b.data.size() == 16);
    CHECK(f.key_a.size() == 16 && f.key_b.size() == 16 && f.master.size() == 16 && f.data.size() == 16);
    const bool b_pair = found(joined({&b.key_a, &b.key_b}));
    const bool b_data = found(b.data);
    const bool f_all = found(joined({&f.key_a, &f.key_b, &f.master, &f.data}));
    std::printf("  keyset 0xB: key A then key B in the image: %d; closing data in the image: %d\n", b_pair, b_data);
    std::printf("  keyset 0xF: key A, key B, master, data as one table entry: %d\n", f_all);
    CHECK(b_pair && b_data && f_all);
    // The order matters: the same four values in another order are not in the image.
    CHECK(!found(joined({&f.key_b, &f.key_a, &f.master, &f.data})) &&
          !found(joined({&f.key_a, &f.key_b, &f.data, &f.master})));
    CHECK(!found(joined({&b.key_b, &b.key_a})) && !found(Bytes(32, 0x5C)));
}

// With every trace channel on, what the syscon, the eMMC and the bignum unit carry
// is never printed: lengths and register names only.
TEST(stage3_traces_masked) {
    CmepMachine m;
    m.power_on();
    MemoryBlockDevice dev(64);
    Bytes marked(512);
    for (std::size_t i = 0; i < 512; i += 4) {
        marked[i] = 0xF0;
        marked[i + 1] = 0xE1;
        marked[i + 2] = 0xD2;
        marked[i + 3] = 0xC3;  // reads as c3d2e1f0
    }
    dev.write(5, 1, marked);
    m.attach_emmc(dev);
    SysconInputs in;
    in.nvs = Bytes(0xB60, 0x5A);
    in.scratchpad = Bytes(0x100, 0x5A);
    m.attach_syscon(std::move(in));
    std::vector<std::string> lines;
    m.diag.set_sink([&](const std::string& line) { lines.push_back(lower(line)); });
    for (Channel c : {Channel::Mmio, Channel::Uart, Channel::Mailbox, Channel::Emmc, Channel::Syscon, Channel::Event})
        m.diag.enable(c, true);
    const auto w = [&](Addr a, unsigned size, std::uint32_t v) { CHECK(m.bus.write(a, size, v)); };
    const auto r = [&](Addr a, unsigned size) {
        std::uint32_t v = 0;
        CHECK(m.bus.read(a, size, v));
        return v;
    };

    // eMMC: bring the card up, then read the marked sector through the data register.
    const Addr sd = cmepmap::sdif0;
    const auto cmd = [&](unsigned index, std::uint32_t arg, unsigned flags) {
        w(sd + 0x08, 4, arg);
        w(sd + 0x0C, 2, 0);
        w(sd + 0x0E, 2, index << 8 | flags);
        w(sd + 0x30, 2, r(sd + 0x30, 2));
        w(sd + 0x32, 2, r(sd + 0x32, 2));
    };
    cmd(0, 0, 0x00);
    cmd(1, 0x40000080, 0x02);
    cmd(2, 0, 0x09);
    cmd(3, 0x10000, 0x1A);
    cmd(9, 0x10000, 0x09);
    cmd(7, 0x10000, 0x1A);
    w(sd + 0x04, 2, 0x7200);
    w(sd + 0x06, 2, 0);
    w(sd + 0x08, 4, 5);
    w(sd + 0x0C, 2, 0x10);
    w(sd + 0x0E, 2, 17 << 8 | 0x3A);
    std::uint32_t seen = 0;
    for (int i = 0; i < 128; i++)
        seen = r(sd + 0x20, 4);
    CHECK(seen == 0xC3D2E1F0);  // the guest side did get the data

    // Syscon: a read of stored bytes, in its two phases.
    const auto exchange = [&](std::uint16_t command, const Bytes& payload) {
        const Bytes packet = SysconModel::packet(command, payload);
        w(cmepmap::gpio0 + 0x0C, 4, 1u << 3);
        w(cmepmap::gpio0 + 0x00, 4, 1u << 3);
        w(cmepmap::spi0 + 0x24, 4, 0x600);
        for (std::size_t i = 0; i < packet.size(); i += 2)
            w(cmepmap::spi0 + 0x04, 4, packet[i] | (i + 1 < packet.size() ? packet[i + 1] << 8 : 0));
        w(cmepmap::spi0 + 0x08, 4, 0);
        w(cmepmap::spi0 + 0x10, 4, 1);
        w(cmepmap::gpio0 + 0x08, 4, 1u << 3);
        std::vector<std::uint32_t> words;
        while (r(cmepmap::spi0 + 0x28, 4) != 0)
            words.push_back(r(cmepmap::spi0 + 0x00, 4));
        w(cmepmap::spi0 + 0x10, 4, 0);
        return words;
    };
    w(cmepmap::gpio0 + 0x14, 4, 3u << 8);
    w(cmepmap::pervasive + 0x2104, 4, 1);
    w(cmepmap::pervasive + 0x1104, 4, 0);
    w(cmepmap::spi0 + 0x20, 4, 0);
    exchange(0x0090, Bytes{0x00, 0x00, 0x08});
    exchange(0x0000, {});
    const std::vector<std::uint32_t> stored = exchange(0x0090, Bytes{0x00, 0x00, 0x08});
    bool got_store = false;
    for (std::uint32_t word : stored)
        got_store = got_store || word == 0x5A5A;
    CHECK(got_store && !m.diag.stopped());

    // Bignum: marked operands in, a result out.
    const Addr bn = cmepmap::bignum;
    for (unsigned i = 0; i < 64; i++) {
        w(bn + 0x108 + 4 * i, 4, i == 0 ? 0xB1A5ED01 : 0xB1A5ED00);
        w(bn + 0x400 + 4 * i, 4, 0xB1A5ED01);
    }
    w(bn + 0x800, 4, 0x90000000 | 64u << 18 | 1u << 9);
    CHECK(r(bn + 0x804, 4) & (1u << 26));
    w(bn + 0x808, 4, 0xE4907E17);  // an exponent can be a private key
    CHECK((r(bn + 0x804, 4) & 0x82000000) == 0);
    std::uint32_t any = 0;
    for (unsigned i = 0; i < 64; i++)
        any |= r(bn + 0x508 + 4 * i, 4);
    CHECK(any != 0 && m.bignum().operations() == 1 && !m.diag.stopped());

    std::size_t masked = 0;
    for (const std::string& line : lines) {
        for (const char* secret : {"c3d2e1f0", "f0e1d2c3", "5a5a", "b1a5ed0", "e4907e17"})
            CHECK(line.find(secret) == std::string::npos);
        masked += line.find("<masked>") != std::string::npos;
    }
    // 128 data-register reads, the syscon words in and out, 128 operand words, 64 result words.
    CHECK(masked >= 128 + 128 + 64 + 10 && lines.size() > masked);
    bool emmc_length = false;
    bool bignum_length = false;
    for (const std::string& line : lines) {
        emmc_length = emmc_length || line.find("emmc data") != std::string::npos;
        bignum_length = bignum_length || line.find("bignum modular exponentiation") != std::string::npos;
    }
    CHECK(emmc_length && bignum_length);
}

// ---------------------------------------------------------------- VitaMachine: both processors

// The few ARM-state encodings the programs below use (condition: always unless named).
namespace arm {
constexpr std::uint32_t movw(unsigned rd, std::uint32_t imm16) {
    return 0xE3000000u | ((imm16 >> 12) << 16) | (rd << 12) | (imm16 & 0xFFF);
}
constexpr std::uint32_t movt(unsigned rd, std::uint32_t imm16) {
    return 0xE3400000u | ((imm16 >> 12) << 16) | (rd << 12) | (imm16 & 0xFFF);
}
constexpr std::uint32_t mov_imm(unsigned rd, std::uint32_t imm8) { return 0xE3A00000u | (rd << 12) | imm8; }
constexpr std::uint32_t add_imm(unsigned rd, unsigned rn, std::uint32_t imm8) {
    return 0xE2800000u | (rn << 16) | (rd << 12) | imm8;
}
constexpr std::uint32_t subs_imm(unsigned rd, unsigned rn, std::uint32_t imm8) {
    return 0xE2500000u | (rn << 16) | (rd << 12) | imm8;
}
constexpr std::uint32_t tst_imm(unsigned rn, std::uint32_t imm8) { return 0xE3100000u | (rn << 16) | imm8; }
constexpr std::uint32_t ldr(unsigned rt, unsigned rn, std::uint32_t imm12) {
    return 0xE5900000u | (rn << 16) | (rt << 12) | imm12;
}
constexpr std::uint32_t str(unsigned rt, unsigned rn, std::uint32_t imm12) {
    return 0xE5800000u | (rn << 16) | (rt << 12) | imm12;
}
constexpr std::uint32_t branch(std::uint32_t cond, std::uint32_t at, std::uint32_t to) {
    return (cond << 28) | 0x0A000000u | (((to - at - 8) >> 2) & 0xFFFFFF);
}
constexpr std::uint32_t ands_imm(unsigned rd, unsigned rn, std::uint32_t imm8) {
    return 0xE2100000u | (rn << 16) | (rd << 12) | imm8;
}
constexpr std::uint32_t orr_imm(unsigned rd, unsigned rn, std::uint32_t imm8) {
    return 0xE3800000u | (rn << 16) | (rd << 12) | imm8;
}
constexpr std::uint32_t cmp_imm(unsigned rn, std::uint32_t imm8) { return 0xE3500000u | (rn << 16) | imm8; }
constexpr std::uint32_t add_lsl(unsigned rd, unsigned rn, unsigned rm, unsigned shift) {
    return 0xE0800000u | (rn << 16) | (rd << 12) | (shift << 7) | rm;
}
constexpr std::uint32_t ldrex(unsigned rt, unsigned rn) { return 0xE1900F9Fu | (rn << 16) | (rt << 12); }
constexpr std::uint32_t strex(unsigned rd, unsigned rt, unsigned rn) {
    return 0xE1800F90u | (rn << 16) | (rd << 12) | rt;
}
constexpr std::uint32_t mcr15(unsigned rt, unsigned crn, unsigned crm, unsigned opc2) {
    return 0xEE000F10u | (crn << 16) | (rt << 12) | (opc2 << 5) | crm;
}
constexpr std::uint32_t mrc15(unsigned rt, unsigned crn, unsigned crm, unsigned opc2) {
    return mcr15(rt, crn, crm, opc2) | 0x00100000u;
}
constexpr std::uint32_t blx(unsigned rm) { return 0xE12FFF30u | rm; }
constexpr std::uint32_t kBxLr = 0xE12FFF1Eu;
constexpr std::uint32_t kWfe = 0xE320F002u, kSev = 0xE320F004u, kNop = 0xE320F000u;
constexpr std::uint32_t kDsb = 0xF57FF04Fu, kIsb = 0xF57FF06Fu;
constexpr std::uint32_t kWfi = 0xE320F003u;
constexpr std::uint32_t kWfiNe = 0x1320F003u;
constexpr std::uint32_t kMrsR1Cpsr = 0xE10F1000u;  // mrs r1, cpsr
constexpr std::uint32_t kMovR2Pc = 0xE1A0200Fu;    // mov r2, pc
constexpr std::uint32_t kEq = 0, kNe = 1, kAlways = 14;

// A program for address 0, where a released core starts.
struct Prog {
    std::vector<std::uint32_t> words;
    std::uint32_t here() const { return static_cast<std::uint32_t>(4 * words.size()); }
    void op(std::uint32_t word) { words.push_back(word); }
    void li(unsigned rd, std::uint32_t value) {  // always two instructions
        op(movw(rd, value & 0xFFFF));
        op(movt(rd, value >> 16));
    }
    void b(std::uint32_t to) { op(branch(kAlways, here(), to)); }
    void bne(std::uint32_t to) { op(branch(kNe, here(), to)); }
    void beq(std::uint32_t to) { op(branch(kEq, here(), to)); }
    void spin() { b(here()); }
};

// The start of a program for core 0 alone: all four cores leave reset at address 0, and
// this sends the other three to sleep for good. r12 is used. Core 0 runs all four
// instructions, each of the others three.
constexpr std::uint32_t kPark = 16;  // its length: the program proper starts here
constexpr std::uint64_t kParkInstructions = 4;
Prog park_other_cores() {
    Prog p;
    p.op(mrc15(12, 0, 0, 5));  // r12 = MPIDR
    p.op(ands_imm(12, 12, 3));
    p.op(kWfiNe);  // 8
    p.bne(8);
    return p;
}
}  // namespace arm

// Into the scratch buffer, through the Cmep's side of it.
void load_arm(VitaMachine& m, const arm::Prog& p) {
    Bytes bytes;
    for (std::uint32_t word : p.words) {
        for (int i = 0; i < 4; i++)
            bytes.push_back(static_cast<std::uint8_t>(word >> (8 * i)));
    }
    CHECK(m.cmep.bus.write_block(cmepmap::secure_ram0, bytes));
}

constexpr int kReleaseInstructions = 7;
// The Cmep holds the ARM in reset and lets it go, as second_loader does. Uses r1, r2.
void emit_release(Asm& a) {
    a.li(r1, cmepmap::pervasive);
    a.li(r2, 0x0001000F);
    a.sw16(r2, 0x1000, r1);
    a.movi8(r2, 0);
    a.sw16(r2, 0x1000, r1);
}
// A Cmep that releases the ARM and sleeps for good.
void start_releasing_cmep(VitaMachine& m) {
    Asm a(cmepmap::sram);
    emit_release(a);
    a.sleep();
    start(m.cmep, a);
}

TEST(vita_machine_memory_map) {
    VitaMachine m(small());
    std::uint32_t v = 0;
    // The scratch buffer: one memory, at 0x1F000000 for the Cmep, there and at 0 for the ARM.
    CHECK(m.cmep.bus.write(0x1F000010, 4, 0xCAFE0010));
    CHECK(m.arm_bus.read(0x10, 4, v) && v == 0xCAFE0010);
    CHECK(m.arm_bus.read(0x1F000010, 4, v) && v == 0xCAFE0010);
    CHECK(m.arm_bus.write(armmap::scratch + 0x7FFC, 4, 0x11223344));
    CHECK(m.cmep.bus.read(cmepmap::secure_ram0 + 0x7FFC, 4, v) && v == 0x11223344);
    CHECK(m.cmep.bus.write(cmepmap::dram + 0x20, 4, 0xD00D0020));
    CHECK(m.arm_bus.read(armmap::dram + 0x20, 4, v) && v == 0xD00D0020);
    CHECK(m.cmep.secure_ram0()->bytes().size() == cmepmap::secure_ram0_size &&
          m.cmep.dram()->bytes().size() == 0x100000);
    // Nothing else of the Cmep's is on the ARM's bus, and nothing reads where nothing is.
    for (Addr a :
         {Addr{0x8000}, Addr{0x1F008000}, cmepmap::sram, cmepmap::sram_cached, cmepmap::cache_tags,
          armmap::dram + 0x100000, cmepmap::status_block, cmepmap::keyring, cmepmap::bigmac, cmepmap::keyring_readout,
          cmepmap::emmc_engine, cmepmap::bignum, armmap::compat_ram + armmap::compat_ram_size})
        CHECK(!m.arm_bus.read(a, 4, v));
    // The Cmep's second secure RAM is what the ARM starts Venezia from.
    CHECK(m.arm_bus.write(armmap::venezia_ram + 0x10, 4, 0x7E9E71A0));
    CHECK(m.cmep.bus.read(cmepmap::secure_ram1 + 0x10, 4, v) && v == 0x7E9E71A0);
    // The compatibility processor's memory is the ARM's alone.
    static_assert(armmap::compat_ram == 0x1C000000 && armmap::compat_ram_size == 0x200000);
    CHECK(m.arm_bus.write(0x1C1FFFFC, 4, 0xC0DE1C1F) && m.arm_bus.read(0x1C1FFFFC, 4, v) && v == 0xC0DE1C1F);
    CHECK(!m.cmep.bus.read(0x1C1FFFFC, 4, v));
    // The ARM's own devices; the Cmep does not see them.
    CHECK(m.arm_bus.read(armmap::scu, 4, v) && m.arm_bus.read(armmap::pl310 + 0x100, 4, v));
    CHECK(!m.cmep.bus.read(armmap::scu, 4, v) && !m.cmep.bus.read(armmap::pl310 + 0x100, 4, v));
    // The mailbox and the boot status, each side with its own view.
    CHECK(m.arm_bus.write(armmap::mailbox + 0x10, 4, 0x1F850000) && m.cmep.bus.read(cmepmap::mailbox + 0x10, 4, v) &&
          v == 0x1F850000);
    m.cmep.boot_status().set(5);
    CHECK(m.arm_bus.read(armmap::cmep_control + 4, 4, v) && v == 5 && m.arm_bus.read(armmap::cmep_control, 4, v) &&
          v == 0);
    CHECK(!m.cmep.bus.read(cmepmap::boot_status, 4, v));
    // The shared devices are the same objects on both buses.
    CHECK(m.arm_bus.read(armmap::pervasive, 4, v) && v == 0x42);
    CHECK(m.arm_bus.write(armmap::uart0 + 0x70, 4, 'A') && m.cmep.bus.write(cmepmap::uart0 + 0x70, 4, 'B'));
    CHECK(m.cmep.uart(0).text() == "AB" && m.cmep.uart_ptr(0).get() == &m.cmep.uart(0));
    CHECK(m.arm_bus.write(armmap::uart0 + 0x10000 + 0x70, 4, 'Z') && m.cmep.uart(1).text() == "Z");
    CHECK(m.arm_bus.write(armmap::pervasive + 0x2100, 4, 1) && m.cmep.pervasive().peek(0x2100) == 1);
    CHECK(m.cmep.pervasive_ptr().get() == &m.cmep.pervasive() && m.cmep.gpio_ptr(0).get() == &m.cmep.gpio(0));
    CHECK(m.arm_bus.write(armmap::gpio0, 4, 0x80) && m.cmep.gpio(0).is_output(7));
    CHECK(!m.cmep.diag.stopped());

    // And what a core reads is what the bus says.
    arm::Prog p = arm::park_other_cores();
    p.b(0x20);  // over the word at 0x14
    while (p.here() < 0x20)
        p.op(0);
    p.op(arm::movw(0, 0x14));  // r0 = 0x14
    p.op(arm::ldr(1, 0, 0));   // r1 = [0x14]
    p.li(2, armmap::scratch_alias);
    p.op(arm::ldr(3, 2, 0x14));  // r3 = [0x1F000014]
    p.li(4, armmap::dram);
    p.op(arm::ldr(5, 4, 0x20));  // r5 = [0x40000020]
    p.li(6, armmap::uart0);
    p.op(arm::mov_imm(7, 'C'));
    p.op(arm::str(7, 6, 0x70));  // a character on UART 0
    p.op(arm::kWfi);
    load_arm(m, p);
    CHECK(m.cmep.bus.write(0x1F000014, 4, 0xCAFE0010));
    start_releasing_cmep(m);
    CHECK(m.run(10000) == VitaMachine::End::Asleep);
    CHECK(m.core(0).reg(1) == 0xCAFE0010 && m.core(0).reg(3) == 0xCAFE0010 && m.core(0).reg(5) == 0xD00D0020);
    CHECK(m.cmep.uart(0).text() == "ABC");
    CHECK(throws<std::out_of_range>([&] { m.core(4); }));
}

// A debugger ends the turn, has the machine for itself, and may take single steps of a core.
TEST(vita_machine_pause_and_step) {
    VitaMachine m(small());
    arm::Prog p = arm::park_other_cores();
    p.op(arm::mov_imm(0, 0));
    const std::uint32_t loop = p.here();
    p.op(arm::add_imm(0, 0, 1));
    p.b(loop);
    load_arm(m, p);
    start_releasing_cmep(m);
    int asked = 0;
    int held = 0;
    m.core(0).on_stop = [&](const ArmStopped& s) {
        CHECK(s.pc == loop);
        if (++asked != 3)
            return false;
        m.pause();
        return true;
    };
    m.core(0).set_stops({loop});
    m.on_pause = [&] {
        held++;
        CHECK(m.core(0).pc() == loop && m.core(0).reg(0) == 2);
        const Picoseconds before = m.scheduler.now();
        m.core(0).on_stop = nullptr;
        m.step(0);
        CHECK(m.core(0).pc() == loop + 4 && m.core(0).reg(0) == 3);
        m.step(0);
        CHECK(m.core(0).pc() == loop && m.core(0).reg(0) == 3 && m.scheduler.now() >= before);
        m.core(0).set_reg(0, 1000);
    };
    m.run(20000);
    CHECK(asked == 3 && held == 1 && m.core(0).reg(0) > 1000);
}

namespace {
// GDB, as far as it is needed here
struct SmallGdb {
    NetStream to;
    std::string in;
    explicit SmallGdb(std::uint16_t port) : to(NetStream::connect_loopback(port)) {}
    void say(std::string_view bytes) {
        for (int i = 0; to.state() == NetStream::State::Connecting && i < 5000; i++)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        CHECK(to.send({reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size()}) == bytes.size());
    }
    // The next packet's body; it takes the acknowledgements out.
    std::string hear() {
        for (int i = 0; i < 10000; i++) {
            const std::size_t from = in.find('$');
            const std::size_t to_ = in.find('#');
            if (from != std::string::npos && to_ != std::string::npos && in.size() >= to_ + 3) {
                std::string body = in.substr(from + 1, to_ - from - 1);
                in.erase(0, to_ + 3);
                if (body != "OK")  // the one for D has nobody to hear it
                    say("+");
                return body;
            }
            Bytes more;
            if (!to.receive(more, 4096))
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            in.append(more.begin(), more.end());
        }
        return "nothing came";
    }
    std::string ask(std::string_view body) {
        say(GdbServer::packet(body));
        return hear();
    }
};
}  // namespace

// The same from outside, over TCP. Without a kernel that it knows, the cores are the threads.
void check_gdb_port(const MachineOptions& options) {
    VitaMachine m(options);
    if (options.two_threads)
        m.set_two_threads(true);
    arm::Prog p = arm::park_other_cores();
    p.op(arm::mov_imm(0, 0));
    p.li(1, armmap::dram + 0x100);
    const std::uint32_t loop = p.here();
    p.op(arm::add_imm(0, 0, 1));
    p.op(arm::str(0, 1, 0));
    p.b(loop);
    load_arm(m, p);
    start_releasing_cmep(m);
    std::string said;
    GdbPort port(0, [&](const std::string& line) { said += line + "\n"; });
    port.attached(m);
    std::vector<std::string> heard;
    std::atomic<bool> over = false;
    std::string failed;
    std::thread pc([&] {
        try {
            SmallGdb gdb(port.port());
            for (const std::string& ask :
                 std::vector<std::string>{"?", "qfThreadInfo", "Hg1", std::format("Z0,{:x},4", loop), "c", "pf", "p0",
                                          "s", "pf", std::format("z0,{:x},4", loop), "P0=00010000", "Z2,40000100,4",
                                          "c", "pf", "m40000100,4", "z2,40000100,4", "D"})
                heard.push_back(gdb.ask(ask));
        } catch (const std::exception& e) {
            failed = e.what();
        }
        over = true;
    });
    // It ends once GDB has gone: until then it is held most of the time.
    for (int i = 0; i < 100000 && !over; i++)
        m.run(20000);
    pc.join();
    port.detached();
    const std::string at = std::format("{:02x}000000", loop);
    const std::string then = std::format("{:02x}000000", loop + 4);
    CHECK(failed.empty());
    CHECK(heard.size() == 17);
    CHECK(heard[0].starts_with("T02thread:1;") && heard[1] == "m1,2,3,4" && heard[2] == "OK" && heard[3] == "OK");
    CHECK(heard[4].starts_with("T05thread:1;") && heard[5] == at && heard[7].starts_with("T05thread:1;"));
    CHECK(heard[8] == then && heard[9] == "OK" && heard[10] == "OK" && heard[11] == "OK");
    CHECK(heard[12].starts_with("T05thread:1;watch:40000100;") && heard[14] == "00010000");
    CHECK(heard[15] == "OK" && heard[16] == "OK");
    CHECK(said.find("held") != std::string::npos && said.find("goes on") != std::string::npos);
    const std::uint32_t before = m.core(0).reg(0);
    m.run(20000);
    CHECK(m.core(0).reg(0) > before && before >= 256);
}
TEST(vita_machine_gdb_port) { check_gdb_port(small()); }

// A program that catches its own faults is held at each of them, or at none. And the cores wait for their caches from
// when GDB says so.
TEST(vita_machine_gdb_monitor) {
    VitaMachine m(small());
    arm::Prog p = arm::park_other_cores();
    p.li(0, 0xE3103000);  // the cores' clock
    p.li(1, 14);
    p.op(arm::str(1, 0, 0));
    p.op(arm::mov_imm(0, 1));
    p.op(arm::mcr15(0, 1, 1, 0));  // SCR: not secure from here on
    const std::uint32_t vectors = 0x100;
    const std::uint32_t loop = 0x140;
    p.li(0, vectors);
    p.op(arm::mcr15(0, 12, 0, 0));  // VBAR
    p.op(0xF1020010);               // cps #16: a program
    p.op(arm::cmp_imm(5, 0));       // which waits for GDB
    p.beq(p.here() - 4);
    p.b(loop);
    while (p.here() < vectors + 4)
        p.op(arm::kNop);
    p.op(arm::add_imm(7, 7, 1));  // undefined: it counts, and goes on behind it
    p.op(0xE1B0F00E);             // movs pc, lr
    while (p.here() < loop)
        p.op(arm::kNop);
    p.op(arm::add_imm(6, 6, 1));
    p.op(0xE7F000F0);  // udf
    p.b(loop);
    load_arm(m, p);
    start_releasing_cmep(m);
    GdbPort port(0, [](const std::string&) {});
    port.attached(m);
    std::vector<std::string> heard;
    std::atomic<bool> over = false;
    std::string failed;
    std::thread pc([&] {
        try {
            SmallGdb gdb(port.port());
            const auto monitor = [&](std::string_view line) {
                std::string ask = "qRcmd,";
                for (const char c : line)
                    ask += std::format("{:02x}", static_cast<unsigned>(c));
                const std::string hex = gdb.ask(ask);
                std::string says;
                for (std::size_t n = 0; n + 1 < hex.size(); n += 2)
                    says += static_cast<char>(std::stoi(hex.substr(n, 2), nullptr, 16));
                heard.push_back(says);
            };
            gdb.ask("P5=01000000");
            heard.push_back(gdb.ask("c"));
            heard.push_back(gdb.ask("pf"));
            monitor("crashes off");
            heard.push_back(gdb.ask(std::format("Z0,{:x},4", loop)));
            for (int n = 0; n < 2; n++) {
                gdb.ask("c");
                heard.push_back(gdb.ask("pf"));
            }
            monitor("crashes");
            monitor("caches");
            monitor("caches on");
            heard.push_back(gdb.ask(std::format("z0,{:x},4", loop)));
            gdb.ask("D");
        } catch (const std::exception& e) {
            failed = e.what();
        }
        over = true;
    });
    for (int i = 0; i < 100000 && !over; i++)
        m.run(20000);
    pc.join();
    CHECK(failed.empty() && heard.size() == 10);
    const std::string at = std::format("{:02x}010000", loop & 0xFF);
    CHECK(heard[0].starts_with("T04thread:1;") && heard[1] == std::format("{:02x}010000", (loop & 0xFF) + 4));
    CHECK(heard[2] == "crashes hold the console: no; 0 passed over\n" && heard[3] == "OK");
    CHECK(heard[4] == at && heard[5] == at);
    CHECK(heard[6] == "crashes hold the console: no; 1 passed over\n");
    CHECK(heard[7] == "the cores do not wait: monitor caches on\n" && heard[8] == "the cores wait for their caches\n");
    CHECK(heard[9] == "OK" && m.core(0).reg(7) > 0);
    // They wait, though the clock was chosen before; and a second time changes nothing.
    const ArmCaches* const caches = m.arm_caches();
    const std::uint64_t wrong = caches->counts(0).mispredicted;
    m.time_arm_caches();
    m.run(20000);
    CHECK(m.arm_caches() == caches && caches->counts(0).mispredicted > wrong);
    port.detached();
}

// The video RAM: 128 MiB beside the DRAM, for the cores and their devices. The Cmep has none of it.
TEST(vita_machine_video_ram) {
    VitaMachine m(small());
    constexpr Addr first = 0x20000000;
    constexpr Addr last = 0x27FFFFFC;
    std::uint32_t v = 1;
    CHECK(m.arm_bus.read(first, 4, v) && v == 0 && m.arm_bus.read(last, 4, v) && v == 0);
    CHECK(!m.arm_bus.read(first - 4, 4, v) && !m.arm_bus.read(last + 4, 4, v));
    CHECK(!m.cmep.bus.read(first, 4, v) && !m.cmep.bus.read(last, 4, v));
    CHECK(m.arm_bus.write(last, 4, 0x71DE0A11) && m.arm_bus.write(first + 0x204, 4, arm::kBxLr));
    CHECK(m.arm_bus.write(first + 0x200, 4, arm::add_imm(6, 6, 5)));
    // A core reads it, writes it and runs code in it.
    arm::Prog p = arm::park_other_cores();
    p.li(0, static_cast<std::uint32_t>(last));
    p.op(arm::ldr(1, 0, 0));
    p.li(2, static_cast<std::uint32_t>(first));
    p.op(arm::str(1, 2, 0x100));
    p.li(3, static_cast<std::uint32_t>(first + 0x200));
    p.op(arm::blx(3));
    p.op(arm::kWfi);
    load_arm(m, p);
    start_releasing_cmep(m);
    CHECK(m.run(10'000) == VitaMachine::End::Asleep && !m.cmep.diag.stopped());
    CHECK(m.core(0).reg(1) == 0x71DE0A11 && m.core(0).reg(6) == 5);
    CHECK(m.arm_bus.read(first + 0x100, 4, v) && v == 0x71DE0A11);
    // What two runs are compared by has it, and what a sleep keeps is the same memory.
    const auto all = m.memory();
    const auto video = std::ranges::find_if(all, [](ByteSpan s) { return s.size() == 0x8000000; });
    CHECK(video != all.end() && rd32(*video, 0x100) == 0x71DE0A11 && rd32(*video, 0x7FFFFFC) == 0x71DE0A11);
}

// The VIP as its driver starts it: image, memory, clock and gate, and the reset let go. Two of
// the mailbox's words are its own, whatever happens to Venezia.
// The device controller of port 2, its three interrupts, its reset, and a PC on the cable.
TEST(vita_machine_usb) {
    struct Idle : UsbDriver {
        void attached(UsbLink& /*link*/, const UsbDescriptors& /*device*/, Port /*port*/) override {}
        void detached() override {}
        Step step() override { return Step::Idle; }
        std::size_t moved() const override { return 0; }
    };
    VitaMachine m(small());
    const auto put = [&](Addr at, std::uint32_t value) { CHECK(m.arm_bus.write(at, 4, value)); };
    const auto get = [&](Addr at) {
        std::uint32_t v = 0;
        CHECK(m.arm_bus.read(at, 4, v));
        return v;
    };
    const auto pending = [&](unsigned line) {
        return (get(armmap::gic_distributor + 0x200 + line / 32 * 4) >> line % 32 & 1) != 0;
    };
    CHECK(throws<std::logic_error>([&] { m.set_usb_cable(true); }));
    m.set_usb_cable(false);
    std::vector<std::string> said;
    m.attach_usb(std::make_unique<Idle>(), [&](const std::string& line) { said.push_back(line); });
    CHECK(throws<std::logic_error>([&] { m.attach_usb(std::make_unique<Idle>(), nullptr); }));

    put(armmap::pervasive + 0x2098, 0xB);
    CHECK(!pending(171) && !pending(155) && !pending(156));
    // GPIO 0's pin 5, which the driver has interrupt while it is low: only while a cable waits for it
    const auto waits = [&] { return !(m.cmep.gpio(0).read(4, 4) & 0x20); };
    CHECK(!waits());
    m.set_usb_cable(true);
    CHECK(waits());
    CHECK(pending(171) && get(armmap::pervasive + 0x10F50) == 4 && !pending(155));
    put(armmap::pervasive + 0x10F54, get(armmap::pervasive + 0x10F54));
    m.scheduler.advance(1'000'000'000'000);
    CHECK(!pending(155));  // no pull-up: the host does nothing
    CHECK(waits());
    put(armmap::usb_device + 0x20C, 0xA);
    CHECK(!waits());
    m.set_usb_cable(true);  // it is in already
    CHECK(!waits());
    m.scheduler.advance(105'000'000'000);  // 100 ms, and into the bus reset
    CHECK(pending(155) && (get(armmap::usb_device + 0x24) & 0x70000) == 0x10000);
    m.scheduler.advance(10'000'000'000);
    CHECK((get(armmap::usb_device + 0x24) & 0x70000) == 0x30000 &&
          (get(armmap::usb_device + 0x200) & 0x3000) == 0x2000);
    put(armmap::pervasive + 0x1098, 2);
    CHECK(!pending(155) && get(armmap::usb_device + 0x200) == 0 && !waits());
    put(armmap::pervasive + 0x1098, 0);
    m.scheduler.advance(1'000'000'000'000);
    CHECK(!pending(155) && said.empty());  // the driver would have to begin again
    m.set_usb_cable(false);
    CHECK(pending(171) && get(armmap::pervasive + 0x10F50) == 0 && !waits());
    CHECK(!m.cmep.diag.stopped());
}

// The three ports' host controllers: where they are, their lines, their reset.
TEST(vita_machine_usb_hosts) {
    VitaMachine m(small());
    const auto put = [&](Addr at, std::uint32_t value) { CHECK(m.arm_bus.write(at, 4, value)); };
    const auto get = [&](Addr at) {
        std::uint32_t v = 0;
        CHECK(m.arm_bus.read(at, 4, v));
        return v;
    };
    const auto pending = [&](unsigned line) {
        return (get(armmap::gic_distributor + 0x200 + line / 32 * 4) >> line % 32 & 1) != 0;
    };
    static_assert(armmap::usb_host[0] == 0xE40E0000 && armmap::usb_host[1] == 0xE40B0000 &&
                  armmap::usb_host[2] == 0xE4020000);
    for (unsigned n = 0; n < 3; n++) {
        const Addr at = armmap::usb_host[n];
        put(armmap::pervasive + 0x1090 + 4 * n, 0);
        put(at + 0x10, 0x00010029);  // EHCI: runs, with its ring; the doorbell
        put(at + 0x18, 0x20);
        CHECK(!pending(146 + 2 * n) && !pending(145 + 2 * n));
        put(at + 0x10, 0x00010069);
        CHECK(pending(146 + 2 * n) && !pending(145 + 2 * n));
        put(at + 0x210, 0x80000004);  // OHCI: runs, and tells of the frames
        put(at + 0x204, 0x80);
        m.scheduler.advance(1'000'000'000);
        CHECK(pending(145 + 2 * n));
        put(armmap::pervasive + 0x1090 + 4 * n, 1);
        CHECK(!pending(146 + 2 * n) && !pending(145 + 2 * n) && get(at + 0x14) == 0x1000 && get(at + 0x204) == 0);
    }
    CHECK(!m.cmep.diag.stopped());
}

// A device in a port, and what has no room beside it.
TEST(vita_machine_usb_devices) {
    struct Stick : UsbLink {
        bool there = false;
        bool pulled_up() const override { return there; }
        void begin_bus_reset() override {}
        void end_bus_reset() override {}
        bool wants_frames() const override { return false; }
        void start_of_frame(unsigned /*number*/) override {}
        Answer setup(std::span<const std::uint8_t, 8> /*packet*/) override { return Answer::Ack; }
        Answer in(unsigned /*endpoint*/, Bytes& /*packet*/) override { return Answer::Nak; }
        Answer out(unsigned /*endpoint*/, ByteSpan /*packet*/) override { return Answer::Nak; }
    };
    for (unsigned port = 0; port < 3; port++) {
        VitaMachine m(small());
        auto made = std::make_unique<Stick>();
        Stick& stick = *made;
        m.plug_usb(port, std::move(made));
        const Addr at = armmap::usb_host[port];
        const auto connected = [&] {
            std::uint32_t v = 0;
            CHECK(m.arm_bus.read(at + 0x54, 4, v));
            return (v & 1) != 0;
        };
        CHECK(m.arm_bus.write(armmap::pervasive + 0x1090 + 4 * port, 4, 0));
        CHECK(m.arm_bus.write(at + 0x50, 4, 1) && m.arm_bus.write(at + 0x54, 4, 0x1000));
        CHECK(!connected());
        stick.there = true;
        stick.on_change();
        m.scheduler.advance(1'000'000'000);
        CHECK(connected());
    }
    {  // More than one share the port through a hub, which is there whether they are or not.
        VitaMachine m(small());
        m.attach_controller();
        for (unsigned i = 0; i < 3; i++)
            m.plug_usb(0, std::make_unique<Stick>());
        CHECK(throws<std::logic_error>([&] { m.plug_usb(0, std::make_unique<Stick>()); }));
        const Addr at = armmap::usb_host[0];
        CHECK(m.arm_bus.write(armmap::pervasive + 0x1090, 4, 0));
        CHECK(m.arm_bus.write(at + 0x50, 4, 1) && m.arm_bus.write(at + 0x54, 4, 0x1000));
        std::uint32_t v = 0;
        CHECK(m.arm_bus.read(at + 0x54, 4, v) && v & 1 && m.usb_hub(0) != nullptr && m.usb_hub(1) == nullptr);
    }
    VitaMachine m(small());
    struct Idle : UsbDriver {
        void attached(UsbLink& /*link*/, const UsbDescriptors& /*device*/, Port /*port*/) override {}
        void detached() override {}
        Step step() override { return Step::Idle; }
        std::size_t moved() const override { return 0; }
    };
    m.attach_usb(std::make_unique<Idle>(), [](const std::string&) {});
    m.set_usb_cable(true);
    CHECK(throws<std::logic_error>([&] { m.plug_usb(2, std::make_unique<Stick>()); }));
    m.set_usb_cable(false);
    m.plug_usb(2, std::make_unique<Stick>());
    CHECK(throws<std::logic_error>([&] { m.set_usb_cable(true); }));
}

TEST(vita_machine_vip) {
    constexpr Addr kImage = armmap::dram + 0x80000;
    constexpr Addr kTwo = armmap::pervasive + 0x10000;
    constexpr Addr kMail = armmap::pervasive + 0x6000;
    constexpr Addr kLock = armmap::pervasive + 0x8000;
    const auto timed = [&](std::uint32_t level, bool media_times = false) {
        VitaMachine m(small());
        if (media_times)
            m.time_media();
        std::uint32_t v = 0;
        const auto put = [&](Addr at, std::uint32_t value) { CHECK(m.arm_bus.write(at, 4, value)); };
        const auto get = [&](Addr at) {
            CHECK(m.arm_bus.read(at, 4, v));
            return v;
        };
        Asm a(0x0080'0000);
        a.ldc(r1, c_id);
        a.srli(r1, 16);
        a.li(r2, 0xE310'8000 + 0x2004);
        a.lw(r3, r2);  // lock 2, which the ARM has
        a.li(r4, armmap::dram + 0x104);
        a.mov(r5, r1);
        a.slli(r5, 3);
        a.add3(r4, r4, r5);
        a.sw(r3, r4);
        a.li(r6, 10000);
        a.label("wait");
        a.addi(r6, -1);
        a.nop();
        a.nop();
        a.bnei(r6, 0, "wait");
        a.li(r2, 0xE310'6054);
        a.mov(r5, r1);
        a.slli(r5, 2);
        a.sub(r2, r5);
        a.movi8(r3, 12);
        a.sw(r3, r2);
        a.halt();
        const Bytes code = a.bytes();
        Bytes turned((code.size() + 7) & ~std::size_t{7});
        for (std::size_t i = 0; i < code.size(); i++)
            turned[i ^ 6] = code[i];
        CHECK(m.arm_bus.write_block(kImage, turned));
        arm::Prog p = arm::park_other_cores();
        p.op(arm::kWfi);
        load_arm(m, p);
        start_releasing_cmep(m);

        CHECK(get(kLock + 0x2000) == 0);
        CHECK(get(kLock + 0x2000) == 1);
        put(armmap::pervasive + 0x2034, 1);
        put(armmap::pervasive + 0x180, 0);
        put(kTwo + 0x100, kImage);
        for (const Addr o : {0x110, 0x114, 0x118, 0x11C, 0x120, 0x200, 0x204, 0x208, 0x20C, 0x210, 0xF60, 0xF64, 0xF68,
                             0xF6C, 0xF70}) {
            put(kTwo + o, 0x4000'0000);
            CHECK(get(kTwo + o) == 0x4000'0000);
        }
        for (Addr o = 0x248; o < 0x26C; o += 4)
            CHECK(get(kTwo + o) == 0);  // nothing was refused
        put(armmap::pervasive + 0x3030, level);
        put(armmap::pervasive + 0x1034, 1);
        put(armmap::pervasive + 0x1034, 0);
        CHECK(m.run(1'000'000) == VitaMachine::End::Asleep && !m.cmep.diag.stopped());
        const Picoseconds took = m.scheduler.now();
        CHECK(get(armmap::dram + 0x100) == 1 && get(armmap::dram + 0x108) == 1);
        // Which interrupt core 0 would take: 56 and 57 are for it, and it hides none.
        put(armmap::gic_distributor + 0x838, 0x0101);
        put(armmap::gic_distributor + 0x104, 3u << 24);
        put(armmap::gic_distributor, 1);
        put(armmap::gic_cpu + 4, 0xF0);
        put(armmap::gic_cpu, 1);
        const auto taken = [&] {
            const std::uint32_t id = get(armmap::gic_cpu + 0xC);
            put(armmap::gic_cpu + 0x10, id);
            return id;
        };
        CHECK(get(kMail + 0x50) == 12 && get(kMail + 0x54) == 12 && taken() == 56);
        put(armmap::pervasive + 0x1030, 1);  // Venezia's reset is not theirs
        CHECK(get(kMail + 0x54) == 12);
        put(kMail + 0xD0, 4);
        CHECK(get(kMail + 0x50) == 8 && taken() == 56);
        put(kMail + 0x50, ~0u);  // as the kernel does before it starts them
        CHECK(get(kMail + 0x50) == 0 && taken() == 57);
        put(armmap::pervasive + 0x1034, 1);
        CHECK(get(kMail + 0x54) == 0 && taken() == 1023);
        put(kLock + 0x2000, 0);
        CHECK(get(kLock + 0x2000) == 0);
        return took;
    };
    // 40,000 instructions of 28/16 clocks at 222 MHz and at 55: 315 and 1,273 microseconds.
    const Picoseconds fast = timed(6);
    const Picoseconds slow = timed(2);
    CHECK(fast > 312'000'000 && fast < 330'000'000);
    CHECK(slow > 1'260'000'000 && slow < 1'330'000'000);
    // With their time taken: 10,000 rounds of 5 clocks, the fifth for the jump.
    const Picoseconds taken = timed(6, true);
    CHECK(taken > 224'000'000 && taken < 240'000'000);

    // A level that is none, with the cores let go.
    VitaMachine m(small());
    CHECK(m.arm_bus.write(kTwo + 0x100, 4, kImage) && m.arm_bus.write(armmap::pervasive + 0x3030, 4, 7) &&
          m.arm_bus.write(armmap::pervasive + 0x1034, 4, 0));
    CHECK(m.cmep.diag.stopped());
}

std::uint32_t word_at(VitaMachine& m, Addr at);

// Venezia's instructions take 21/16 clocks of the frequency that the ARM chose, also when it chooses
// another one in between, and none of them pass without a frequency. The timer counts the clocks.
TEST(vita_machine_venezia_clock) {
    constexpr Addr kImage = armmap::dram + 0x80000;
    constexpr Addr kResult = armmap::dram + 0x100;
    constexpr std::uint64_t kInstructions = 40'000;
    constexpr std::uint64_t kClocks = kInstructions * 21 / 16;
    struct Took {
        Picoseconds time;
        std::uint32_t clocks;
    };
    const auto timed = [&](std::uint32_t level, std::uint32_t later, bool media_times = false) {
        VitaMachine m(small());
        if (media_times)
            m.time_media();
        const auto put = [&](Addr at, std::uint32_t value) { CHECK(m.arm_bus.write(at, 4, value)); };
        Asm a(0x0080'0000);
        a.ldc(r1, c_id);
        a.srli(r1, 16);
        a.and3(r1, r1, 7);
        a.bnei(r1, 0, "rest");
        a.li(r2, 0x004F'D080);
        a.li(r4, kResult);
        a.lw(r3, r2);
        a.sw(r3, r4);
        a.li(r6, kInstructions / 4);
        a.label("wait");
        a.addi(r6, -1);
        a.nop();
        a.nop();
        a.bnei(r6, 0, "wait");
        a.lw(r3, r2);
        a.addi(r4, 4);
        a.sw(r3, r4);
        a.label("rest");
        a.sleep();
        a.bra("rest");
        CHECK(m.arm_bus.write_block(kImage, a.bytes()));
        arm::Prog p = arm::park_other_cores();
        p.op(arm::kWfi);
        load_arm(m, p);
        start_releasing_cmep(m);
        put(armmap::pervasive + 0x10380, kImage);
        put(armmap::pervasive + 0x3020, level);
        put(armmap::pervasive + 0x1030, 1);
        put(armmap::pervasive + 0x1030, 0);
        if (later != level) {  // half way
            if (level) {
                CHECK(m.run(kInstructions / 2) == VitaMachine::End::Budget);
            } else {
                CHECK(m.run(1'000'000) == VitaMachine::End::Asleep && m.scheduler.now() < 10'000'000);
            }
            put(armmap::pervasive + 0x3020, later);
        }
        CHECK(m.run(1'000'000) == VitaMachine::End::Asleep && !m.cmep.diag.stopped());
        return Took{m.scheduler.now(), word_at(m, kResult + 4) - word_at(m, kResult)};
    };
    const auto alike = [](std::uint64_t got, std::uint64_t wanted) {
        return got > wanted * 99 / 100 && got < wanted * 102 / 100;
    };
    const auto time = [](std::uint64_t clocks, std::uint64_t mhz) { return clocks * 1'000'000 / mhz; };
    for (const auto& [level, mhz] : {std::pair{1u, 41}, {5u, 166}, {7u, 333}}) {
        const Took t = timed(level, level);
        CHECK(alike(t.time, time(kClocks, mhz)) && alike(t.clocks, kClocks));
    }
    const Took down = timed(5, 1);
    const Took up = timed(1, 5);
    const Took late = timed(0, 5);
    CHECK(alike(down.time, time(kClocks / 2, 166) + time(kClocks / 2, 41)) && alike(down.clocks, kClocks));
    CHECK(alike(up.time, down.time) && alike(up.clocks, kClocks));
    CHECK(alike(late.time, time(kClocks, 166)) && alike(late.clocks, kClocks));
    const Took taken = timed(5, 5, true);  // a fifth clock for each jump
    CHECK(alike(taken.time, time(kInstructions / 4 * 5, 166)) && alike(taken.clocks, kInstructions / 4 * 5));
}

// ---- the eMMC from the ARM

// One command to the SD controller at r0, as a loader gives it; the status it leaves is
// taken into r2 (normal) and r3 (error) and cleared. r1 is used.
constexpr std::uint32_t strh_r0(unsigned rt, std::uint32_t o) {
    return 0xE1C000B0u | rt << 12 | (o >> 4) << 8 | (o & 15);
}
constexpr std::uint32_t ldrh_r0(unsigned rt, std::uint32_t o) {
    return 0xE1D000B0u | rt << 12 | (o >> 4) << 8 | (o & 15);
}
void sd_command(arm::Prog& p, unsigned index, std::uint32_t argument, std::uint16_t mode, unsigned flags) {
    p.li(1, argument);
    p.op(arm::str(1, 0, 0x08));
    p.li(1, mode);
    p.op(strh_r0(1, 0x0C));
    p.li(1, index << 8 | flags);
    p.op(strh_r0(1, 0x0E));
    if (flags & 0x20) {  // data: until they are there, or an error
        p.li(1, 0x8002);
        p.op(ldrh_r0(2, 0x30));
        p.op(0xE1120001u);  // tst r2, r1
        p.op(0x0AFFFFFCu);  // beq to the ldrh
    }
    p.op(ldrh_r0(2, 0x30));
    p.op(ldrh_r0(3, 0x32));
    p.op(strh_r0(2, 0x30));
    p.op(strh_r0(3, 0x32));
}

// Core 0 brings the card up and has sector 5 put at `target` by ADMA2, in two pieces.
void emit_read_of_sector_5(arm::Prog& p, Addr target) {
    constexpr Addr kTable = armmap::dram + 0x2000;
    p.li(4, kTable);
    for (unsigned i = 0; i < 2; i++) {
        p.li(5, 0x100u << 16 | (i == 0 ? 0x21u : 0x23u));  // 0x100 bytes; the second is the last
        p.op(arm::str(5, 4, 8 * i));
        p.li(5, target + 0x100 * i);
        p.op(arm::str(5, 4, 8 * i + 4));
    }
    p.li(0, armmap::sdif0);
    p.li(1, 0xFFFF);
    p.op(strh_r0(1, 0x34));  // every status shows
    p.op(strh_r0(1, 0x36));
    p.op(arm::mov_imm(1, 7));
    p.op(strh_r0(1, 0x2C));  // the card's clock
    sd_command(p, 0, 0, 0, 0x00);
    sd_command(p, 1, 0x40000080, 0, 0x02);
    sd_command(p, 2, 0, 0, 0x09);
    sd_command(p, 3, 0x10000, 0, 0x1A);
    sd_command(p, 9, 0x10000, 0, 0x09);
    sd_command(p, 7, 0x10000, 0, 0x1A);
    p.op(arm::mov_imm(1, 0x10));
    p.op(0xE5C01028u);  // strb r1, [r0, #0x28]: 32-bit ADMA2
    p.li(1, 0x200);
    p.op(strh_r0(1, 0x04));  // blocks of 512 bytes
    p.op(arm::mov_imm(1, 1));
    p.op(strh_r0(1, 0x06));  // one
    p.li(1, kTable);
    p.op(arm::str(1, 0, 0x58));
    sd_command(p, 17, 5, 0x13, 0x3A);
    p.op(arm::kWfi);
}

TEST(vita_machine_arm_reads_emmc) {
    MemoryBlockDevice dev(16);
    Bytes sector(512);
    for (std::size_t i = 0; i < sector.size(); i++)
        sector[i] = static_cast<std::uint8_t>(i * 5 + (i >> 8) + 1);
    dev.write(5, 1, sector);
    const auto run = [&](VitaMachine& m, Addr target) {
        arm::Prog p = arm::park_other_cores();
        emit_read_of_sector_5(p, target);
        load_arm(m, p);
        start_releasing_cmep(m);
        return m.run(3'000'000);
    };
    {
        VitaMachine m(small());
        m.cmep.attach_emmc(dev);
        CHECK(m.scheduler.now() == 0);
        CHECK(run(m, armmap::dram + 0x3000) == VitaMachine::End::Asleep && !m.cmep.diag.stopped());
        CHECK(m.core(0).reg(2) == 0x0003 && m.core(0).reg(3) == 0);  // command and transfer complete
        CHECK(m.cmep.sdif().commands_run() == 7);
        CHECK(m.scheduler.now() > 250'000'000 && m.scheduler.now() < 400'000'000);  // the card's time
        Bytes seen(512);
        CHECK(m.arm_bus.read_block(armmap::dram + 0x3000, seen) && seen == sector);
        CHECK(mem(m.cmep, cmepmap::dram + 0x3000, 512) == sector);
    }
    {
        // Nothing in the socket: every command times out, and the loader is told so.
        VitaMachine m(small());
        CHECK(run(m, armmap::dram + 0x3000) == VitaMachine::End::Asleep && !m.cmep.diag.stopped());
        CHECK(m.core(0).reg(2) == 0x8000 && m.core(0).reg(3) == 0x0001);
        CHECK(word_at(m, armmap::dram + 0x3000) == 0);
    }
    // The controller writes where the Cmep can: not to memory that only the ARM has. The
    // run stops, and nothing has been written.
    for (Addr target : {armmap::dram2, armmap::compat_ram}) {
        VitaMachine m(small());
        m.cmep.attach_emmc(dev);
        CHECK(run(m, target) == VitaMachine::End::Stopped && m.cmep.diag.report().kind == "sdif");
        CHECK(word_at(m, target) == 0 && word_at(m, target + 0x100) == 0);
    }
    // The other two controllers have nothing in them.
    VitaMachine m(small());
    m.cmep.attach_emmc(dev);
    std::uint32_t v = 0;
    static_assert(armmap::sdif0 == 0xE0B00000 && armmap::sdif1 == 0xE0C00000 && armmap::sdif2 == 0xE0C10000);
    CHECK(m.arm_bus.read(armmap::sdif0 + 0x24, 4, v) && v != 0x00020000);
    for (Addr base : {armmap::sdif1, armmap::sdif2}) {
        CHECK(m.arm_bus.read(base + 0x24, 4, v) && v == 0x00020000);
        CHECK(m.arm_bus.write(base + 0x36, 2, 0xFFFF) && m.arm_bus.write(base + 0x0E, 2, 0) &&
              m.arm_bus.read(base + 0x30, 2, v) && v == 0x8000);
        CHECK(!m.arm_bus.read(base + 0x44, 4, v) && !m.cmep.bus.read(base + 0x24, 4, v));
    }
}

// A block whose reset line is pulled forgets what it was told, and its neighbours do not.
TEST(vita_machine_resets_blocks) {
    VitaMachine m(small());
    std::uint32_t v = 0;
    struct Block {
        Addr word, at;
        std::uint32_t value;
    };
    // The GPU's interrupts; GPIO 0's direction; the settings of I2C 0 and 1, I2S 7, UART 1, a DMA controller's channel,
    // a storage controller's block.
    static constexpr Block kBlocks[] = {{0x1010, armmap::gpu + 0x130, 0x4000},
                                        {0x1100, armmap::gpio0, 0x80},
                                        {0x10DC, 0xE0490010, 0x123},
                                        {0x10C0, 0xE0420010, 0x45},
                                        {0x10CC, 0xE0450010, 0x67},
                                        {0x1124, armmap::uart0 + 0x10010, 0x1},
                                        {0x1050, 0xE3000000, 0x1000},
                                        {0x1054, 0xE3010000, 0x2000}};
    for (const Block& b : kBlocks)
        CHECK(m.arm_bus.write(b.at, 4, b.value) && m.arm_bus.read(b.at, 4, v) && v == b.value);
    CHECK(m.arm_bus.write(armmap::sdif1 + 0x04, 2, 0x200) && m.arm_bus.read(armmap::sdif1 + 0x04, 2, v) && v == 0x200);
    for (std::size_t n = 0; n < std::size(kBlocks); n++) {
        CHECK(m.arm_bus.write(armmap::pervasive + kBlocks[n].word, 4, 1));
        for (std::size_t other = 0; other < std::size(kBlocks); other++)
            CHECK(m.arm_bus.read(kBlocks[other].at, 4, v) && v == (other <= n ? 0 : kBlocks[other].value));
    }
    CHECK(m.arm_bus.read(armmap::sdif1 + 0x04, 2, v) && v == 0x200);
    CHECK(m.arm_bus.write(armmap::pervasive + 0x10A4, 4, 1) && m.arm_bus.read(armmap::sdif1 + 0x04, 2, v) && v == 0);
}

// A shop console's memory: half as much, no second bank and no controller for it, and the chip says so.
TEST(vita_machine_retail_memory) {
    MachineOptions options;
    options.have_retail_memory();
    VitaMachine m(options);
    std::uint32_t v = 0;
    CHECK(m.arm_bus.write(0x5FFFFFFC, 4, 0x5FFF1234) && m.cmep.bus.read(0x5FFFFFFC, 4, v) && v == 0x5FFF1234);
    CHECK(!m.arm_bus.read(0x60000000, 4, v) && !m.cmep.bus.read(0x60000000, 4, v));
    CHECK(!m.arm_bus.read(armmap::dram2, 4, v) && !m.arm_bus.read(armmap::ddrc1, 4, v));
    // Bit 31: no development kit, so the loader counts two channels of the same part (docs/hardware/ddrc.md).
    CHECK(m.arm_bus.read(armmap::pervasive, 4, v) && v == 0x80000042);
    CHECK(m.arm_bus.write(armmap::ddrc0 + 0x8120, 4, 8) && m.arm_bus.read(armmap::ddrc0 + 0x8120, 4, v));
    CHECK(options.dram_bytes == std::size_t{2} * (0x800000u << ((v >> 10) & 0xF)));
    CHECK(m.memory().size() + 1 == VitaMachine(MachineOptions{}).memory().size());
}

// All of a development kit's memory: one gigabyte, the same for the Cmep, its DMA and
// the ARM, and nothing after it that is not the ARM's second bank.
TEST(vita_machine_whole_dram) {
    VitaMachine m(MachineOptions{});
    Bus& cmep = m.cmep.bus;
    std::uint32_t v = 1;
    CHECK(cmep.write(0x7FFFFFFC, 4, 0x7FFF1234) && m.arm_bus.read(0x7FFFFFFC, 4, v) && v == 0x7FFF1234);
    CHECK(m.arm_bus.write(0x60000000, 4, 0x60001234) && cmep.read(0x60000000, 4, v) && v == 0x60001234);
    CHECK(m.arm_bus.read(0x40000000, 4, v) && v == 0);  // the upper half is not the lower again
    CHECK(!cmep.read(0x80000000, 4, v) && !cmep.write(0x80000000, 4, 1) && !cmep.read(0x7FFFFFFE, 4, v));
    CHECK(m.arm_bus.read(armmap::dram2, 4, v) && v == 0);
    CHECK(!m.arm_bus.read(armmap::dram2 + static_cast<Addr>(MachineOptions{}.dram2_bytes), 4, v));

    // Bigmac copies from the lower half to the upper.
    Bytes data(0x100);
    for (std::size_t i = 0; i < data.size(); i++)
        data[i] = static_cast<std::uint8_t>(i * 7 + 1);
    CHECK(cmep.write_block(0x40001000, data));
    for (const auto& [offset, value] : std::vector<std::pair<Addr, std::uint32_t>>{
             {0x00, 0x40001000}, {0x04, 0x60001000}, {0x08, 0x100}, {0x0C, 0x2080}, {0x10, 0}, {0x14, 0}, {0x1C, 1}})
        CHECK(cmep.write(cmepmap::bigmac + offset, 4, value));
    CHECK(cmep.read(cmepmap::bigmac + 0x24, 4, v) && v == 0);
    CHECK(mem(m.cmep, 0x60001000, 0x100) == data);

    // And an ARM core stores where the kernel's page table for the upper half goes.
    arm::Prog p = arm::park_other_cores();
    p.li(4, 0x77F00000);
    p.li(5, 0x5AFE77F0);
    p.op(arm::str(5, 4, 0));
    p.op(arm::ldr(6, 4, 0));
    p.op(arm::kWfi);
    load_arm(m, p);
    start_releasing_cmep(m);
    CHECK(m.run(10000) == VitaMachine::End::Asleep && !m.cmep.diag.stopped());
    CHECK(m.core(0).reg(6) == 0x5AFE77F0 && cmep.read(0x77F00000, 4, v) && v == 0x5AFE77F0);
}

// Review Focus 3: nothing of the ARM runs before the reset register lets it go.
TEST(vita_machine_arm_held_until_release) {
    arm::Prog p = arm::park_other_cores();
    p.op(arm::kMrsR1Cpsr);        // kPark: r1 = cpsr
    p.op(arm::kMovR2Pc);          // r2 = kPark + 0xC
    p.op(arm::add_imm(3, 3, 1));  // r3 counts the times the core came through here
    p.op(arm::kWfi);
    {
        // Code at 0 and a Cmep that never writes the register.
        VitaMachine m(small());
        load_arm(m, p);
        Asm a(cmepmap::sram);
        a.label("spin");
        a.addi(r1, 1);
        a.bra("spin");
        start(m.cmep, a);
        CHECK(m.run(5000) == VitaMachine::End::Budget);
        CHECK(!m.arm_released() && m.core(0).instructions() == 0 && m.cmep.cpu.instructions() == 5000);
        // 0 written over 0 is not a release: the cores were never held by the register.
        CHECK(m.cmep.bus.write(cmepmap::pervasive + 0x1000, 4, 0));
        CHECK(m.run(5000) == VitaMachine::End::Budget && !m.arm_released() && m.core(0).instructions() == 0);
        // A value that is neither word is something nobody modelled.
        CHECK(m.cmep.bus.write(cmepmap::pervasive + 0x1000, 4, 0x00010000));
        CHECK(m.run(5000) == VitaMachine::End::Stopped && m.cmep.diag.report().kind == "unknown reset setting");
        CHECK(lower(m.cmep.diag.report().detail).find("0x00010000") != std::string::npos);
        CHECK(m.cmep.diag.report().detail.find("core 0:") == std::string::npos);  // the host wrote it
    }
    VitaMachine m(small());
    load_arm(m, p);
    start_releasing_cmep(m);
    // Up to the hold word: still nothing.
    CHECK(m.run(5) == VitaMachine::End::Budget && !m.arm_released() && m.core(0).instructions() == 0);
    CHECK(m.cmep.pervasive().peek(0x1000) == 0x0001000F);
    CHECK(m.run(1000) == VitaMachine::End::Asleep && m.arm_released());
    CHECK(m.cmep.cpu.instructions() == kReleaseInstructions + 1);
    // From pc 0, in secure SVC with interrupts masked.
    const std::uint64_t once = arm::kParkInstructions + 4;
    CHECK(m.core(0).instructions() == once && m.core(0).reg(2) == arm::kPark + 0xC && m.core(0).reg(3) == 1);
    CHECK((m.core(0).reg(1) & 0x1F) == 0x13 && (m.core(0).reg(1) & 0xC0) == 0xC0 && m.core(0).secure());
    for (unsigned n = 1; n < 4; n++)
        CHECK(m.core(n).instructions() == 3 && m.core(n).halted());
    CHECK(m.cmep.events().size() == 2 && m.cmep.events()[0].kind == "arm reset" && m.cmep.events()[0].source == "cmep");
    CHECK(m.cmep.events()[1].text == "0x00000000" && m.cmep.events()[1].instruction == kReleaseInstructions - 1);
    // The hold word puts core 0 back in reset; the next release starts it at 0 again.
    CHECK(m.cmep.bus.write(cmepmap::pervasive + 0x1000, 4, 0x0001000F));
    CHECK(m.run(1000) == VitaMachine::End::Asleep && !m.arm_released() && m.core(0).instructions() == once);
    CHECK(m.core(0).pc() == 0 && m.core(0).reg(3) == 0 && !m.core(0).halted());  // as reset leaves it
    m.core(0).set_irq(0, true);                                                  // a line does not wake a core in reset
    CHECK(m.run(1000) == VitaMachine::End::Asleep && m.core(0).instructions() == once);
    m.core(0).set_irq(0, false);
    CHECK(m.cmep.bus.write(cmepmap::pervasive + 0x1000, 4, 0));
    CHECK(m.run(1000) == VitaMachine::End::Asleep && m.arm_released());
    CHECK(m.core(0).instructions() == 2 * once && m.core(0).reg(3) == 1 && m.core(0).reg(2) == arm::kPark + 0xC);
    for (unsigned n = 1; n < 4; n++)
        CHECK(m.core(n).instructions() == 6);
    CHECK(!m.cmep.diag.stopped());
}

const MachineEvent* find_progress(const VitaMachine& m, const std::string& code) {
    for (const MachineEvent& e : m.cmep.events()) {
        if (e.kind == "progress" && e.text == code)
            return &e;
    }
    return nullptr;
}

TEST(vita_machine_progress_from_arm) {
    for (std::uint64_t slice : {256u, 1u, 4096u}) {
        MachineOptions o = small();
        o.arm_slice = slice;
        VitaMachine m(o);
        arm::Prog p = arm::park_other_cores();
        p.li(0, armmap::gpio0);
        p.li(1, 0x00810000);
        p.op(arm::str(1, 0, 8));  // code 0x81
        p.li(2, 3000);
        const std::uint32_t loop = p.here();
        p.op(arm::subs_imm(2, 2, 1));
        p.bne(loop);
        p.li(1, 0x00830000);
        p.op(arm::str(1, 0, 8));  // code 0x83, after kPark, 4 + 1 + 2 + 6000 + 2 instructions
        p.spin();
        load_arm(m, p);
        start_releasing_cmep(m);
        std::vector<std::string> seen;
        m.cmep.on_event = [&](const MachineEvent& e) { seen.push_back(e.source + " " + e.kind + " " + e.text); };
        CHECK(m.run(100, 0x99) == VitaMachine::End::Budget);  // a code nobody shows
        CHECK(m.run(1'000'000, 0x83) == VitaMachine::End::Reached);
        CHECK(seen == std::vector<std::string>({"cmep arm reset 0x0001000f", "cmep arm reset 0x00000000",
                                                "arm0 progress 0x81", "arm0 progress 0x83"}));
        const MachineEvent* first = find_progress(m, "0x81");
        const MachineEvent* second = find_progress(m, "0x83");
        CHECK(first && second && first->source == "arm0" && second->source == "arm0");
        // The count is the core's own, at the instruction that wrote: whatever the slice.
        CHECK(first->instruction == 8 && second->instruction == 6013);
        CHECK(second->time - first->time == 6005 * o.arm_ps_per_instruction);
        // Within one slice of the write (a slice may run four instructions over).
        CHECK(m.core(0).instructions() > 6013 && m.core(0).instructions() <= 6013 + slice + 4);
        // Asked again, it waits for the code to be shown again.
        CHECK(m.run(2000, 0x83) == VitaMachine::End::Budget);
        CHECK(!m.cmep.diag.stopped());
    }
}

struct TwoPrograms {
    std::vector<std::uint32_t> cmep, arm;              // registers at the end
    std::vector<std::string> cmep_events, arm_events;  // kind, text, that processor's count
    std::uint64_t cmep_instructions = 0, arm_instructions = 0;
    std::string digest;
    bool operator==(const TwoPrograms&) const = default;
};

// Both processors compute and show codes, then sleep.
TwoPrograms run_two_programs(std::uint64_t arm_slice, std::uint64_t cmep_slice) {
    MachineOptions o = small();
    o.arm_slice = arm_slice;
    o.cmep_slice = cmep_slice;
    VitaMachine m(o);
    arm::Prog p = arm::park_other_cores();
    p.li(0, armmap::gpio0);
    p.li(2, 20000);
    const std::uint32_t first = p.here();
    p.op(arm::add_imm(3, 3, 3));  // r3 += 3
    p.op(arm::subs_imm(2, 2, 1));
    p.bne(first);
    p.li(1, 0x00810000);
    p.op(arm::str(1, 0, 8));  // 0x81
    p.li(2, 7000);
    const std::uint32_t second = p.here();
    p.op(arm::add_imm(4, 4, 5));  // r4 += 5
    p.op(arm::subs_imm(2, 2, 1));
    p.bne(second);
    p.li(1, 0x00830000);
    p.op(arm::str(1, 0, 8));  // 0x83
    p.op(arm::kWfi);
    load_arm(m, p);
    Asm a(cmepmap::sram);
    emit_release(a);
    a.li(r5, cmepmap::gpio0);
    a.movu16(r3, 900);
    a.label("one");
    a.addi(r4, 3);
    a.addi(r3, -1);
    a.bnez(r3, "one");
    a.li(r6, 0x00410000);
    a.sw16(r6, 8, r5);  // 0x41
    a.movu16(r3, 1500);
    a.label("two");
    a.addi(r7, 5);
    a.addi(r3, -1);
    a.bnez(r3, "two");
    a.li(r6, 0x00430000);
    a.sw16(r6, 8, r5);  // 0x43
    a.sleep();
    start(m.cmep, a);
    CHECK(m.run(10'000'000) == VitaMachine::End::Asleep && !m.cmep.diag.stopped());
    TwoPrograms out;
    out.cmep.assign(std::begin(m.cmep.cpu.gpr), std::end(m.cmep.cpu.gpr));
    for (unsigned n = 0; n < 13; n++)
        out.arm.push_back(m.core(0).reg(n));
    for (const MachineEvent& e : m.cmep.events()) {
        (e.source == "cmep" ? out.cmep_events : out.arm_events)
            .push_back(e.kind + " " + e.text + " " + std::to_string(e.instruction));
    }
    out.cmep_instructions = m.cmep.cpu.instructions();
    out.arm_instructions = m.core(0).instructions();
    out.digest = m.digest();
    return out;
}

TEST(vita_machine_interleave_repeatable) {
    const TwoPrograms a = run_two_programs(256, 1000);
    const TwoPrograms b = run_two_programs(256, 1000);
    CHECK(a == b && a.digest == b.digest);
    CHECK(a.cmep[4] == 2700 && a.cmep[7] == 7500 && a.arm[3] == 60000 && a.arm[4] == 35000);
    CHECK(a.cmep_events.size() == 4 && a.arm_events.size() == 2);
    // One line for each code: who showed it, the code, its own count, the clock.
    CHECK(std::count(a.digest.begin(), a.digest.end(), '\n') == 4);
    for (const char* line : {"cmep 0x41 ", "cmep 0x43 ", "arm0 0x81 60010 ", "arm0 0x83 81015 "})
        CHECK(a.digest.find(line) != std::string::npos);
    // A different slice is a different interleaving, and neither program can tell.
    const std::vector<std::pair<std::uint64_t, std::uint64_t>> slices = {
        {1, 1000}, {16, 1000}, {4096, 1000}, {256, 1}, {1, 1}};
    for (const auto& [arm_slice, cmep_slice] : slices) {
        TwoPrograms c = run_two_programs(arm_slice, cmep_slice);
        CHECK(c == run_two_programs(arm_slice, cmep_slice));
        c.digest = a.digest;  // the clock at each code may differ with the slice; nothing else may
        CHECK(c == a);
    }
}

// What a core sees of a Cmep that is awake does not depend on arm_slice: it polls a
// word the Cmep sets now and then, and shows a code each time.
TEST(vita_machine_slice_with_cmep_awake) {
    std::string first;
    for (const std::uint64_t slice : {1u, 16u, 256u, 4096u}) {
        MachineOptions o = small();
        o.arm_slice = slice;
        VitaMachine m(o);
        arm::Prog p = arm::park_other_cores();
        p.li(0, armmap::gpio0);
        p.li(1, 0x40001000);
        p.op(arm::mov_imm(2, 1));
        const std::uint32_t look = p.here();
        p.op(arm::ldr(3, 1, 0));
        p.op(0xE1530002u);  // cmp r3, r2
        p.bne(look);
        p.op(0xE1A04802u);  // mov r4, r2, lsl #16
        p.op(arm::str(4, 0, 8));
        p.op(arm::add_imm(2, 2, 1));
        p.op(arm::cmp_imm(2, 5));
        p.bne(look);
        p.op(arm::kWfi);
        load_arm(m, p);
        Asm a(cmepmap::sram);
        emit_release(a);
        a.li(r5, 0x40001000);
        a.movi8(r4, 1);
        a.label("round");
        a.movu16(r3, 1700);
        a.label("wait");
        a.addi(r3, -1);
        a.bnez(r3, "wait");
        a.sw(r4, r5);
        a.addi(r4, 1);
        a.li(r6, 5);
        a.bne(r4, r6, "round");
        a.movu16(r3, 5000);  // still awake while the last one is seen
        a.label("on");
        a.addi(r3, -1);
        a.bnez(r3, "on");
        a.sleep();
        start(m.cmep, a);
        CHECK(m.run(10'000'000) == VitaMachine::End::Asleep && !m.cmep.diag.stopped());
        std::string seen = m.digest();
        CHECK(std::count(seen.begin(), seen.end(), '\n') == 4);
        seen += std::to_string(m.core(0).instructions());
        if (first.empty())
            first = seen;
        CHECK(seen == first);
    }
}

TEST(vita_machine_clock) {
    for (std::uint64_t ps : {1000u, 2500u}) {
        MachineOptions o = small();
        o.arm_ps_per_instruction = ps;
        VitaMachine m(o);
        arm::Prog p = arm::park_other_cores();
        p.li(0, 500'000);
        const std::uint32_t loop = p.here();
        p.op(arm::subs_imm(0, 0, 1));
        p.bne(loop);  // 1,000,000 instructions
        p.op(arm::kWfi);
        load_arm(m, p);
        start_releasing_cmep(m);
        CHECK(m.scheduler.now() == 0);
        // The Cmep's eight instructions at 56 MHz, the last of them its sleep.
        CHECK(m.run(kReleaseInstructions + 1) == VitaMachine::End::Budget && m.arm_released());
        const Picoseconds start = m.scheduler.now();
        CHECK(start == 8 * 1'000'000'000'000ull / 56'000'000 && m.core(0).instructions() == 0);
        // Part of the way: the clock is where the ARM is, to within a slice.
        CHECK(m.run(400'000) == VitaMachine::End::Budget);
        CHECK(m.scheduler.now() - start == m.core(0).instructions() * ps);
        CHECK(m.core(0).instructions() >= 400'000 - 9 && m.core(0).instructions() <= 400'000 - 9 + 4);  // 9: the others
        CHECK(m.run(5'000'000) == VitaMachine::End::Asleep);
        CHECK(m.core(0).instructions() == 1'000'007 && m.cmep.cpu.instructions() == 8);
        CHECK(m.scheduler.now() - start == 1'000'007 * ps);
        // Asleep, the clock stands.
        CHECK(m.run(1000) == VitaMachine::End::Asleep && m.scheduler.now() - start == 1'000'007 * ps);
    }
    // A faster Cmep clock is less time for each of its instructions.
    VitaMachine m(small());
    Asm a(cmepmap::sram);
    a.li(r1, cmepmap::pervasive + 0x3040);
    a.li(r2, 0x10006);
    a.sw(r2, r1);  // 111 MHz from here
    a.label("spin");
    a.addi(r3, 1);
    a.bra("spin");
    start(m.cmep, a);
    CHECK(m.run(5) == VitaMachine::End::Budget && m.cmep.cpu.clock_hz() == 111'000'000);
    const Picoseconds before = m.scheduler.now();
    CHECK(m.run(111'000) == VitaMachine::End::Budget && m.scheduler.now() - before == 1'000'000'000);
    CHECK(throws<std::invalid_argument>([] {
        MachineOptions o = small();
        o.arm_slice = 0;
        VitaMachine bad(o);
    }));
}

// Review Focus 1: an offset nobody modelled stops the ARM as it stops the Cmep.
TEST(vita_machine_unmodelled_register_stops) {
    VitaMachine m(small());
    arm::Prog p = arm::park_other_cores();
    p.li(0, armmap::pervasive + 0x310);
    p.op(arm::ldr(1, 0, 0));  // kPark + 8
    p.op(arm::kWfi);
    load_arm(m, p);
    start_releasing_cmep(m);
    CHECK(m.run(10000) == VitaMachine::End::Stopped);
    const StopReport& r = m.cmep.diag.report();
    CHECK(r.kind == "bus fault" && r.pc == arm::kPark + 8);
    CHECK(r.detail.find("core 0") != std::string::npos && lower(r.detail).find("e3100310") != std::string::npos);
    CHECK(m.core(0).pc() == arm::kPark + 8 && m.core(0).instructions() == 6);
    CHECK(m.run(10000) == VitaMachine::End::Stopped && m.core(0).instructions() == 6);
    // The Cmep's part of the map is not the ARM's: its status block, say.
    VitaMachine other(small());
    arm::Prog q = arm::park_other_cores();
    q.li(0, cmepmap::status_block);
    q.op(arm::str(1, 0, 0x10));  // kPark + 8
    load_arm(other, q);
    start_releasing_cmep(other);
    CHECK(other.run(10000) == VitaMachine::End::Stopped && other.cmep.diag.report().kind == "bus fault");
    CHECK(other.cmep.diag.report().pc == arm::kPark + 8 &&
          lower(other.cmep.diag.report().detail).find("e0020010") != std::string::npos);
}

// Review Focus 4: a wait that never ends is found on the processor that waits, and only
// when no other processor could still end it.
TEST(vita_machine_arm_stuck_wait) {
    static constexpr std::uint64_t window = 30000;
    // ARM: polls pervasive +0x30 for bit 0, then r5 = 9 and sleeps.
    const auto arm_poll = [] {
        arm::Prog p = arm::park_other_cores();
        p.li(0, armmap::pervasive + 0x30);
        p.op(arm::ldr(1, 0, 0));  // kPark + 8: the word
        p.op(arm::tst_imm(1, 1));
        p.beq(arm::kPark + 8);
        p.op(arm::mov_imm(5, 9));
        p.op(arm::kWfi);
        return p;
    };
    // ARM: reads three registers and writes one, for ever.
    const auto arm_busy = [] {
        arm::Prog p = arm::park_other_cores();
        p.li(0, armmap::gpio0);
        p.op(arm::ldr(1, 0, 0));  // kPark + 8
        p.op(arm::ldr(1, 0, 0x34));
        p.op(arm::ldr(1, 0, 0x10));
        p.op(arm::str(1, 0, 0x0C));
        p.b(arm::kPark + 8);
        return p;
    };
    // Cmep, after the release (r1 = pervasive): polls pervasive +0x44 for bit 0.
    const auto cmep_poll = [](Asm& a) {
        const std::uint32_t at = a.here();
        a.label("poll");
        a.lw16(r3, 0x44, r1);
        a.and3(r4, r3, 1);
        a.beqz(r4, "poll");
        a.sleep();
        return at;
    };
    // A wait that another processor at work excuses: not stopped for more than three
    // windows of the one that waits, stopped after Diagnostics::kPatience of them.
    const auto excused_for_a_while = [](VitaMachine& m, const std::function<std::uint64_t()>& waited,
                                        const std::string& waits, const std::string& busy) {
        while (waited() < 3 * window + 1000) {
            if (m.run(1000) != VitaMachine::End::Budget)
                throw TestFailure(waits + " after " + std::to_string(waited()) + ": " + m.cmep.diag.report().detail);
        }
        CHECK(m.run(3'000'000) == VitaMachine::End::Stopped);
        const StopReport& r = m.cmep.diag.report();
        CHECK(r.kind == "stuck wait" && r.detail.find(waits + ": ") == 0);
        if (!r.detail.ends_with("; " + busy + " was busy all along"))
            throw TestFailure(waits + " after " + std::to_string(waited()) + ": " + r.detail);
        CHECK(waited() >= Diagnostics::kPatience * window && waited() < Diagnostics::kPatience * window + 3000);
    };
    {
        // The bit never sets and the Cmep is asleep for good: nobody is left to set it.
        VitaMachine m(small());
        m.cmep.diag.set_stuck_window(window);
        load_arm(m, arm_poll());
        start_releasing_cmep(m);
        CHECK(m.run(3'000'000) == VitaMachine::End::Stopped);
        const StopReport& r = m.cmep.diag.report();
        CHECK(r.kind == "stuck wait" && r.pc == arm::kPark + 8);
        CHECK(r.detail.find("core 0: ") == 0 && lower(r.detail).find("e3100030") != std::string::npos);
        CHECK(m.core(0).instructions() >= window && m.core(0).instructions() < window + 1000);
    }
    {
        // Each waits for something only the other could do: both are stuck, and the
        // first to have waited a whole window is the one reported.
        VitaMachine m(small());
        m.cmep.diag.set_stuck_window(window);
        load_arm(m, arm_poll());
        Asm a(cmepmap::sram);
        emit_release(a);
        cmep_poll(a);
        start(m.cmep, a);
        CHECK(m.run(3'000'000) == VitaMachine::End::Stopped);
        const StopReport& r = m.cmep.diag.report();
        CHECK(r.kind == "stuck wait" && r.pc == arm::kPark + 8 && r.detail.find("core 0: ") == 0);
        CHECK(m.core(0).instructions() >= window && m.core(0).instructions() < window + 1000);
    }
    {
        // The Cmep waits and the ARM sleeps: the Cmep's wait, reported as it always was.
        VitaMachine m(small());
        m.cmep.diag.set_stuck_window(window);
        arm::Prog p = arm::park_other_cores();
        p.op(arm::kWfi);
        load_arm(m, p);
        Asm a(cmepmap::sram);
        emit_release(a);
        const std::uint32_t poll = cmep_poll(a);
        start(m.cmep, a);
        CHECK(m.run(3'000'000) == VitaMachine::End::Stopped);
        const StopReport& r = m.cmep.diag.report();
        CHECK(r.kind == "stuck wait" && r.pc == poll);
        CHECK(r.detail.find("cmep: the program has only been reading e3100044") == 0);
        // Counted from when the ARM fell asleep, which is after the Cmep's second slice.
        CHECK(m.cmep.cpu.instructions() >= window && m.cmep.cpu.instructions() < window + 3000);
    }
    {
        // The ARM polls while the Cmep is busy with devices: the Cmep may yet set the bit,
        // so this is not a stuck wait for a good while, and the Cmep's reads and writes
        // are not taken for the ARM's.
        VitaMachine m(small());
        m.cmep.diag.set_stuck_window(window);
        load_arm(m, arm_poll());
        Asm a(cmepmap::sram);
        emit_release(a);
        a.li(r5, cmepmap::gpio0);
        a.label("busy");
        a.lw16(r3, 0x00, r5);
        a.lw16(r3, 0x34, r5);
        a.lw16(r3, 0x00, r1);
        a.sw16(r3, 0x0C, r5);
        a.addi(r6, 1);
        a.bra("busy");
        start(m.cmep, a);
        excused_for_a_while(m, [&] { return m.core(0).instructions(); }, "core 0", "cmep");
    }
    {
        // The Cmep looks at one register once and then computes, as it does after taking
        // a request: its last device access was a read, and it is busy all the same.
        VitaMachine m(small());
        m.cmep.diag.set_stuck_window(window);
        load_arm(m, arm_poll());
        Asm a(cmepmap::sram);
        emit_release(a);
        a.li(r5, cmepmap::gpio0);
        a.lw16(r3, 0x00, r5);
        a.label("compute");
        a.addi(r6, 1);
        a.bra("compute");
        start(m.cmep, a);
        excused_for_a_while(m, [&] { return m.core(0).instructions(); }, "core 0", "cmep");
    }
    {
        // The other way round: the Cmep polls while the ARM is busy.
        VitaMachine m(small());
        m.cmep.diag.set_stuck_window(window);
        load_arm(m, arm_busy());
        Asm a(cmepmap::sram);
        emit_release(a);
        cmep_poll(a);
        start(m.cmep, a);
        excused_for_a_while(m, [&] { return m.cmep.cpu.instructions(); }, "cmep", "core 0");
    }
    {
        // A wait the other processor ends.
        MachineOptions o = small();
        o.cmep_slice = 10;  // so that the ARM is let go before the Cmep is done
        VitaMachine m(o);
        m.cmep.diag.set_stuck_window(window);
        load_arm(m, arm_poll());
        Asm a(cmepmap::sram);
        emit_release(a);
        a.movu16(r3, 200);
        a.label("count");
        a.addi(r3, -1);
        a.bnez(r3, "count");
        a.movi8(r3, 1);
        a.sw16(r3, 0x30, r1);
        a.sleep();
        start(m.cmep, a);
        CHECK(m.run(3'000'000) == VitaMachine::End::Asleep && !m.cmep.diag.stopped());
        CHECK(m.core(0).reg(5) == 9 && m.core(0).instructions() > 1000);
    }
    {
        // A stop a device raises during an ARM slice says which core.
        VitaMachine m(small());
        arm::Prog p = arm::park_other_cores();
        p.li(0, armmap::pervasive + 0x1000);
        p.li(1, 0x00010000);
        p.op(arm::str(1, 0, 0));  // kPark + 0x10: a reset word nobody modelled
        p.op(arm::kWfi);
        load_arm(m, p);
        start_releasing_cmep(m);
        CHECK(m.run(10000) == VitaMachine::End::Stopped);
        const StopReport& r = m.cmep.diag.report();
        CHECK(r.kind == "unknown reset setting" && r.pc == arm::kPark + 0x10 && r.detail.find("core 0: ") == 0);
        CHECK(m.core(0).pc() == arm::kPark + 0x10 && m.core(0).instructions() == 8);
    }
}

TEST(vita_machine_all_asleep) {
    VitaMachine m(small());
    arm::Prog p = arm::park_other_cores();
    p.op(arm::kWfi);
    p.op(arm::mov_imm(5, 7));
    p.spin();
    load_arm(m, p);
    start_releasing_cmep(m);
    CHECK(m.run(1'000'000) == VitaMachine::End::Asleep && !m.cmep.diag.stopped());
    CHECK(m.core(0).halted() && m.cmep.cpu.sleeping() && m.core(0).instructions() == 5);
    CHECK(m.cmep.cpu.instructions() == kReleaseInstructions + 1);
    const Picoseconds slept = m.scheduler.now();
    CHECK(m.run(1'000'000) == VitaMachine::End::Asleep && m.core(0).instructions() == 5 && m.scheduler.now() == slept);
    // Something on the clock can still wake a core: then the machine is not asleep, and
    // the time to the event passes without an instruction.
    m.scheduler.schedule(5'000'000, [&] { m.core(0).set_irq(0, true); });
    CHECK(m.run(1000) == VitaMachine::End::Budget);
    CHECK(m.core(0).reg(5) == 7 && m.core(0).instructions() >= 1005 && m.scheduler.now() >= slept + 5'000'000);
    CHECK(m.cmep.cpu.instructions() == kReleaseInstructions + 1);
    // A Cmep that never sleeps keeps the machine awake.
    VitaMachine awake(small());
    load_arm(awake, p);
    Asm a(cmepmap::sram);
    emit_release(a);
    a.label("spin");
    a.addi(r3, 1);
    a.bra("spin");
    start(awake.cmep, a);
    CHECK(awake.run(20000) == VitaMachine::End::Budget && awake.core(0).halted());
    CHECK(awake.cmep.cpu.instructions() == 20000 - 14 && awake.core(0).instructions() == 5);
}

// ---- four cores

// What the memory a released core sees holds at `at`.
std::uint32_t word_at(VitaMachine& m, Addr at) {
    std::uint32_t v = 0;
    CHECK(m.arm_bus.read(at, 4, v));
    return v;
}
void put_word(VitaMachine& m, Addr at, std::uint32_t v) { CHECK(m.arm_bus.write(at, 4, v)); }

// r12 = the core's number, r11 = 0x40001000 + 4 * the number.
arm::Prog per_core_prologue() {
    arm::Prog p;
    p.op(arm::mrc15(12, 0, 0, 5));
    p.op(arm::ands_imm(12, 12, 3));
    p.li(11, 0x40001000);
    p.op(arm::add_lsl(11, 11, 12, 2));
    return p;
}
// Shows progress code `base` + the core's number. Uses r9 and r10.
void show_code_and_number(arm::Prog& p, unsigned base) {
    p.li(9, armmap::gpio0);
    p.op(arm::add_imm(10, 12, base));
    p.op(0xE1A0A80Au);  // mov r10, r10, lsl #16
    p.op(arm::str(10, 9, 8));
}
// `count` times two instructions that do nothing but take time. Uses r8.
void compute(arm::Prog& p, std::uint32_t count) {
    p.li(8, count);
    const std::uint32_t loop = p.here();
    p.op(arm::subs_imm(8, 8, 1));
    p.bne(loop);
}
// Waits until the word at [rn] is `value`, asleep in between. Uses r4.
void wait_for(arm::Prog& p, unsigned rn, std::uint32_t value) {
    const std::uint32_t look = p.here();
    p.op(arm::ldr(4, rn, 0));
    p.op(arm::cmp_imm(4, value));
    p.beq(p.here() + 12);
    p.op(arm::kWfe);
    p.b(look);
}
// Puts `value` in the word at [rn] and tells the others. Uses r4.
void tell(arm::Prog& p, unsigned rn, std::uint32_t value) {
    p.op(arm::mov_imm(4, value));
    p.op(arm::str(4, rn, 0));
    p.op(arm::kDsb);
    p.op(arm::kSev);
}

// ---- the ARM and the Cmep together

// The whole machine as the made-up second loader leaves it, with a program for the ARM
// in the scratch buffer. The kernel image is at kFakeImageAt.
struct WithKernel {
    MachineKeys keys = fake_machine_keys();
    Bytes body;
    Installed in;
    VitaMachine m;
    explicit WithKernel(const MachineOptions& options)
        : body(loader_with_kernel(fake_kernel(), keys)), in(&body), m(options) {
        const LoadedLoader sl = run_stage0(*in.dev, in.console, keys.loader);
        machine_stage0(m.cmep, Stage0Inputs{in.console, keys, sl, false});
        m.first_loader = [this](CmepMachine& c) { machine_stage0_reload(c, keys); };
        CHECK(m.run(1000) == VitaMachine::End::Asleep && m.cmep.mailbox().wrote_release());
    }
    void release(const arm::Prog& p) {
        load_arm(m, p);
        CHECK(m.cmep.bus.write(cmepmap::pervasive + 0x1000, 4, 0x0001000F));
        CHECK(m.cmep.bus.write(cmepmap::pervasive + 0x1000, 4, 0));
    }
};
constexpr Addr kTaken = 0x40002000;  // where these programs keep what they read, in order

// Core 0 alone from here: r0 = the Cmep controller, r1 = the mailbox, r5 = kTaken.
arm::Prog handshake_prologue() {
    arm::Prog p = arm::park_other_cores();
    p.li(0, armmap::cmep_control);
    p.li(1, armmap::mailbox);
    p.li(5, kTaken);
    return p;
}
void keep(arm::Prog& p, unsigned rt) { p.op(0xE4850004u | (rt << 12)); }  // str rt, [r5], #4
void reset_cmep(arm::Prog& p) {
    p.op(arm::mov_imm(2, 1));
    p.op(arm::str(2, 0, 0));
    p.op(arm::mov_imm(2, 0));
    p.op(arm::str(2, 0, 0));
}
void post(arm::Prog& p, std::uint32_t word) {
    p.li(2, word);
    p.op(arm::str(2, 1, 0x10));
}
// Waits for a word from the Cmep, keeps it and acknowledges it.
void take(arm::Prog& p) {
    const std::uint32_t look = p.here();
    p.op(arm::ldr(3, 1, 0));
    p.op(arm::cmp_imm(3, 0));
    p.beq(look);
    keep(p, 3);
    p.op(arm::str(3, 1, 0));
}

// The ARM starts a kernel on the Cmep the way SKBL does: reset, image address, the
// kernel's two reports with the shared buffer's address between them in two writes, a
// request and its answer. The same whatever the slice.
TEST(vita_machine_cmep_handshake) {
    std::string first;
    for (const std::uint64_t slice : {1u, 256u, 4096u}) {
        MachineOptions o = small();
        o.arm_slice = slice;
        WithKernel w(o);
        VitaMachine& m = w.m;
        const std::uint64_t before = m.cmep.cpu.instructions();
        arm::Prog p = handshake_prologue();
        reset_cmep(p);
        p.op(arm::ldr(2, 0, 0));
        keep(p, 2);
        p.op(arm::ldr(2, 0, 4));
        keep(p, 2);
        compute(p, 5000);  // until the address is posted the Cmep has nothing to run
        const std::uint32_t posting = p.here();
        post(p, kFakeImageAt | 1);
        take(p);  // 1
        take(p);  // 0x101
        post(p, 0x40080000);
        p.op(arm::mov_imm(2, 1));
        p.op(arm::str(2, 1, 0x10));
        take(p);           // 0x102
        compute(p, 3000);  // long enough for the kernel to be asleep
        post(p, 0x00080901);
        take(p);  // the answer
        p.li(9, armmap::gpio0);
        p.li(10, 0x00330000);
        p.op(arm::str(10, 9, 8));
        p.op(arm::kWfi);
        put_word(m, 0x40080000, 0x40090000);
        put_word(m, 0x40080004, 0x1000);
        w.release(p);
        // Held or waiting, the Cmep runs nothing.
        while (m.core(0).instructions() < 4 + posting / 4 - 4 + 2 * 4998 && !m.cmep.diag.stopped())
            m.run(1);
        CHECK(m.cmep.cpu.instructions() == before);
        CHECK(m.run(10'000'000) == VitaMachine::End::Asleep && !m.cmep.diag.stopped());
        const std::vector<std::uint32_t> expected = {0, 0x80000005, 1, 0x101, 0x102, 1};
        for (std::size_t i = 0; i < expected.size(); i++)
            CHECK(word_at(m, kTaken + static_cast<Addr>(4 * i)) == expected[i]);
        CHECK(m.cmep.cpu.gpr[9] == 1 && m.cmep.cpu.gpr[6] == 0x40080000 && m.cmep.cpu.gpr[5] == 0x00080901);
        CHECK(m.cmep.cpu.sleeping() && m.cmep.mailbox().from_arm() == 0 && m.cmep.mailbox().to_arm() == 0);
        // What second_loader said is not lost with the reset.
        CHECK(m.second_loader_released() && !m.second_loader_held());
        std::string seen = m.digest();
        CHECK(seen.find("arm0 0x33 ") == 0);
        seen += std::to_string(m.core(0).instructions()) + " " + std::to_string(m.cmep.cpu.instructions());
        if (first.empty())
            first = seen;
        CHECK(seen == first);
    }
}

// An address with no loader image: first_loader's word 2 for the ARM and a line that
// says why. With no first_loader given, a stop.
TEST(vita_machine_cmep_image_refused) {
    arm::Prog p = handshake_prologue();
    reset_cmep(p);
    post(p, 0x40300001);
    take(p);
    p.op(arm::kWfi);
    {
        WithKernel w(small());
        VitaMachine& m = w.m;
        const std::uint64_t before = m.cmep.cpu.instructions();
        w.release(p);
        CHECK(m.run(100'000) == VitaMachine::End::Asleep && !m.cmep.diag.stopped());
        CHECK(word_at(m, kTaken) == 2 && m.cmep.cpu.instructions() == before);
        std::vector<std::string> said;
        for (const MachineEvent& e : m.cmep.events()) {
            if (e.kind == "first loader")
                said.push_back(e.text);
        }
        CHECK(said.size() == 1 && said[0].find("refused") == 0 && said[0].find("0x40300000") != std::string::npos);
    }
    {
        WithKernel w(small());
        w.m.first_loader = nullptr;
        w.release(p);
        CHECK(w.m.run(100'000) == VitaMachine::End::Stopped);
        CHECK(w.m.cmep.diag.report().kind == "no first loader");
    }
    {
        // Let go with nothing posted: the Cmep waits, and the ARM is told of its own wait.
        WithKernel w(small());
        arm::Prog q = handshake_prologue();
        reset_cmep(q);
        take(q);
        w.release(q);
        w.m.cmep.diag.set_stuck_window(20'000);
        CHECK(w.m.run(1'000'000) == VitaMachine::End::Stopped);
        CHECK(w.m.cmep.diag.report().kind == "stuck wait");
        CHECK(w.m.cmep.diag.report().detail.find("core 0") != std::string::npos);
    }
    {
        // Posted while the Cmep is still held: taken when it is let go.
        WithKernel w(small());
        arm::Prog q = handshake_prologue();
        q.op(arm::mov_imm(2, 1));
        q.op(arm::str(2, 0, 0));
        post(q, kFakeImageAt | 1);
        q.op(arm::ldr(2, 1, 0));
        keep(q, 2);
        q.op(arm::mov_imm(2, 0));
        q.op(arm::str(2, 0, 0));
        take(q);
        take(q);
        q.op(arm::kWfi);
        w.release(q);
        CHECK(w.m.run(100'000) == VitaMachine::End::Budget &&
              !w.m.cmep.diag.stopped());  // the kernel waits for a buffer
        CHECK(word_at(w.m, kTaken) == 0 && word_at(w.m, kTaken + 4) == 1 && word_at(w.m, kTaken + 8) == 0x101);
    }
}

// ---- interrupts

constexpr std::uint32_t kReturnFromInterrupt = 0xE25EF004u;  // subs pc, lr, #4
// Fills with zeros up to `at`.
void pad_to(arm::Prog& p, std::uint32_t at) {
    CHECK(p.here() <= at);
    while (p.here() < at)
        p.op(0);
}
// The start of a program with an IRQ handler: r12 = the core's number, r0 = the
// distributor, r1 = the CPU interface, and cores 2 and 3 asleep for good. The handler
// takes the interrupt (r7), ends it, counts it (r6), shows 0x20 + the core's number and
// returns. `calm`: what else it does before it ends the interrupt.
arm::Prog with_irq_handler(const std::function<void(arm::Prog&)>& calm = {}) {
    arm::Prog p;
    p.b(0x60);
    pad_to(p, 0x18);
    p.b(0x20);
    pad_to(p, 0x20);
    p.op(arm::ldr(7, 1, 0x0C));
    if (calm)
        calm(p);
    p.op(arm::str(7, 1, 0x10));
    p.op(arm::add_imm(6, 6, 1));
    show_code_and_number(p, 0x20);
    p.op(kReturnFromInterrupt);
    pad_to(p, 0x60);
    p.op(arm::mrc15(12, 0, 0, 5));
    p.op(arm::ands_imm(12, 12, 3));
    p.li(0, armmap::gic_distributor);
    p.li(1, armmap::gic_cpu);
    p.op(arm::cmp_imm(12, 2));
    const std::uint32_t past = p.here();
    p.op(0x3A000000u | ((8 - 8) / 4 + 1));  // bcc over the next two
    p.op(arm::kWfi);
    p.b(past + 4);
    p.op(arm::mov_imm(2, 0xF8));
    p.op(arm::str(2, 1, 4));  // the priority mask
    p.op(arm::mov_imm(2, 1));
    p.op(arm::str(2, 1, 0));
    p.op(arm::str(2, 0, 0));
    return p;
}

// Core 0 interrupts core 1, which sleeps in a wfi.
TEST(vita_machine_sgi_wakes) {
    std::string first;
    for (const std::uint64_t slice : {1u, 256u, 4096u}) {
        MachineOptions o = small();
        o.arm_slice = slice;
        VitaMachine m(o);
        std::vector<std::string> lines;
        m.cmep.diag.set_sink([&](const std::string& line) { lines.push_back(line); });
        m.cmep.diag.enable(Channel::Irq, true);
        arm::Prog p = with_irq_handler();
        p.op(arm::cmp_imm(12, 0));
        const std::uint32_t to_sleeper = p.here();
        p.op(0);  // bne: core 1's part
        compute(p, 700);
        show_code_and_number(p, 0x10);
        p.li(2, 0x00020005);
        p.op(arm::str(2, 0, 0xF00));
        p.op(arm::add_imm(3, 3, 1));
        compute(p, 700);
        p.op(arm::kWfi);
        p.words[to_sleeper / 4] = arm::branch(arm::kNe, to_sleeper, p.here());
        p.op(0xF1080080u);  // cpsie i
        p.op(arm::kWfi);
        show_code_and_number(p, 0x30);
        p.op(arm::kWfi);
        load_arm(m, p);
        start_releasing_cmep(m);
        CHECK(m.run(1'000'000) == VitaMachine::End::Asleep && !m.cmep.diag.stopped());
        CHECK(m.core(1).reg(6) == 1 && m.core(1).reg(7) == 5 && m.core(0).reg(6) == 0);
        CHECK(std::count(lines.begin(), lines.end(), "irq: core 1: takes interrupt 5 from core 0") == 1);
        CHECK(std::count(lines.begin(), lines.end(), "irq: core 1: ends interrupt 5 from core 0") == 1);
        const MachineEvent* const sent = find_progress(m, "0x10");
        const MachineEvent* const taken = find_progress(m, "0x21");
        const MachineEvent* const after = find_progress(m, "0x31");
        CHECK(sent && taken && after && taken->time < after->time);
        // The code, two for the word, the request; then the vector, three in the handler
        // and four that show the code, the fifth being the one that does.
        CHECK(taken->time == sent->time + (3 + 1 + 3 + 5) * o.arm_ps_per_instruction);
        if (first.empty())
            first = m.digest();
        CHECK(m.digest() == first);
    }
}

// A word from the Cmep is interrupt 200: here a secure one, taken as an FIQ by the
// monitor, the way SKBL sets it up.
TEST(vita_machine_mailbox_interrupt) {
    VitaMachine m(small());
    arm::Prog p = arm::park_other_cores();
    p.li(0, armmap::gic_distributor);
    p.li(1, armmap::gic_cpu);
    p.li(3, 0x1000);
    p.op(arm::mcr15(3, 12, 0, 1));  // MVBAR
    p.op(arm::mov_imm(3, 4));
    p.op(arm::mcr15(3, 1, 1, 0));  // SCR.FIQ
    p.op(arm::mov_imm(2, 0xF8));
    p.op(arm::str(2, 1, 4));
    p.op(arm::mov_imm(2, 9));
    p.op(arm::str(2, 1, 0));
    p.op(arm::mov_imm(2, 1));
    p.op(arm::str(2, 0, 0));
    p.op(0xE5C02000u | 0x8C8);  // strb r2, [r0, #0x8C8]: core 0
    p.li(2, 0x100);
    p.op(arm::str(2, 0, 0x118));
    p.op(0xF1080040u);  // cpsie f
    p.op(arm::kWfi);
    p.op(arm::mov_imm(9, 1));
    p.op(arm::kWfi);
    pad_to(p, 0x101C);
    p.op(0xE10F6000u);  // mrs r6, cpsr
    p.op(arm::ldr(7, 1, 0x0C));
    p.li(4, armmap::mailbox);
    p.op(arm::ldr(5, 4, 0));
    p.op(arm::str(5, 4, 0));
    p.op(arm::str(7, 1, 0x10));
    p.op(arm::add_imm(10, 10, 1));
    p.op(kReturnFromInterrupt);
    load_arm(m, p);
    Asm a(cmepmap::sram);
    emit_release(a);
    a.movu16(r3, 3000);
    a.label("wait");
    a.addi(r3, -1);
    a.bnez(r3, "wait");
    a.li(r4, cmepmap::mailbox);
    a.li(r5, 0x101);
    a.sw(r5, r4);
    a.sleep();
    start(m.cmep, a);
    CHECK(m.run(1'000'000) == VitaMachine::End::Asleep && !m.cmep.diag.stopped());
    CHECK(m.core(0).reg(7) == 200 && m.core(0).reg(5) == 0x101 && (m.core(0).reg(6) & 0x1F) == 0x16);
    CHECK(m.core(0).reg(10) == 1 && m.core(0).reg(9) == 1 && m.cmep.mailbox().to_arm() == 0);
}

// A line that the Cmep raises reaches a core at the Cmep's own time, however long the Cmep's
// turn is and whatever it does after.
TEST(vita_machine_cmep_line_in_time) {
    std::string first;
    for (const std::uint64_t slice : {1u, 1000u, 3000u}) {
        MachineOptions o = small();
        o.cmep_slice = slice;
        VitaMachine m(o);
        arm::Prog p = arm::park_other_cores();
        p.li(0, armmap::gic_distributor);
        p.li(1, armmap::gic_cpu);
        p.li(4, armmap::mailbox);
        p.li(5, armmap::gpio0);
        p.li(6, 0x00200000);  // code 0x20
        p.op(arm::mov_imm(2, 0xF8));
        p.op(arm::str(2, 1, 4));
        p.op(arm::mov_imm(2, 1));
        p.op(arm::str(2, 1, 0));
        p.op(arm::str(2, 0, 0));
        p.op(0xE5C02000u | 0x8C8);  // strb r2, [r0, #0x8C8]: interrupts 200 and 201 to core 0
        p.op(0xE5C02000u | 0x8C9);
        p.li(2, 0x300);
        p.op(arm::str(2, 0, 0x118));
        const std::uint32_t again = p.here();
        p.op(arm::kWfi);  // a line ends it, though the core masks interrupts
        p.op(arm::str(6, 5, 8));
        p.op(arm::add_lsl(6, 6, 2, 8));  // r2 is 0x300: the next code is 0x23
        p.op(arm::ldr(7, 1, 0x0C));
        p.op(arm::ldr(3, 4, 0x00));
        p.op(arm::str(3, 4, 0x00));
        p.op(arm::ldr(3, 4, 0x04));
        p.op(arm::str(3, 4, 0x04));
        p.op(arm::str(7, 1, 0x10));
        p.b(again);
        load_arm(m, p);

        Asm a(cmepmap::sram);
        emit_release(a);
        a.li(r4, cmepmap::mailbox);
        a.li(r5, cmepmap::gpio0);
        a.movi8(r6, 1);
        const auto wait = [&a](const char* label) {
            a.movu16(r3, 3000);
            a.label(label);
            a.addi(r3, -1);
            a.bnez(r3, label);
        };
        wait("one");
        a.li(r7, 0x00100000);
        a.sw16(r7, 8, r5);  // code 0x10
        a.sw16(r6, 0x00, r4);
        wait("two");
        a.li(r7, 0x00110000);
        a.sw16(r7, 8, r5);  // code 0x11
        a.sw16(r6, 0x04, r4);
        wait("three");
        a.sleep();
        start(m.cmep, a);

        CHECK(m.run(1'000'000) == VitaMachine::End::Asleep && !m.cmep.diag.stopped());
        const std::pair<const char*, const char*> codes[] = {{"0x10", "0x20"}, {"0x11", "0x23"}};
        for (const auto& [sent, taken] : codes) {
            const MachineEvent* const from = find_progress(m, sent);
            const MachineEvent* const to = find_progress(m, taken);
            CHECK(from && to);
            // Two of the Cmep's instructions, at 56 MHz, and at most two of the core's.
            CHECK(to->time > from->time && to->time - from->time <= 2 * 17'858 + 2 * o.arm_ps_per_instruction);
        }
        if (first.empty())
            first = m.digest();
        CHECK(!first.empty() && m.digest() == first);
    }
}

// A question and its answer on the mailbox's second channel, each announced by an
// interrupt: the Cmep's channel 9, the ARM's interrupt 201.
TEST(vita_machine_second_mailbox) {
    std::string first;
    for (const std::uint64_t slice : {1u, 256u, 4096u}) {
        MachineOptions o = small();
        o.arm_slice = slice;
        VitaMachine m(o);
        arm::Prog p;
        p.b(0x80);
        pad_to(p, 0x18);
        p.b(0x20);
        pad_to(p, 0x20);
        p.op(arm::ldr(7, 1, 0x0C));
        p.op(arm::ldr(5, 4, 0x04));
        p.op(arm::str(5, 4, 0x04));
        p.op(arm::str(7, 1, 0x10));
        p.op(arm::add_imm(6, 6, 1));
        show_code_and_number(p, 0x20);
        p.op(kReturnFromInterrupt);
        pad_to(p, 0x80);
        p.op(arm::mrc15(12, 0, 0, 5));
        p.op(arm::ands_imm(12, 12, 3));
        p.op(arm::kWfiNe);
        p.bne(0x88);
        p.li(0, armmap::gic_distributor);
        p.li(1, armmap::gic_cpu);
        p.li(4, armmap::mailbox);
        p.op(arm::mov_imm(2, 0xF8));
        p.op(arm::str(2, 1, 4));
        p.op(arm::mov_imm(2, 1));
        p.op(arm::str(2, 1, 0));
        p.op(arm::str(2, 0, 0));
        p.op(0xE5C02000u | 0x8C9);  // strb r2, [r0, #0x8C9]: core 0
        p.li(2, 0x200);
        p.op(arm::str(2, 0, 0x118));
        p.op(0xF1080080u);  // cpsie i
        p.li(2, 0x40101);
        p.op(arm::str(2, 4, 0x14));
        p.op(arm::kWfi);
        p.b(p.here() - 4);
        load_arm(m, p);

        Asm h(0x800300);
        h.li(r11, cmepmap::mailbox);
        h.lw16(r5, 0x14, r11);
        h.sw16(r5, 0x14, r11);
        h.movi8(r8, 5);
        h.sw16(r8, 0x04, r11);
        h.addi(r9, 1);
        h.reti();
        Asm a(0x801000);
        emit_release(a);
        a.label("again");
        a.sleep();
        a.bra("again");
        load_interrupt_guest(m.cmep, 9, h, a);
        m.cmep.cpu.control_bus_write(2, 0x200);

        CHECK(m.run(100'000) == VitaMachine::End::Asleep && !m.cmep.diag.stopped());
        CHECK(m.cmep.cpu.gpr[9] == 1 && m.cmep.cpu.gpr[5] == 0x40101);
        CHECK(m.core(0).reg(6) == 1 && m.core(0).reg(7) == 201 && m.core(0).reg(5) == 5);
        CHECK(m.cmep.mailbox().second_to_arm() == 0 && m.cmep.mailbox().second_from_arm() == 0);
        if (first.empty())
            first = m.digest();
        CHECK(!first.empty() && m.digest() == first);
    }
}

// Two cores, one in each world, read the same addresses at the same time.
TEST(vita_machine_gic_worlds) {
    VitaMachine m(small());
    arm::Prog p = per_core_prologue();
    p.op(arm::add_lsl(11, 11, 12, 4));  // r11 = 0x40001000 + 20 * the number
    p.li(0, armmap::gic_distributor);
    p.li(1, armmap::gic_cpu);
    p.op(arm::mov_imm(2, 0xF8));
    p.op(arm::str(2, 1, 4));
    p.op(arm::mov_imm(2, 0xB));
    p.op(arm::str(2, 1, 0));
    p.li(2, 0xFFFFFFFF);
    p.op(arm::str(2, 0, 0x80));
    p.op(arm::cmp_imm(12, 1));
    p.bne(0x200);
    p.op(0xF1020016u);  // cps #0x16: Monitor
    p.op(arm::mov_imm(2, 1));
    p.op(arm::mcr15(2, 1, 1, 0));  // SCR.NS
    p.op(arm::mov_imm(2, 0xD3));
    p.op(0xE16FF002u);  // msr spsr_cxsf, r2
    p.li(14, 0x200);
    p.op(0xE1B0F00Eu);  // movs pc, lr
    pad_to(p, 0x200);
    unsigned at = 0;
    for (const auto& [base, offset] : {std::pair<unsigned, unsigned>{1, 0x00}, {1, 0x04}, {0, 0x80}, {0, 0x100}}) {
        p.op(arm::ldr(3, base, offset));
        p.op(arm::str(3, 11, at));
        at += 4;
    }
    p.op(arm::kWfi);
    load_arm(m, p);
    start_releasing_cmep(m);
    CHECK(m.run(100'000) == VitaMachine::End::Asleep && !m.cmep.diag.stopped());
    CHECK(m.core(0).secure() && !m.core(1).secure());
    const auto seen = [&](unsigned core, unsigned n) { return word_at(m, 0x40001000 + 20 * core + 4 * n); };
    CHECK(seen(0, 0) == 0xB && seen(0, 1) == 0xF8 && seen(0, 2) == 0xF800FFFF && seen(0, 3) == 0xFFFF);
    CHECK(seen(1, 0) == 1 && seen(1, 1) == 0xF0 && seen(1, 2) == 0 && seen(1, 3) == 0xFFFF);
    // The host's own reads are core 0's, secure.
    CHECK(word_at(m, armmap::gic_cpu) == 0xB);
    // A reset of the cores is one of the controller too.
    CHECK(m.cmep.bus.write(cmepmap::pervasive + 0x1000, 4, 0x0001000F));
    CHECK(m.run(1000) == VitaMachine::End::Asleep && word_at(m, armmap::gic_cpu) == 0);
}

// A timer's interrupt comes at one place in the program, whatever the slices are: while
// core 0 computes, and while it sleeps.
TEST(vita_machine_alarm) {
    for (const bool asleep : {false, true}) {
        std::string first;
        for (const std::uint64_t slice : {1u, 16u, 256u, 4096u, 65536u}) {
            MachineOptions o = small();
            o.arm_slice = slice;
            VitaMachine m(o);
            arm::Prog p = with_irq_handler([](arm::Prog& h) {
                h.op(arm::ldr(3, 5, 0));     // the count
                h.op(arm::str(4, 5, 0x18));  // the status
            });
            p.op(arm::cmp_imm(12, 0));
            const std::uint32_t others = p.here();
            p.op(0);  // bne: core 1 sleeps
            p.li(5, 0xE20B6000);
            p.op(arm::mov_imm(4, 2));
            p.li(2, 0xFFFFFFFF);
            p.op(arm::str(2, 5, 0x08));
            p.op(arm::str(2, 5, 0x0C));
            p.li(2, 0x2F34500D);
            p.op(arm::str(2, 5, 0x1C));
            p.li(2, 1u << (141 - 128));  // interrupt 141 on, for core 0
            p.op(arm::str(2, 0, 0x110));
            p.op(arm::mov_imm(2, 1));
            p.op(arm::ldr(3, 0, 0x88C));
            p.op(arm::add_lsl(3, 3, 2, 8));
            p.op(arm::str(3, 0, 0x88C));
            p.op(0xF1080080u);  // cpsie i
            p.op(arm::mov_imm(2, 50));
            p.op(arm::str(2, 5, 0x08));  // low half first, as the kernel does
            p.op(arm::mov_imm(2, 0));
            p.op(arm::str(2, 5, 0x0C));
            if (asleep) {
                p.op(arm::kWfi);
            } else {
                compute(p, 40'000);
            }
            show_code_and_number(p, 0x30);
            p.words[others / 4] = arm::branch(arm::kNe, others, p.here());
            p.op(arm::kWfi);
            load_arm(m, p);
            start_releasing_cmep(m);
            CHECK(m.run(1'000'000) == VitaMachine::End::Asleep && !m.cmep.diag.stopped());
            CHECK(m.core(0).reg(6) == 1 && m.core(0).reg(7) == 141 && m.core(0).reg(3) == 51);
            CHECK(m.scheduler.until_next_event() == UINT64_MAX);
            const MachineEvent* const taken = find_progress(m, "0x20");
            const MachineEvent* const after = find_progress(m, "0x30");
            CHECK(taken && after && taken->time < after->time);
            if (first.empty())
                first = m.digest();
            CHECK(m.digest() == first);
        }
    }
}

// The timer counts the time of the core that reads it.
TEST(vita_machine_timer) {
    for (const std::uint64_t slice : {1u, 256u, 4096u}) {
        MachineOptions o = small();
        o.arm_slice = slice;
        CHECK(o.arm_ps_per_instruction == 1000);  // 1000 instructions are a microsecond
        VitaMachine m(o);
        arm::Prog p = arm::park_other_cores();
        p.li(0, 0xE20B6000);
        p.li(1, 0xFFFFFFFF);
        p.op(arm::str(1, 0, 8));
        p.op(arm::str(1, 0, 0xC));
        p.li(1, 0x2F34500D);
        const std::uint32_t started = p.here();
        p.op(arm::str(1, 0, 0x1C));
        compute(p, 1234);  // 1233 times its two instructions beyond those laid down
        const std::uint32_t one = p.here();
        p.op(arm::ldr(2, 0, 0));
        compute(p, 5000);
        const std::uint32_t two = p.here();
        p.op(arm::ldr(3, 0, 0));
        // Until 40 more have passed: far longer than the stuck window below.
        p.op(arm::add_imm(5, 3, 40));
        const std::uint32_t look = p.here();
        p.op(arm::ldr(4, 0, 0));
        p.op(0xE1540005u);  // cmp r4, r5
        p.op(arm::branch(arm::kNe, p.here(), look));
        p.op(arm::kWfi);
        load_arm(m, p);
        m.cmep.diag.set_stuck_window(5000);
        start_releasing_cmep(m);
        CHECK(m.run(1'000'000) == VitaMachine::End::Asleep && !m.cmep.diag.stopped());
        const std::uint32_t to_one = (one - started) / 4 + 2 * 1233;
        const std::uint32_t to_two = (two - started) / 4 + 2 * (1233 + 4999);
        CHECK(m.core(0).reg(2) == to_one / 1000 && m.core(0).reg(3) == to_two / 1000);
        CHECK(m.core(0).reg(4) == m.core(0).reg(3) + 40);
    }
    // One that stands still is a wait that never ends.
    VitaMachine m(small());
    arm::Prog p = arm::park_other_cores();
    p.li(0, 0xE20B6000);
    const std::uint32_t look = p.here();
    p.op(arm::ldr(4, 0, 0));
    p.op(arm::cmp_imm(4, 1));
    p.op(arm::branch(arm::kNe, p.here(), look));
    p.op(arm::kWfi);
    load_arm(m, p);
    m.cmep.diag.set_stuck_window(5000);
    start_releasing_cmep(m);
    CHECK(m.run(1'000'000) == VitaMachine::End::Stopped && m.cmep.diag.report().kind == "stuck wait");
}

// A key slot of DMA controller 5 that the Cmep fills: written, never shown, and out of
// the ARM's reach.
TEST(vita_machine_dmac_keyring_masked) {
    VitaMachine m(small());
    std::vector<std::string> lines;
    m.cmep.diag.set_sink([&](const std::string& line) { lines.push_back(line); });
    m.cmep.diag.enable(Channel::Mmio, true);
    Asm a(cmepmap::sram);
    a.li(r1, 0xE04E0360);
    for (unsigned n = 0; n < 8; n++) {
        a.li(r2, 0x5EC4E700 + n);
        a.sw(r2, r1);
        a.addi(r1, 4);
    }
    a.sleep();
    start(m.cmep, a);
    CHECK(m.run(10'000) == VitaMachine::End::Asleep && !m.cmep.diag.stopped());
    CHECK(lines.size() == 8);
    for (const std::string& line : lines)
        CHECK(line.find("<masked>") != std::string::npos && line.find("5ec4e7") == std::string::npos);
    std::uint32_t v = 0;
    CHECK(!m.cmep.bus.read(0xE04E0360, 4, v) && m.cmep.bus.write(0xE04E0340, 4, 0) &&
          m.cmep.dma_keyring->key(0x1B).size() == 0x20 && m.cmep.dma_keyring->key(0x1C).empty());
    CHECK(m.arm_bus.write(0xE04E0400, 4, 1) && m.arm_bus.write(0xE04E0000, 4, 0) && !m.arm_bus.write(0xE04E0020, 4, 0));
    CHECK(!m.arm_bus.write(0xE04E0360, 4, 0) && !m.arm_bus.read(0xE04E0360, 4, v) &&
          !m.cmep.bus.write(0xE04E0400, 4, 0));
    // Every slot is hidden, whoever gets to write it one day.
    CHECK(m.cmep.diag.masked(0xE04E0000) && m.cmep.diag.masked(0xE04E03FC) && !m.cmep.diag.masked(0xE04E0400));
}

// Sound from the microphone to memory: codec, I2S port 1, mixer 2 and DMA controller 4.
TEST(vita_machine_records) {
    constexpr Picoseconds kMillisecond = 1'000'000'000;
    VitaMachine m(small());
    m.microphone = [](Picoseconds at) { return static_cast<std::int16_t>(1000 + at / kMillisecond); };
    const auto write = [&](Addr at, std::uint32_t v) { CHECK(m.arm_bus.write(at, 4, v)); };
    const auto word = [&](Addr at) {
        std::uint32_t v = 0;
        CHECK(m.arm_bus.read(at, 4, v));
        return v;
    };
    for (const auto& [at, value] :
         {std::pair{0x5Au, 0x92u}, {0x19u, 0xE8u}, {0x00u, 0x127u}, {0x20u, 0x20u}, {0x25u, 0x18u}, {0x22u, 8u}})
        i2c_write(m, 0, 0x1A, {0, at, value >> 8, value & 0xFF});
    // Straight from the codec's port to memory: mixer 2 gives nothing without the driver's program (sound_records).
    const Addr tag = 0x40002000;
    const Addr sound = 0x40003000;
    const auto record = [&](Addr port) {
        for (unsigned n = 0; n < 0x180; n += 4)
            write(sound + n, 0xFFFFFFFF);
        const std::uint32_t words[8] = {port, sound, 0x05000180, 0x064000, 0, 0, 0x10, 0xFFFFFFFF};
        for (unsigned n = 0; n < 8; n++)
            write(tag + 4 * n, words[n]);
        write(0xE0400000 + 0x80 * 8 + 0x20, tag);
        m.scheduler.advance(5 * kMillisecond / 2);
        return std::array{word(sound), word(sound + 0xBC), word(sound + 0xC4), word(sound + 0x17C)};
    };
    using Words = std::array<std::uint32_t, 4>;
    m.scheduler.advance(5 * kMillisecond - m.scheduler.now());
    CHECK(record(0xE0430100) == Words{});  // the port is off
    m.scheduler.advance(5 * kMillisecond / 2);
    write(0xE0430004, 1);
    CHECK((record(0xE0430100) == Words{1010, 1010, 1011, 1011}));
    CHECK(record(0xE0420100) == Words{});  // Bluetooth's
    m.microphone = nullptr;
    CHECK(record(0xE0430100) == Words{} && !m.cmep.diag.stopped());
}

TEST(vita_machine_retail_handheld) {
    MachineOptions options;
    options.have_retail_handheld();
    VitaMachine m(options);
    std::uint32_t v = 0;
    CHECK(m.arm_bus.write(0x5FFFFFFC, 4, 17));
    CHECK(!m.arm_bus.read(0x60000000, 4, v));
    CHECK(!m.arm_bus.read(armmap::dram2, 4, v));
    CHECK(!m.arm_bus.read(armmap::ddrc1, 4, v));
    for (Addr at : {armmap::debug_sdio0, armmap::debug_sdio1}) {
        CHECK(!m.arm_bus.read(at, 4, v));
        CHECK(!m.arm_bus.write(at, 4, 1));
    }
    // The controller that is not there stays in its reset, which the kernel looks at as it panics or sleeps.
    CHECK(m.cmep.pervasive().peek(0x1164) == 1 && m.cmep.pervasive().peek(0x1160) == 0);
    m.cmep.pervasive().reset();  // as a loader that is put in place does
    CHECK(m.cmep.pervasive().peek(0x1164) == 1 && m.cmep.pervasive().peek(0x1160) == 0);
    CHECK(VitaMachine(small()).cmep.pervasive().peek(0x1164) == 0);
}

// The debug SDIO's functions in the machine: the CP answers on its own time, each channel
// has its interrupt, DMA controller 6 reaches function 1, and the windows are not traced.
TEST(vita_machine_debug_sdio) {
    VitaMachine m(small());
    std::vector<std::string> lines;
    m.cmep.diag.set_sink([&](const std::string& line) { lines.push_back(line); });
    m.cmep.diag.enable(Channel::Mmio, true);
    const auto write = [&](Addr at, std::uint32_t v) { CHECK(m.arm_bus.write(at, 4, v)); };
    const auto read = [&](Addr at) {
        std::uint32_t v = 0;
        CHECK(m.arm_bus.read(at, 4, v));
        return v;
    };
    // The interrupt controller: both lines on, sent to core 0, whose view the host has.
    write(armmap::gic_distributor, 1);
    write(armmap::gic_cpu, 1);
    write(armmap::gic_cpu + 4, 0xF0);
    for (unsigned line : {178u, 184u}) {
        CHECK(m.arm_bus.write(armmap::gic_distributor + 0x400 + line, 1, 0x80) &&
              m.arm_bus.write(armmap::gic_distributor + 0x800 + line, 1, 1));
        write(armmap::gic_distributor + 0x100 + 4 * (line / 32), 1u << line % 32);
    }
    // Takes the interrupt that is waiting, if one is; 1023 means none.
    const auto taken = [&] {
        const std::uint32_t id = read(armmap::gic_cpu + 0x0C);
        if (id != 1023)
            write(armmap::gic_cpu + 0x10, id);
        return id;
    };
    // "Ready" on each function, core 2's channel on function 0: the answer is "down".
    for (const auto& [base, channel, interrupt] :
         {std::tuple<Addr, unsigned, unsigned>{0xE5800000, 2, 178}, {0xE5810000, 0, 184}}) {
        const Addr window = base + 0xC00 + 0x100 * channel;
        const Addr status = base + 0x108 + 0x10 * channel;
        const std::uint32_t ready[6] = {0x40000016, 0x6000A000, 0x100, 0, 0x0402, 0x0100};
        for (unsigned n = 0; n < 6; n++)
            write(window + 0x20 + 4 * n, ready[n]);
        write(window + 4, 0x16);
        write(window + 8, 2);
        write(base + 0x100 + 0x10 * channel, 2);
        CHECK(read(status) == 0x40000 && taken() == 1023);
        write(status, 0x40000);
        m.scheduler.advance(100'000'000);
        CHECK(read(status) == 7 && read(base + 0x800 + 0x100 * channel) == 0x14 && taken() == interrupt);
        CHECK(read(base + 0x800 + 0x100 * channel + 0x20 + 16) == 0x100);
        write(status, 7);
        taken();  // the level is down; what was pending of it goes
        CHECK(taken() == 1023);
    }
    // A notice of the kit's settings, by DMA.
    const Addr source = 0x40002000;
    const std::uint32_t notice[5] = {0x40000400, 0x0000A000, 0x2000, 0, 0x0106};
    for (unsigned n = 0; n < 5; n++)
        write(source + 4 * n, notice[n]);
    write(0xE5810C00, 0);
    write(0xE5810C04, 0x400);
    write(0xE5810C08, 1);
    write(0xE5810100, 2);
    write(0xE5810108, 0x20000);
    write(0xE5810100, 4);
    CHECK(read(0xE5810100) == 4);
    for (const auto& [at, value] : {std::pair{0x00u, source},
                                    {0x04u, 0xE5810000u},
                                    {0x08u, 0x40000400u},
                                    {0x0Cu, 0x00101000u},
                                    {0x18u, 0x400000u},
                                    {0x1Cu, 1u}})
        write(0xE50C0000 + at, value);
    CHECK(read(0xE5810100) == 0 && !m.cmep.diag.stopped());
    for (const std::string& line : lines) {
        if (line.find("e5800c") != std::string::npos || line.find("e5810c") != std::string::npos)
            CHECK(line.find("<masked>") != std::string::npos);
    }
    CHECK(m.cmep.diag.masked(0xE5800800) && m.cmep.diag.masked(0xE5810FFF) && !m.cmep.diag.masked(0xE5810100));
}

// ---- four cores together

TEST(vita_machine_four_cores_start) {
    VitaMachine m(small());
    arm::Prog p = per_core_prologue();
    p.op(arm::mrc15(0, 0, 0, 5));
    p.op(arm::str(0, 11, 0));
    p.spin();
    load_arm(m, p);
    start_releasing_cmep(m);
    CHECK(m.run(5) == VitaMachine::End::Budget && !m.arm_released());
    for (unsigned n = 0; n < 4; n++)
        CHECK(m.core(n).instructions() == 0 && word_at(m, 0x40001000 + 4 * n) == 0);
    CHECK(m.run(1000) == VitaMachine::End::Budget && m.arm_released() && !m.cmep.diag.stopped());
    std::uint64_t ran[4];
    for (unsigned n = 0; n < 4; n++) {
        CHECK(word_at(m, 0x40001000 + 4 * n) == 0x80000000u + n);
        ran[n] = m.core(n).instructions();
        CHECK(ran[n] + 64 >= ran[0] && ran[n] <= ran[0] + 64 && ran[n] > 180);  // in step
    }
    // Held again, none runs; let go again, all start over.
    CHECK(m.cmep.bus.write(cmepmap::pervasive + 0x1000, 4, 0x0001000F));
    CHECK(m.run(1000) == VitaMachine::End::Asleep && !m.arm_released());
    for (unsigned n = 0; n < 4; n++) {
        CHECK(m.core(n).instructions() == ran[n] && m.core(n).pc() == 0);
        put_word(m, 0x40001000 + 4 * n, 0);
    }
    CHECK(m.cmep.bus.write(cmepmap::pervasive + 0x1000, 4, 0));
    CHECK(m.run(1000) == VitaMachine::End::Budget && m.arm_released());
    for (unsigned n = 0; n < 4; n++)
        CHECK(word_at(m, 0x40001000 + 4 * n) == 0x80000000u + n);
}

TEST(vita_machine_sev_wakes) {
    for (const bool sev_first : {false, true}) {
        for (const std::uint64_t slice : {1u, 256u, 4096u}) {
            MachineOptions o = small();
            o.arm_slice = slice;
            VitaMachine m(o);
            arm::Prog p = per_core_prologue();
            p.op(arm::cmp_imm(12, 0));
            const std::uint32_t to_sleeper = p.here();
            p.op(0);  // bne: the sleepers' part
            if (!sev_first)
                compute(p, 250);
            show_code_and_number(p, 0x10);
            p.op(arm::kSev);
            p.op(arm::kWfi);
            p.words[to_sleeper / 4] = arm::branch(arm::kNe, to_sleeper, p.here());
            if (sev_first)
                compute(p, 250);
            p.op(arm::kWfe);
            show_code_and_number(p, 0x10);
            p.op(arm::mov_imm(0, 1));
            p.op(arm::str(0, 11, 0));
            p.op(arm::kWfi);
            load_arm(m, p);
            start_releasing_cmep(m);
            CHECK(m.run(100'000, 0x10) == VitaMachine::End::Reached);
            for (unsigned n = 1; n < 4; n++)
                CHECK(word_at(m, 0x40001000 + 4 * n) == 0 && m.core(n).halted() == !sev_first);
            CHECK(m.run(100'000) == VitaMachine::End::Asleep && !m.cmep.diag.stopped());
            const MachineEvent* const sent = find_progress(m, "0x10");
            for (unsigned n = 1; n < 4; n++) {
                CHECK(word_at(m, 0x40001000 + 4 * n) == 1);
                const MachineEvent* const woke = find_progress(m, "0x1" + std::to_string(n));
                CHECK(sent && woke && woke->source == "arm" + std::to_string(n));
                // The sev is the instruction after the code; a woken core runs four more
                // before the one that shows its own.
                if (!sev_first)
                    CHECK(woke->time == sent->time + (2 + 4) * o.arm_ps_per_instruction);
            }
        }
    }
}

// Two that one event wakes both go on from it: neither waits for the other's turn to end.
TEST(vita_machine_woken_together) {
    for (const std::uint64_t slice : {1u, 16u, 256u, 4096u}) {
        MachineOptions o = small();
        o.arm_slice = slice;
        VitaMachine m(o);
        arm::Prog p = per_core_prologue();
        p.op(arm::kWfi);
        show_code_and_number(p, 0x10);
        compute(p, 250);
        show_code_and_number(p, 0x20);
        p.op(arm::kWfi);
        load_arm(m, p);
        start_releasing_cmep(m);
        CHECK(m.run(100'000) == VitaMachine::End::Asleep);
        const auto lines = [&m](bool level) {
            return [&m, level] {
                m.core(0).set_irq(0, level);
                m.core(2).set_irq(0, level);
            };
        };
        const Picoseconds at = m.scheduler.now() + 5'000'000;
        m.scheduler.schedule(5'000'000, lines(true));
        m.scheduler.schedule(5'000'000 + 20 * o.arm_ps_per_instruction, lines(false));
        CHECK(m.run(100'000) == VitaMachine::End::Asleep && !m.cmep.diag.stopped());
        CHECK(m.core(1).halted() && !find_progress(m, "0x11") && !find_progress(m, "0x13"));
        for (const char* code : {"0x10", "0x20"}) {
            const MachineEvent* const one = find_progress(m, code);
            const MachineEvent* const other = find_progress(m, std::string(code).replace(3, 1, "2"));
            CHECK(one && other && one->source == "arm0" && other->source == "arm2");
            CHECK(one->time == other->time && one->time > at);
            CHECK(one->time < at + (code[2] == '1' ? 10 : 600) * o.arm_ps_per_instruction);
        }
    }
}

// A barrier as boot code writes it: the last of four to arrive sets the count back and
// signals, the others sleep until they see it. It works because the cores keep step:
// one that ran far ahead would count down again before a slow one had seen the four.
TEST(vita_machine_barrier) {
    constexpr Addr count = 0x40002000;
    constexpr Addr counters = 0x40002100;
    constexpr Addr lock = 0x40002200;
    std::string first;
    for (const std::uint64_t slice : {1u, 16u, 256u, 4096u}) {
        MachineOptions o = small();
        o.arm_slice = slice;
        VitaMachine m(o);
        arm::Prog p = per_core_prologue();
        p.li(0, count);
        p.li(1, counters);
        p.op(arm::add_lsl(1, 1, 12, 2));
        p.li(6, lock);
        p.op(arm::mov_imm(2, 200));
        p.op(arm::mov_imm(3, 0));
        const std::uint32_t again = p.here();
        p.op(arm::ldrex(4, 0));
        p.op(arm::subs_imm(4, 4, 1));
        p.op(arm::strex(5, 4, 0));
        p.op(arm::cmp_imm(5, 0));
        p.bne(again);
        p.op(arm::cmp_imm(4, 0));
        const std::uint32_t to_last = p.here();
        p.op(0);  // beq last
        const std::uint32_t wait = p.here();
        p.op(arm::kWfe);
        p.op(arm::ldr(4, 0, 0));
        p.op(arm::cmp_imm(4, 4));
        p.bne(wait);
        const std::uint32_t to_done = p.here();
        p.op(0);  // b done
        p.words[to_last / 4] = arm::branch(arm::kEq, to_last, p.here());
        tell(p, 0, 4);
        p.words[to_done / 4] = arm::branch(arm::kAlways, to_done, p.here());
        p.op(arm::add_imm(3, 3, 1));  // thirty instructions to the next one
        p.op(arm::str(3, 1, 0));
        for (int i = 0; i < 26; i++)
            p.op(arm::kNop);
        p.op(arm::subs_imm(2, 2, 1));
        p.bne(again);
        // The same four on one counter, behind a spinlock.
        p.op(arm::mov_imm(2, 200));
        const std::uint32_t take = p.here();
        p.op(arm::ldrex(4, 6));
        p.op(arm::cmp_imm(4, 0));
        p.bne(take);
        p.op(arm::mov_imm(4, 1));
        p.op(arm::strex(5, 4, 6));
        p.op(arm::cmp_imm(5, 0));
        p.bne(take);
        p.op(arm::ldr(4, 6, 4));
        p.op(arm::add_imm(4, 4, 1));
        p.op(arm::str(4, 6, 4));
        p.op(arm::mov_imm(4, 0));
        p.op(arm::str(4, 6, 0));
        p.op(arm::subs_imm(2, 2, 1));
        p.bne(take);
        show_code_and_number(p, 0x50);
        p.op(arm::kWfi);
        load_arm(m, p);
        put_word(m, count, 4);
        start_releasing_cmep(m);
        CHECK(m.run(3'000'000) == VitaMachine::End::Asleep && !m.cmep.diag.stopped());
        for (unsigned n = 0; n < 4; n++)
            CHECK(word_at(m, counters + 4 * n) == 200);
        CHECK(word_at(m, count) == 4 && word_at(m, lock + 4) == 800);
        const std::string digest = m.digest();
        CHECK(std::count(digest.begin(), digest.end(), '\n') == 4);
        if (first.empty())
            first = digest;
        CHECK(digest == first);
    }
}

// The firmware's meeting of the four cores: whoever comes first waits for the count to
// be 0 and sets it to 4 again, which the others wait for. One that is there again before
// they have looked leaves them asleep for good.
TEST(vita_machine_meeting) {
    constexpr Addr count = 0x40002000;
    constexpr Addr counters = 0x40002100;
    // The firmware's next meeting is 30 instructions on. It holds from half of that.
    for (const auto& [together, gap] :
         {std::pair{8u, 20}, {64u, 20}, {1000u, 20}, {64u, 8}, {64u, 11}, {64u, 14}, {64u, 17}}) {
        MachineOptions o = small();
        o.arm_together = together;
        VitaMachine m(o);
        arm::Prog p = per_core_prologue();
        p.li(0, count);
        p.li(1, counters);
        p.op(arm::add_lsl(1, 1, 12, 2));
        p.op(arm::mov_imm(2, 200));
        p.op(arm::mov_imm(3, 0));
        const std::uint32_t again = p.here();
        p.op(arm::ldrex(6, 0));
        p.op(arm::subs_imm(4, 6, 1));
        p.op(arm::strex(5, 4, 0));
        p.op(arm::cmp_imm(5, 0));
        p.bne(again);
        p.op(arm::kDsb);
        p.op(arm::kSev);
        p.op(arm::cmp_imm(6, 4));
        const std::uint32_t to_others = p.here();
        p.op(0);  // bne others
        const std::uint32_t first = p.here();
        p.op(arm::ldr(4, 0, 0));
        p.op(arm::cmp_imm(4, 0));
        const std::uint32_t to_all = p.here();
        p.op(0);  // beq all
        p.op(arm::kWfe);
        p.op(arm::branch(arm::kAlways, p.here(), first));
        p.words[to_all / 4] = arm::branch(arm::kEq, to_all, p.here());
        tell(p, 0, 4);
        const std::uint32_t to_done = p.here();
        p.op(0);  // b done
        p.words[to_others / 4] = arm::branch(arm::kNe, to_others, p.here());
        const std::uint32_t others = p.here();
        p.op(arm::ldr(4, 0, 0));
        p.op(arm::cmp_imm(4, 4));
        const std::uint32_t to_met = p.here();
        p.op(0);  // beq done
        p.op(arm::kWfe);
        p.op(arm::branch(arm::kAlways, p.here(), others));
        p.words[to_done / 4] = arm::branch(arm::kAlways, to_done, p.here());
        p.words[to_met / 4] = arm::branch(arm::kEq, to_met, p.here());
        p.op(arm::add_imm(3, 3, 1));
        p.op(arm::str(3, 1, 0));
        for (int i = 0; i < gap; i++)
            p.op(arm::kNop);
        p.op(arm::subs_imm(2, 2, 1));
        p.bne(again);
        p.op(arm::kWfi);
        load_arm(m, p);
        put_word(m, count, 4);
        start_releasing_cmep(m);
        CHECK(m.run(3'000'000) == VitaMachine::End::Asleep && !m.cmep.diag.stopped());
        for (unsigned n = 0; n < 4; n++)
            CHECK(word_at(m, counters + 4 * n) == 200);
    }
}

// ---- core 1 on a thread of its own

namespace {
enum class Threads { Never, Always, Turned };  // the last: over and back all the time
MachineOptions for_two_threads(std::uint64_t apart = 8'000'000) {
    MachineOptions o = small();
    o.two_threads = true;
    o.two_threads_after = 0;
    o.two_threads_apart = apart;
    return o;
}
VitaMachine::End run_on(VitaMachine& m, Threads threads, std::uint64_t instructions) {
    if (threads != Threads::Turned) {
        if (threads == Threads::Always)
            m.set_two_threads(true);
        return m.run(instructions);
    }
    VitaMachine::End end = VitaMachine::End::Budget;
    for (std::uint64_t n = 0; end == VitaMachine::End::Budget && n < instructions; n += 3001) {
        m.set_two_threads(!m.on_two_threads() && n / 3001 % 2);
        end = m.run(3001);
    }
    return end;
}
constexpr Threads kThreads[] = {Threads::Never, Threads::Always, Threads::Turned};
bool two_threads_here() {
    try {
        VitaMachine m(for_two_threads());
        return true;
    } catch (const std::invalid_argument&) {
        return false;
    }
}
void two_threads_or_skip() {
    if (!two_threads_here())
        throw TestSkip("built with a compiler whose program cannot run two threads in the console's memory");
}
}  // namespace

// Four cores count together: in a word, in two of them, and behind a lock whose holder tells the others.
TEST(vita_machine_two_threads_count) {
    two_threads_or_skip();
    constexpr Addr word = 0x40002000;
    constexpr Addr pair = 0x40002040;
    constexpr Addr lock = 0x40002080;
    constexpr std::uint32_t kTimes = 3000;
    arm::Prog p = per_core_prologue();
    p.li(0, word);
    p.li(1, pair);
    p.li(6, lock);
    p.li(2, kTimes);
    const std::uint32_t again = p.here();
    p.op(arm::ldrex(4, 0));
    p.op(arm::add_imm(4, 4, 1));
    p.op(arm::strex(5, 4, 0));
    p.op(arm::cmp_imm(5, 0));
    p.bne(again);
    const std::uint32_t both = p.here();
    p.op(0xE1B14F9Fu);  // ldrexd r4, r5, [r1]
    p.op(0xE2944001u);  // adds r4, r4, #1
    p.op(0xE2A55000u);  // adc r5, r5, #0
    p.op(0xE1A17F94u);  // strexd r7, r4, r5, [r1]
    p.op(arm::cmp_imm(7, 0));
    p.bne(both);
    const std::uint32_t take = p.here();
    p.op(arm::ldrex(4, 6));
    p.op(arm::cmp_imm(4, 0));
    p.beq(p.here() + 12);
    p.op(arm::kWfe);
    p.b(take);
    p.op(arm::mov_imm(4, 1));
    p.op(arm::strex(5, 4, 6));
    p.op(arm::cmp_imm(5, 0));
    p.bne(take);
    p.op(arm::kDsb);
    p.op(arm::ldr(4, 6, 0x40));
    p.op(arm::add_imm(4, 4, 1));
    p.op(arm::str(4, 6, 0x40));
    p.op(arm::kDsb);
    tell(p, 6, 0);
    p.op(arm::subs_imm(2, 2, 1));
    p.bne(again);
    show_code_and_number(p, 0x50);
    p.op(arm::kWfi);
    std::string alone;
    std::uint64_t alone_took = 0;
    {
        VitaMachine m(small());
        load_arm(m, p);
        put_word(m, pair, 0xFFFFFF00);
        start_releasing_cmep(m);
        CHECK(m.run(20'000'000) == VitaMachine::End::Asleep);
        CHECK(throws<std::logic_error>([&] { m.set_two_threads(true); }));
        alone = m.digest();
        alone_took = m.scheduler.now();
    }
    for (const Threads threads : kThreads) {
        for (const std::uint64_t apart : {100'000u, 8'000'000u}) {
            VitaMachine m(for_two_threads(apart));
            load_arm(m, p);
            put_word(m, pair, 0xFFFFFF00);
            start_releasing_cmep(m);
            CHECK(run_on(m, threads, 60'000'000) == VitaMachine::End::Asleep && !m.cmep.diag.stopped());
            CHECK(word_at(m, word) == 4 * kTimes && word_at(m, lock + 0x40) == 4 * kTimes && word_at(m, lock) == 0);
            CHECK(word_at(m, pair) == 4 * kTimes - 0x100 && word_at(m, pair + 4) == 1);
            const std::string digest = m.digest();
            CHECK(std::count(digest.begin(), digest.end(), '\n') == 4);
            if (threads == Threads::Never)  // it may, and does not: the same run as without the option
                CHECK(digest == alone && m.scheduler.now() == alone_took);
        }
    }
}

// Two cores hand a word to each other, asleep in between: an event that got lost would leave both asleep.
TEST(vita_machine_two_threads_events) {
    two_threads_or_skip();
    constexpr Addr word = 0x40002000;
    constexpr std::uint32_t kTimes = 4000;
    for (const Threads threads : kThreads) {
        for (const unsigned other : {0u, 3u}) {
            VitaMachine m(for_two_threads());
            arm::Prog p = per_core_prologue();
            p.li(0, word);
            p.li(2, kTimes);
            p.op(arm::cmp_imm(12, 1));
            const std::uint32_t to_first = p.here();
            p.op(0);  // beq
            p.op(arm::cmp_imm(12, other));
            const std::uint32_t to_second = p.here();
            p.op(0);  // beq
            p.op(arm::kWfi);
            for (const auto& [from, waits, says] : {std::tuple{to_first, 0u, 1u}, {to_second, 1u, 0u}}) {
                p.words[from / 4] = arm::branch(arm::kEq, from, p.here());
                const std::uint32_t again = p.here();
                wait_for(p, 0, waits);
                tell(p, 0, says);
                p.op(arm::subs_imm(2, 2, 1));
                p.bne(again);
                show_code_and_number(p, 0x50);
                p.op(arm::kWfi);
            }
            load_arm(m, p);
            start_releasing_cmep(m);
            CHECK(run_on(m, threads, 30'000'000) == VitaMachine::End::Asleep && !m.cmep.diag.stopped());
            CHECK(find_progress(m, "0x51") && find_progress(m, "0x5" + std::to_string(other)));
        }
    }
}

// Core 0 interrupts core 1 and waits until it has seen that, again and again. None is lost, and none comes twice.
TEST(vita_machine_two_threads_interrupts) {
    two_threads_or_skip();
    constexpr Addr seen = 0x40002000;
    constexpr std::uint32_t kTimes = 200;
    for (const Threads threads : kThreads) {
        VitaMachine m(for_two_threads());
        arm::Prog p = with_irq_handler();
        p.li(3, seen);
        p.op(arm::cmp_imm(12, 0));
        const std::uint32_t to_sleeper = p.here();
        p.op(0);                                  // bne: core 1's part
        for (std::uint32_t n = 1; n <= 2; n++) {  // half of them while it is at work, half while it sleeps
            p.li(2, kTimes / 2);
            const std::uint32_t again = p.here();
            p.op(arm::ldr(5, 3, 0));
            p.li(4, 0x00020005);
            p.op(arm::str(4, 0, 0xF00));
            const std::uint32_t look = p.here();
            p.op(arm::ldr(4, 3, 0));
            p.op(0xE1540005u);  // cmp r4, r5
            p.beq(look);
            if (n == 2)
                compute(p, 100);
            p.op(arm::subs_imm(2, 2, 1));
            p.bne(again);
        }
        p.op(arm::kWfi);
        p.words[to_sleeper / 4] = arm::branch(arm::kNe, to_sleeper, p.here());
        const std::uint32_t again = p.here();
        p.op(0xF10C0080u);  // cpsid i
        p.op(arm::str(6, 3, 0));
        p.op(arm::cmp_imm(6, kTimes));
        const std::uint32_t to_end = p.here();
        p.op(0);  // beq
        p.op(arm::kWfi);
        p.op(0xF1080080u);  // cpsie i
        p.op(arm::kIsb);
        p.b(again);
        p.words[to_end / 4] = arm::branch(arm::kEq, to_end, p.here());
        p.op(arm::kWfi);
        load_arm(m, p);
        start_releasing_cmep(m);
        CHECK(run_on(m, threads, 10'000'000) == VitaMachine::End::Asleep && !m.cmep.diag.stopped());
        CHECK(word_at(m, seen) == kTimes && m.core(1).reg(6) == kTimes && m.core(0).reg(6) == 0);
    }
}

// One core writes a function anew, says so to the instruction caches of all, and another one calls it.
TEST(vita_machine_two_threads_new_code) {
    two_threads_or_skip();
    constexpr Addr code = 0x40003000;
    constexpr Addr word = 0x40002000;
    constexpr Addr wrong = 0x40002040;
    constexpr std::uint32_t kTimes = 200;
    for (const Threads threads : kThreads) {
        for (const unsigned writer : {0u, 1u}) {
            VitaMachine m(for_two_threads());
            arm::Prog p = per_core_prologue();
            p.li(0, word);
            p.li(1, code);
            p.li(3, arm::mov_imm(5, 0));  // the function's first instruction
            p.li(6, wrong);
            p.op(arm::mov_imm(2, 0));
            p.op(arm::cmp_imm(12, writer));
            const std::uint32_t to_writer = p.here();
            p.op(0);  // beq
            p.op(arm::cmp_imm(12, 1 - writer));
            p.beq(p.here() + 8);
            p.op(arm::kWfi);
            const std::uint32_t reads = p.here();
            wait_for(p, 0, 1);
            p.op(arm::add_imm(2, 2, 1));
            p.op(arm::kIsb);
            p.op(arm::blx(1));
            p.op(0xE1550002u);  // cmp r5, r2
            p.op(0x15865000u);  // strne r5, [r6]
            tell(p, 0, 0);
            p.op(arm::cmp_imm(2, kTimes));
            p.bne(reads);
            show_code_and_number(p, 0x50);
            p.op(arm::kWfi);
            p.words[to_writer / 4] = arm::branch(arm::kEq, to_writer, p.here());
            const std::uint32_t writes = p.here();
            p.op(arm::add_imm(2, 2, 1));
            p.op(arm::add_imm(3, 3, 1));
            p.op(arm::str(3, 1, 0));
            p.op(arm::kDsb);
            p.op(arm::mcr15(2, 7, 1, 0));  // ICIALLUIS
            p.op(arm::kDsb);
            tell(p, 0, 1);
            wait_for(p, 0, 0);
            p.op(arm::cmp_imm(2, kTimes));
            p.bne(writes);
            p.op(arm::kWfi);
            load_arm(m, p);
            put_word(m, code + 4, arm::kBxLr);
            start_releasing_cmep(m);
            CHECK(run_on(m, threads, 10'000'000) == VitaMachine::End::Asleep && !m.cmep.diag.stopped());
            CHECK(word_at(m, wrong) == 0 && find_progress(m, "0x5" + std::to_string(1 - writer)));
        }
    }
}

TEST(vita_machine_two_threads_gdb_port) {
    two_threads_or_skip();
    check_gdb_port(for_two_threads());
}

// A place in the code holds whoever comes to it, also core 1 with translations of its own.
TEST(vita_machine_gdb_holds_core_1) {
    std::vector<MachineOptions> all{small()};
    if (two_threads_here())
        all.push_back(for_two_threads());
    for (const MachineOptions& options : all) {
        VitaMachine m(options);
        if (options.two_threads)
            m.set_two_threads(true);
        arm::Prog p = per_core_prologue();
        p.op(arm::cmp_imm(12, 1));
        const std::uint32_t sleeps = p.here();
        p.op(arm::kWfiNe);
        p.bne(sleeps);
        const std::uint32_t loop = p.here();
        p.op(arm::add_imm(0, 0, 1));
        p.b(loop);
        load_arm(m, p);
        start_releasing_cmep(m);
        GdbPort port(0, [](const std::string&) {});
        port.attached(m);
        std::vector<std::string> heard;
        std::atomic<bool> over = false;
        std::string failed;
        std::thread pc([&] {
            try {
                SmallGdb gdb(port.port());
                for (const std::string& ask :
                     std::vector<std::string>{"?", std::format("Z0,{:x},4", loop), "c", "Hg2", "pf", "D"})
                    heard.push_back(gdb.ask(ask));
            } catch (const std::exception& e) {
                failed = e.what();
            }
            over = true;
        });
        for (int i = 0; i < 100000 && !over; i++)
            m.run(20000);
        pc.join();
        port.detached();
        CHECK(failed.empty() && heard.size() == 6);
        CHECK(heard[1] == "OK" && heard[2].starts_with("T05thread:2;"));
        CHECK(heard[4] == std::format("{:02x}000000", loop));
    }
}

// A core changes the clock of all of them over and over, in the middle of core 1's turns. What core 1 has done by then
// took the time that it takes at the old clock. Whoever is a turn ahead or behind then does as much of it at the other
// clock, so each lasts for many turns.
TEST(vita_machine_two_threads_clock) {
    two_threads_or_skip();
    constexpr std::uint32_t kTimes = 20;
    constexpr std::uint32_t kLoops = 20'000;
    for (const unsigned who : {0u, 1u}) {
        std::array<double, 2> took{};
        for (const Threads threads : {Threads::Never, Threads::Always}) {
            VitaMachine m(for_two_threads(1'000'000));
            arm::Prog p = per_core_prologue();
            p.op(arm::cmp_imm(12, 2));
            const std::uint32_t to_sleep = p.here();
            p.op(0);  // bhs
            p.op(arm::cmp_imm(12, who));
            const std::uint32_t to_work = p.here();
            p.op(0);  // bne
            p.li(3, 0xE3103000);
            p.li(2, kTimes);
            const std::uint32_t again = p.here();
            for (const std::uint32_t clock : {14u, 3u}) {
                p.li(4, clock);
                p.op(arm::str(4, 3, 0));
                compute(p, kLoops);
            }
            p.op(arm::subs_imm(2, 2, 1));
            p.bne(again);
            p.words[to_sleep / 4] = arm::branch(0x2, to_sleep, p.here());
            p.op(arm::kWfi);
            p.words[to_work / 4] = arm::branch(arm::kNe, to_work, p.here());
            compute(p, who ? kLoops : 3 * kTimes * kLoops);  // core 1 is the last to be done
            p.op(arm::kWfi);
            load_arm(m, p);
            start_releasing_cmep(m);
            CHECK(run_on(m, threads, 20'000'000) == VitaMachine::End::Asleep && !m.cmep.diag.stopped());
            took[threads == Threads::Always] = static_cast<double>(m.scheduler.now());
        }
        CHECK(took[1] > took[0] * 0.98 && took[1] < took[0] * 1.02);
    }
}

// A debugger's look at all cores: nobody is in the middle of a turn. And it can have one thread for as long as it
// likes.
TEST(vita_machine_two_threads_stand_still) {
    two_threads_or_skip();
    VitaMachine m(for_two_threads());
    arm::Prog p = per_core_prologue();
    const std::uint32_t loop = p.here();
    p.op(arm::add_imm(0, 0, 1));
    p.op(0xE1A01000u);  // mov r1, r0
    p.b(loop);
    load_arm(m, p);
    start_releasing_cmep(m);
    unsigned looked = 0;
    unsigned two = 0;
    std::uint32_t last = 0;
    std::function<void()> look = [&] {
        m.stand_still();
        two += m.on_two_threads();
        const std::uint32_t n = m.core(1).reg(0);
        CHECK(n - m.core(1).reg(1) <= 1 && n >= last);
        last = n;
        if (++looked == 100)
            m.keep_one_thread(true);
        if (looked == 200)
            m.keep_one_thread(false);
        m.scheduler.schedule(3'000'000, look);
    };
    m.scheduler.schedule(3'000'000, look);
    m.set_two_threads(true);
    CHECK(m.run(20'000'000) == VitaMachine::End::Budget && !m.on_two_threads());
    CHECK(looked > 300 && two > looked - 110 && two <= looked - 100 && last > 1000);

    // The caches are for one thread, whoever wants two.
    looked = two = 0;
    m.time_arm_caches();
    CHECK(m.run(5'000'000) == VitaMachine::End::Budget && looked > 300 && two == 0);
}

// The turns after an event are short, and end at a branch like any others: a loop of 11
// instructions is not cut into eights.
TEST(vita_machine_close_turns) {
    VitaMachine m(small());
    arm::Prog p = per_core_prologue();
    p.op(arm::mov_imm(2, 200));
    const std::uint32_t again = p.here();
    p.op(arm::kSev);
    p.op(arm::mov_imm(3, 5));
    const std::uint32_t inner = p.here();
    for (int i = 0; i < 9; i++)
        p.op(arm::kNop);
    p.op(arm::subs_imm(3, 3, 1));
    p.bne(inner);
    p.op(arm::subs_imm(2, 2, 1));
    p.bne(again);
    p.op(arm::kWfi);
    load_arm(m, p);
    start_releasing_cmep(m);
    CHECK(m.run(3'000'000) == VitaMachine::End::Asleep && !m.cmep.diag.stopped());
    std::uint64_t turns = 0;
    std::uint64_t instructions = 0;
    for (unsigned n = 0; n < 4; n++) {
        turns += m.work().turns[1 + n];  // behind the Cmep's
        instructions += m.work().instructions[1 + n];
    }
    CHECK(instructions > 4 * 200 * 5 * 11 && turns <= 4 * 200 * 5);
}

// They last until every core that is awake has run the few instructions it takes to look, and not
// longer.
TEST(vita_machine_looked) {
    VitaMachine m(small());
    arm::Prog p = per_core_prologue();
    p.op(arm::mov_imm(2, 200));
    const std::uint32_t again = p.here();
    p.op(arm::cmp_imm(12, 0));
    const std::uint32_t to_rest = p.here();
    p.op(0);          // bne rest
    p.op(arm::kSev);  // only core 0's
    p.words[to_rest / 4] = arm::branch(arm::kNe, to_rest, p.here());
    p.op(arm::mov_imm(3, 32));
    const std::uint32_t inner = p.here();
    for (int i = 0; i < 9; i++)
        p.op(arm::kNop);
    p.op(arm::subs_imm(3, 3, 1));
    p.bne(inner);
    p.op(arm::subs_imm(2, 2, 1));
    p.bne(again);
    p.op(arm::kWfi);
    load_arm(m, p);
    start_releasing_cmep(m);
    CHECK(m.run(3'000'000) == VitaMachine::End::Asleep && !m.cmep.diag.stopped());
    std::uint64_t turns = 0;
    std::uint64_t instructions = 0;
    for (unsigned n = 0; n < 4; n++) {
        turns += m.work().turns[1 + n];
        instructions += m.work().instructions[1 + n];
    }
    // 330 instructions by 64 at a time are 5 turns and a bit, and looking takes one or two more.
    if (instructions < 4 * 200 * 32 * 11 || turns > 6000)
        throw TestFailure(std::to_string(turns) + " turns for " + std::to_string(instructions) + " instructions");
}

// An event that finds the other cores asleep, and none of them for an event, wakes nobody: the core
// that sends it goes on with its turn.
TEST(vita_machine_event_for_nobody) {
    VitaMachine m(small());
    arm::Prog p = per_core_prologue();
    p.op(arm::cmp_imm(12, 0));
    const std::uint32_t to_sleep = p.here();
    p.op(0);  // bne sleep
    p.op(arm::mov_imm(2, 250));
    const std::uint32_t again = p.here();
    p.op(arm::kSev);
    for (int i = 0; i < 9; i++)
        p.op(arm::kNop);
    p.op(arm::subs_imm(2, 2, 1));
    p.bne(again);
    p.words[to_sleep / 4] = arm::branch(arm::kNe, to_sleep, p.here());
    p.op(arm::kWfi);
    load_arm(m, p);
    start_releasing_cmep(m);
    CHECK(m.run(3'000'000) == VitaMachine::End::Asleep && !m.cmep.diag.stopped());
    if (m.work().instructions[1] < 250 * 12 || m.work().turns[1] > 40) {
        throw TestFailure(std::to_string(m.work().turns[1]) + " turns for " + std::to_string(m.work().instructions[1]) +
                          " instructions");
    }
}

// The guest's choice of clock, and its divider, from inside a slice: the instructions take their clocks
// at each, and a read of a device that is not one of the processor's own 0.2 us more.
TEST(vita_machine_arm_clock) {
    const auto time_of = [](std::uint32_t selector, std::uint32_t divider, std::uint64_t slice,
                            std::uint32_t device = 0) {
        MachineOptions o = small();
        o.arm_slice = slice;
        VitaMachine m(o);
        arm::Prog p = per_core_prologue();
        p.op(arm::cmp_imm(12, 0));
        p.bne(p.here() + 8);
        const std::uint32_t skip = p.here();
        p.op(0);  // b over the spin of the other three
        p.op(arm::kWfi);
        p.words[skip / 4 - 1] = arm::branch(arm::kNe, skip - 4, p.here() - 4);
        p.words[skip / 4] = arm::branch(arm::kAlways, skip, p.here());
        p.li(0, 0xE3103000);
        p.li(1, selector);
        p.li(2, divider);
        p.op(arm::str(1, 0, 0));
        p.op(arm::str(2, 0, 4));
        for (int i = 0; i < 1000; i++)
            p.op(arm::kNop);
        if (device) {
            p.li(0, device);
            for (int i = 0; i < 100; i++)
                p.op(arm::ldr(1, 0, 0));
        }
        p.op(arm::kWfi);
        load_arm(m, p);
        start_releasing_cmep(m);
        const VitaMachine::End end = m.run(1'000'000);
        if (m.cmep.diag.stopped())
            return Picoseconds{0};
        CHECK(end == VitaMachine::End::Asleep);
        return m.scheduler.now();
    };
    for (const std::uint64_t slice : {7u, 256u}) {
        const Picoseconds fast = time_of(14, 0, slice);
        const Picoseconds slow = time_of(7, 0, slice);
        const Picoseconds half = time_of(7, 8, slice);
        const Picoseconds clocks = (half - slow) / 3003;  // of a thousand `nop` in the kernel: one and its share each
        CHECK(clocks > 2200 && clocks < 2300 && half - slow == clocks * 3003);
        // The clock is chosen a few instructions before the divider.
        const auto fits = [clocks](Picoseconds more, Picoseconds ps) {
            return more >= clocks * ps && more < (clocks + 20) * ps;
        };
        CHECK(fits(slow - fast, 3003 - 2252));
        CHECK(half == time_of(7, 8, 1000));
        CHECK(time_of(8, 0, slice) == fast && time_of(10, 0, slice) == slow);
        for (const auto& [selector, ps] : {std::pair{12u, 8000}, {13u, 4000}})
            CHECK(fits(time_of(selector, 0, slice) - slow, ps - 3003));
        for (const std::uint32_t selector : {9u, 15u})
            CHECK(fits(slow - time_of(selector, 0, slice), 3003 - 2000));
        for (const std::uint32_t selector : {0u, 2u, 11u, 16u})
            CHECK(time_of(selector, 0, slice) == 0);  // nobody knows these
        CHECK(time_of(7, 16, slice) == 0);
        // The level 2 cache's controller, then a timer: 66 and 88 whole clocks make 0.2 us.
        const Picoseconds own = time_of(7, 0, slice, 0x1A00'2000);
        CHECK(own - slow > 200 * 3003 && own - slow < 250 * 3003);
        CHECK(time_of(7, 0, slice, 0xE20B'6000) - own == 100 * 66 * 3003);
        CHECK(time_of(14, 0, slice, 0xE20B'6000) - time_of(14, 0, slice, 0x1A00'2000) == 100 * 88 * 2252);
    }
    // What is due at a time comes after the same instruction, whatever the core waited for before.
    std::vector<std::uint64_t> first;
    for (const std::uint64_t slice : {1u, 7u, 256u, 4096u}) {
        MachineOptions o = small();
        o.arm_slice = slice;
        VitaMachine m(o);
        arm::Prog p = arm::park_other_cores();
        p.li(0, 0xE3103000);
        p.li(1, 14);
        p.op(arm::str(1, 0, 0));
        p.li(0, 0xE20B6000);
        p.li(2, 1000);
        const std::uint32_t loop = p.here();
        p.op(arm::ldr(1, 0, 0));
        for (int i = 0; i < 200; i++)
            p.op(arm::kNop);
        p.op(arm::subs_imm(2, 2, 1));
        p.bne(loop);
        p.op(arm::kWfi);
        load_arm(m, p);
        start_releasing_cmep(m);
        std::vector<std::uint64_t> then;
        for (unsigned n = 1; n <= 10; n++)
            m.scheduler.schedule(n * 77'700'000, [&] { then.push_back(m.core(0).instructions()); });
        CHECK(m.run(1'000'000) == VitaMachine::End::Asleep && !m.cmep.diag.stopped());
        CHECK(then.size() == 10 && then[9] > 100'000 && then[9] < 170'000);
        if (first.empty())
            first = then;
        CHECK(then == first);
    }
}

// Review Focus 2: nobody left to send the event.
TEST(vita_machine_deadlock_reported) {
    VitaMachine m(small());
    CHECK(m.where() == "the ARM cores are in reset");
    arm::Prog p = per_core_prologue();  // 5 instructions
    p.op(arm::add_lsl(15, 15, 12, 3));  // 0x14: to 0x1C + 8 * the number
    p.op(arm::kNop);
    for (int n = 0; n < 4; n++) {
        p.op(arm::kWfe);
        p.spin();
    }
    load_arm(m, p);
    start_releasing_cmep(m);
    CHECK(m.run(1'000'000) == VitaMachine::End::Asleep && !m.cmep.diag.stopped());
    CHECK(m.where() ==
          "core 0 asleep at 00000020, core 1 asleep at 00000028, core 2 asleep at 00000030, "
          "core 3 asleep at 00000038");
    // One that is not asleep is not called so.
    m.core(2).signal_event();
    CHECK(m.run(100) == VitaMachine::End::Budget);
    CHECK(m.where().find("core 1 asleep at 00000028, core 2 at 00000030, core 3 asleep") != std::string::npos);
}

// Review Focus 4: code one core has run and another replaces.
TEST(vita_machine_code_rewritten) {
    enum class Invalidate { All, Line, Nothing };
    // The routine at `run_at`, written again through `write_at`; the second result.
    const auto second_result = [](Addr run_at, Addr write_at, Invalidate how, bool fresh) {
        MachineOptions o = small();
        o.arm_fresh = fresh;
        VitaMachine m(o);
        arm::Prog p = per_core_prologue();
        p.li(0, 0x40001100);  // the flag
        p.li(1, run_at);
        p.li(2, write_at);
        p.op(arm::cmp_imm(12, 1));
        const std::uint32_t to_runner = p.here();
        p.op(0);  // beq: core 1's part
        p.op(arm::cmp_imm(12, 0));
        p.op(arm::kWfiNe);
        p.bne(p.here() - 4);
        wait_for(p, 0, 1);  // core 0
        p.li(3, arm::mov_imm(5, 2));
        p.op(arm::str(3, 2, 0));
        p.op(arm::kDsb);
        if (how == Invalidate::All) {
            p.op(arm::mcr15(3, 7, 1, 0));  // ICIALLUIS
        } else if (how == Invalidate::Line) {
            p.op(arm::mcr15(2, 7, 5, 1));  // ICIMVAU
        }
        tell(p, 0, 2);
        p.op(arm::kWfi);
        p.words[to_runner / 4] = arm::branch(arm::kEq, to_runner, p.here());
        p.op(arm::blx(1));  // core 1
        p.op(arm::str(5, 11, 0x40));
        tell(p, 0, 1);
        wait_for(p, 0, 2);
        p.op(arm::kIsb);
        p.op(arm::blx(1));
        p.op(arm::str(5, 11, 0x80));
        p.op(arm::kWfi);
        load_arm(m, p);
        put_word(m, run_at, arm::mov_imm(5, 1));
        put_word(m, run_at + 4, arm::kBxLr);
        start_releasing_cmep(m);
        CHECK(m.run(100'000) == VitaMachine::End::Asleep && !m.cmep.diag.stopped());
        CHECK(word_at(m, 0x40001044) == 1);
        return word_at(m, 0x40001084);
    };
    const std::pair<Addr, Addr> places[] = {{0x40003000, 0x40003000}, {0x1000, 0x1F001000}, {0x1F001000, 0x1000}};
    for (const auto& [run_at, write_at] : places) {
        CHECK(second_result(run_at, write_at, Invalidate::All, false) == 2);
        CHECK(second_result(run_at, write_at, Invalidate::Line, false) == 2);
        // Forgotten: the core may go on with what it has (1), or translate again for the
        // end of a count (2). arm_fresh always shows it.
        const std::uint32_t forgotten = second_result(run_at, write_at, Invalidate::Nothing, false);
        CHECK(forgotten == 1 || forgotten == 2);
        CHECK(second_result(run_at, write_at, Invalidate::Nothing, true) == 2);
    }
}

TEST(vita_machine_tlb_broadcast) {
    constexpr Addr l1 = 0x40004000;
    constexpr Addr l2 = 0x40008000;
    constexpr Addr page_a = 0x40010000;
    constexpr Addr page_b = 0x40011000;
    constexpr Addr va = 0x60000000;
    // TLB invalidate by address, for every core or for the one that does it.
    const auto second_result = [](bool everywhere) {
        VitaMachine m(small());
        for (const Addr section : {0x00000000u, 0x40000000u})
            put_word(m, l1 + 4 * (section >> 20), section | 0xC02);  // identity, read and write
        put_word(m, l1 + 4 * (va >> 20), l2 | 0x01);
        put_word(m, l2, page_a | 0x32);
        put_word(m, page_a, 0xAAAA);
        put_word(m, page_b, 0xBBBB);
        arm::Prog p = per_core_prologue();
        p.op(arm::cmp_imm(12, 2));
        p.words.push_back(arm::branch(11, p.here(), p.here() + 12));  // blt: cores 0 and 1 go on
        p.op(arm::kWfi);
        p.b(p.here() - 4);
        p.li(0, l1);
        p.op(arm::mcr15(0, 2, 0, 0));  // TTBR0
        p.op(arm::mov_imm(0, 1));
        p.op(arm::mcr15(0, 3, 0, 0));  // DACR: domain 0 a client
        p.op(arm::mrc15(0, 1, 0, 0));
        p.op(arm::orr_imm(0, 0, 1));
        p.op(arm::mcr15(0, 1, 0, 0));  // SCTLR.M
        p.op(arm::kIsb);
        p.li(0, 0x40001100);
        p.li(1, va);
        p.li(2, l2);
        p.op(arm::cmp_imm(12, 1));
        const std::uint32_t to_reader = p.here();
        p.op(0);            // beq: core 1's part
        wait_for(p, 0, 1);  // core 0
        p.li(3, page_b | 0x32);
        p.op(arm::str(3, 2, 0));
        p.op(arm::kDsb);
        p.op(arm::mcr15(1, 8, everywhere ? 3 : 7, 1));  // TLBIMVAIS or TLBIMVA
        tell(p, 0, 2);
        p.op(arm::kWfi);
        p.words[to_reader / 4] = arm::branch(arm::kEq, to_reader, p.here());
        p.op(arm::ldr(5, 1, 0));  // core 1
        p.op(arm::str(5, 11, 0x40));
        tell(p, 0, 1);
        wait_for(p, 0, 2);
        p.op(arm::ldr(5, 1, 0));
        p.op(arm::str(5, 11, 0x80));
        p.op(arm::kWfi);
        load_arm(m, p);
        start_releasing_cmep(m);
        CHECK(m.run(100'000) == VitaMachine::End::Asleep && !m.cmep.diag.stopped());
        CHECK(word_at(m, 0x40001044) == 0xAAAA);
        return word_at(m, 0x40001084);
    };
    CHECK(second_result(true) == 0xBBBB);
    CHECK(second_result(false) == 0xAAAA);
}

// What SKBL finds on the ARM's bus between 0x83 and 0x88, reached from ARM code.
// The blocks the kernel's core modules set up and leave alone, page by page.
TEST(vita_machine_set_up_blocks) {
    VitaMachine m(small());
    const auto takes = [&](Addr at, std::uint32_t value) {
        CHECK(m.arm_bus.write(at, 4, value) && !m.cmep.diag.stopped());
        CHECK(!m.cmep.bus.write(at, 4, value));
    };
    static_assert(armmap::long_timer0 == 0xE20B1000 && armmap::word_timer0 == 0xE20B7000 &&
                  armmap::vfp_interrupts == 0xE3320000);
    for (Addr n = 0; n < 5; n++) {
        for (Addr o : {0x00u, 0x04u, 0x08u, 0x0Cu, 0x10u, 0x14u, 0x1Cu})
            takes(armmap::long_timer0 + 0x1000 * n + o, 0);
        takes(armmap::long_timer0 + 0x1000 * n + 0x18, 3);
    }
    for (Addr n = 0; n < 8; n++) {
        for (Addr o : {0x00u, 0x04u, 0x08u, 0x0Cu})
            takes(armmap::word_timer0 + 0x1000 * n + o, 0);
        takes(armmap::word_timer0 + 0x1000 * n + 0x14, 3);
    }
    for (Addr n = 0; n < 4; n++) {
        takes(armmap::vfp_interrupts + 0x1000 * n, 0x87);
        takes(armmap::vfp_interrupts + 0x1000 * n + 0x100, 1);
        // The branches before a crash, which its report shows: none are kept, without watch_arm.
        std::uint32_t value = 0;
        CHECK(m.arm_bus.read(armmap::vfp_interrupts + 0x1000 * n + 0x100, 4, value) && value == 1);
        for (Addr o = 0x200; o < 0x400; o += 4)
            CHECK(m.arm_bus.read(armmap::vfp_interrupts + 0x1000 * n + o, 4, value) && value == 0);
    }
    takes(0xE0400904, 0xFFFF);
    for (Addr at : {0xE040090Cu, 0xE0400914u, 0xE040091Cu})
        takes(at, 0);
    for (Addr at : {armmap::vfp_interrupts + 0x200, armmap::vfp_interrupts + 0x4000, Addr{0xE20B0000}, Addr{0xE20BF000},
                    armmap::word_timer0 + 0x10, armmap::word_timer0 + 0x18})
        CHECK(!m.arm_bus.write(at, 4, 0));
}

// The branches and the floating-point exceptions of each core: a division by zero of its own.
TEST(vita_machine_watches_arm) {
    for (const bool watched : {true, false}) {
        VitaMachine m(small());
        if (watched)
            m.watch_arm();
        arm::Prog p = per_core_prologue();
        p.li(8, armmap::vfp_interrupts);
        p.op(arm::add_lsl(8, 8, 12, 12));
        p.li(9, 0x40002000);
        p.op(arm::add_lsl(9, 9, 12, 8));
        p.li(7, armmap::gic_distributor);
        p.li(0, 0x00F00000);
        p.op(0xEE01'0F50);  // mcr p15, 0, r0, c1, c0, 2: the coprocessors 10 and 11 are open
        p.op(arm::kIsb);
        p.li(0, 0x40000000);
        p.op(0xEEE8'0A10);  // vmsr fpexc, r0
        p.li(0, 0x3F800000);
        p.op(0xEE00'0A90);  // vmov s1, r0
        p.op(arm::mov_imm(3, 0));
        p.op(0xEE01'3A10);  // vmov s2, r3
        p.op(arm::mov_imm(1, 1));
        p.op(arm::mov_imm(2, 0x87));
        p.op(arm::str(2, 8, 0x000));
        p.op(arm::str(1, 8, 0x100));
        p.op(0xEE80'0A81);  // vdiv.f32 s0, s1, s2
        const std::uint32_t branch = p.here();
        p.b(branch + 4);
        p.op(arm::ldr(0, 8, 0x004));
        p.op(arm::str(0, 9, 0));
        p.op(arm::ldr(0, 7, 0x204));  // what is pending: 32 to 63
        p.op(arm::str(0, 9, 4));
        p.op(0xEEE1'3A10);  // vmsr fpscr, r3
        p.op(arm::str(1, 8, 0x004));
        p.op(arm::ldr(0, 8, 0x004));
        p.op(arm::str(0, 9, 8));
        p.op(arm::kWfi);
        load_arm(m, p);
        start_releasing_cmep(m);
        CHECK(m.run(100'000) == VitaMachine::End::Asleep && !m.cmep.diag.stopped());
        std::uint32_t pending = 0;
        CHECK(m.arm_bus.read(armmap::gic_distributor + 0x204, 4, pending) && (pending & 0xF0) == 0);
        for (Addr n = 0; n < 4; n++) {
            const Addr page = armmap::vfp_interrupts + 0x1000 * n;
            const Addr seen = 0x40002000 + 0x100 * n;
            CHECK(word_at(m, seen) == (watched ? 2u : 0u) && word_at(m, seen + 8) == 0);
            CHECK((word_at(m, seen + 4) >> (4 + n) & 1) == (watched ? 1u : 0u));
            std::uint32_t control = 0;
            std::uint32_t from = 0;
            std::uint32_t to = 0;
            std::uint32_t what = 0;
            CHECK(m.arm_bus.read(page + 0x100, 4, control) && m.arm_bus.read(page + 0x204, 4, from) &&
                  m.arm_bus.read(page + 0x208, 4, to) && m.arm_bus.read(page + 0x20C, 4, what));
            if (watched) {
                CHECK(control == 1 && from == branch && to == branch + 4 && what == 0x8000'0400);
            } else {
                CHECK(control == 1 && !from && !to && !what);
            }
        }
    }
}

// What nothing answers stops the run, or is told to the firmware: the registers, and the interrupt of the side that
// asked.
TEST(vita_machine_bus_errors) {
    for (const bool told : {true, false}) {
        VitaMachine m(small());
        if (told)
            m.report_bus_errors();
        arm::Prog p;
        p.li(9, 0x40002000);
        p.li(8, 0xE9000000);
        p.op(arm::ldr(0, 8, 4));
        p.op(arm::str(0, 9, 0));
        p.li(8, 0xEC040000);
        p.op(arm::ldr(0, 8, 0x60));
        p.op(arm::str(0, 9, 4));
        p.li(8, armmap::pervasive + 0x10000);
        p.op(arm::ldr(0, 8, 0xDD4));
        p.op(arm::str(0, 9, 8));
        p.li(8, armmap::gic_distributor);
        p.op(arm::ldr(0, 8, 0x204));  // what is pending: 32 to 63
        p.op(arm::str(0, 9, 12));
        // A DMA controller that is sent where nothing is
        p.li(8, 0xE3000000);
        p.li(0, 0x10000000);
        p.op(arm::str(0, 8, 0x04));
        p.op(arm::mov_imm(0, 4));
        p.op(arm::str(0, 8, 0x08));
        p.op(arm::mov_imm(0, 0x0C));
        p.op(arm::str(0, 8, 0x0C));
        p.op(arm::mov_imm(0, 1));
        p.op(arm::str(0, 8, 0x1C));
        p.op(arm::kWfi);
        load_arm(m, p);
        start_releasing_cmep(m);
        const VitaMachine::End end = m.run(100'000);
        if (!told) {
            CHECK(end != VitaMachine::End::Asleep && m.cmep.diag.stopped() &&
                  m.cmep.diag.report().kind == "bus fault" && !m.bus_errors());
            continue;
        }
        CHECK(end == VitaMachine::End::Asleep && !m.cmep.diag.stopped());
        CHECK(word_at(m, 0x40002000) == 0 && word_at(m, 0x40002004) == 0xE9000004 && word_at(m, 0x40002008) == 1 &&
              word_at(m, 0x4000200C) == 2);
        CHECK(m.bus_errors()->noted() > 4);  // of each core one, and the controller's
        std::uint32_t value = 0;
        // No device has a word where these registers are.
        for (const Addr first :
             {0xE3110000u, 0xE3100000u, 0xE3000000u, 0xE3010000u, 0xE5000000u, 0xE5010000u, 0xE0400000u,
              0xE0410000u, 0xE50C0000u, 0xE6008000u, 0xE600C000u, 0xE5888000u, 0xE588C000u, 0xE50D1000u,
              0xE580F000u, 0xE581F000u, 0xE20BF000u, 0xE8001000u, 0xEC000000u, 0xEC040000u}) {
            for (Addr at = first; at < first + 0x1000; at += 4)
                CHECK((!m.bus_errors()->read(at, 4, value) || !m.arm_bus.read(at, 4, value)));
        }
        // The bridges to the PSP's side answer for themselves.
        for (const Addr at :
             {0xE8000108u, 0xE800011Cu, 0xE8300008u, 0xE830002Cu, 0xE8300208u, 0xE8301008u, 0xE8301010u, 0xE830120Cu})
            CHECK((m.arm_bus.read(at, 4, value) && value == 0));
        CHECK(!m.cmep.diag.stopped());
        CHECK(m.bus_errors()->read(0xEC640060, 4, value) && value == 0x10000000 &&
              m.bus_errors()->read(0xE3110D94, 4, value) && value == 1u << 6);
        CHECK(m.arm_bus.read(armmap::gic_distributor + 0x204, 4, value) && (value & 3) == 3);
    }
}

// Every core has its own timer at the same address, and its own interrupt from it. A watchdog that nobody feeds stops
// the run.
// The snoop control unit says which cores take part in coherency: here all but core 2.
TEST(vita_machine_coherent_cores) {
    VitaMachine m(small());
    arm::Prog p;
    p.op(arm::mrc15(12, 0, 0, 5));
    p.op(arm::ands_imm(12, 12, 3));
    p.li(9, 0x40002000);
    p.op(arm::add_lsl(9, 9, 12, 4));
    p.op(arm::mov_imm(0, 0x41));
    p.op(arm::cmp_imm(12, 2));
    p.op(arm::branch(arm::kEq, p.here(), p.here() + 8));
    p.op(arm::mcr15(0, 1, 0, 1));
    p.op(arm::str(0, 9, 4));
    p.op(arm::cmp_imm(12, 0));
    p.op(arm::kWfiNe);
    for (std::uint32_t core = 1; core < 4; core++) {
        const std::uint32_t wait = p.here();
        p.op(arm::ldr(0, 9, 16 * core + 4));
        p.op(arm::tst_imm(0, 1));
        p.beq(wait);
    }
    p.li(8, armmap::scu);
    p.op(arm::ldr(0, 8, 0x04));
    p.op(arm::str(0, 9, 0));
    p.op(arm::mrc15(1, 0, 0, 5));
    p.op(arm::str(1, 9, 8));
    p.op(arm::kWfi);
    load_arm(m, p);
    start_releasing_cmep(m);
    CHECK(m.run(100'000) == VitaMachine::End::Asleep && !m.cmep.diag.stopped());
    CHECK(word_at(m, 0x40002000) == 0x55B3 && (word_at(m, 0x40002008) & 3) == 0);
}

TEST(vita_machine_private_timers) {
    for (const bool guards : {false, true}) {
        VitaMachine m(small());
        arm::Prog p;
        p.op(arm::mrc15(12, 0, 0, 5));
        p.op(arm::ands_imm(12, 12, 3));
        p.li(9, 0x40002000);
        p.op(arm::add_lsl(9, 9, 12, 4));
        p.li(8, armmap::private_timers);
        p.op(arm::add_imm(1, 12, 1));
        p.op(arm::mov_imm(0, 0));
        p.op(arm::add_lsl(0, 0, 1, 7));  // 128 ticks more for each
        p.op(arm::str(0, 8, 0x00));
        p.op(arm::mov_imm(0, 5));
        p.op(arm::str(0, 8, 0x08));
        const std::uint32_t wait = p.here();
        p.op(arm::ldr(0, 8, 0x0C));
        p.op(arm::tst_imm(0, 1));
        p.beq(wait);
        p.li(8, armmap::gic_distributor);
        p.op(arm::ldr(0, 8, 0x200));  // what is pending for this core
        p.op(arm::str(0, 9, 0));
        p.li(8, armmap::private_timers);
        p.op(arm::ldr(0, 8, 0x00));
        p.op(arm::str(0, 9, 4));
        if (guards) {
            p.op(arm::mov_imm(0, 200));
            p.op(arm::str(0, 8, 0x20));
            p.op(arm::mov_imm(0, 9));
            p.op(arm::str(0, 8, 0x28));
        }
        p.op(arm::kWfi);
        load_arm(m, p);
        start_releasing_cmep(m);
        const VitaMachine::End end = m.run(100'000);
        if (guards) {
            CHECK(m.cmep.diag.stopped() && m.cmep.diag.report().kind == "arm watchdog");
            continue;
        }
        CHECK(end == VitaMachine::End::Asleep && !m.cmep.diag.stopped());
        for (unsigned n = 0; n < 4; n++)
            CHECK(word_at(m, 0x40002000 + 16 * n) == 1u << 29 && word_at(m, 0x40002004 + 16 * n) == 128 * (n + 1));
    }
}

TEST(vita_machine_soc_map) {
    struct Access {
        Addr at;
        bool reads_back;
    };
    std::vector<Access> all = {
        {0xE6000090, true},
        {0xE6000094, true},
        {0xE5880000, true},
        {0xE58880A8, true},
        {0x80000000, true},
        {0x80FFFFFC, true},
        {0xE8000010, false},
        {0xE8301210, false},
        {0xE20B6000, true},
        {0xE20B6004, true},
        {0xE20B6008, false},
        {0xE20B600C, false},
        {0xEC560880, false},
        {0xEC560884, false},
        {0xEC560888, false},
        {0xEC56088C, false},
        {0xEC060480, false},
        {0xEC060484, false},
        {0xEC060488, true},
        {0xEC06048C, true},
        {0xEC0604A0, true},
        {0xEC0604A4, true},
        {0xEC0604A8, true},
        {0xEC0604AC, true},
        {0xE8301880, false},
        {0xE8301980, false},
        {0xE8301A80, false},
        {0xE8301B80, false},
        {0xE830180C, false},
        {0xE830190C, false},
        {0xE8301A0C, false},
        {0xE8301B0C, false},
        {0xE0400800, false},
        {0xE0400804, false},
        {0xE0400924, false},
        {0xE040092C, false},
        {0xE0400934, false},
        {0xE040093C, false},
        {0xE04E0400, false},
        {0xE04E0404, false},
        {armmap::pl310 + 0x104, true},
        {armmap::pervasive + 0x3C, true},
        {0xE50D1048, true},
        {0xE50D1050, true},
        {0xE50D10C0, true},
        {0xE50D10C4, true},
    };
    for (Addr n = 0; n < 6; n++) {
        all.push_back({0xEC070078 + n * 0x100000, false});
        all.push_back({0xEC07007C + n * 0x100000, false});
    }
    for (Addr dmac : {0xE3000000u, 0xE3010000u, 0xE5000000u, 0xE5010000u, 0xE0410000u, 0xE50C0000u}) {
        all.push_back({dmac + 0x100, false});
        all.push_back({dmac + 0x104, false});
    }
    VitaMachine m(small());
    arm::Prog p = arm::park_other_cores();
    p.li(3, 0x40001000);
    for (std::size_t i = 0; i < all.size(); i++) {
        p.li(0, all[i].at);
        // The keyring's second setting takes nothing else.
        p.li(1, all[i].at == 0xE04E0404 ? 0xFFFFFFFF : 0x5A000000 + static_cast<std::uint32_t>(i));
        p.op(arm::str(1, 0, 0));
        if (all[i].reads_back) {
            p.op(arm::ldr(2, 0, 0));
            p.op(arm::str(2, 3, static_cast<std::uint32_t>(4 * i)));
        }
    }
    p.op(arm::kWfi);
    p.li(0, 0xE8301210);
    const std::uint32_t reading = p.here();
    p.op(arm::ldr(1, 0, 0));
    load_arm(m, p);
    start_releasing_cmep(m);
    CHECK(m.run(100'000) == VitaMachine::End::Asleep && !m.cmep.diag.stopped());
    for (std::size_t i = 0; i < all.size(); i++)
        CHECK(word_at(m, 0x40001000 + static_cast<Addr>(4 * i)) == (all[i].reads_back ? 0x5A000000 + i : 0));
    // The first DDR controller is the Cmep's own, and the SonyRegbus is both sides'; the rest
    // the Cmep's bus does not have.
    std::uint32_t v = 0;
    CHECK(m.cmep.bus.read(cmepmap::ddrc + 0x90, 4, v) && v == 0x5A000000);
    for (const Access& a : all) {
        if (a.at >> 16 != cmepmap::ddrc >> 16 && a.at >> 20 != armmap::pervasive >> 20 &&
            a.at >> 12 != armmap::sonyregbus >> 12)
            CHECK(!m.cmep.bus.read(a.at, 4, v) && !m.cmep.bus.write(a.at, 4, 0));
    }
    // The bank ends where it says.
    CHECK(!m.arm_bus.read(0x81000000, 4, v));
    // Nobody has seen what these read as.
    m.core(0).set_irq(0, true);
    CHECK(m.run(100) == VitaMachine::End::Stopped);
    const StopReport& r = m.cmep.diag.report();
    CHECK(r.kind == "bus fault" && r.pc == reading && r.detail.find("core 0: ") == 0);
    CHECK(r.detail.find("grab") != std::string::npos);
}

// Something on the clock that comes back for ever and wakes nobody.
TEST(vita_machine_repeating_event_ends) {
    VitaMachine m(small());
    arm::Prog p = arm::park_other_cores();
    p.op(arm::kWfi);
    load_arm(m, p);
    start_releasing_cmep(m);
    CHECK(m.run(1000) == VitaMachine::End::Asleep);
    std::uint64_t fired = 0;
    std::function<void()> again = [&] {
        if (++fired < 50'000)  // or a run that never returns would not fail but hang
            m.scheduler.schedule(1000, again);
    };
    m.scheduler.schedule(1000, again);
    CHECK(m.run(1000) == VitaMachine::End::Budget);
    CHECK(fired >= 999 && fired <= 1001);
}

// ---------------------------------------------------------------- the run command

// The Cmep's part of a made-up second loader: it leaves `program` at the start of the
// scratch buffer, where a released ARM core starts. Uses r1, r2.
void emit_arm_program(Asm& a, const arm::Prog& program) {
    a.li(r1, cmepmap::secure_ram0);
    for (std::size_t i = 0; i < program.words.size(); i++) {
        a.li(r2, program.words[i]);
        a.sw16(r2, static_cast<int>(4 * i), r1);
    }
}

// An ARM program that shows `codes` on the progress display and sleeps. `pause_before`
// (an index into codes, or -1) puts some thousands of instructions before that code,
// so that it falls in a later slice than the one before it.
arm::Prog arm_progress_program(const std::vector<unsigned>& codes, int pause_before = -1) {
    arm::Prog p = arm::park_other_cores();
    p.li(0, armmap::gpio0);
    for (std::size_t i = 0; i < codes.size(); i++) {
        if (static_cast<int>(i) == pause_before) {
            p.li(2, 3000);
            const std::uint32_t loop = p.here();
            p.op(arm::subs_imm(2, 2, 1));
            p.bne(loop);
        }
        p.li(1, codes[i] << 16);
        p.op(arm::str(1, 0, 8));
    }
    p.op(arm::kWfi);
    return p;
}

struct Ran {
    int status = -1;
    std::vector<std::string> lines;
    bool has(const std::string& part) const { return index_of(part) >= 0; }
    int index_of(const std::string& part) const {
        for (std::size_t i = 0; i < lines.size(); i++) {
            if (lines[i].find(part) != std::string::npos)
                return static_cast<int>(i);
        }
        return -1;
    }
    std::size_t count(const std::string& part) const {
        std::size_t n = 0;
        for (const std::string& line : lines)
            n += line.find(part) != std::string::npos;
        return n;
    }
};

Ran run_made_up_loader(const Asm& code, const std::function<void(RunRequest&)>& change = {}) {
    const MachineKeys keys = fake_machine_keys();
    const Bytes body = whole_blocks(code.bytes());
    const Installed in(&body);
    RunRequest request;
    request.max_instructions = 100000;
    request.swap_smi_modulus = false;  // the made-up loader holds no SMI modulus
    request.machine = small();
    if (change)
        change(request);
    Ran result;
    request.out = [&](const std::string& line) { result.lines.push_back(line); };
    result.status = run_second_loader(*in.dev, in.console, keys, request);
    return result;
}

// A made-up second loader: shows 0x40, leaves the ARM its program, writes `mailbox`
// (as the real one ends: 0x604 over the word it found, then 0x700), lets the ARM go
// and sleeps for good.
Asm loader_releasing(const arm::Prog& program, const std::vector<std::uint32_t>& mailbox = {0x605, 0x700}) {
    Asm a(cmepmap::sram);
    a.li(r1, cmepmap::gpio0);
    a.li(r2, 0x00400000);
    a.sw16(r2, 8, r1);
    emit_arm_program(a, program);
    a.li(r1, cmepmap::mailbox);
    for (std::uint32_t w : mailbox) {
        a.li(r2, w);
        a.sw(r2, r1);
    }
    emit_release(a);
    a.sleep();
    return a;
}

void run_command_tests(bool exit_status_only) {
    const auto run = [](const Asm& code, const std::function<void(RunRequest&)>& change = {}) {
        return run_made_up_loader(code, change);
    };
    const auto mailbox_then_sleep = [](std::initializer_list<std::uint32_t> words) {
        Asm a(cmepmap::sram);
        a.li(r1, cmepmap::mailbox);
        for (std::uint32_t w : words) {
            a.li(r2, w);
            a.sw(r2, r1);
        }
        a.sleep();
        return a;
    };
    const std::string success = "second_loader reported success: the ARM is released to run the kernel boot loader";
    // The exit status says one thing: did the run get as far as this build is known to
    // get (kLastKnownProgress), without second_loader reporting failure.
    static_assert(kLastKnownProgress == 0xA9);
    {
        const Ran ok = run(loader_releasing(arm_progress_program({0x81, 0x82, 0xA9})));
        CHECK(ok.status == 0);
        // Each code with the processor that showed it, the Cmep's first.
        const int c40 = ok.index_of("cmep: progress: 0x40");
        const int a81 = ok.index_of("arm0: progress: 0x81");
        const int a82 = ok.index_of("arm0: progress: 0x82");
        const int a83 = ok.index_of("arm0: progress: 0xa9");
        CHECK(c40 > 0 && c40 < a81 && a81 < a82 && a82 < a83);
        CHECK(ok.count("progress: ") == 4 && !ok.has("arm0: progress: 0x40") && !ok.has("cmep: progress: 0x8"));
        CHECK(ok.has(success) && ok.has("mailbox word 00000700"));
        // Asleep: where each core is, for the case that they should not be.
        CHECK(ok.has("core 0 asleep at ") && ok.has(", core 3 asleep at 0000000c"));
        CHECK(ok.lines.back().find("reached 0xa9") == 0 && ok.lines.back().find("asleep") != std::string::npos);

        // The ARM stops showing codes at 0x82: not as far as this build gets.
        const Ran early = run(loader_releasing(arm_progress_program({0x81, 0x82})));
        CHECK(early.status == 1 && early.has(success) && early.has("arm0: progress: 0x82") &&
              !early.has("progress: 0xa9"));
        CHECK(early.lines.back().find("0x82") != std::string::npos &&
              early.lines.back().find("arm0") != std::string::npos);
        CHECK(early.lines.back().find("0xa9") != std::string::npos);  // and what it was expected to reach

        // second_loader's word of success alone is not the end any more: the ARM has to get there.
        const Ran no_arm = run(mailbox_then_sleep({0x605, 0x700}));
        CHECK(no_arm.status == 1 && no_arm.has(success) && no_arm.has("mailbox word 00000700"));
        CHECK(no_arm.lines.back().find("no progress code") != std::string::npos);
        CHECK(run(mailbox_then_sleep({0x604})).status == 1);

        // Failure, in any order with anything else, is failure: also when the ARM got to 0xA9.
        const arm::Prog all = arm_progress_program({0x81, 0x82, 0xA9});
        for (const auto& words :
             std::vector<std::vector<std::uint32_t>>{{0x609}, {0x609, 0x700}, {0x605, 0x609}, {0x60D}}) {
            const Ran bad = run(loader_releasing(all, words));
            CHECK(bad.status == 1 && bad.has("arm0: progress: 0xa9") &&
                  bad.lines.back() == "the loader reported failure");
            Asm a(cmepmap::sram);
            a.li(r1, cmepmap::mailbox);
            for (std::uint32_t w : words) {
                a.li(r2, w);
                a.sw(r2, r1);
            }
            a.sleep();
            const Ran held = run(a);
            CHECK(held.status == 1 && held.lines.back() == "the loader reported failure");
        }
        // However many words follow the success word, a failure word among them counts.
        {
            Asm a(cmepmap::sram);
            a.li(r1, cmepmap::mailbox);
            a.li(r2, 0x605);
            a.sw(r2, r1);
            a.li(r2, 0x700);
            for (int i = 0; i < 70; i++)
                a.sw(r2, r1);
            a.li(r2, 0x609);
            a.sw(r2, r1);
            a.sleep();
            const Ran late = run(a);
            CHECK(late.status == 1 && late.lines.back() == "the loader reported failure");
        }
        // Neither word is not a report of failure, and 0xA9 is what counts.
        CHECK(run(mailbox_then_sleep({})).status == 1 && run(mailbox_then_sleep({0x700})).status == 1);
        CHECK(run(loader_releasing(all, {})).status == 0 && run(loader_releasing(all, {0x600})).status == 0);

        // 0xA9 and then a stop: the stop is beyond what this build models, and is shown.
        arm::Prog beyond = arm_progress_program({0x81, 0x82, 0xA9});
        beyond.words.pop_back();  // the wfi
        beyond.li(3, 0x1D001000);
        beyond.op(arm::ldr(4, 3, 0));
        beyond.op(arm::kWfi);
        const Ran past = run(loader_releasing(beyond));
        CHECK(past.status == 0 && past.has("stopped beyond what this build models: ") && past.has("core 0"));
        CHECK(past.has("1d001000") && past.has("last device accesses:"));
        CHECK(past.lines.back().find("reached 0xa9") == 0 && past.lines.back().find("stopped") != std::string::npos);
        // The same stop before 0xA9 is a failure, and says where.
        arm::Prog before = arm_progress_program({0x81, 0x82});
        before.words.pop_back();
        before.li(3, 0x1D001000);
        before.op(arm::ldr(4, 3, 0));
        const Ran short_of = run(loader_releasing(before));
        CHECK(short_of.status == 1 && short_of.has("stopped after ") && !short_of.has("beyond what this build models"));
        CHECK(short_of.has("core 0") && short_of.lines.back().find("0x82") != std::string::npos);
        // 0xA9 and still running at the limit: reached all the same.
        arm::Prog spins = arm_progress_program({0x81, 0x82, 0xA9});
        spins.words.pop_back();
        spins.spin();
        // The PC at the USB cable has the time the run was given, not the host's.
        struct Pc : UsbDriver {
            void attached(UsbLink& /*link*/, const UsbDescriptors& /*device*/, Port /*port*/) override {}
            void detached() override {}
            Step step() override { return Step::Idle; }
            std::size_t moved() const override { return 0; }
        };
        std::int64_t pc_time = 0;
        const Ran on = run(loader_releasing(spins), [&](RunRequest& r) {
            r.max_instructions = 20000;
            r.machine.cp_clock.seconds = 1'790'000'000;
            r.usb = [&](Scheduler&, const UsbLog&, std::int64_t now) {
                pc_time = now;
                return std::make_unique<Pc>();
            };
        });
        CHECK(pc_time == 1'790'000'000);
        CHECK(on.status == 0 && on.has("still running after ") && on.lines.back().find("reached 0xa9") == 0);
        // A Cmep that stops, or spins, before the ARM is let go.
        Asm s2(cmepmap::sram);
        s2.li(r1, cmepmap::mailbox);
        s2.li(r2, 0x605);
        s2.sw(r2, r1);
        s2.li(r1, cmepmap::pervasive + 0x4018);
        s2.lw(r2, r1);
        s2.sleep();
        CHECK(run(s2).status == 1);
        Asm s3(cmepmap::sram);
        s3.li(r1, cmepmap::mailbox);
        s3.li(r2, 0x605);
        s3.sw(r2, r1);
        s3.label("spin");
        s3.bra("spin");
        CHECK(run(s3, [](RunRequest& r) { r.max_instructions = 5000; }).status == 1);
    }
    if (exit_status_only)
        return;
    const auto hello = [] {
        Asm a(cmepmap::sram);
        a.li(r1, cmepmap::uart0);
        for (char c : std::string("hi\n")) {
            a.movi8(r3, c);
            a.sw16(r3, 0x70, r1);
        }
        return a;
    };
    {
        Asm a = hello();
        a.sleep();
        const Ran r = run(a);
        // Asleep without a word about success is not success.
        CHECK(r.status == 1 && r.lines.size() == 6);
        CHECK(r.lines[1] == "the communication processor's clock is at 2026-01-01 00:00:00 UTC");
        CHECK(r.lines[0].find("stage 0") == 0 && r.lines[2] == "cmep: uart: hi");
        CHECK(r.lines[3].find("asleep after 9 instructions") != std::string::npos && r.has("mailbox word 00000001"));
        CHECK(r.lines[4] == "the loader went to sleep without reporting success or failure");
        CHECK(r.lines[5].find("no progress code") != std::string::npos);
        // With the channel traced the text still comes once, with its source.
        const Ran traced = run(a, [](RunRequest& q) { q.trace = parse_trace_channels("uart,mmio"); });
        CHECK(traced.status == 1 && traced.count("uart: hi") == 1 && traced.has("cmep: uart: hi"));
        CHECK(traced.has("W32 e2030070"));
    }
    {
        // Text from the ARM on the same port is the ARM's.
        arm::Prog p = arm::park_other_cores();
        p.li(0, armmap::uart0);
        for (char c : std::string("yo\n")) {
            p.op(arm::mov_imm(1, static_cast<std::uint32_t>(c)));
            p.op(arm::str(1, 0, 0x70));
        }
        p.op(arm::kWfi);
        Asm a = hello();
        emit_arm_program(a, p);
        emit_release(a);
        a.sleep();
        const Ran r = run(a);
        const int cmep = r.index_of("cmep: uart: hi");
        const int arm0 = r.index_of("arm0: uart: yo");
        CHECK(r.status == 1 && cmep > 0 && cmep < arm0 && r.count("uart: ") == 2);
    }
    {
        // The loader's own failure report: 0x608 in the mailbox word, then sleep.
        Asm a(cmepmap::sram);
        a.li(r1, cmepmap::mailbox);
        a.lw(r2, r1);
        a.or3(r2, r2, 0x608);
        a.sw(r2, r1);
        a.sleep();
        const Ran r = run(a);
        CHECK(r.status == 1 && r.has("mailbox word 00000609") && r.has("reported failure"));
    }
    {
        Asm a(cmepmap::sram);
        a.label("spin");
        a.addi(r1, 1);
        a.bra("spin");
        const Ran r = run(a, [](RunRequest& q) { q.max_instructions = 5000; });
        CHECK(r.status == 1 && r.has("still running after 5000 instructions"));
    }
    {
        // A stop is a failure, and says where.
        Asm a(cmepmap::sram);
        a.li(r1, cmepmap::pervasive + 0x4018);
        a.lw(r2, r1);
        a.sleep();
        const Ran r = run(a);
        CHECK(r.status == 1 && r.has("unmapped access at pc 00040008") && r.has("e3104018"));
    }
    {
        // --arm-slice reaches the machine: the same codes at any slice, and 0 is refused.
        const Asm a = loader_releasing(arm_progress_program({0x81, 0x82, 0xA9}, 2));
        const Ran one = run(a, [](RunRequest& q) { q.arm_slice = 1; });
        const Ran big = run(a, [](RunRequest& q) { q.arm_slice = 4096; });
        CHECK(one.status == 0 && big.status == 0 && one.count("arm0: progress: ") == 3 &&
              big.count("arm0: progress: ") == 3);
        CHECK(throws<std::invalid_argument>([&] { run(a, [](RunRequest& q) { q.arm_slice = 0; }); }));
        if (two_threads_here()) {
            const Ran two = run(a, [](RunRequest& q) {
                q.machine.two_threads = true;
                q.machine.two_threads_after = 0;
                q.two_threads_from = 0;
            });
            CHECK(two.status == 0 && two.count("arm0: progress: ") == 3);
        }
        CHECK(throws<std::invalid_argument>(
            [&] { run(a, [](RunRequest& q) { q.machine.two_threads = q.arm_caches = true; }); }));
    }
    CHECK(parse_trace_channels("").empty() && parse_trace_channels("event,,mmio").size() == 2);
    CHECK(parse_trace_channels("arm") == std::vector<Channel>{Channel::Arm});
    CHECK(parse_trace_channels("irq") == std::vector<Channel>{Channel::Irq});
    CHECK(throws<std::invalid_argument>([] { parse_trace_channels("mmio,keys"); }));
    using Interpreted = RunRequest::Interpreted;
    CHECK(parse_interpreted("") == Interpreted{} && parse_interpreted("mep") == Interpreted{.mep = true} &&
          parse_interpreted("syscon") == Interpreted{.syscon = true});
    CHECK((parse_interpreted("mixers,mep") == Interpreted{.mep = true, .mixers = true}) &&
          parse_interpreted("motion") == Interpreted{.motion = true} &&
          parse_interpreted("psp") == Interpreted{.psp = true} &&
          parse_interpreted("gpu") == Interpreted{.gpu = true} &&
          (parse_interpreted("all") == Interpreted{true, true, true, true, true, true}));
    CHECK(throws<std::invalid_argument>([] { parse_interpreted("mep,arm"); }));
    // With the swap asked for and no modulus in the image, nothing runs.
    {
        const MachineKeys keys = fake_machine_keys();
        const Bytes body = whole_blocks(hello().bytes());
        const Installed in(&body);
        RunRequest request;
        request.machine = small();
        std::vector<std::string> lines;
        request.out = [&](const std::string& line) { lines.push_back(line); };
        CHECK(throws<FormatError>([&] { run_second_loader(*in.dev, in.console, keys, request); }));
        CHECK(lines.empty());
    }
}

// Review Focus 5: --until ends the run at a progress code, and the exit status says
// whether that code was shown.
TEST(run_command_until) {
    // Some thousands of instructions lie between 0x82 and 0xA9: more than a slice.
    const Asm a = loader_releasing(arm_progress_program({0x81, 0x82, 0xA9}, 2));
    const Ran whole = run_made_up_loader(a);
    CHECK(whole.status == 0 && whole.has("arm0: progress: 0xa9"));

    const Ran at82 = run_made_up_loader(a, [](RunRequest& r) { r.until = 0x82; });
    CHECK(at82.status == 0 && at82.has("arm0: progress: 0x82") && !at82.has("progress: 0xa9"));
    CHECK(at82.lines.back().find("0x82 appeared") == 0);
    // A code of the Cmep's ends the run as well, before the ARM has shown anything.
    const Ran at40 = run_made_up_loader(a, [](RunRequest& r) { r.until = 0x40; });
    CHECK(at40.status == 0 && at40.has("cmep: progress: 0x40") && !at40.has("arm0: progress"));

    const Ran never = run_made_up_loader(a, [](RunRequest& r) { r.until = 0x99; });
    CHECK(never.status == 1 && never.has("arm0: progress: 0xa9"));  // 0xA9 is not what was asked for
    CHECK(never.lines.back().find("0x99 never appeared") == 0);
    // Nor does second_loader's failure word matter to it, either way.
    const Asm failing = loader_releasing(arm_progress_program({0x81, 0x82, 0xA9}, 2), {0x609});
    CHECK(run_made_up_loader(failing, [](RunRequest& r) { r.until = 0x82; }).status == 0);
    // The code shown, and then a stop in the same slice: it appeared.
    arm::Prog stops = arm_progress_program({0x81, 0x82});
    stops.words.pop_back();
    stops.li(3, 0x1D001000);
    stops.op(arm::ldr(4, 3, 0));
    const Ran stopped = run_made_up_loader(loader_releasing(stops), [](RunRequest& r) { r.until = 0x82; });
    CHECK(stopped.status == 0 && stopped.lines.back().find("0x82 appeared") == 0);

    // What --until takes: one byte, in hex or decimal.
    CHECK(parse_progress_code("0x82") == 0x82 && parse_progress_code("0X83") == 0x83 &&
          parse_progress_code("131") == 0x83);
    CHECK(parse_progress_code("0") == 0 && parse_progress_code("0xff") == 0xFF && parse_progress_code("255") == 255);
    for (const char* bad :
         {"0x1FF", "256", "banana", "", "0x", "-1", "+3", " 5", "5 ", "0x8g", "82h", "1e2", "99999999999999999999"})
        CHECK(throws<std::invalid_argument>([&] { parse_progress_code(bad); }));
}

// --arm-fresh: the same run unless the guest runs code it has not invalidated.
TEST(run_command_arm_fresh) {
    // A routine in the scratch buffer gives the code to show. Core 0 calls it, writes it
    // again through the buffer's other address, forgets to invalidate, and calls again.
    const auto program = [](bool invalidate) {
        arm::Prog p = arm::park_other_cores();
        const auto show = [&p] {
            p.op(arm::blx(1));  // r5 = the code
            p.li(0, armmap::gpio0);
            p.op(0xE1A05805u);  // mov r5, r5, lsl #16
            p.op(arm::str(5, 0, 8));
        };
        compute(p, 1000);  // the others begin meanwhile: that drops changed code for all
        p.li(1, 0x1000);
        p.li(2, 0x1F001000);
        p.li(3, arm::mov_imm(5, 0x81));
        p.op(arm::str(3, 1, 0));
        p.li(3, arm::kBxLr);
        p.op(arm::str(3, 1, 4));
        show();
        p.li(3, arm::mov_imm(5, 0xA9));
        p.op(arm::str(3, 2, 0));
        if (invalidate)
            p.op(arm::mcr15(3, 7, 5, 0));  // ICIALLU
        compute(p, 1000);                  // into another turn: that is where fresh begins
        p.li(3, 0x00020000);               // a different code in between
        p.li(0, armmap::gpio0);
        p.op(arm::str(3, 0, 8));
        show();
        p.op(arm::kWfi);
        return loader_releasing(p);
    };
    const auto fresh = [](RunRequest& r) { r.arm_fresh = true; };
    const Ran right = run_made_up_loader(program(true));
    const Ran right_fresh = run_made_up_loader(program(true), fresh);
    CHECK(right.status == 0 && right.has("arm0: progress: 0xa9") && right_fresh.lines == right.lines);
    const Ran wrong = run_made_up_loader(program(false));
    const Ran wrong_fresh = run_made_up_loader(program(false), fresh);
    CHECK(wrong.status == 1 && !wrong.has("progress: 0xa9"));
    CHECK(wrong_fresh.status == 0 && wrong_fresh.has("arm0: progress: 0xa9"));
}

// The boot has got as far as a code when core 0 shows it: the others show the same ones,
// some of them earlier.
TEST(pace_follows_the_clock) {
    using namespace std::chrono_literals;
    constexpr Picoseconds ms = 1'000'000'000;
    Pace pace;
    CHECK(pace.wait(700 * ms, 5000ms) == 0ms);  // whenever it begins, that is on time
    CHECK(pace.wait(716 * ms, 5004ms) == 12ms);
    CHECK(pace.wait(732 * ms, 5032ms) == 0ms);
    // A little late: it may make up for that.
    CHECK(pace.wait(748 * ms, 5088ms) == 0ms && pace.wait(764 * ms, 5090ms) == 0ms &&
          pace.wait(796 * ms, 5092ms) == 4ms);
    // Half a second late: it goes on from there, and only the slack is made up for.
    CHECK(pace.wait(812 * ms, 5612ms) == 0ms);
    CHECK(pace.wait(912 * ms, 5612ms) == 50ms);
    // The machine slept, and its clock went on in one step.
    CHECK(pace.wait(1912 * ms, 5662ms) == 1000ms);
    CHECK(pace.wait(9000 * ms, 6662ms) == 0ms && pace.wait(9010 * ms, 6662ms) == 10ms);
}

// Pictures and speed for the window's title: of the last second, told with the pictures or without.
TEST(window_rates) {
    using namespace std::chrono_literals;
    constexpr Picoseconds ms = 1'000'000'000;
    RunRates rates;
    CHECK(!rates.tell(700 * ms, 5000ms) && rates.text().empty());  // it begins anywhere
    // At full speed, with a picture for each 1/60 of a second.
    unsigned news = 0;
    for (unsigned n = 1; n <= 57; n++) {
        rates.add_picture();
        news += rates.tell(700 * ms + n * 1000 * ms / 60, 5000ms + n * 1000ms / 60);
    }
    CHECK(news == 1 && rates.text() == "60 FPS / 100% Speed");
    // No pictures, and only half the speed: nothing is new until a second is over.
    CHECK(!rates.tell(1800 * ms, 6200ms) && rates.text() == "60 FPS / 100% Speed");
    CHECK(rates.tell(2650 * ms, 7950ms) && rates.text() == "0 FPS / 50% Speed");
    for (unsigned n = 0; n < 45; n++)
        rates.add_picture();
    CHECK(rates.tell(6650 * ms, 9450ms) && rates.text() == "30 FPS / 267% Speed");
}

TEST(input_script_reads) {
    const auto steps = parse_input_script(
        "# a walk through the menu\n"
        "4000 press cross   # held\r\n"
        "\n"
        "4250 release cross\n"
        "5000 push circle\n"
        "5050 stick right 0 255\n"
        "3000 tap 959 543\n"
        "4000 touch 10 20\n"
        "4250 lift\n"
        "6000 cable in\n"
        "7000 cable out\n");
    const Picoseconds ms = 1'000'000'000;
    CHECK(steps.size() == 9);
    const Picoseconds times[] = {3000, 3100, 4000, 4250, 5000, 5050, 5100, 6000, 7000};
    for (std::size_t n = 0; n < steps.size(); n++)
        CHECK(steps[n].at == times[n] * ms);
    CHECK(steps[0].controls.front[0] == (Controls::Finger{true, 1918, 1086}) && !steps[1].controls.front[0].down);
    CHECK(steps[2].controls.buttons == button::cross && steps[2].controls.front[0] == (Controls::Finger{true, 20, 40}));
    CHECK(steps[3].controls.buttons == 0 && !steps[3].controls.front[0].down);
    CHECK(steps[5].controls.buttons == button::circle &&
          steps[5].controls.sticks == (std::array<std::uint8_t, 4>{0x80, 0x80, 0, 255}));
    CHECK(steps[6].controls.buttons == 0 && steps[6].controls.sticks[3] == 255);
    CHECK(!steps[6].controls.usb_cable && steps[7].controls.usb_cable && !steps[8].controls.usb_cable);
    CHECK(parse_input_script("").empty());
    // The network's adapter, which may be in from the start.
    Controls in;
    in.network_adapter = true;
    const auto plugs = parse_input_script("1000 lift\n2000 network out\n3000 network in\n", in);
    CHECK(plugs.size() == 3 && plugs[0].controls.network_adapter && !plugs[1].controls.network_adapter &&
          plugs[2].controls.network_adapter);
    CHECK(!parse_input_script("1000 lift")[0].controls.network_adapter);
    // The charger and the battery: a battery made as full as it was before counts too.
    const auto charge =
        parse_input_script("1000 battery 15\n2000 charger in\n3000 battery 15\n4000 charger out\n5000 battery 100\n");
    CHECK(charge.size() == 5 && charge[0].controls.battery == (Controls::Charge{15, 1}) && !charge[0].controls.charger);
    CHECK(charge[1].controls.battery == charge[0].controls.battery && charge[1].controls.charger &&
          charge[2].controls.battery == (Controls::Charge{15, 2}));
    CHECK(charge[2].controls.charger && !charge[3].controls.charger &&
          charge[4].controls.battery == (Controls::Charge{100, 3}));
    for (const char* bad :
         {"10 battery", "10 battery 101", "10 battery -1", "10 charger", "10 charger up", "press cross", "10 press",
          "10 press crosses", "10 tap 960 0", "10 tap 1", "10 dance", "10 lift 3", "-1 lift", "10 stick up 1 1",
          "10 cable", "10 cable up", "10 network", "10 network off", "99999999999 lift"}) {
        bool refused = false;
        try {
            (void)parse_input_script(std::string("1 lift\n") + bad);
        } catch (const std::invalid_argument& e) {
            refused = std::string(e.what()).starts_with("line 2: ");
        }
        CHECK(refused);
    }
}

// Headphones or a headset: there is one socket for both.
TEST(input_script_keyboard) {
    const auto steps = parse_input_script("100 type a B/\n900 key enter\n");
    using Keys = Controls::Keys;
    CHECK(steps.size() == 10 && steps[0].controls.keys == Keys({0, {0x04}}) && steps[1].controls.keys == Keys{});
    CHECK(steps[2].controls.keys == Keys({0, {0x2C}}) && steps[4].controls.keys == Keys({2, {0x05}}));
    CHECK(steps[6].controls.keys == Keys({0, {0x38}}) && steps[8].controls.keys == Keys({0, {0x28}}));
    CHECK(steps[9].controls.keys == Keys{} && steps[9].at == 1'000'000'000'000);
    CHECK(throws<std::invalid_argument>([] { parse_input_script("100 type \xC3\xB1"); }));
    CHECK(throws<std::invalid_argument>([] { parse_input_script("100 type"); }));
    CHECK(throws<std::invalid_argument>([] { parse_input_script("100 key any"); }));
    Keys keys;
    for (const unsigned place : {0u, 1u, 2u, 3u, 4u, 5u, 6u, 0x7Eu})
        typed_keys::press(keys, mac_keys::usage(place), true);
    CHECK(keys == Keys({0, {0x04, 0x16, 0x07, 0x09, 0x0B, 0x0A}}));
    typed_keys::press(keys, mac_keys::usage(0), false);
    typed_keys::press(keys, mac_keys::usage(0x7E), true);
    CHECK(keys.down[0] == 0x52 && typed_keys::held(true, false, true) == 5);
    // A PC's: the same keys, by other places. 0x48 is the number pad's 8, or the arrow.
    CHECK(pc_keys::usage(0x1E, false) == 0x04 && pc_keys::usage(0x2C, false) == 0x1D);
    CHECK(pc_keys::usage(0x1C, false) == 0x28 && pc_keys::usage(0x58, false) == 0x45);
    CHECK(pc_keys::usage(0x48, false) == 0x60 && pc_keys::usage(0x48, true) == 0x52);
    CHECK(!pc_keys::usage(0x2A, false) && !pc_keys::usage(0x59, false) && !pc_keys::usage(0x5B, true));
}

TEST(input_script_headphones) {
    const auto steps = parse_input_script(
        "1000 headphones in\n2000 headphones out\n3000 headset in\n4000 headphones in\n5000 headset in\n6000 headset "
        "out\n7000 lift\n");
    const Jack wanted[] = {Jack::headphones, Jack::empty, Jack::headset, Jack::headphones,
                           Jack::headset,    Jack::empty, Jack::empty};
    CHECK(steps.size() == std::size(wanted));
    for (std::size_t n = 0; n < steps.size(); n++)
        CHECK(steps[n].controls.jack == wanted[n]);
    for (const char* bad : {"1 headphones", "1 headphones up", "1 headset", "1 headset off", "1 headphone in"})
        CHECK(throws<std::invalid_argument>([&] { (void)parse_input_script(bad); }));
    // The key takes out what is in, and else puts headphones in.
    Plugs plugs(false, false);
    Controls keys;
    Controls now;
    const auto press = [&] {
        keys.jack = keys.jack == Jack::empty ? Jack::headphones : Jack::empty;
        return plugs.press(keys, now);
    };
    CHECK(plugs.press(keys, now).empty() && now.jack == Jack::empty);
    CHECK(press().empty() && now.jack == Jack::headphones && plugs.press(keys, now).empty() &&
          now.jack == Jack::headphones);
    CHECK(press().empty() && now.jack == Jack::empty);
    now.jack = Jack::headset;  // a script put it in
    CHECK(press().empty() && now.jack == Jack::empty && press().empty() && now.jack == Jack::headphones);
}

// Several fingers, on the front and on the back; without a number it is the first on the front.
TEST(input_script_fingers) {
    using Finger = Controls::Finger;
    const auto steps = parse_input_script(
        "1000 touch 10 20\n1100 touch 30 40 finger 2\n1200 touch 480 54 back\n1300 touch 959 444 back finger 4\n"
        "1400 touch 5 6 finger 6\n1500 lift\n1600 lift finger 2\n1700 lift back finger 4\n1800 lift finger 1 "
        "back\n1900 lift finger 6\n"
        "2000 tap 100 200 back finger 3\n");
    CHECK(steps.size() == 12);
    const Controls& all = steps[4].controls;
    CHECK(all.front[0] == (Finger{true, 20, 40}) && all.front[1] == (Finger{true, 60, 80}) && !all.front[2].down &&
          all.front[5] == (Finger{true, 10, 12}));
    CHECK(all.back[0] == (Finger{true, 960, 108}) && !all.back[1].down && all.back[3] == (Finger{true, 1918, 888}));
    CHECK(!steps[5].controls.front[0].down && steps[5].controls.front[1].down && !steps[6].controls.front[1].down &&
          steps[6].controls.back[3].down);
    CHECK(!steps[7].controls.back[3].down && steps[7].controls.back[0].down && !steps[8].controls.back[0].down &&
          steps[8].controls.front[5].down);
    CHECK(!steps[9].controls.front[5].down);
    CHECK(steps[10].controls.back[2] == (Finger{true, 200, 400}) && steps[10].at == 2'000'000'000'000 &&
          !steps[11].controls.back[2].down);
    for (const char* bad :
         {"1 touch 1 2 finger", "1 touch 1 2 finger 0", "1 touch 1 2 finger 7", "1 touch 1 100 back finger 5",
          "1 touch 1 100 front", "1 touch 1 53 back", "1 touch 1 445 back", "1 lift back finger 5", "1 lift finger 2 3",
          "1 touch 1 100 back back", "1 lift finger 1 finger 2"})
        CHECK(throws<std::invalid_argument>([&] { (void)parse_input_script(bad); }));
}

// The mouse is a finger on the front, or on the back; Ctrl makes a second one, opposite.
TEST(mouse_is_fingers) {
    using Finger = Controls::Finger;
    Controls c;
    MouseFingers mouse;
    mouse.move(c, 100, 200, false);  // no button is down
    CHECK(c == Controls{});
    mouse.press(false);
    mouse.move(c, 100, 200, false);
    CHECK(c.front[0] == (Finger{true, 100, 200}) && !c.front[1].down && !c.back[0].down);
    mouse.move(c, 960, 500, true);
    CHECK(c.front[0] == (Finger{true, 960, 500}) && c.front[1] == (Finger{true, 959, 587}));
    mouse.move(c, 0, 0, true);
    CHECK(c.front[1] == (Finger{true, 1919, 1087}));
    mouse.move(c, 5, 6, false);  // Ctrl is let go
    CHECK(c.front[0].down && !c.front[1].down);
    mouse.move(c, 5, 6, true);
    mouse.lift(c);
    CHECK(!c.front[0].down && !c.front[1].down);
    mouse.move(c, 7, 8, true);
    CHECK(!c.front[0].down);
    mouse.press(true);
    mouse.move(c, 1919, 1087, true);  // the pad on the back ends before the picture does
    CHECK(c.back[0] == (Finger{true, 1919, 889}) && c.back[1] == (Finger{true, 0, 108}) && !c.front[0].down);
    mouse.lift(c);
    CHECK(!c.back[0].down && !c.back[1].down);
    CHECK(mouse.turn());  // now it is on the back without being asked for, and on the front if it is
    mouse.press(false);
    mouse.move(c, 5, 200, false);
    CHECK(c.back[0].down && !c.front[0].down);
    CHECK(!mouse.turn());  // not for a finger that is there
    mouse.move(c, 6, 200, false);
    CHECK(c.back[0] == (Finger{true, 6, 200}) && !c.front[0].down);
    mouse.lift(c);
    mouse.press(false);
    mouse.move(c, 5, 200, false);
    CHECK(c.front[0].down && !c.back[0].down);
}

// The buttons below the window's picture: in the middle, none over another, and found where they are.
TEST(window_buttons) {
    for (const int dpi : {96, 144, 192}) {
        const int least = button_bar::kLeastWidth * dpi / 96;
        const int height = button_bar::kHeight * dpi / 96;
        for (const int width : {least, 960 * dpi / 96, 3001}) {
            int before = 0;
            for (unsigned n = 0; n < button_bar::kItems.size(); n++) {
                const button_bar::Box box = button_bar::place(n, width, 500, dpi);
                CHECK(box.left > before && box.right < width && box.top > 500 && box.bottom < 500 + height);
                CHECK(button_bar::at(box.left, box.top, width, 500, dpi) == n &&
                      button_bar::at(box.right - 1, box.bottom - 1, width, 500, dpi) == n);
                CHECK(!button_bar::at(box.right, box.top, width, 500, dpi) &&
                      !button_bar::at(box.left, box.top - 1, width, 500, dpi));
                before = box.right;
            }
            CHECK(std::abs(button_bar::place(0, width, 0, dpi).left - (width - before)) <= 3);
        }
    }
    std::vector<std::uint32_t> buttons;
    for (const button_bar::Item& item : button_bar::kItems) {
        if (item.what == button_bar::What::Console)
            buttons.push_back(item.button);
    }
    CHECK((buttons == std::vector{button::power, button::ps, button::select, button::start}));
}

TEST(window_screenshots) {
    const std::filesystem::path dir = scratch_dir("window_screenshots");
    const std::vector<std::uint32_t> pixels = {0xFF0000FF, 0xFF00FF00, 0xFFFF0000, 0xFFFFFFFF};
    std::set<std::filesystem::path> names;
    for (unsigned n = 0; n < 5; n++) {  // some of them within the same thousandth
        const std::filesystem::path file = keep_screenshot(dir, 2, 2, pixels);
        CHECK(file.parent_path() == dir / "VitaEMU" && read_file(file) == png_file(2, 2, pixels));
        names.insert(file);
    }
    CHECK(names.size() == 5);
    CHECK(throws<std::runtime_error>([&] { (void)keep_screenshot(dir, 960, 544, {}); }));
}

// A controller beside the keys: its buttons join theirs, and a stick that is not at rest goes before them.
TEST(gamepad_joins_keys) {
    using gamepads::Pad;
    Controls keys;
    keys.buttons = button::cross;
    keys.sticks = {0, 0x80, 0x80, 255};
    keys.back[1] = {true, 5, 200};
    CHECK(gamepads::with(keys, {}) == keys);
    Pad pad;
    pad.buttons = button::l;
    pad.sticks = {3000, -2000, 32767, 0};  // the left one is only worn
    pad.back[0] = {true, 700, 300};
    const Controls both = gamepads::with(keys, pad);
    CHECK(both.buttons == (button::cross | button::l) &&
          both.sticks == (std::array<std::uint8_t, 4>{0, 0x80, 255, 0x80}));
    CHECK(both.back[0] == pad.back[0] && both.back[1] == keys.back[1]);
    const auto left = [](int x, int y) {
        Pad p;
        p.sticks = {x, y, 0, 0};
        const Controls c = gamepads::with({}, p);
        CHECK(c.sticks[2] == 0x80 && c.sticks[3] == 0x80);
        return std::array<int, 2>{c.sticks[0], c.sticks[1]};
    };
    CHECK(left(-32767, 0) == (std::array{0, 0x80}) && left(0, 32767) == (std::array{0x80, 255}) &&
          left(32767, 32767) == (std::array{255, 255}));
    CHECK(left(4000, 0) == (std::array{0x80, 0x80}) && left(4500, 0)[0] > 0x80 &&
          left(4500, 0)[0] < 0x84);  // it begins gently
    CHECK(left(-18432, 0)[0] == 64 && left(18432, 0)[0] == 191);
}

TEST(gamepad_xbox) {
    using gamepads::xbox;
    CHECK(xbox(0, 0, 0, {}) == gamepads::Pad{} && xbox(0x1000, 0, 0, {}).buttons == button::cross &&
          xbox(0x8001, 0, 0, {}).buttons == (button::triangle | button::up));
    CHECK(xbox(0x2130, 0, 0, {}).buttons == (button::circle | button::l | button::start | button::select));
    CHECK(xbox(0, 255, 63, {}).buttons == button::l2 && xbox(0, 0, 64, {}).buttons == button::r2);
    CHECK(xbox(0x0400, 0, 0, {}).buttons == button::ps && xbox(0x00C0, 0, 0, {}).buttons == button::ps &&
          xbox(0x0040, 0, 0, {}).buttons == button::l3);
    CHECK(button::on_handheld(button::l2 | button::l3 | button::cross) == (button::l | button::cross) &&
          button::on_handheld(button::r2 | button::r3) == button::r && button::on_handheld(button::ps) == button::ps);
    CHECK(xbox(0, 0, 0, {-32768, 32767, 100, -32768}).sticks == (std::array{-32767, -32767, 100, 32767}));
}

TEST(gamepad_sony) {
    using gamepads::sony;
    constexpr std::uint16_t kFour = 0x09CC;
    constexpr std::uint16_t kSense = 0x0CE6;
    // The parts of a report, at the places where each kind has them.
    const auto report = [](std::size_t size, std::uint8_t id, std::size_t sticks, std::size_t buttons,
                           std::size_t touch) {
        std::vector<std::uint8_t> r(size);
        r[0] = id;
        r[sticks] = 0;
        r[sticks + 1] = 255;
        r[sticks + 2] = 128;
        r[sticks + 3] = 127;
        r[buttons] = 0x20 | 3;
        r[buttons + 1] = 0x22;
        r[buttons + 2] = 0xF9;  // cross, right and down; R1, options; PS beside a counter
        if (touch) {
            const std::uint8_t fingers[] = {0x05, 0x34, 0x12, 0x00, 0x86, 1, 1, 1};  // x 0x234, y 1; the second is up
            std::ranges::copy(fingers, r.begin() + static_cast<std::ptrdiff_t>(touch));
        }
        return r;
    };
    const auto read = [](std::uint16_t product, const std::vector<std::uint8_t>& r) {
        const auto pad = sony(product, r);
        CHECK(pad &&
              pad->buttons == (button::cross | button::right | button::down | button::r | button::start | button::ps));
        CHECK(pad->sticks[0] == -32767 && pad->sticks[1] == 32767 && std::abs(pad->sticks[2]) < 200 &&
              std::abs(pad->sticks[3]) < 200);
        return *pad;
    };
    for (const auto& [product, r] : {std::pair{kFour, report(64, 0x01, 1, 5, 35)},
                                     {kFour, report(547, 0x11, 3, 7, 37)},
                                     {kSense, report(64, 0x01, 1, 8, 33)},
                                     {kSense, report(78, 0x31, 2, 9, 34)}}) {
        const auto pad = read(product, r);
        CHECK(pad.back[0] == (Controls::Finger{true, 0x234, Controls::kBackTop}) && !pad.back[1].down);
    }
    // By Bluetooth they begin with a short one, as long as it is and as Windows fills it up.
    for (const auto& [product, size] : {std::pair{kFour, 10u}, {kFour, 547u}, {kSense, 10u}, {kSense, 78u}})
        CHECK(!read(product, report(size, 0x01, 1, 5, 0)).back[0].down);
    // The touch pad's far corner is the back pad's.
    auto far = report(64, 0x01, 1, 8, 33);
    far[34] = 0x7F;
    far[35] = 0x77;
    far[36] = 0x43;  // 1919, 1079
    CHECK(sony(kSense, far)->back[0] == (Controls::Finger{true, 1919, Controls::kBackBottom}));
    // Eight ways and none
    auto way = report(64, 0x01, 1, 5, 35);
    way[6] = way[7] = 0;
    const std::uint32_t ways[] = {button::up,
                                  button::up | button::right,
                                  button::right,
                                  button::right | button::down,
                                  button::down,
                                  button::down | button::left,
                                  button::left,
                                  button::left | button::up,
                                  0};
    for (unsigned n = 0; n < 9; n++) {
        way[5] = static_cast<std::uint8_t>(n);
        CHECK(sony(kFour, way)->buttons == ways[n]);
    }
    CHECK(!sony(0x0268, way) && !sony(kFour, {}) && !sony(kFour, std::vector<std::uint8_t>{1, 2, 3}) &&
          !sony(kFour, report(78, 0x31, 2, 9, 34)) && !sony(kSense, std::vector<std::uint8_t>(20, 0x31)));
}

// The USB cable or the network's adapter, by an input script and by the keys.
TEST(connector_takes_one_plug) {
    CHECK(Plugs(false, true).network_at_first());
    CHECK(!Plugs(true, true).network_at_first() && !Plugs(false, false).network_at_first() &&
          !Plugs(true, false).network_at_first());
    const auto fits = [](Plugs plugs, const char* script) {
        Controls start;
        start.network_adapter = plugs.network_at_first();
        return !throws<std::invalid_argument>([&] { plugs.check(parse_input_script(script, start)); });
    };
    CHECK(fits({false, false}, "1 lift") && fits({true, false}, "1 cable in") &&
          fits({false, true}, "1 network out\n2 network in"));
    CHECK(!fits({false, true}, "1 cable in") && !fits({false, false}, "1 cable in") &&
          !fits({true, false}, "1 network in"));
    CHECK(fits({true, true}, "1 cable in\n2 cable out\n3 network in") &&
          !fits({true, true}, "1 cable in\n2 network in"));

    // A key pressed changes over what `keys` says; held or let go, nothing.
    Controls keys;
    Controls now;
    Plugs both(true, true);
    const auto cable = [&] {
        keys.usb_cable = !keys.usb_cable;
        return both.press(keys, now);
    };
    const auto adapter = [&] {
        keys.network_adapter = !keys.network_adapter;
        return both.press(keys, now);
    };
    CHECK(both.press(keys, now).empty() && !now.usb_cable && !now.network_adapter);
    CHECK(cable().empty() && now.usb_cable && both.press(keys, now).empty() && now.usb_cable);
    CHECK(!adapter().empty() && now.usb_cable && !now.network_adapter);
    CHECK(cable().empty() && !now.usb_cable && !now.network_adapter);  // the one that was refused stays out
    CHECK(adapter().empty() && now.network_adapter);
    CHECK(!cable().empty() && !now.usb_cable && now.network_adapter);
    CHECK(adapter().empty() && !now.network_adapter && !now.usb_cable);

    // In from the start: the first press takes it out.
    Plugs alone(false, true);
    keys = {};
    now = {};
    now.network_adapter = alone.network_at_first();
    keys.network_adapter = true;
    CHECK(alone.press(keys, now).empty() && !now.network_adapter);
    keys.usb_cable = true;
    CHECK(!alone.press(keys, now).empty() && !now.usb_cable);
    Plugs none(false, false);
    CHECK(!none.press(keys, now).empty() && !now.usb_cable && !now.network_adapter);
}

// --seconds ends the run on the machine's clock, however much is left to do; --picture
// writes nothing for a panel that is off.
TEST(run_command_ends_in_time) {
    arm::Prog p = arm::park_other_cores();
    p.op(arm::branch(arm::kAlways, p.here(), p.here()));
    const Asm forever = loader_releasing(p);
    const auto limited = [&](std::uint64_t ms) {
        return run_made_up_loader(forever, [&](RunRequest& r) {
            r.time_limit = ms * 1'000'000'000;
            r.max_instructions = UINT64_MAX;
        });
    };
    CHECK(limited(2).status == 1 && limited(2).lines == limited(2).lines && limited(2).lines != limited(3).lines);

    const fs_path file = std::filesystem::temp_directory_path() / "vitaemu-no-picture.png";
    std::filesystem::remove(file);
    const Ran dark = run_made_up_loader(forever, [&](RunRequest& r) {
        r.time_limit = 1'000'000'000;
        r.picture_file = file;
    });
    CHECK(dark.has("the panel shows nothing: no picture was written") && !std::filesystem::exists(file));
}

// A sleeping console in a file: it comes back as it was, and only over what it went to sleep on.
TEST(sleeping_console_file) {
    namespace fs = std::filesystem;
    const fs::path file = fs::temp_directory_path() / "vitaemu-sleeping-console";
    SleepingConsole console;
    const auto ram = [](std::size_t size) { return std::make_shared<Ram>(size, Ram::Kind::Gated); };
    console.memory = {ram(0x100000), ram(0x4000), ram(0x20000)};
    const auto put = [](Ram& r, std::size_t at, std::uint8_t v) { r.bytes()[at] = v; };
    put(*console.memory.dram, 0, 1);  // the first page, two in the middle that touch, the last one
    put(*console.memory.dram, 0x5FFF, 2);
    put(*console.memory.dram, 0x6000, 3);
    put(*console.memory.dram, 0xFFFFF, 4);
    put(*console.memory.video_ram, 0x10001, 5);
    console.syscon = {9, 8, 7};
    console.cp_clock = {1'800'000'000, 3600};
    SleepsOver over{};
    over[31] = 1;
    write_sleeping_console(file, console, over);
    fs::path unfinished = file;
    unfinished += ".new";
    CHECK(fs::file_size(file) < 0x8000 && !fs::exists(unfinished));
    const SleepingConsole back = read_sleeping_console(file, over);
    CHECK(back.syscon == console.syscon && back.cp_clock.seconds == 1'800'000'000 && back.cp_clock.difference == 3600);
    for (const auto memory : {&KeptMemory::dram, &KeptMemory::dram2, &KeptMemory::video_ram})
        CHECK(std::ranges::equal((back.memory.*memory)->bytes(), (console.memory.*memory)->bytes()));

    CHECK(throws<FormatError>([&] { (void)read_sleeping_console(file, SleepsOver{}); }));
    CHECK(throws<FormatError>([&] { (void)read_sleeping_console(fs::path(file) += ".none", over); }));
    const Bytes whole = read_file(file);
    const auto refused = [&](const Bytes& bytes) {
        write_file(file, bytes);
        return throws<FormatError>([&] { (void)read_sleeping_console(file, over); });
    };
    CHECK(!refused(whole));
    for (const std::size_t size :
         {std::size_t{0}, std::size_t{10}, std::size_t{60}, whole.size() / 2, whole.size() - 1})
        CHECK(refused(Bytes(whole.begin(), whole.begin() + size)));
    Bytes other = whole;
    other.push_back(0);
    CHECK(refused(other));
    for (const std::size_t at :
         {std::size_t{70}, whole.size() / 2, whole.size() - 1}) {  // one bit of its clock, a memory, the sum
        other = whole;
        other[at] ^= 1;
        CHECK(refused(other));
    }
    // A piece that would lie outside: the first one's place, behind the header, the syscon and the size.
    other = whole;
    wr64(other, 16 + 8 + 32 + 16 + 8 + 3 + 8, 0xFF000);
    wr64(other, 16 + 8 + 32 + 16 + 8 + 3 + 16, 0x2000);
    CHECK(refused(other));
    fs::remove(file);
}

// Whoever holds the run to a clock hears of each second, picture or not, and changes nothing.
TEST(run_command_tells_its_time) {
    arm::Prog p = arm::park_other_cores();
    p.op(arm::branch(arm::kAlways, p.here(), p.here()));
    std::vector<Picoseconds> told;
    const auto ran = [&](bool tell) {
        return run_made_up_loader(loader_releasing(p), [&](RunRequest& r) {
            r.time_limit = 1'010'000'000'000;
            r.max_instructions = UINT64_MAX;
            if (tell)
                r.pace = [&told](Picoseconds time) { told.push_back(time); };
        });
    };
    CHECK(ran(true).lines == ran(false).lines);
    CHECK(told.size() == 1 && told[0] >= 1'000'000'000'000 && told[0] < 1'001'000'000'000);
}

TEST(run_command_counts_core_0) {
    const auto program = [](unsigned core_0_shows) {
        arm::Prog p = per_core_prologue();
        p.op(arm::cmp_imm(12, 0));
        p.li(0, armmap::gpio0);
        p.li(1, 0x00A90000);
        p.words.push_back(arm::branch(arm::kNe, p.here(), p.here() + 12));
        p.li(1, core_0_shows << 16);
        p.op(arm::str(1, 0, 8));
        p.op(arm::kWfi);
        return loader_releasing(p);
    };
    const Ran others = run_made_up_loader(program(0x82));
    CHECK(others.status == 1 && others.has("arm1: progress: 0xa9") &&
          others.lines.back().find("did not reach 0xa9") == 0);
    CHECK(run_made_up_loader(program(0xA9)).status == 0);
}

// --trace arm: what the core itself does, as ArmCore tells it.
TEST(run_command_arm_trace) {
    // A value the program holds in a register throughout: a trace of what the core does
    // (where it sleeps, which exception it took) never shows what it computes with.
    const auto with_marker = [](arm::Prog p) {
        const std::uint32_t last = p.words.back();
        p.words.pop_back();
        p.li(5, 0xCAFEF00D);
        p.op(last);
        return p;
    };
    const Asm sleeper = loader_releasing(with_marker(arm_progress_program({0x81, 0x82, 0xA9})));
    const Ran plain = run_made_up_loader(sleeper);
    CHECK(plain.status == 0 && !plain.has("leave reset") && !plain.has("sleep: wfi"));

    const Ran r = run_made_up_loader(sleeper, [](RunRequest& q) { q.trace = parse_trace_channels("arm"); });
    CHECK(r.status == 0 && r.lines.size() == plain.lines.size() + 5);  // the release and four wfi
    const int out = r.index_of("  arm: the four cores leave reset");
    const int first = r.index_of("arm0: progress: 0x81");
    const int last = r.index_of("arm0: progress: 0xa9");
    const int wfi = r.index_of("  arm0: sleep: wfi at ");
    CHECK(out > 0 && out < first && first < last && last < wfi);
    CHECK(r.count("leave reset") == 1 && r.count("sleep: wfi") == 4 && r.count("arm3: sleep: wfi") == 1 &&
          !r.has("core 0: "));
    // An exception is told too: svc goes to the vector at 8, inside the same program.
    arm::Prog p = arm_progress_program({0x81});
    p.words.back() = 0xEF000000;  // svc 0 in place of the wfi
    const Ran svc = run_made_up_loader(loader_releasing(with_marker(p)), [](RunRequest& q) {
        q.trace = parse_trace_channels("arm");
        q.max_instructions = 3000;
    });
    CHECK(svc.has("  arm0: exception: ") && svc.count("leave reset") == 1);
    for (const Ran* result : {&r, &svc}) {
        for (const std::string& line : result->lines)
            CHECK(lower(line).find("cafef00d") == std::string::npos);
    }
}

// ---- the PSP side

constexpr Addr kPspVideo = 0x20000000, kPspResult = 0x40001000, kPspRom = 0x40020000, kPspBuffer = 0x40040000;
constexpr std::uint32_t kPspColour = 0xFF3366CC, kPspChallenge = 0x0BADF00D;

// Stores a word at an address. Uses r2 and r3.
void put(arm::Prog& p, std::uint32_t at, std::uint32_t value) {
    p.li(2, at);
    p.li(3, value);
    p.op(arm::str(3, 2, 0));
}
// Sleeps until the interrupt handler has counted `count` (in r6).
void wait_interrupts(arm::Prog& p, std::uint32_t count) {
    p.op(0xF10C0080u);  // cpsid i
    const std::uint32_t look = p.here();
    p.op(0xF1080080u);  // cpsie i
    p.op(arm::kNop);
    p.op(0xF10C0080u);
    p.op(arm::cmp_imm(6, static_cast<std::uint8_t>(count)));
    const std::uint32_t out = p.here();
    p.op(0);
    p.op(arm::kWfi);
    p.b(look);
    p.words[out / 4] = arm::branch(arm::kEq, out, p.here());
}

// What the driver does to start the PSP, in an ARM program of our own, with our own code
// in the SRAM where Sony's boot program would go: compat clock and power, banks, SRAM, the
// LCD DMA, the lines, reset. Then it answers the core's mail and takes its picture.
arm::Prog psp_driver(std::size_t rom_words) {
    constexpr std::uint32_t pv = armmap::pervasive;
    arm::Prog p;
    p.b(0x60);
    pad_to(p, 0x18);
    p.b(0x20);
    pad_to(p, 0x20);
    p.op(arm::ldr(7, 1, 0x0C));
    p.op(arm::str(7, 1, 0x10));
    p.op(arm::add_imm(6, 6, 1));
    p.op(kReturnFromInterrupt);
    pad_to(p, 0x60);
    p.op(arm::mrc15(12, 0, 0, 5));
    p.op(arm::ands_imm(12, 12, 3));
    const std::uint32_t park = p.here();
    p.op(arm::kWfiNe);
    p.bne(park);
    p.li(0, armmap::gic_distributor);
    p.li(1, armmap::gic_cpu);
    put(p, armmap::gic_distributor + 0xC10, 0xAAAAAAAA);  // 64 to 79 are edges
    put(p, armmap::gic_distributor + 0x844, 0x01010101);  // 68 to 71 for core 0
    put(p, armmap::gic_distributor + 0x444, 0xA0A0A0A0);
    put(p, armmap::gic_distributor + 0x108, 1u << 4);  // 68: line 4
    put(p, armmap::gic_cpu + 4, 0xF8);
    put(p, armmap::gic_cpu, 1);
    put(p, armmap::gic_distributor, 1);
    // Power, clock: still held.
    put(p, pv + 0x30C4, 0);
    put(p, pv + 0x2020, 0);
    put(p, pv + 0x02FC, 1);
    put(p, pv + 0x31E0, 0x0A);
    put(p, pv + 0x1020, 1);
    put(p, pv + 0x30A0, 1);
    put(p, pv + 0x30C0, 1);
    put(p, pv + 0x02FC, 0);
    put(p, pv + 0x2020, 3);
    const std::uint32_t bank[4] = {0, 0x1000000, 0x1000000, 0x3000000};
    for (unsigned n = 0; n < 4; n++)
        put(p, armmap::grab + 0x120 + 4 * n, (kPspVideo + bank[n]) | 1);
    // The boot program and the challenge, into the SRAM.
    put(p, armmap::sonyregbus + 4, 4);
    p.li(4, kPspRom);
    p.li(5, armmap::psp_sram);
    p.li(8, static_cast<std::uint32_t>(rom_words));
    const std::uint32_t copy = p.here();
    p.op(arm::ldr(3, 4, 0));
    p.op(arm::str(3, 5, 0));
    p.op(arm::add_imm(4, 4, 4));
    p.op(arm::add_imm(5, 5, 4));
    p.op(arm::subs_imm(8, 8, 1));
    p.bne(copy);
    put(p, armmap::psp_sram + 0xFC0, kPspChallenge);
    put(p, armmap::sonyregbus + 4, 0);
    // The LCD DMA, with the values its driver writes.
    const std::pair<Addr, std::uint32_t> writes[] = {
        {0x24, 0xFF0000}, {0x28, 0}, {0xC0, 0},          {0x34, 480},       {0x38, 0},
        {0x3C, 272},      {0x40, 0}, {0x4C, kPspBuffer}, {0x78, 0},         {0x84, 0},
        {0x50, 2048},     {0x94, 2}, {0x98, 1},          {0xC0, 0x1000000}, {0x04, 1}};
    for (const auto& [at, value] : writes)
        put(p, armmap::psp_lcd_dma + at, value);
    put(p, armmap::psp_lines + 0x80 + 4 * 7, 1);  // line 7 is let through
    // Go.
    put(p, pv + 0x2020, 0);
    put(p, pv + 0x1020, 0);
    put(p, pv + 0x02FC, 0);
    put(p, pv + 0x2020, 3);
    wait_interrupts(p, 1);
    put(p, armmap::sonyregbus + 4, 10);
    p.li(4, armmap::psp_sram + 0x800);
    p.op(arm::ldr(3, 4, 0));
    p.li(5, kPspResult);
    p.op(arm::str(3, 5, 0));
    p.op(arm::str(7, 5, 4));
    put(p, armmap::psp_sram + 0x840, kPspColour);
    put(p, armmap::psp_lines + 4 * 7, 1);
    wait_interrupts(p, 2);
    p.li(4, kPspBuffer + 271 * 2048 + 479 * 4);
    p.op(arm::ldr(3, 4, 0));
    p.li(5, kPspResult);
    p.op(arm::str(3, 5, 8));
    show_code_and_number(p, 0x40);
    p.op(arm::kWfi);
    return p;
}

void load_psp_test(VitaMachine& m) {
    const Bytes rom = pspprograms::console_boot();
    CHECK(rom.size() <= 0x800);
    CHECK(m.arm_bus.write_block(kPspRom, rom));
    load_arm(m, psp_driver(rom.size() / 4));
    start_releasing_cmep(m);
}

// The whole of stage 7: the PSP core runs our program, talks to the ARM through the SRAM
// and the lines both ways, and its picture arrives in the ARM's memory. The same whatever
// the slices are.
// `timed`: with VitaMachine::time_psp, which changes when things happen, and not what. Returns what its core ran.
std::uint64_t psp_with_arm(bool timed) {
    std::string first;
    std::uint64_t ran = 0;
    for (const std::uint64_t slice : {1u, 256u, 4096u}) {
        MachineOptions o = small();
        o.arm_slice = slice;
        VitaMachine m(o);
        if (timed)
            m.time_psp();
        load_psp_test(m);
        const VitaMachine::End end = m.run(200'000'000, 0x40);
        if (m.cmep.diag.stopped())
            throw TestFailure("stopped: " + m.cmep.diag.report().kind + ": " + m.cmep.diag.report().detail);
        CHECK(end == VitaMachine::End::Reached);
        CHECK(word_at(m, kPspResult) == ~kPspChallenge);
        CHECK(word_at(m, kPspResult + 4) == 68);
        CHECK(word_at(m, kPspResult + 8) == kPspColour);
        for (unsigned y = 0; y < 272; y += 17) {
            for (unsigned x = 0; x < 480; x += 29)
                CHECK(word_at(m, kPspBuffer + y * 2048 + x * 4) == kPspColour);
        }
        CHECK(word_at(m, armmap::compat_ram) == kPspColour);  // its video RAM
        CHECK(m.psp().cpu().gpr[17] == 1);                    // s1: the interrupt it took
        CHECK(m.core(0).reg(6) == 2);
        CHECK(m.psp().running() && m.work().instructions[7] > (timed ? 1'000u : 500'000u));
        if (first.empty()) {
            first = m.digest();
            ran = m.psp().cpu().instructions();
        }
        CHECK(m.digest() == first && m.psp().cpu().instructions() == ran);
        // Switched off again as the driver does it, the core is gone and its devices are new.
        CHECK(m.arm_bus.write(armmap::pervasive + 0x1020, 4, 1));
        CHECK(!m.psp().running());
        std::uint32_t v = 0;
        CHECK(m.psp().bus().bus().read(pspmap::lines + 0x08, 4, v) && v == 0);
    }
    return ran;
}

TEST(vita_machine_psp) { psp_with_arm(false); }
TEST(vita_machine_psp_times) { CHECK(psp_with_arm(true) < psp_with_arm(false)); }
TEST(vita_machine_psp_exact) {
    VitaMachine m(small());
    m.exact_psp();
    load_psp_test(m);
    CHECK(m.run(200'000'000, 0x40) == VitaMachine::End::Reached && !m.cmep.diag.stopped());
    PspBus& bus = m.psp().bus();
    const std::uint32_t place = m.psp().ge().mirrored(0x40, false);
    CHECK(place != 0x40 && bus.ram(pspmap::edram + pspmap::edram_size + 0x40, 4) == bus.ram(pspmap::edram + place, 4));
}

// The registers compat.skprx and the secure world's calls for it use, in their order: power,
// boot program, start, a call and its return, the wait for the ARM's display, interrupts,
// the picture, and the way down with the PSP still busy. Twice, for a second title. What
// the program writes down of round n is at kPspResult + n * 0x100.
arm::Prog psp_driver_rounds(std::size_t rom_words) {
    constexpr std::uint32_t pv = armmap::pervasive;
    constexpr std::uint32_t ports = armmap::grab + 0x1000;
    constexpr std::uint32_t dma = armmap::psp_lcd_dma;
    constexpr std::uint32_t sram = armmap::psp_sram;
    arm::Prog p;
    p.b(0x80);
    pad_to(p, 0x18);
    p.b(0x20);
    pad_to(p, 0x20);
    // The interrupt: noted at r12, counted in r6. For a call (68) and for the display (74)
    // the line is let through and raised, each read back; r9 is the lines less 64 of them.
    p.op(arm::ldr(7, 1, 0x0C));
    p.op(arm::str(7, 1, 0x10));
    p.op(arm::str(7, 12, 0));
    p.op(arm::add_imm(12, 12, 4));
    p.op(arm::add_imm(6, 6, 1));
    p.op(arm::add_lsl(10, 9, 7, 2));
    p.op(arm::cmp_imm(7, 68));
    p.beq(0x48);
    p.op(arm::cmp_imm(7, 74));
    p.bne(0x58);
    CHECK(p.here() == 0x48);
    p.op(arm::str(11, 10, 0x80));
    p.op(arm::ldr(13, 10, 0x80));
    p.op(arm::str(11, 10, 0));
    p.op(arm::ldr(13, 10, 0));
    p.op(kReturnFromInterrupt);
    pad_to(p, 0x80);
    p.op(arm::mrc15(12, 0, 0, 5));
    p.op(arm::ands_imm(12, 12, 3));
    const std::uint32_t park = p.here();
    p.op(arm::kWfiNe);
    p.bne(park);
    p.li(0, armmap::gic_distributor);
    p.li(1, armmap::gic_cpu);
    p.li(9, armmap::psp_lines - 4 * 64);
    p.li(11, ~0u);
    put(p, armmap::gic_distributor + 0xC10, 0xAAAAAAAA);
    for (const Addr word : {0x44u, 0x48u}) {
        put(p, armmap::gic_distributor + 0x800 + word, 0x01010101);
        put(p, armmap::gic_distributor + 0x400 + word, 0xA0A0A0A0);
    }
    put(p, armmap::gic_distributor + 0x108, 0x7F0);  // 68 to 74
    put(p, armmap::gic_cpu + 4, 0xF8);
    put(p, armmap::gic_cpu, 1);
    put(p, armmap::gic_distributor, 1);
    const auto note = [&](std::uint32_t from, std::uint32_t to) {
        p.li(2, from);
        p.op(arm::ldr(3, 2, 0));
        p.li(2, to);
        p.op(arm::str(3, 2, 0));
    };
    // Reads a word until `test`, which sets the flags of r3, says equal or not equal.
    const auto until = [&](std::uint32_t at, std::uint32_t test, bool equal) {
        p.li(2, at);
        const std::uint32_t again = p.here();
        p.op(arm::ldr(3, 2, 0));
        p.op(test);
        if (equal) {
            p.bne(again);
        } else {
            p.beq(again);
        }
    };
    constexpr std::uint32_t kIsZero = arm::cmp_imm(3, 0);
    constexpr std::uint32_t kTestBit24 = 0xE3130401;  // tst r3, #0x1000000
    const auto stop_ports = [&](std::uint32_t mask) {
        put(p, ports + 0x204, mask);
        put(p, ports + 0x200, mask);
        until(ports + 0x208, kIsZero, true);
        until(ports + 0x20C, kIsZero, true);
    };
    const auto pause = [&] {
        p.li(4, 20000);
        const std::uint32_t again = p.here();
        p.op(arm::subs_imm(4, 4, 1));
        p.bne(again);
    };
    for (std::uint32_t round = 0; round < 2; round++) {
        const std::uint32_t result = kPspResult + round * 0x100;
        p.li(12, result + 0x40);
        p.op(arm::mov_imm(6, 0));
        const std::uint32_t bank[4] = {0, 0x1000000, 0x1000000, 0x3000000};
        for (unsigned n = 0; n < 4; n++)
            put(p, armmap::grab + 0x120 + 4 * n, (kPspVideo + bank[n]) | 1);
        put(p, pv + 0x30C4, 0);
        stop_ports(0xFFF);
        for (const auto& [at, value] : std::initializer_list<std::pair<Addr, std::uint32_t>>{{0x2020, 0},
                                                                                             {0x02FC, 1},
                                                                                             {0x31E0, 0x0F},
                                                                                             {0x1020, 1},
                                                                                             {0x30A0, 1},
                                                                                             {0x30C0, 1},
                                                                                             {0x02FC, 0},
                                                                                             {0x2020, 3}})
            put(p, pv + at, value);
        stop_ports(0);
        // The secure module's part.
        note(armmap::sonyregbus + 4, result);
        put(p, armmap::sonyregbus + 4, 4);
        p.li(4, kPspRom);
        p.li(5, sram);
        p.li(8, static_cast<std::uint32_t>(rom_words));
        const std::uint32_t copy = p.here();
        p.op(arm::ldr(3, 4, 0));
        p.op(arm::str(3, 5, 0));
        p.op(arm::add_imm(4, 4, 4));
        p.op(arm::add_imm(5, 5, 4));
        p.op(arm::subs_imm(8, 8, 1));
        p.bne(copy);
        put(p, sram + 0xFC0, kPspChallenge + round);
        put(p, armmap::sonyregbus + 4, 0);
        // Reset let go.
        stop_ports(0xFFF);
        put(p, pv + 0x2020, 0);
        put(p, pv + 0x1020, 0);
        put(p, pv + 0x02FC, 0);
        put(p, pv + 0x2020, 3);
        stop_ports(0);
        put(p, dma + 0x24, 0xFF0000);
        put(p, dma + 0x28, 0);
        put(p, dma + 0xC0, 0);
        until(dma + 0xC0, kTestBit24, true);
        until(dma + 0x30, kIsZero, true);
        for (const auto& [at, value] :
             std::initializer_list<std::pair<Addr, std::uint32_t>>{{0x34, 480},
                                                                   {0x38, 0},
                                                                   {0x3C, 272},
                                                                   {0x40, 0},
                                                                   {0x4C, kPspBuffer + round * 0x100000},
                                                                   {0x78, 0},
                                                                   {0x84, 0},
                                                                   {0x50, 2048},
                                                                   {0x94, 2},
                                                                   {0x98, 1},
                                                                   {0xC0, 0x1000000},
                                                                   {0x04, 1}})
            put(p, dma + at, value);
        wait_interrupts(p, 1);
        put(p, armmap::sonyregbus + 4, 10);
        for (unsigned line = 0; line < 32; line++) {
            if (line != 1 && line != 14)
                put(p, armmap::psp_lines + 0x80 + 4 * line, ~0u);
        }
        note(sram + 0x800, result + 4);
        put(p, sram + 0x840, kPspColour + round);
        put(p, armmap::psp_lines + 4 * 7, ~0u);
        wait_interrupts(p, 3);
        note(sram + 0x844, result + 8);
        for (int i = 0; i < 2; i++) {
            until(sram + 0x8C8, kIsZero, true);
            put(p, sram + 0x8C8, 1);
            put(p, armmap::psp_lines + 4 * 17, ~0u);
        }
        until(sram + 0x8C8, kIsZero, true);
        until(kPspBuffer + round * 0x100000 + 271 * 2048 + 479 * 4, kIsZero, false);
        until(kPspVideo + 0x104, kIsZero, false);
        note(kPspVideo + 0x104, result + 0x0C);
        put(p, kPspVideo + 0x104, 0);
        // Down: the picture's way first, then the power.
        put(p, dma + 0xBC, 0x1000000);
        until(dma + 0xBC, kTestBit24, false);
        put(p, dma, 1);
        until(dma + 0x08, kIsZero, true);
        put(p, dma + 0xBC, 0x11100000);
        until(dma + 0xBC, kIsZero, true);
        stop_ports(0xC0);
        note(kPspVideo + 0x100, result + 0x10);
        for (unsigned n = 0; n < 8; n++)
            put(p, armmap::grab + 0x120 + 4 * n, 0);
        pause();
        note(kPspVideo + 0x100, result + 0x14);
        put(p, armmap::sonyregbus + 4, 0);
        for (const auto& [at, value] : std::initializer_list<std::pair<Addr, std::uint32_t>>{{0x2020, 0},
                                                                                             {0x02FC, 1},
                                                                                             {0x1020, 1},
                                                                                             {0x1024, 1},
                                                                                             {0x2024, 0},
                                                                                             {0x30A0, 0},
                                                                                             {0x30C0, 0},
                                                                                             {0x2024, 1},
                                                                                             {0x1024, 0}})
            put(p, pv + at, value);
        stop_ports(0);
        put(p, pv + 0x30C4, 1);  // the GPU's again
    }
    p.op(arm::mov_imm(12, 0));  // core 0
    show_code_and_number(p, 0x40);
    p.op(arm::kWfi);
    return p;
}

TEST(vita_machine_psp_driver) {
    std::vector<std::string> digests;
    for (const std::uint64_t slice : {1u, 256u, 256u, 4096u}) {
        MachineOptions o = small();
        o.arm_slice = slice;
        o.dram_bytes = 0x200000;  // two buffers
        VitaMachine m(o);
        const Bytes rom = pspprograms::driver_partner();
        CHECK(rom.size() <= 0x800 && m.arm_bus.write_block(kPspRom, rom));
        load_arm(m, psp_driver_rounds(rom.size() / 4));
        start_releasing_cmep(m);
        const VitaMachine::End end = m.run(200'000'000, 0x40);
        if (m.cmep.diag.stopped())
            throw TestFailure("stopped: " + m.cmep.diag.report().kind + ": " + m.cmep.diag.report().detail);
        CHECK(end == VitaMachine::End::Reached);
        for (std::uint32_t round = 0; round < 2; round++) {
            const Addr r = kPspResult + round * 0x100;
            CHECK(word_at(m, r) == 4);  // the SRAM's access word is new each time
            CHECK(word_at(m, r + 4) == ~(kPspChallenge + round));
            CHECK(word_at(m, r + 8) == ~(kPspColour + round));
            CHECK(word_at(m, r + 0x0C) == (1u << 4 | 1u << 7 | 1u << 10 | 1u << 17));          // what the PSP was sent
            CHECK(word_at(m, r + 0x10) != 0 && word_at(m, r + 0x14) == word_at(m, r + 0x10));  // it stood still
            CHECK(word_at(m, r + 0x40) == 68 && word_at(m, r + 0x44) == 71 && word_at(m, r + 0x48) == 74 &&
                  word_at(m, r + 0x4C) == 0);
            for (unsigned y = 0; y < 272; y += 17) {
                CHECK(word_at(m, kPspBuffer + round * 0x100000 + y * 2048 + y * 4) ==
                      ((kPspColour + round) | 0xFF000000));
            }
        }
        CHECK(!m.psp().running() && m.psp().bus().bank(0) == 0);
        digests.push_back(m.digest());
    }
    CHECK(digests[1] == digests[2]);
}

// The PSP side is switched off while its core sleeps, and started again: it begins at the
// moment of the write that lets it go, as the first time, and not when the ARM's turn is over.
arm::Prog psp_starts(std::uint32_t rounds) {
    constexpr std::uint32_t pv = armmap::pervasive;
    arm::Prog p;
    p.b(0x80);
    pad_to(p, 0x80);
    p.op(arm::mrc15(12, 0, 0, 5));
    p.op(arm::ands_imm(12, 12, 3));
    const std::uint32_t park = p.here();
    p.op(arm::kWfiNe);
    p.bne(park);
    put(p, armmap::grab + 0x120, kPspVideo | 1);
    for (const auto& [at, value] :
         std::initializer_list<std::pair<Addr, std::uint32_t>>{{0x30A0, 1}, {0x30C0, 1}, {0x2020, 3}})
        put(p, pv + at, value);
    for (std::uint32_t round = 1; round <= rounds; round++) {
        put(p, pv + 0x1020, 0);
        p.li(2, kPspVideo + 0x100);
        const std::uint32_t again = p.here();
        p.op(arm::ldr(3, 2, 0));
        p.op(arm::cmp_imm(3, round));
        p.bne(again);
        compute(p, 1000);  // it is asleep by now
        if (round < rounds)
            put(p, pv + 0x1020, 1);
    }
    p.op(arm::mov_imm(12, 0));  // core 0
    show_code_and_number(p, 0x40);
    p.op(arm::kWfi);
    return p;
}

TEST(vita_machine_psp_again) {
    constexpr Picoseconds kArmInstruction = 1000;
    Picoseconds first = 0;
    for (const std::uint32_t rounds : {1u, 2u}) {
        for (const std::uint64_t slice : {1u, 7u, 256u, 4096u}) {
            MachineOptions o = small();
            o.arm_slice = slice;
            VitaMachine m(o);
            CHECK(m.psp().bus().bus().write_block(pspmap::sram, pspprograms::sleeper()));
            load_arm(m, psp_starts(rounds));
            // Core 0 never sleeps, so its instructions tell the time.
            Picoseconds let_go = 0;
            m.psp().on_let_go = [&, was = m.psp().on_let_go] {
                let_go = m.core(0).instructions() * kArmInstruction;
                was();
            };
            start_releasing_cmep(m);
            CHECK(m.run(200'000'000, 0x40) == VitaMachine::End::Reached && !m.cmep.diag.stopped());
            CHECK(word_at(m, kPspVideo + 0x100) == rounds && m.psp().running() && m.psp().stays_asleep());
            std::uint32_t since = 0;
            CHECK(m.psp().bus().bus().read(pspmap::system_time, 4, since) && let_go);
            // From the write to the program's clock, and what core 0 did not run from the start.
            const Picoseconds took = m.scheduler.now() - std::uint64_t{since} * 1'000'000 / (0xFFFF * 48) - let_go;
            if (!first)
                first = took;
            CHECK(took + 1 >= first && took <= first + 1);
        }
    }
}

// A machine whose PSP side is never started, and what it will not guess at.
TEST(vita_machine_psp_words) {
    VitaMachine m(small());
    std::uint32_t v = 0;
    CHECK(!m.psp().running() && !m.psp().ge().has_threads());
    CHECK(m.arm_bus.read(armmap::pervasive + 0x1020, 4, v) && v == 1);  // held from the start
    CHECK(m.memory().size() == 6);
    // What SKBL writes on the SonyRegbus goes on working, from both sides.
    CHECK(m.arm_bus.write(armmap::sonyregbus + 0x10, 4, 1) && m.cmep.bus.write(armmap::sonyregbus + 0x10, 4, 1));
    CHECK(!m.cmep.diag.stopped());
    // The secure module's way to the SRAM.
    CHECK(m.cmep.bus.write(armmap::sonyregbus + 4, 4, 4) && m.cmep.bus.write(armmap::psp_sram + 0x20, 4, 0x1234));
    CHECK(m.arm_bus.read(armmap::psp_sram + 0x20, 4, v) && v == 0x1234);
    CHECK(m.cmep.diag.masked(armmap::psp_sram + 0x20) && m.cmep.diag.masked(pspmap::sram) &&
          m.cmep.diag.masked(pspmap::scratchpad));
    // The SonyRegbus's reset, for itself: the access word is 4 again.
    CHECK(m.arm_bus.write(armmap::sonyregbus + 4, 4, 10) && m.arm_bus.write(armmap::pervasive + 0x1024, 4, 1));
    CHECK(m.arm_bus.write(armmap::pervasive + 0x1024, 4, 0) && m.arm_bus.read(armmap::sonyregbus + 4, 4, v) && v == 4);
    // The clock: 222 MHz is one, 3 is nothing, and only matters once it is let go.
    CHECK(m.arm_bus.write(armmap::pervasive + 0x30C4, 4, 3) && !m.cmep.diag.stopped());
    CHECK(m.arm_bus.write(armmap::pervasive + 0x30C4, 4, 2));
    for (const auto& [at, value] : std::vector<std::pair<Addr, std::uint32_t>>{{0x30A0, 1}, {0x30C0, 1}, {0x2020, 3}})
        CHECK(m.arm_bus.write(armmap::pervasive + at, 4, value));
    CHECK(!m.psp().running());
    CHECK(m.arm_bus.write(armmap::pervasive + 0x1020, 4, 0) && m.psp().running());
    CHECK(m.psp().cpu().clock_hz() == 222'000'000);
    CHECK(m.memory().size() == 8);
    // The flag beside the reset and the gate hold it still.
    CHECK(m.arm_bus.write(armmap::pervasive + 0x02FC, 4, 1) && !m.psp().running());
    CHECK(m.arm_bus.write(armmap::pervasive + 0x02FC, 4, 0) && m.psp().running());
    CHECK(m.arm_bus.write(armmap::pervasive + 0x2020, 4, 1) && !m.psp().running());
    CHECK(m.arm_bus.write(armmap::pervasive + 0x2020, 4, 3) && m.psp().running());
    CHECK(!m.cmep.diag.stopped());
    CHECK(m.arm_bus.write(armmap::pervasive + 0x30C4, 4, 3));
    CHECK(m.cmep.diag.stopped() && m.cmep.diag.report().kind == "unknown clock setting");

    // Whatever is no known clock stops the start, too, and the core stays where it is.
    for (const std::uint32_t clock : {1u, 3u, 4u, 0x80000002u}) {
        VitaMachine c(small());
        for (const auto& [at, value] :
             std::vector<std::pair<Addr, std::uint32_t>>{{0x30C4, clock}, {0x30A0, 1}, {0x30C0, 1}, {0x2020, 3}})
            CHECK(c.arm_bus.write(armmap::pervasive + at, 4, value));
        CHECK(!c.cmep.diag.stopped());
        CHECK(c.arm_bus.write(armmap::pervasive + 0x1020, 4, 0));
        CHECK(c.cmep.diag.stopped() && !c.psp().running());
        CHECK(c.cmep.diag.report().kind == "unknown clock setting");
        CHECK(c.cmep.diag.report().detail.find("holds " + std::to_string(clock)) != std::string::npos);
    }

    // A line whose interrupt would be Venezia's: 80 and up, for the ARM.
    for (const unsigned line : {16u, 17u, 31u}) {
        VitaMachine high(small());
        CHECK(high.arm_bus.write(armmap::gic_distributor, 4, 1) &&
              high.arm_bus.write(armmap::gic_distributor + 0x108, 4, ~0u));
        for (const Addr edges : {0xC10u, 0xC14u})
            CHECK(high.arm_bus.write(armmap::gic_distributor + edges, 4, 0xAAAAAAAA));
        CHECK(high.psp().bus().bus().write(pspmap::lines + 0x20, 4, 1u << 15) && !high.cmep.diag.stopped());
        CHECK(high.arm_bus.read(armmap::gic_distributor + 0x208, 4, v) && v == 1u << 15);
        CHECK(high.psp().bus().bus().write(pspmap::lines + 0x20, 4, 1u << line));
        CHECK(high.cmep.diag.stopped() && high.cmep.diag.report().kind == "unknown line");
        CHECK(high.cmep.diag.report().detail.find("line " + std::to_string(line) + " ") != std::string::npos);
        CHECK(high.arm_bus.read(armmap::gic_distributor + 0x208, 4, v) && v == 1u << 15);  // nothing came of it
    }
}

TEST(run_command_synthetic) { run_command_tests(false); }
TEST(run_command_exit_status) { run_command_tests(true); }

}  // namespace

}  // namespace vitaemu
