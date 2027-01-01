// Sony's secure kernel boot loader (SKBL) of 3.65 on the four ARM cores, from the reset
// vector to progress code 0xA9, and Sony's secure_kernel started by it on the Cmep:
// docs/boot/kernel-boot-loader.md, docs/boot/secure-kernel.md.
//
// The loader's serial text is firmware output: these tests pin it by length and
// SHA-256 and never print it.
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#include "boot/install.h"
#include "common/io.h"
#include "crypto/crypto.h"
#include "firmware/card_seed.h"
#include "firmware/keys.h"
#include "firmware/sce.h"
#include "firmware/slb2.h"
#include "host/kit/kit_text.h"
#include "host/net/net_socket.h"
#include "host/usb/usb_host.h"
#include "host/usb/usbip_device.h"
#include "host/usb/usbip_server.h"
#include "hw/board/card_auth.h"
#include "machine/run_command.h"
#include "machine/stage0.h"
#include "machine/vita_machine.h"
#include "storage/emmc_layout.h"
#include "storage/volume_format.h"
#include "test_firmware.h"
#include "test_util.h"

namespace vitaemu {

using fs_path = std::filesystem::path;
using testfw::RealFirmware;

namespace {

// The console as generated goes on to the home screen, which is far for a test. Its whole runs
// end at a set time on the machine's clock, after the kit's debug modules have met the
// communication processor and started the blocks that only they use. A stop of the
// test's own, so that the digest of a run says where every processor was.
constexpr Picoseconds kEndAt = 2'000'000'000'000;
constexpr const char *kEndKind = "end of the test", *kEndDetail = "the set time";
// The kernel's core modules in its own order, and before them the one that starts them.
const std::vector<std::string> kModules = {
    "ScePsp2BootConfig", "SceSysmem",     "SceExcpmgr",         "SceKernelIntrMgr",  "SceKernelBusError",
    "SceSystimer",       "SceSblACMgr",   "SceKernelThreadMgr", "SceKernelDmacMgr",  "SceSblSmschedProxy",
    "SceSblAuthMgr",     "SceProcessmgr", "SceIofilemgr",       "SceKernelModulemgr"};
// What a development kit starts next: its debug channel to the communication processor.
const std::vector<std::string> kKitModules = {"SceSDbgSdio", "SceDeci4pSDfMgr"};
constexpr std::size_t kCodesToA9 = 18 + 3 * 10;       // progress codes, core 0's and the others'
constexpr std::uint64_t kLimit = 200'000'000;         // about three times what a run to 0xA9 takes
constexpr std::uint64_t kWholeLimit = 2'000'000'000;  // far more than a run to kEndAt takes

// A VitaMachine set up as `vitaemu run` sets it up, which notes what every UART had
// sent when second_loader released the ARM.
struct Skbl {
    VitaMachine vm;
    std::array<std::size_t, cmepmap::uart_ports> sent_at_release{};
    std::size_t events_at_release = 0;
    bool release_seen = false;

    // `model`: the syscon model in place of the syscon's own firmware.
    Skbl(RealFirmware& real, const MachineOptions& options = {}, bool model = false) : vm(options) {
        const LoadedLoader sl = run_stage0(real.dev, real.console, real.keys.loader);
        machine_stage0(vm.cmep, Stage0Inputs{real.console, real.keys, sl, true});
        vm.first_loader = [&real](CmepMachine& c) { machine_stage0_reload(c, real.keys); };
        vm.cmep.attach_emmc(real.dev);
        if (model) {
            vm.cmep.attach_syscon(syscon_inputs_for(real.console, real.keys));
        } else {
            vm.attach_ernie(ernie_config_for(real.console, real.page));
            vm.attach_motion(std::make_unique<MotionBoard>(real.console.motion_flash(), vm.cmep.diag));
        }
        vm.cmep.on_event = [this](const MachineEvent& e) {
            if (e.kind != "arm reset" || e.text != "0x00000000" || release_seen)
                return;
            release_seen = true;
            events_at_release = vm.cmep.events().size();
            for (unsigned port = 0; port < cmepmap::uart_ports; port++)
                sent_at_release[port] = vm.cmep.uart(port).text().size();
        };
    }
    // What a port has sent since the release, byte for byte.
    std::string sent_since_release(unsigned port) { return vm.cmep.uart(port).text().substr(sent_at_release[port]); }
    // The progress codes shown since the release, each with who showed it.
    std::vector<std::pair<std::string, unsigned>> codes_since_release() const {
        std::vector<std::pair<std::string, unsigned>> out;
        const std::vector<MachineEvent>& events = vm.cmep.events();
        for (std::size_t i = events_at_release; i < events.size(); i++) {
            if (events[i].kind == "progress")
                out.emplace_back(events[i].source, number_of(events[i]));
        }
        return out;
    }
    // Core 0's event for `code`: it carries the core's instruction count and its time.
    const MachineEvent& arm_event(unsigned code) const {
        for (const MachineEvent& e : vm.cmep.events()) {
            if (e.kind == "progress" && e.source == "arm0" && number_of(e) == code)
                return e;
        }
        throw TestFailure("core 0 never showed progress code " + std::to_string(code));
    }
    // Nothing but core 0 has caused an event since the release.
    bool only_arm0_since_release() const {
        const std::vector<MachineEvent>& events = vm.cmep.events();
        for (std::size_t i = events_at_release; i < events.size(); i++) {
            if (events[i].source != "arm0")
                return false;
        }
        return true;
    }
    // Runs until core 0 shows 0x83, and no further than its turn goes.
    bool reaches_83() { return vm.run(kLimit, 0x83) == VitaMachine::End::Reached && !vm.cmep.diag.stopped(); }
    // Runs to 0x88, and checks how the cores have been set up by then.
    void to_88() {
        CHECK(vm.run(kLimit, 0x88) == VitaMachine::End::Reached && !vm.cmep.diag.stopped());
        for (unsigned n = 0; n < 4; n++) {
            const std::uint32_t sctlr = vm.core(n).sysreg(15, 0, 1, 0, 0, true);
            CHECK(vm.core(n).secure() && (sctlr & 0x1005) == 0x1005);  // MMU, data and instruction caches
        }
        CHECK((vm.pl310().read(0x100, 4) & 1) == 1);
    }
    // What second_loader measured the memory as, where it leaves it: in the block for the
    // kernel boot loader and in the keyring.
    void memory_is_a_gigabyte() {
        std::uint32_t told = 0;
        CHECK(vm.cmep.bus.read(0x1F000164, 4, told));
        const std::uint32_t kept = rd32(vm.cmep.keyring.value(0x513), 0);
        std::printf("  the memory's size: %08x, %08x in slot 0x513 (flags %08x)\n", told, kept,
                    vm.cmep.keyring.flags(0x513));
        CHECK(told == 0x40000000 && kept == 0x40000000);
    }
    // Runs until every core has shown 0xA9, the last progress code there is, and checks
    // what has happened on the way.
    void to_a9() {
        // Who has called the secure monitor since core 0's 0xA1, and the last code that
        // core had shown by then. And everything the interrupt controller says.
        std::vector<std::pair<unsigned, unsigned>> monitor_calls;
        for (unsigned n = 0; n < 4; n++) {
            vm.core(n).on_trace = [this, n, &monitor_calls](const std::string& what) {
                if (what.find("exception: smc at ") == std::string::npos)
                    return;
                const std::vector<unsigned> zeros = codes_of("arm0");
                const std::vector<unsigned> own = codes_of("arm" + std::to_string(n));
                if (std::ranges::find(zeros, 0xA1u) != zeros.end())
                    monitor_calls.emplace_back(n, own.empty() ? 0u : own.back());
            };
        }
        unsigned interrupts = 0;
        const auto gic_trace = vm.gic().on_trace;
        vm.gic().on_trace = [&](const std::string&) { interrupts++; };
        const VitaMachine::End end = vm.run(kLimit, 0xA9);
        // The cores show it within some 35,000 instructions of each other.
        const auto all_there = [this] {
            return std::ranges::all_of(std::array{"arm0", "arm1", "arm2", "arm3"}, [this](const char* who) {
                const std::vector<unsigned> own = codes_of(who);
                return !own.empty() && own.back() == 0xA9;
            });
        };
        for (int i = 0; i < 1000 && !all_there() && !vm.cmep.diag.stopped(); i++)
            vm.run(100);
        vm.gic().on_trace = gic_trace;
        for (unsigned n = 0; n < 4; n++)
            vm.core(n).on_trace = nullptr;
        CHECK(end == VitaMachine::End::Reached && !vm.cmep.diag.stopped());
        const std::vector<unsigned> zero = {0x81, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89,
                                            0xA1, 0xA2, 0xA3, 0xA4, 0xA5, 0xA6, 0xA7, 0xA8, 0xA9};
        const std::vector<unsigned> others = {0x85, 0x86, 0x87, 0x88, 0x89, 0xA5, 0xA6, 0xA7, 0xA8, 0xA9};
        CHECK(codes_of("arm0") == zero);
        for (const char* other : {"arm1", "arm2", "arm3"})
            CHECK(codes_of(other) == others);
        CHECK(codes_since_release().size() == kCodesToA9);  // and nobody else showed one
        for (unsigned n = 0; n < 4; n++)
            CHECK(!vm.core(n).secure());
        // Core 0 alone has gone to the monitor: between 0xA1 and 0xA2, and between 0xA8
        // and 0xA9.
        for (const auto& [n, code] : monitor_calls)
            std::printf("  monitor call by core %u after 0x%02x\n", n, code);
        CHECK(monitor_calls == (std::vector<std::pair<unsigned, unsigned>>{{0, 0xA1}, {0, 0xA8}}));
        // The interrupt controller is on for both worlds, as core 0 sees it from the secure
        // one, and has had nothing to do.
        std::uint32_t interface = 0;
        std::uint32_t distributor = 0;
        CHECK(vm.arm_bus.read(armmap::gic_cpu, 4, interface) &&
              vm.arm_bus.read(armmap::gic_distributor, 4, distributor));
        CHECK(interface == 0xB && distributor == 3 && interrupts == 0);
        // Secure_kernel waits for the next request.
        CHECK(vm.cmep.cpu.sleeping() && vm.cmep.cpu.can_wake());
    }
    // Runs on from 0xA9 to kEndAt. No further progress code comes.
    void to_the_end() {
        vm.scheduler.schedule(kEndAt - vm.scheduler.now(),
                              [this] { vm.cmep.diag.stop(kEndKind, 0, kEndDetail); });  // of no processor
        const VitaMachine::End end = vm.run(kWholeLimit);
        const StopReport& r = vm.cmep.diag.report();
        std::printf("  the end: %s: %s\n", r.kind.c_str(), r.detail.substr(0, 60).c_str());
        CHECK(end == VitaMachine::End::Stopped);
        CHECK(r.kind == kEndKind && r.detail.find(kEndDetail) == 0);
        CHECK(codes_since_release().size() == kCodesToA9);
    }
    // Whether the modules started are the core ones and then the kit's, in that order.
    bool kit_started() {
        std::vector<std::string> expected = kModules;
        expected.insert(expected.end(), kKitModules.begin(), kKitModules.end());
        const std::vector<std::string> started = modules_started();
        return started.size() >= expected.size() && std::equal(expected.begin(), expected.end(), started.begin());
    }
    // The names of the modules reported as started on port 1, in order. A report is a line
    // "[Name   ]:..." with " OK" in it; its text is the firmware's and is not repeated here.
    std::vector<std::string> modules_started() {
        std::vector<std::string> out;
        std::istringstream text(sent_since_release(1));
        for (std::string line; std::getline(text, line);) {
            const std::size_t end = line.find_first_of(" ]");
            if (line.empty() || line[0] != '[' || end == std::string::npos || line.find("]:") == std::string::npos ||
                line.find(" OK") == std::string::npos)
                continue;
            out.push_back(line.substr(1, end - 1));
        }
        for (const std::string& name : out)
            std::printf("  started: %s\n", name.c_str());
        return out;
    }
    // The codes one processor has shown since the release, in order.
    std::vector<unsigned> codes_of(const std::string& source) const {
        std::vector<unsigned> out;
        for (const auto& [who, code] : codes_since_release()) {
            if (who == source)
                out.push_back(code);
        }
        return out;
    }
};

const std::vector<std::pair<std::string, unsigned>> kSkblCodes = {{"arm0", 0x81}, {"arm0", 0x82}, {"arm0", 0x83}};

Bytes ram(Bus& bus, Addr at, std::size_t size) {
    Bytes out(size);
    CHECK(bus.read_block(at, out));
    return out;
}

// From the reset vector to 0x83 on the console as generated: no communication
// processor, so SKBL turns its default switches on and its banner is on UART 1.
TEST(skbl_reaches_83) {
    const fs_path fw = env_or_skip("VITAEMU_FW_365");
    const fs_path key_dir = env_or_skip("VITAEMU_KEYS");
    RealFirmware real(fw, key_dir);
    Skbl s(real);
    VitaMachine& vm = s.vm;

    // second_loader to its last code, then to the write that lets the ARM go. A
    // release acts when the Cmep's slice ends, so core 0 has not run when it shows.
    CHECK(vm.run(kLimit, 0x40) == VitaMachine::End::Reached);
    for (int i = 0; i < 1000 && !vm.arm_released(); i++)
        vm.run(1000);
    CHECK(vm.arm_released() && s.release_seen && !vm.cmep.diag.stopped());
    ArmCore& core = vm.core(0);
    CHECK(core.instructions() == 0 && core.pc() == 0);     // the reset vector
    CHECK(core.secure() && (core.cpsr() & 0x1F) == 0x13);  // secure Supervisor
    CHECK((core.cpsr() & 0x20) == 0);                      // ARM state

    // What is at address 0: the kernel boot loader's fourth load, the one whose address
    // is below 0x8000, which second_loader put at 0x1F000000 (the same memory).
    const Bytes self = slb2_read(real.pup.images.at("boot_slb2"), "kernel_boot_loader.self");
    const std::vector<SceSegment> segments = sce_decrypt(self, KeyStore::load_sceutils_dir(key_dir));
    const auto elf_at = static_cast<std::size_t>(rd64(self, 0x40));
    const auto phdr_at = static_cast<std::size_t>(rd64(self, 0x48));
    const std::uint32_t entry = rd32(self, elf_at + 0x18);
    const unsigned phnum = rd16(self, elf_at + 0x2C);
    unsigned loads = 0;
    unsigned low_loads = 0;
    for (unsigned i = 0; i < phnum; i++) {
        const std::size_t ph = phdr_at + 32 * i;
        const std::uint32_t type = rd32(self, ph);
        const std::uint32_t paddr = rd32(self, ph + 12);
        const std::uint32_t filesz = rd32(self, ph + 16);
        if (type != 1)
            continue;
        const SceSegment* seg = nullptr;
        for (const SceSegment& candidate : segments) {
            if (candidate.data.size() == filesz)
                seg = &candidate;
        }
        CHECK(seg != nullptr);
        loads++;
        CHECK(ram(vm.arm_bus, paddr, filesz) == seg->data);  // where the ARM will find it
        if (paddr < 0x8000) {
            low_loads++;
            CHECK(paddr == 0 && ram(vm.cmep.bus, 0x1F000000, filesz) == seg->data);
        }
    }
    CHECK(loads == 4 && low_loads == 1);

    // The first instruction is the one at address 0, and it goes to the image's entry.
    for (int i = 0; i < 100000 && core.instructions() == 0; i++) {
        CHECK(core.pc() == 0);
        vm.run(1);
    }
    CHECK(core.instructions() == 1 && core.pc() == entry && !vm.cmep.diag.stopped());

    CHECK(s.reaches_83());
    CHECK(s.codes_since_release() == kSkblCodes && s.only_arm0_since_release());
    s.memory_is_a_gigabyte();
    // Still in the secure world, in System mode. Why is psp2's account: its reset code
    // ends in System mode and calls the C code from there. Cores 1-3 run as well,
    // and have shown nothing yet.
    CHECK(core.secure() && (core.cpsr() & 0x1F) == 0x1F);
    for (unsigned n = 1; n < 4; n++)
        CHECK(vm.core(n).instructions() > 0 && vm.core(n).secure());

    // The banner: on UART 1 and nowhere else, six lines, each ended by CR LF and
    // otherwise printable ASCII. The lengths are the format's; the first line is the
    // same on every console, the last holds the boot's session ID.
    for (unsigned port = 0; port < cmepmap::uart_ports; port++)
        CHECK(s.sent_since_release(port).empty() == (port != 1));
    const std::string text = s.sent_since_release(1);
    std::vector<std::string> lines;
    std::size_t start = 0;
    for (std::size_t at; (at = text.find("\r\n", start)) != std::string::npos; start = at + 2)
        lines.push_back(text.substr(start, at - start));
    CHECK(start == text.size());  // nothing after the last line end
    std::vector<std::size_t> lengths;
    for (const std::string& line : lines) {
        lengths.push_back(line.size());
        CHECK(std::ranges::all_of(line, [](char c) { return c >= 0x20 && c < 0x7F; }));
    }
    std::printf("  banner: %zu bytes in %zu lines on UART 1\n", text.size(), lines.size());
    CHECK(lengths == (std::vector<std::size_t>{51, 50, 19, 37, 18, 45}));
    CHECK(hex_text(sha256(bytes_in(lines[0]))) == "9ac0f932b9bf37a9adc502ed8d63e4156a2c0e3bd86d01662e4e7c1228ced28e");

    for (unsigned code : {0x81u, 0x82u, 0x83u}) {
        const MachineEvent& e = s.arm_event(code);
        std::printf("  0x%02x: core 0 instruction %llu, at %llu ps\n", code,
                    static_cast<unsigned long long>(e.instruction), static_cast<unsigned long long>(e.time));
    }
    std::printf("  the Cmep ran %llu instructions, core 0 %llu\n",
                static_cast<unsigned long long>(vm.cmep.cpu.instructions()),
                static_cast<unsigned long long>(core.instructions()));
}

// A console whose DIP word 1 is not zero (switch 32: a communication processor has
// written its version) keeps the switches it has, and none of them is a debug port:
// SKBL still programs UART 1 and shows 0x82, and sends nothing.
TEST(skbl_silent_console) {
    const fs_path fw = env_or_skip("VITAEMU_FW_365");
    const fs_path key_dir = env_or_skip("VITAEMU_KEYS");
    RealFirmware real(fw, key_dir, {32});
    CHECK(real.console.dip_switch(32));
    Skbl s(real);
    CHECK(s.reaches_83());
    CHECK(s.release_seen && s.codes_since_release() == kSkblCodes && s.only_arm0_since_release());
    s.memory_is_a_gigabyte();  // the hardware's, whatever the switches say
    for (unsigned port = 0; port < cmepmap::uart_ports; port++)
        CHECK(s.sent_since_release(port).empty());
    std::printf("  core 0 ran %llu instructions, 0x83 at %llu\n",
                static_cast<unsigned long long>(s.vm.core(0).instructions()),
                static_cast<unsigned long long>(s.arm_event(0x83).instruction));
}

// How many of the machine's device accesses went to the second DDR controller, counted
// from the trace: the size, then the address. (SKBL also writes the address, as a value,
// to a bus firewall, on every console.)
void count_ddrc1(Skbl& s, unsigned& count) {
    s.vm.cmep.diag.set_sink([&count](const std::string& line) { count += line.find("32 e588") != std::string::npos; });
    s.vm.cmep.diag.enable(Channel::Mmio, true);
}

// How SKBL starts Sony's secure_kernel on the Cmep, word for word: the real loader and
// the real kernel, with nothing in between but the mailbox.
TEST(skbl_starts_secure_kernel) {
    const fs_path fw = env_or_skip("VITAEMU_FW_365");
    const fs_path key_dir = env_or_skip("VITAEMU_KEYS");
    RealFirmware real(fw, key_dir);
    Skbl s(real);
    CmepMachine& cmep = s.vm.cmep;
    s.to_88();
    // Every write to one of the mailbox's two words or to the reset register: who, where,
    // what. A read is not looked at.
    std::vector<std::string> said;
    cmep.diag.set_sink([&](const std::string& line) {
        const std::size_t at = line.find(" W32 e00");
        if (at == std::string::npos || (line.compare(at + 5, 8, "e0000000") && line.compare(at + 5, 8, "e0000010") &&
                                        line.compare(at + 5, 8, "e0010000")))
            return;
        said.push_back(line.substr(0, line.find(':')) + " " + line.substr(at + 5));
    });
    cmep.diag.enable(Channel::Mmio, true);
    CHECK(s.vm.run(kLimit, 0x89) == VitaMachine::End::Reached && !cmep.diag.stopped());
    const std::vector<std::string> expected = {
        "core 0 e0010000 00000001", "core 0 e0010000 00000000",  // the Cmep is reset
        "core 0 e0000010 1f850001",                              // the image
        "cmep e0000010 ffffffff",   "core 0 e0000000 00000001",  // the kernel runs; first_loader's 1 is taken
        "cmep e0000000 00000101",   "core 0 e0000000 00000101", "core 0 e0000010 401282c0",
        "core 0 e0000010 00000001",  // the shared buffer, in two writes
        "cmep e0000010 ffffffff",   "cmep e0000000 00000102",   "core 0 e0000000 00000102",  // ready
        "core 0 e0000010 00080a01", "cmep e0000010 ffffffff",   "cmep e0000000 00000001",   "core 0 e0000000 00000001",
        "core 0 e0000010 00080901", "cmep e0000010 ffffffff",   "cmep e0000000 00000001",   "core 0 e0000000 00000001"};
    CHECK(said.size() >= expected.size() && std::equal(expected.begin(), expected.end(), said.begin()));
    // One more request, which gets no answer; whether the kernel has taken it by the
    // time 0x89 is shown is a matter of time.
    CHECK(said.size() > expected.size() && said[expected.size()] == "core 0 e0000010 00001001");
    CHECK(cmep.boot_status().value() == 0x80000005);

    // Then it sleeps, both words empty, interrupt channel 8 enabled and nothing else, and
    // it has locked the firmware-version slot against writing.
    s.to_a9();
    CHECK(said.size() == expected.size() + 2 && said.back() == "cmep e0000010 ffffffff");
    CHECK(cmep.mailbox().to_arm() == 0 && cmep.mailbox().from_arm() == 0);
    CHECK(cmep.cpu.control_bus_read(2) == 0x100 && (cmep.cpu.pc() & 0xFFF00000) == 0x00800000);
    std::uint32_t status = 0;
    CHECK(cmep.bus.write(cmepmap::keyring + 0x28, 4, 0x50E) && cmep.bus.read(cmepmap::keyring + 0x2C, 4, status));
    CHECK(status == 0x10000003);
}

// Tests that boot the default console leave the digest of the run (every code any
// processor showed, at which instruction and when, and the same of the end) for
// skbl_same_run to compare, so that each boots once. ctest names the directory; a test run by hand has none, and then
// checks only its own run.
fs_path digest_file(const std::string& test) {
    const char* dir = std::getenv("VITAEMU_DIGEST_DIR");
    return dir && *dir ? fs_path(dir) / (test + ".txt") : fs_path();
}
// Before the boot, so that a run that fails leaves none behind.
void forget_digest(const std::string& test) {
    if (const fs_path file = digest_file(test); !file.empty())
        std::filesystem::remove(file);
}
constexpr const char* kEndMark = "end: ";
void keep_digest(const std::string& test, VitaMachine& vm) {
    const fs_path file = digest_file(test);
    if (file.empty())
        return;
    std::ofstream out(file, std::ios::binary);
    out << vm.digest();
    // Where a run that went on to the stop ended, to the instruction.
    if (vm.cmep.diag.stopped()) {
        const StopReport& r = vm.cmep.diag.report();
        out << kEndMark << r.kind << ": " << r.detail << "\n";
        out << "cmep " << vm.cmep.cpu.instructions() << "\n";
        for (unsigned n = 0; n < 4; n++)
            out << "arm" << n << " " << vm.core(n).instructions() << "\n";
        out << "clock " << vm.scheduler.now() << "\n";
    }
    out.close();
    CHECK(out.good());
}
void boot_for_digest(const std::string& test, RealFirmware& real, const MachineOptions& options = {},
                     bool whole = true) {
    forget_digest(test);
    Skbl s(real, options);
    s.to_a9();
    if (whole)
        s.to_the_end();
    keep_digest(test, s.vm);
}

// What the loader and the kernel ask the eMMC for from now on: reading, and no command
// that erases. A run that gets as far as the mounting of the partitions writes blocks too.
// `also` sees every line too.
void note_card_commands(Skbl& s, std::map<unsigned, unsigned>& commands,
                        const std::function<void(const std::string&)>& also = {}) {
    s.vm.cmep.diag.set_sink([&commands, also](const std::string& line) {
        if (also)
            also(line);
        if (const std::size_t at = line.find("emmc CMD"); at != std::string::npos)
            commands[static_cast<unsigned>(std::stoul(line.substr(at + 8)))]++;
    });
    s.vm.cmep.diag.enable(Channel::Mmio, false);
    s.vm.cmep.diag.enable(Channel::Emmc, true);
}
void known_commands(const std::map<unsigned, unsigned>& commands, bool writes = false) {
    CHECK(commands.count(18) == 1);
    for (const auto& [index, count] : commands) {
        std::printf("  CMD%u: %u\n", index, count);
        const std::vector<unsigned> known = {0, 1,  2,  3,  5,  6,  7,  8,
                                             9, 13, 16, 17, 18, 23, 30, 55};  // 30 asks about write protection
        CHECK(std::ranges::find(known, index) != known.end() || (writes && (index == 24 || index == 25)));
    }
}

// To kEndAt on the console as generated: a development kit's branches.
TEST(kernel_starts) {
    const fs_path fw = env_or_skip("VITAEMU_FW_365");
    const fs_path key_dir = env_or_skip("VITAEMU_KEYS");
    RealFirmware real(fw, key_dir);
    forget_digest("kernel_starts");
    Skbl s(real);
    unsigned ddrc1 = 0;
    count_ddrc1(s, ddrc1);
    s.to_88();
    CHECK(ddrc1 > 0);
    // The banner is all there is on the serial ports, as at 0x83.
    for (unsigned port = 0; port < cmepmap::uart_ports; port++)
        CHECK(s.sent_since_release(port).size() == (port == 1 ? 232u : 0u));
    s.to_a9();
    std::map<unsigned, unsigned> commands;
    note_card_commands(s, commands);
    s.to_the_end();
    known_commands(commands, true);
    CHECK(s.kit_started());
    // By now the non-secure world's loader has said something too, on the same port.
    for (unsigned port = 0; port < cmepmap::uart_ports; port++)
        CHECK(port == 1 ? s.sent_since_release(port).size() > 232 : s.sent_since_release(port).empty());
    std::printf("%s", s.vm.digest().c_str());  // codes, instruction counts and times: nothing of the firmware's
    keep_digest("kernel_starts", s.vm);
}

// The same with DIP switch 32: a released console's branches, and no text.
TEST(kernel_starts_silent) {
    const fs_path fw = env_or_skip("VITAEMU_FW_365");
    const fs_path key_dir = env_or_skip("VITAEMU_KEYS");
    RealFirmware real(fw, key_dir, {32});
    Skbl s(real);
    unsigned ddrc1 = 0;
    count_ddrc1(s, ddrc1);
    s.to_88();
    s.to_a9();
    std::map<unsigned, unsigned> commands;
    // This console prints nothing, so what the core modules do to the hardware has to
    // show that they started: the first write of each of four of them, in order.
    const std::vector<std::string> wanted = {"W32 e3320100 00000001", "W32 e20b101c 00000000", "W32 e0400904 0000ffff",
                                             "W32 e3320000 00000087"};
    std::vector<std::string> seen;
    note_card_commands(s, commands, [&](const std::string& line) {
        for (const std::string& w : wanted) {
            if (line.find(w) != std::string::npos && std::ranges::find(seen, w) == seen.end())
                seen.push_back(w);
        }
    });
    s.vm.cmep.diag.enable(Channel::Mmio, true);
    // This one does not stop: on to the first switch from one thread to another.
    for (int i = 0; i < 300 && seen.size() < wanted.size() && !s.vm.cmep.diag.stopped(); i++)
        s.vm.run(1'000'000);
    CHECK(!s.vm.cmep.diag.stopped());
    known_commands(commands);
    CHECK(seen == wanted);
    CHECK(ddrc1 == 0);
    for (unsigned port = 0; port < cmepmap::uart_ports; port++)
        CHECK(s.sent_since_release(port).empty());
    std::printf("%s", s.vm.digest().c_str());
}

// The whole kernel, its drivers and the start of the user modules: at the end of them the
// panel shows the maker's logo, the same picture for a quarter of a second.
TEST(kernel_shows_logo) {
    const fs_path fw = env_or_skip("VITAEMU_FW_365");
    const fs_path key_dir = env_or_skip("VITAEMU_KEYS");
    RealFirmware real(fw, key_dir, {32});
    Skbl s(real);
    std::vector<std::uint32_t> last;
    unsigned same = 0;
    unsigned frames = 0;
    s.vm.on_picture = [&] {
        Picture picture;
        if (!s.vm.picture(picture) ||
            std::ranges::all_of(picture.pixels, [](std::uint32_t p) { return !(p & 0xFFFFFF); }))
            return;
        frames++;
        same = picture.pixels == last ? same + 1 : 0;
        CHECK(picture.width == 960 && picture.height == 544);
        last = std::move(picture.pixels);
    };
    for (int i = 0; i < 4000 && same < 15 && !s.vm.cmep.diag.stopped(); i++)
        s.vm.run(1'000'000);
    CHECK(!s.vm.cmep.diag.stopped() && same >= 15);
    CHECK(s.vm.motion() && s.vm.motion()->instructions() > 100'000);  // the kernel has let the sensor chip start
    Bytes shown;
    for (std::uint32_t pixel : last) {
        shown.insert(shown.end(), {static_cast<std::uint8_t>(pixel), static_cast<std::uint8_t>(pixel >> 8),
                                   static_cast<std::uint8_t>(pixel >> 16)});
    }
    std::printf("  %u frames, %s\n", frames, hex_text(sha256(shown)).c_str());
    CHECK(hex_text(sha256(shown)) == "7d7d89c978704045f6f6d6540809ad84c18e6f203bb1854bbbdc9f53ecf90285");
}

// The first start makes the registry, and the second finds it; which is the shorter depends on
// how fast the cores are. In both the shell must come after the logo has faded in, or the logo's last steps leave its
// layer opaque over every application (docs/hardware/display.md).
TEST(kernel_second_boot) {
    const fs_path fw = env_or_skip("VITAEMU_FW_365");
    const fs_path key_dir = env_or_skip("VITAEMU_KEYS");
    RealFirmware real(fw, key_dir, {32});  // what the first start writes stays in its storage
    real.console.set_memory_card(true);    // so that it does not restart: kernel_turns_its_card_on
    std::array<Picoseconds, 2> shell{};
    for (Picoseconds& at : shell) {
        Skbl s(real);
        const auto iftu = [&](Addr offset) {
            std::uint32_t v = 0;
            CHECK(s.vm.arm_bus.read(0xE5020000 + offset, 4, v));
            return v;
        };
        while (s.vm.scheduler.now() < 9'000'000'000'000 && !s.vm.cmep.diag.stopped()) {
            s.vm.run(1'000'000);
            if (iftu(0x2020) != 2) {
                at = 0;
            } else if (!at) {
                at = s.vm.scheduler.now();
            }
        }
        CHECK(!s.vm.cmep.diag.stopped() && at != 0 && iftu(0x10A0) == 1);
    }
    std::printf("  the shell's layer after %llu and %llu ms\n", shell[0] / 1'000'000'000, shell[1] / 1'000'000'000);
}

// As it is installed a console has storage for a memory card of its own, but does not use it. With no card in the slot
// either, the shell turns it on as it first starts, in the syscon's settings, and has the console restart.
TEST(kernel_turns_its_card_on) {
    const fs_path fw = env_or_skip("VITAEMU_FW_365");
    const fs_path key_dir = env_or_skip("VITAEMU_KEYS");
    RealFirmware real(fw, key_dir, {32});
    CHECK(!real.console.memory_card());
    Skbl s(real);
    auto end = VitaMachine::End::Budget;
    while (s.vm.scheduler.now() < 9'000'000'000'000 && !s.vm.cmep.diag.stopped() && end != VitaMachine::End::PoweredOff)
        end = s.vm.run(1'000'000);
    CHECK(!s.vm.cmep.diag.stopped() && end == VitaMachine::End::PoweredOff);
    std::printf("  it restarts after %llu ms\n", s.vm.scheduler.now() / 1'000'000'000);
    const Bytes settings = s.vm.take_ernie()->memory().nvs;
    std::ranges::copy(ByteSpan(settings).first(real.console.nvs().size()), real.console.nvs().begin());
    CHECK(real.console.memory_card());
}

// With the network's adapter in the connector the kernel makes port 2 a host, finds the
// adapter there and gives it an address: the port is enabled and the lists run.
void finds_adapter(NetAdapter::Kind kind) {
    const fs_path fw = env_or_skip("VITAEMU_FW_365");
    const fs_path key_dir = env_or_skip("VITAEMU_KEYS");
    RealFirmware real(fw, key_dir, {32});
    struct Nobody : NetLink {
        void attached(Scheduler& /*scheduler*/, Turn /*turn*/) override {}
        void detached() override {}
        void send(ByteSpan /*frame*/) override {}
    } network;
    struct Idle : UsbDriver {
        void attached(UsbLink& /*link*/, const UsbDescriptors& /*device*/, Port /*port*/) override {}
        void detached() override {}
        Step step() override { return Step::Idle; }
        std::size_t moved() const override { return 0; }
    };
    Skbl s(real);
    s.vm.attach_usb(std::make_unique<Idle>(), [](const std::string&) {});
    s.vm.attach_network(network, {2, 1, 2, 3, 4, 5}, false, kind);
    Controls in;
    in.network_adapter = true;
    s.vm.set_controls(in);
    std::uint32_t port = 0;
    std::uint32_t command = 0;
    for (int i = 0; i < 4000 && !(port & 4) && !s.vm.cmep.diag.stopped(); i++) {
        s.vm.run(1'000'000);
        CHECK(s.vm.arm_bus.read(armmap::usb_host[2] + 0x54, 4, port) &&
              s.vm.arm_bus.read(armmap::usb_host[2] + 0x10, 4, command));
    }
    CHECK(!s.vm.cmep.diag.stopped() && (port & 5) == 5 && (command & 0x21) == 0x21);
    // Then the ring has a queue for a pipe with data, of a device that has been given an address.
    const auto word = [&](Addr at) {
        std::uint32_t v = 0;
        CHECK(s.vm.arm_bus.read(at, 4, v));
        return v;
    };
    bool found = false;
    for (int i = 0; i < 1000 && !found && !s.vm.cmep.diag.stopped(); i++) {
        s.vm.run(1'000'000);
        std::uint32_t at = word(armmap::usb_host[2] + 0x28) & ~31u;
        for (int n = 0; n < 16 && at && !found; n++, at = word(at) & ~31u)
            found = (word(at + 4) & 0x7F) && (word(at + 4) >> 8 & 0xF);
    }
    CHECK(!s.vm.cmep.diag.stopped() && found);
    // Pulled out while the driver uses it, and the cable to a PC put in instead.
    Controls cable;
    cable.usb_cable = true;
    s.vm.set_controls(cable);
    for (int i = 0; i < 300 && !s.vm.cmep.diag.stopped(); i++)
        s.vm.run(1'000'000);
    CHECK(!s.vm.cmep.diag.stopped() && !(word(armmap::usb_host[2] + 0x54) & 5));
}

// The same adapter at the PC: the console has it over USB/IP, from our own server. The kernel's drivers set it up, and
// it has a pipe for its frames.
TEST(kernel_finds_adapter_over_usbip) {
    const fs_path fw = env_or_skip("VITAEMU_FW_365");
    const fs_path key_dir = env_or_skip("VITAEMU_KEYS");
    RealFirmware real(fw, key_dir, {32});
    Skbl s(real);
    std::vector<std::string> log;
    const UsbLog say = [&](const std::string& line) { log.push_back(line); };
    const auto listener = std::make_shared<NetListener>();
    CHECK(listener->listen_loopback(0));
    const std::unique_ptr<NetAdapter> chip =
        make_net_adapter(NetAdapter::Kind::Smsc, {2, 1, 2, 3, 4, 5}, s.vm.cmep.diag);
    chip->set_cable(true);
    chip->set_powered(true);
    UsbipServer server(s.vm.scheduler, say, listener);
    const UsbHost pc(*chip, s.vm.scheduler, server, say);
    s.vm.plug_usb(
        2, std::make_unique<UsbipDevice>(
               s.vm.scheduler, say,
               UsbipDevice::Source{.bus_id = "1-1", .port = listener->port(), .retry = std::chrono::milliseconds(10)}));
    s.vm.set_controls({});
    const auto word = [&](Addr at) {
        std::uint32_t v = 0;
        CHECK(s.vm.arm_bus.read(at, 4, v));
        return v;
    };
    bool found = false;
    for (int i = 0; i < 8000 && !found && !s.vm.cmep.diag.stopped(); i++) {
        s.vm.run(1'000'000);
        std::uint32_t at = word(armmap::usb_host[2] + 0x28) & ~31u;
        for (int n = 0; n < 16 && at && !found; n++, at = word(at) & ~31u)
            found = (word(at + 4) & 0x7F) && (word(at + 4) >> 8 & 0xF);
    }
    for (const std::string& line : log)
        std::printf("  %s\n", line.c_str());
    CHECK(!s.vm.cmep.diag.stopped() && found);
}

// The same with a USB 1.1 hub between the two. Its port goes to the OHCI companion, the kernel's
// hub driver finds the adapter behind it, and the adapter gets a pipe for its data there.
// SMSC's driver asks for less than 8 KB at this speed, which is one transfer descriptor. Realtek's
// asks for 16 KB as ever, and the kernel makes two of it: a short frame ends the first, which tells
// nobody, and the request is over only with the next frame. So main.cpp refuses that pair.
void finds_hub(NetAdapter::Kind kind) {
    const fs_path fw = env_or_skip("VITAEMU_FW_365");
    const fs_path key_dir = env_or_skip("VITAEMU_KEYS");
    RealFirmware real(fw, key_dir, {32});
    struct Nobody : NetLink {
        void attached(Scheduler& /*scheduler*/, Turn /*turn*/) override {}
        void detached() override {}
        void send(ByteSpan /*frame*/) override {}
    } network;
    Skbl s(real);
    s.vm.attach_network(network, {2, 1, 2, 3, 4, 5}, true, kind);
    Controls in;
    in.network_adapter = true;
    s.vm.set_controls(in);
    const auto word = [&](Addr at) {
        std::uint32_t v = 0;
        CHECK(s.vm.arm_bus.read(at, 4, v));
        return v;
    };
    // The ED of the bulk list for endpoint 1, IN, at an address behind the hub's, once it has work.
    std::uint32_t found = 0;
    for (int i = 0; i < 15000 && !found && !s.vm.cmep.diag.stopped(); i++) {
        s.vm.run(1'000'000);
        std::uint32_t at = word(armmap::usb_host[2] + 0x228);
        for (int n = 0; n < 16 && at && !found; n++, at = word(at + 12) & ~15u) {
            if ((word(at) & 0x7F) > 1 && (word(at) >> 7 & 0x3F) == 0x21 && (word(at) >> 16 & 0x7FF) == 64 &&
                (word(at + 8) ^ word(at + 4)) & ~15u)
                found = at;
        }
    }
    CHECK(found);
    // Its transfers: how long, and whether they take a short packet and then interrupt.
    std::vector<std::uint32_t> sizes;
    std::vector<std::uint32_t> silent;
    for (std::uint32_t td = word(found + 8) & ~15u; td != (word(found + 4) & ~15u) && sizes.size() < 8;
         td = word(td + 8) & ~15u) {
        CHECK(word(td) & 0x40000);
        sizes.push_back(word(td + 12) - word(td + 4) + 1);
        silent.push_back((word(td) >> 21 & 7) == 7);
    }
    if (kind == NetAdapter::Kind::Smsc) {
        CHECK((sizes == std::vector<std::uint32_t>{0x1EC0} && silent == std::vector<std::uint32_t>{0}));
    } else {
        CHECK((sizes == std::vector<std::uint32_t>{0x2000, 0x2000} && silent == std::vector<std::uint32_t>{1, 0}));
    }
    const std::uint32_t port = word(armmap::usb_host[2] + 0x254);
    CHECK(!s.vm.cmep.diag.stopped() && found && (port & 0x103) == 0x103 && word(armmap::usb_host[2] + 0x54) & 0x2000);
    s.vm.set_controls({});
    for (int i = 0; i < 300 && !s.vm.cmep.diag.stopped(); i++)
        s.vm.run(1'000'000);
    // The pins are gone: the kernel has stopped both controllers, and nobody is at either.
    CHECK(!s.vm.cmep.diag.stopped() && !(word(armmap::usb_host[2] + 0x254) & 3) &&
          !(word(armmap::usb_host[2] + 0x54) & 1));
    CHECK(!word(armmap::usb_host[2] + 0x50) && !(word(armmap::usb_host[2] + 0x204) & 0xC0));
}

// The same console and settings give the same run, to the instruction: this one and
// kernel_starts's.
TEST(skbl_repeatable) {
    const fs_path fw = env_or_skip("VITAEMU_FW_365");
    const fs_path key_dir = env_or_skip("VITAEMU_KEYS");
    RealFirmware real(fw, key_dir);
    boot_for_digest("skbl_repeatable", real);
    // --until acts when the turn ends. At one instruction that is the first branch after the
    // one that showed the code.
    MachineOptions options;
    options.arm_slice = 1;
    Skbl s(real, options);
    CHECK(s.reaches_83());
    CHECK(s.codes_since_release() == kSkblCodes);
    CHECK(s.vm.core(0).instructions() > s.arm_event(0x83).instruction &&
          s.vm.core(0).instructions() < s.arm_event(0x83).instruction + 32);
}

// No setting of the emulator's own changes the run: not how long a core that is awake
// alone runs before the machine looks up from it, and not whether translated code and
// addresses are kept from one turn to the next. Tests of their own, to run side by side.
void skbl_slice(std::uint64_t slice) {
    const fs_path fw = env_or_skip("VITAEMU_FW_365");
    const fs_path key_dir = env_or_skip("VITAEMU_KEYS");
    RealFirmware real(fw, key_dir);
    MachineOptions options;
    CHECK(options.arm_slice != slice);
    options.arm_slice = slice;
    // One instruction at a time is too slow in a Debug build to go on: that run ends at 0xA9.
    boot_for_digest("skbl_slice_" + std::to_string(slice), real, options, slice != 1);
}
TEST(skbl_fresh) {
    const fs_path fw = env_or_skip("VITAEMU_FW_365");
    const fs_path key_dir = env_or_skip("VITAEMU_KEYS");
    RealFirmware real(fw, key_dir);
    MachineOptions options;
    options.arm_fresh = true;
    boot_for_digest("skbl_fresh", real, options);
}

// The model in the syscon's place: the same codes, the same modules, the same end.
TEST(skbl_syscon_model) {
    const fs_path fw = env_or_skip("VITAEMU_FW_365");
    const fs_path key_dir = env_or_skip("VITAEMU_KEYS");
    RealFirmware real(fw, key_dir);
    Skbl s(real, {}, true);
    s.to_a9();
    s.to_the_end();
    CHECK(s.kit_started());
}

// The runs of the tests above were one and the same. ctest runs those first.
TEST(skbl_same_run) {
    (void)env_or_skip("VITAEMU_FW_365");
    (void)env_or_skip("VITAEMU_KEYS");
    (void)env_or_skip("VITAEMU_DIGEST_DIR");
    const auto digest_of = [](const std::string& test) {
        const fs_path file = digest_file(test);
        std::ifstream in(file, std::ios::binary);
        const std::string digest((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        if (digest.empty())
            throw TestFailure(test + " left no digest in " + file.string());
        return digest;
    };
    const std::string reference = digest_of("kernel_starts");
    const std::size_t end = reference.find(kEndMark);
    CHECK(end != std::string::npos);
    const std::string codes = reference.substr(0, end);
    for (const char* who : {"arm0", "arm1", "arm2", "arm3"})
        CHECK(codes.find(std::string(who) + " 0xa9 ") != std::string::npos);
    // skbl_slice_1 ends at 0xA9, and the syscon goes on talking after it: of that run the
    // codes are compared, not the last thing the syscon said.
    const auto progress_of = [](const std::string& digest) { return digest.substr(0, digest.find("syscon ")); };
    for (const char* test : {"skbl_repeatable", "skbl_slice_1", "skbl_slice_16", "skbl_slice_4096", "skbl_fresh"}) {
        if (std::string(test) == "skbl_slice_1" ? progress_of(digest_of(test)) != progress_of(codes)
                                                : digest_of(test) != reference) {
            throw TestFailure(std::string(test) + " did not run as kernel_starts did: compare their files in " +
                              digest_file(test).parent_path().string());
        }
    }
}

// A window that is closed puts the console to sleep, and the next run wakes it: the shell is there
// at once, and the loaders do not go to the end again.
TEST(console_sleeps_between_runs) {
    const fs_path fw = env_or_skip("VITAEMU_FW_365");
    const fs_path key_dir = env_or_skip("VITAEMU_KEYS");
    RealFirmware real(fw, key_dir, {32});
    real.console.set_memory_card(true);  // or it restarts once: kernel_turns_its_card_on
    constexpr Picoseconds kSecond = 1'000'000'000'000;
    std::vector<std::string> lines;
    std::shared_ptr<SleepingConsole> asleep = std::make_shared<SleepingConsole>();
    unsigned pictures = 0;
    std::uint32_t clock = 1'800'000'000;
    Picoseconds now = 0;
    Picture last;  // of those that are given as a whole
    // Closed after so long; whether it sleeps then.
    const auto run = [&](Picoseconds closed_at, const std::string& input = "", bool somebody_there = true) {
        lines.clear();
        pictures = 0;
        now = 0;
        bool kept = false;
        RunRequest request;
        request.max_instructions = 40'000'000'000;
        request.syscon = ernie_config_for(real.console, real.page);
        request.machine.cp_clock.seconds = clock;
        request.out = [&](const std::string& line) { lines.push_back(line); };
        request.pace = [&](Picoseconds time) { now = time; };
        request.show = [&](const Picture& picture) {
            pictures++;
            last = picture;
        };
        request.show_later =
            [&](const RunRequest::Draw& draw) {  // every other one is drawn here, and the others not at all
                Picture picture;
                if (pictures++ % 2)
                    draw(picture);
                CHECK(picture.pixels.empty() ||
                      (picture.width == 960 && picture.height == 544 && picture.pixels.size() == 960 * 544));
            };
        request.quit = [&] { return now >= closed_at; };
        request.input = parse_input_script(input);
        if (somebody_there)
            request.controls = [] { return Controls{}; };  // who could switch it on again
        request.time_limit = closed_at + 30 * kSecond;
        request.sleeping = asleep;
        request.keep_sleeping = [&](const SleepingConsole& console) {
            *asleep = console;
            kept = true;
        };
        CHECK(run_second_loader(real.dev, real.console, real.keys, request) == 0);
        return kept;
    };
    const auto said = [&](const std::string& what) {
        return std::ranges::any_of(lines,
                                   [&](const std::string& line) { return line.find(what) != std::string::npos; });
    };
    // Closed while it starts: that is all.
    CHECK(!run(kSecond) && said("still starting") && !asleep->memory.dram);
    CHECK(!run(23 * kSecond) && said("still starting"));
    CHECK(run(25 * kSecond) && said("progress: 0xa9") && said("sleeps until the next run") && asleep->memory.dram);
    // Closed again at once, too, before it hears its button.
    clock = asleep->cp_clock.seconds + 100;
    for (const Picoseconds closed_at : {5 * kSecond, 2 * kSecond}) {
        const std::uint32_t slept = clock - asleep->cp_clock.seconds;
        CHECK(run(closed_at) && said("has slept for " + std::to_string(slept) + " s and wakes") &&
              !said("progress: 0xa9") && said("sleeps until the next run"));
        std::printf("  %u pictures by %llu s\n", pictures, closed_at / kSecond);
        CHECK(closed_at < 5 * kSecond || pictures > 60);
        clock += 1000;
    }
    // Asleep by its own button: its time goes on and is told, so that the window can be closed then too.
    CHECK(run(25 * kSecond, "3000 push power") && now >= 25 * kSecond && !said("the console is put to sleep") &&
          said("sleeps until the next run"));
    CHECK(last.width == 960 && last.height == 544 &&  // and its screen is dark
          std::ranges::all_of(last.pixels, [](std::uint32_t pixel) { return pixel == 0xFF00'0000; }));
    // The last thing that the input does wakes it: the run does not end while its syscon is about to.
    CHECK(run(27 * kSecond, "3000 push power\n25000 press power\n25010 release power", false) &&
          said("the syscon let the SoC go again"));
    // One that cannot wake is given up, and the console starts.
    asleep->memory.video_ram.reset();
    CHECK(!run(kSecond) && said("does not wake, and the console starts") && said("still starting"));
}

// The command a person runs, on the real firmware: to 0xA9 with --until, and without
// it to kEndAt, the time a test gives it.
// With a PC at the communication processor the kernel's text comes out there. Only counted:
// it is the firmware's.
TEST(kit_text_real_365) {
    const fs_path fw = env_or_skip("VITAEMU_FW_365");
    const fs_path key_dir = env_or_skip("VITAEMU_KEYS");
    RealFirmware real(fw, key_dir);
    struct Pc : CpNetwork {
        std::map<std::string, unsigned> lines;  // by who wrote them
        unsigned machines = 0;
        bool there = false;
        KitText text{[this](const std::string& line) { lines[line.substr(0, line.find(']') + 1)]++; }};
        void attached(Cp& cp, Scheduler& /*scheduler*/) override {
            cp.to_pc = [this](ByteSpan packet) { text.packet(packet); };
            cp.pc(true);
            machines++;
            there = true;
        }
        void detached() override { there = false; }
    };
    const auto pc = std::make_shared<Pc>();
    RunRequest request;
    request.max_instructions = 4'000'000'000;
    request.time_limit = 6'000'000'000'000;
    request.syscon = ernie_config_for(real.console, real.page);
    request.machine.cp_clock.seconds = 1'800'000'000;
    request.kit = pc;
    bool beyond = false;
    bool switched = false;
    request.out = [&](const std::string& line) { beyond = beyond || line.starts_with("stopped beyond"); };
    request.picture_wanted = [] { return false; };
    request.show = [](const Picture&) {};
    request.quit = [&] { return pc->lines.size() == 4 && pc->lines["[kernel 0]"] >= 20; };
    request.keep_syscon = [&](const ErnieBoard::Memory& memory) {
        switched = memory.scratchpad[kDipSwitchOffset + kKitPortSwitch / 8] >> (kKitPortSwitch % 8) & 1;
    };
    CHECK(run_second_loader(real.dev, real.console, real.keys, request) == 0);
    pc->text.flush();
    for (const auto& [who, count] : pc->lines)
        std::printf("  %s %u lines\n", who.c_str(), count);
    CHECK(!beyond && pc->machines == 1 && !pc->there && switched);
    CHECK(pc->lines.size() == 4 && pc->lines["[kernel 0]"] >= 20);
}

TEST(run_command_real_to_a9) {
    const fs_path fw = env_or_skip("VITAEMU_FW_365");
    const fs_path key_dir = env_or_skip("VITAEMU_KEYS");
    RealFirmware real(fw, key_dir);
    Bytes kept;
    const auto run = [&](std::optional<unsigned> until, std::vector<std::string>& lines) {
        RunRequest request;
        request.max_instructions = until ? kLimit : kWholeLimit;
        if (!until)
            request.time_limit = kEndAt;
        request.until = until;
        request.syscon = ernie_config_for(real.console, real.page);
        request.machine.cp_clock = {1'800'000'000, 60};
        request.keep_syscon = [&](const ErnieBoard::Memory& memory) { kept = memory.scratchpad; };
        request.out = [&](const std::string& line) { lines.push_back(line); };
        return run_second_loader(real.dev, real.console, real.keys, request);
    };
    // Where a line is; the end if there is none.
    const auto index_of = [](const std::vector<std::string>& lines, const std::string& line) {
        return static_cast<std::size_t>(std::ranges::find(lines, line) - lines.begin());
    };
    const auto starting = [](const std::vector<std::string>& lines, const std::string& prefix) {
        return std::count_if(lines.begin(), lines.end(),
                             [&](const std::string& line) { return line.starts_with(prefix); });
    };

    std::vector<std::string> to_a9;
    CHECK(run(0xA9, to_a9) == 0 && !to_a9.empty());
    // The syscon has what the communication processor said, and development mode with it.
    CHECK(kept.size() == kScratchpadSize && rd32(kept, kDipSwitchOffset) == 1'800'000'060 &&
          rd32(kept, kDipSwitchOffset + 8) == 1'800'000'000);
    CHECK((rd32(kept, kDipSwitchOffset + 4) & 0xFFFF) != 0 && kept[kDipSwitchOffset + 19] >> 7);
    std::size_t last = index_of(to_a9, "cmep: progress: 0x40");
    for (const char* code : {"0x81", "0x82", "0x83", "0x84", "0x85", "0x86", "0x87", "0x88", "0x89", "0xa1", "0xa2",
                             "0xa3", "0xa4", "0xa5", "0xa6", "0xa7", "0xa8"}) {
        const std::size_t at = index_of(to_a9, std::string("arm0: progress: ") + code);
        CHECK(last < at && at < to_a9.size());
        last = at;
    }
    CHECK(starting(to_a9, "arm0: uart: ") > 6);  // SKBL's six lines, then the next loader's
    const std::size_t reset = index_of(to_a9, "arm0: cmep reset: the ARM side reset the Cmep");
    CHECK(index_of(to_a9, "arm0: progress: 0x88") < reset &&
          reset < index_of(to_a9, "arm0: first loader: loaded the image the ARM posted"));
    CHECK(index_of(to_a9, "arm0: first loader: loaded the image the ARM posted") <
          index_of(to_a9, "arm0: progress: 0x89"));
    CHECK(starting(to_a9, "stopped beyond what this build models") == 0);
    CHECK(to_a9.back().find("0xa9 appeared: ") == 0);

    std::vector<std::string> whole;
    CHECK(run(std::nullopt, whole) == 0 && !whole.empty());
    for (const char* who : {"arm0", "arm1", "arm2", "arm3"})
        CHECK(starting(whole, std::string(who) + ": progress: 0xa9") == 1);
    CHECK(starting(whole, "stopped beyond what this build models") == 0);
    std::size_t next = 0;  // the modules' lines, in order
    for (const std::string& line : whole) {
        next += next < kModules.size() && line.starts_with("arm0: uart: [" + kModules[next] + " ") &&
                line.find(" OK") != std::string::npos;
    }
    CHECK(next == kModules.size());
    CHECK(index_of(whole, "second_loader reported success: the ARM is released to run the kernel boot loader") <
          whole.size());
    CHECK(whole.back() ==
          "reached 0xa9, the last progress code this build is known to reach: still running at the time limit");
    std::printf("  report lines: %zu with --until 0xa9, %zu without\n", to_a9.size(), whole.size());
}

// An ordinary Memory Stick in the memory card slot: the kernel's driver gives the slot its supply,
// reads what the stick says of itself, asks for the proof that only Sony's cards have, hears that
// the stick has no such command, and takes the supply away. docs/hardware/msif.md.
TEST(kernel_refuses_memory_stick) {
    const fs_path fw = env_or_skip("VITAEMU_FW_365");
    const fs_path key_dir = env_or_skip("VITAEMU_KEYS");
    RealFirmware real(fw, key_dir, {32});
    real.console.set_memory_card(true);  // or it restarts once: kernel_turns_its_card_on
    Skbl s(real);
    std::vector<std::string> said;
    s.vm.cmep.diag.set_sink([&](const std::string& line) {
        const std::size_t at = line.find("memory stick: ");
        if (at != std::string::npos)
            said.push_back(line.substr(at + 14));
    });
    s.vm.cmep.diag.enable(Channel::Emmc, true);
    auto file = std::make_shared<MemoryBlockDevice>(65536);
    s.vm.attach_memory_stick(file);
    Controls in;
    Controls out;
    in.memory_stick = true;
    s.vm.set_controls(in);
    const auto run = [&](unsigned ms) {
        for (unsigned i = 0; i < ms && !s.vm.cmep.diag.stopped(); i++)
            s.vm.run(1'000'000);
    };
    const std::vector<std::string> refusal = {"power on", "command 24", "command 48", "power off"};
    for (unsigned i = 0; i < 150 && said.size() < refusal.size() && !s.vm.cmep.diag.stopped(); i++)
        run(100);
    run(500);  // and that was all: it does not try again
    CHECK(said == refusal);
    // Out, and in again: the same once more, or up to three times while the shell starts.
    s.vm.set_controls(out);
    run(500);
    CHECK(said == refusal);
    said.clear();
    s.vm.set_controls(in);
    run(1500);
    CHECK(!said.empty() && said.size() % refusal.size() == 0 && said.size() <= 3 * refusal.size() &&
          !s.vm.cmep.diag.stopped());
    for (std::size_t n = 0; n < said.size(); n++)
        CHECK(said[n] == refusal[n % refusal.size()]);
}

// The real firmware and an ordinary SD card in the memory card slot (--sd-card). The kernel mounts it
// without the proof of a Vita memory card, and keeps the slot's supply on.
TEST(kernel_takes_sd_card) {
    const fs_path fw = env_or_skip("VITAEMU_FW_365");
    const fs_path key_dir = env_or_skip("VITAEMU_KEYS");
    RealFirmware real(fw, key_dir, {32});
    Skbl s(real);
    std::vector<std::string> said;
    s.vm.cmep.diag.set_sink([&](const std::string& line) {
        const std::size_t at = line.find("memory stick: ");
        if (at != std::string::npos)
            said.push_back(line.substr(at + 14));
    });
    s.vm.cmep.diag.enable(Channel::Emmc, true);
    constexpr std::uint32_t kSectors = 65536;
    constexpr std::uint32_t kFirst = 0x800;
    auto file = std::make_shared<MemoryBlockDevice>(kSectors);
    Bytes mbr(512);
    mbr[0x1BE + 4] = 7;
    wr32(mbr, 0x1BE + 8, kFirst);
    wr32(mbr, 0x1BE + 12, kSectors - kFirst);
    wr16(mbr, 0x1FE, 0xAA55);
    file->write_bytes(0, mbr);
    format_exfat(*file, kFirst, kSectors - kFirst, 1);
    s.vm.attach_sd_card(file);
    Controls in;
    in.memory_stick = true;
    s.vm.set_controls(in);
    for (unsigned i = 0; i < 30000 && said.size() < 4 && !s.vm.cmep.diag.stopped(); i++)
        s.vm.run(1'000'000);
    for (unsigned i = 0; i < 500 && !s.vm.cmep.diag.stopped(); i++)
        s.vm.run(1'000'000);  // it would have taken the supply away by now
    for (const std::string& line : said)
        std::printf("%s\n", line.c_str());
    CHECK(!s.vm.cmep.diag.stopped());
    const std::vector<MachineEvent>& events = s.vm.cmep.events();
    CHECK(std::count_if(events.begin(), events.end(), [](const MachineEvent& e) {
              return e.kind == "sd card" && e.text == "the firmware's memory card driver takes it";
          }) == 1);
    CHECK(said.size() >= 4 && said[0] == "power on" && said[1] == "command 24" && said[2] == "command 20");
    for (const char* never : {"power off", "command 48", "command 4b"})
        CHECK(std::ranges::find(said, never) == said.end());
}

// The real firmware and an SD card on a passive adapter (--sd-adapter): the driver sends the packet with
// which it speaks to any stick, nobody is ready, and it takes the supply away. No command reaches the
// card. docs/hardware/sd-adapter.md.
TEST(kernel_passes_over_adapter) {
    const fs_path fw = env_or_skip("VITAEMU_FW_365");
    const fs_path key_dir = env_or_skip("VITAEMU_KEYS");
    RealFirmware real(fw, key_dir, {32});
    Skbl s(real);
    unsigned packets = 0;
    unsigned others = 0;
    s.vm.cmep.diag.set_sink([&](const std::string& line) {
        if (line.find("sd adapter: packet ") != std::string::npos) {
            (line.find("packet 8004 on one line, 82 clocks: nobody is ready") != std::string::npos ? packets
                                                                                                   : others)++;
        }
    });
    s.vm.cmep.diag.enable(Channel::Emmc, true);
    s.vm.attach_sd_adapter(std::make_shared<MemoryBlockDevice>(65536));
    Controls in;
    in.memory_stick = true;
    s.vm.set_controls(in);
    const auto reports = [&] {
        const std::vector<MachineEvent>& events = s.vm.cmep.events();
        return std::count_if(events.begin(), events.end(),
                             [](const MachineEvent& e) { return e.kind == "sd adapter"; });
    };
    for (unsigned i = 0; i < 15000 && !reports() && !s.vm.cmep.diag.stopped(); i++)
        s.vm.run(1'000'000);
    for (unsigned i = 0; i < 500 && !s.vm.cmep.diag.stopped(); i++)
        s.vm.run(1'000'000);  // and that was all
    const SdCard::Heard& card = s.vm.sd_adapter()->card.heard();
    CHECK(!s.vm.cmep.diag.stopped() && reports() == 1 && packets == 9 && others == 0);
    CHECK(card.clocks == 9 * 82 && card.commands == 0 && card.answers == 0);
}

// The same with the adapter's own driver in the firmware's memory (--sd-driver): the kernel gets the card
// started, reads its partition table, and keeps the slot's supply on.
TEST(kernel_uses_adapter) {
    const fs_path fw = env_or_skip("VITAEMU_FW_365");
    const fs_path key_dir = env_or_skip("VITAEMU_KEYS");
    RealFirmware real(fw, key_dir, {32});
    Skbl s(real);
    s.vm.attach_sd_adapter(std::make_shared<MemoryBlockDevice>(65536), SlotAdapter::kWiring, true);
    Controls in;
    in.memory_stick = true;
    s.vm.set_controls(in);
    const SdCard::Heard& card = s.vm.sd_adapter()->card.heard();
    for (unsigned i = 0; i < 15000 && !card.sectors_read && !s.vm.cmep.diag.stopped(); i++)
        s.vm.run(1'000'000);
    for (unsigned i = 0; i < 500 && !s.vm.cmep.diag.stopped(); i++)
        s.vm.run(1'000'000);  // it would have taken the supply away by now
    std::printf("%s\n", s.vm.sd_adapter()->report().c_str());
    std::vector<std::string> said;
    for (const MachineEvent& e : s.vm.cmep.events()) {
        if (e.kind == "sd adapter")
            said.push_back(e.text);
    }
    CHECK(!s.vm.cmep.diag.stopped() && card.sectors_read == 1);
    CHECK(said == std::vector<std::string>{"its driver is in the place of the firmware's memory card driver"});
}

// The real firmware and a Vita memory card without a certificate. With the seed from the firmware and
// any media id the card passes the console's challenge: command 0x4A is the console's own proof, which
// it sends only when the card's MAC is the one it worked out. Then it looks at the exFAT volume and
// asks for the certificate, 0x4B. This card has none, so the console turns it away there and takes
// the slot's supply away, as it does with any card that is not genuine.
TEST(kernel_memory_card_authenticates) {
    const fs_path fw = env_or_skip("VITAEMU_FW_365");
    const fs_path key_dir = env_or_skip("VITAEMU_KEYS");
    RealFirmware real(fw, key_dir, {32});
    Skbl s(real);
    std::vector<std::string> said;
    s.vm.cmep.diag.set_sink([&](const std::string& line) {
        const std::size_t at = line.find("memory stick: ");
        if (at != std::string::npos)
            said.push_back(line.substr(at + 14));
    });
    s.vm.cmep.diag.enable(Channel::Emmc, true);

    constexpr std::uint32_t kSectors = 65536;
    constexpr std::uint32_t kFirst = 0x800;  // 32 MB
    auto file = std::make_shared<MemoryBlockDevice>(kSectors);
    Bytes mbr(512);
    mbr[0x1BE + 4] = 7;  // one partition, exFAT
    wr32(mbr, 0x1BE + 8, kFirst);
    wr32(mbr, 0x1BE + 12, kSectors - kFirst);
    wr16(mbr, 0x1FE, 0xAA55);
    file->write_bytes(0, mbr);
    format_exfat(*file, kFirst, kSectors - kFirst, 1);

    CardAuth::Identity id{};
    const Bytes mid = hex("a0a1a2a3a4a5a6a7a8a9aaabacadaeaf");
    std::ranges::copy(mid, id.media_id.begin());
    id.capacity_exponent = 25;
    s.vm.attach_memory_card(file, CardAuth(rmauth_seed_from_emmc(real.dev, KeyStore::load_sceutils_dir(key_dir)), id));
    Controls in;
    in.memory_stick = true;
    s.vm.set_controls(in);
    const auto off = [&] { return std::ranges::find(said, "power off") != said.end(); };
    for (unsigned i = 0; i < 30000 && !off() && !s.vm.cmep.diag.stopped(); i++)
        s.vm.run(1'000'000);
    if (s.vm.cmep.diag.stopped())
        std::printf("stopped: %s, %s\n", s.vm.cmep.diag.report().kind.c_str(), s.vm.cmep.diag.report().detail.c_str());
    for (const std::string& line : said)
        std::printf("%s\n", line.c_str());
    CHECK(!s.vm.cmep.diag.stopped());
    CHECK((said == std::vector<std::string>{"power on", "command 24", "command 48", "command 49", "command 4a",
                                            "command 20", "command 20", "command 4b", "power off"}));
}

// The seed read through the eMMC's own os0 partition equals the one read straight from the
// firmware file -- so the --memory-card CLI, which has only the eMMC, gets the right seed.
TEST(card_seed_from_emmc) {
    const fs_path fw = env_or_skip("VITAEMU_FW_365");
    const fs_path key_dir = env_or_skip("VITAEMU_KEYS");
    RealFirmware real(fw, key_dir);
    const KeyStore keys = KeyStore::load_sceutils_dir(key_dir);
    const auto from_emmc = rmauth_seed_from_emmc(real.dev, keys);
    const auto from_file = rmauth_media_seed_from_self(read_file(fw / "fs" / "os0" / "sm" / "rmauth_sm.self"), keys);
    CHECK(from_emmc == from_file);
    // With HENkaku Enso the entry of the os0 in use leads to its loader: the other os0 has the seed as well.
    MasterBlock mb = MasterBlock::parse(real.dev.read_bytes(0, kSectorSize));
    const auto in_use =
        std::ranges::find_if(mb.partitions, [](const Partition& p) { return p.code == PartCode::Os0 && p.active; });
    CHECK(in_use != mb.partitions.end());
    in_use->offset = kEnsoSector;
    real.dev.write_bytes(0, mb.serialise());
    CHECK(rmauth_seed_from_emmc(real.dev, keys) == from_file);
}

TEST(kernel_finds_adapter) { finds_adapter(NetAdapter::Kind::Smsc); }
TEST(kernel_finds_hub) { finds_hub(NetAdapter::Kind::Smsc); }
TEST(kernel_finds_realtek) { finds_adapter(NetAdapter::Kind::Realtek); }
TEST(kernel_finds_realtek_hub) { finds_hub(NetAdapter::Kind::Realtek); }
TEST(skbl_slice_1) { skbl_slice(1); }
TEST(skbl_slice_16) { skbl_slice(16); }
TEST(skbl_slice_4096) { skbl_slice(4096); }

}  // namespace

}  // namespace vitaemu
