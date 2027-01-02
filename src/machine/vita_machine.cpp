#include "machine/vita_machine.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <format>
#include <map>
#include <ranges>
#include <stdexcept>
#include <utility>

#include "boot/loader_image.h"
#include "common/bytes.h"
#include "hw/arm/global_timer.h"
#include "hw/board/camera_sensor.h"
#include "hw/board/clock_generator.h"
#include "hw/board/hdmi_monitor.h"
#include "hw/radio/radio_chip.h"
#include "hw/register_list.h"
#include "hw/soc/camera_port.h"
#include "hw/soc/dmac.h"
#include "hw/soc/perf_monitor.h"
#include "hw/soc/soc_timer.h"
#include "hw/soc/spi_master.h"
#include "machine/adapter_driver.h"
#include "machine/audio_path.h"
#include "machine/card_check.h"
#include "machine/network_drivers.h"
#include "machine/two_threads.h"

namespace vitaemu {

namespace {
using Kind = RegisterList::Kind;

// Blocks the loaders and the kernel write a few settings to: docs/hardware/interconnect.md.
void map_settings_blocks(Bus& bus) {
    const auto map = [&bus](Addr base, const char* name, std::map<Addr, Kind> registers) {
        bus.map_device(base, 0x1000, std::make_shared<RegisterList>(name, std::move(registers)));
    };
    constexpr Kind kWrite = Kind::WriteOnly;
    constexpr Kind kBoth = Kind::ReadWrite;
    constexpr Kind kZero = Kind::ReadZero;
    const auto range = [](std::map<Addr, Kind> registers, Addr first, Addr last, Kind kind = Kind::ReadWrite) {
        for (Addr at = first; at <= last; at += 4)
            registers.emplace(at, kind);
        return registers;
    };
    static constexpr const char* kInterconnect[] = {"interconnect 0", "interconnect 1", "interconnect 2",
                                                    "interconnect 3", "interconnect 4", "interconnect 5"};
    for (Addr n = 0; n < 6; n++)
        map(0xEC070000 + n * 0x100000, kInterconnect[n], {{0x78, kWrite}, {0x7C, kWrite}});
    // What the kernel's lowio sets up: docs/hardware/lowio-blocks.md.
    map(0xE20C0000, "pwm", {{0x00, kBoth}, {0x04, kBoth}, {0x08, kBoth}, {0x20, kBoth}, {0x24, kBoth}, {0x28, kBoth}});
    // The audio blocks: docs/hardware/audio.md. The mixers, the clocks and I2S 7 are in map_lowio.
    static constexpr const char* kI2s[] = {"i2s 0", "i2s 1", "i2s 2", "i2s 3", "i2s 5", "i2s 4"};
    for (Addr n = 0; n < std::size(kI2s); n++) {
        map(0xE0420000 + 0x10000 * n, kI2s[n],
            {{0x04, kBoth}, {0x10, kBoth}, {0x14, kZero}, {0x18, kBoth}, {0x20, kBoth}, {0x24, kBoth}, {0xF8, kBoth}});
    }
    map(0xE04D0000, "s/pdif", {{0x00, kBoth}, {0x1C, kBoth}});
    map(0xE04D2000, "s/pdif, transmitter", {{0x00, kBoth}});
    map(0xE04D3000, "s/pdif, clock", range({{0x00, kBoth}}, 0x200, 0x248));
    map(0xE8200000, "video memory controller",
        {{0x00, kBoth},
         {0x04, kBoth},
         {0x08, kBoth},
         {0x0C, kBoth},
         {0x10, kBoth},
         {0x14, kBoth},
         {0x18, kBoth},
         {0x1C, kBoth},
         {0x24, Kind::Refresh},
         {0x28, kBoth},
         {0x2C, kBoth},
         {0x38, kBoth},
         {0x3C, kBoth},
         {0x230, kBoth},
         {0x234, kBoth},
         {0x238, kBoth},
         {0x23C, kBoth},
         {0x240, kBoth},
         {0x244, kBoth}});
    map(0xEC560000, "lpddr1 firewall", {{0x880, kWrite}, {0x884, kWrite}, {0x888, kWrite}, {0x88C, kWrite}});
    map(0xEC060000, "lpddr0 firewall",
        {{0x48, kWrite},
         {0x4C, kWrite},
         {0x480, kWrite},
         {0x484, kWrite},
         {0x488, kBoth},
         {0x48C, kBoth},
         {0x4A0, kBoth},
         {0x4A4, kBoth},
         {0x4A8, kBoth},
         {0x4AC, kBoth}});
}

std::shared_ptr<RegisterList> audio_clocks() {
    std::map<Addr, Kind> registers = {{0x00, Kind::ReadWrite}, {0x100, Kind::ReadWrite}};
    for (Addr at = 0x08; at <= 0x4C; at += 4)
        registers.emplace(at, Kind::ReadWrite);
    return std::make_shared<RegisterList>("audio clocks", std::move(registers));
}

std::shared_ptr<RegisterList> speaker_port() {
    constexpr Kind kBoth = Kind::ReadWrite;
    return std::make_shared<RegisterList>("i2s 7", std::map<Addr, Kind>{{0x04, kBoth},
                                                                        {0x10, kBoth},
                                                                        {0x14, Kind::ReadZero},
                                                                        {0x18, kBoth},
                                                                        {0x20, kBoth},
                                                                        {0x24, kBoth},
                                                                        {0xF8, kBoth}});
}

Random seeded(std::uint64_t seed) {
    const std::string text = "dmac 5 " + std::to_string(seed);
    return Random::from_seed(Bytes(text.begin(), text.end()));
}

constexpr std::uint32_t kHoldValue = 0x0001000F;                          // the reset register with all four cores held
constexpr unsigned kWordTimerInterrupt = 128, kLongTimerInterrupt = 136;  // of the first of each
constexpr unsigned kMailboxInterrupt = 200;  // the Cmep's mailbox word is not 0; the next one: its second word
// How far an ARM core may get ahead of another that is awake after an event was sent, until every
// one that is awake has run kLook instructions and so has looked what it was about. The firmware's
// meeting of four cores needs it: the last to come sets a counter back that the others wait for,
// and none may be back there before all have looked.
// To look takes the others three instructions, and a turn has eight, so what counts is how far
// one gets ahead: kClose, and up to kCloseOn more to end at a branch. The next meeting is about
// 30 on. A turn cut inside a block costs a translation of its own. (kLook 4 passes
// vita_machine_meeting too, 0 does not.)
constexpr std::uint64_t kClose = 8, kLook = 16;
// An ARM instruction takes a clock until the guest has chosen the clock, and what arm_cost says from
// then on: about kArmClocks, which only the length of the turns goes by, and half a clock at least. A
// read of a device takes kDeviceRead besides. Measured on a dev kit (docs/hardware/cortex-a9.md, "How
// long things take").
constexpr unsigned kArmClocks = 2;
constexpr Picoseconds kDeviceRead = 200'000;
constexpr std::uint64_t kSharedSlice = 256;               // a lone ARM core's slice while the Cmep is awake
constexpr std::uint64_t kVeneziaSlice = MepTurns::kTurn;  // of each of its cores; the VIP's too
constexpr std::uint64_t kPspSlice = 256;
constexpr unsigned kUsbPort = 2;
constexpr unsigned kFloatInterrupt = 36;  // of core 0
constexpr unsigned kPspInterrupt = 64;    // of line 0 from the PSP
constexpr unsigned kPspArmLines = 16;     // from 80 the numbers are Venezia's
constexpr Picoseconds kSecond = 1'000'000'000'000ull;
constexpr std::uint64_t kVipMhz[] = {0, 41, 55, 83, 111, 166, 222};
constexpr Picoseconds kIdleSyscon = kSecond / 1000;  // how far it may be behind while no frame is open
constexpr unsigned kCardInterrupt = 60,
                   kMsifInterrupt = 61;  // something went into the memory card slot or came out; its controller
constexpr Addr kDmac[] = {0xE3000000, 0xE3010000, 0xE5000000, 0xE5010000, 0xE0400000, armmap::dmac5, 0xE50C0000};
constexpr unsigned kCableLine = 5;  // GPIO 0's pin that is low while a PC's cable waits for the driver
constexpr unsigned kHdmiLine = 13;  // GPIO 0's pin from the HDMI transmitter
constexpr unsigned kMotionSelect = 27, kMotionLine = 28;  // GPIO 0's pins to the motion sensor chip
constexpr Picoseconds kSocPatience = 5 * kSecond;         // the syscon lets the SoC go after 1.77 s
constexpr unsigned kDebugSdioInterrupt[2] = {176, 184};   // of the first channel of each function
}  // namespace

VitaMachine::VitaMachine(const MachineOptions& options)
    : cmep(options),
      options_(options),
      random_(seeded(options.seed)),
      arm_clock_(options.arm_ps_per_instruction),
      arm_instruction_(arm_clock_) {
    if (options.arm_slice == 0 || options.cmep_slice == 0 || options.arm_ps_per_instruction == 0)
        throw std::invalid_argument("VitaMachine: a slice and the ARM instruction time must not be 0");

    // The ARM's address space: the scratch buffer twice, DRAM and a second bank of it,
    // its own devices, and the objects the Cmep's bus has for GPIO 0, the UARTs,
    // pervasive, the first DDR controller and the eMMC's SD controller.
    const std::shared_ptr<Ram> scratch = cmep.secure_ram0();
    const std::shared_ptr<Ram> dram = cmep.dram();
    arm_bus.map_ram(armmap::scratch, scratch, 0, scratch->bytes().size(), "scratch buffer");
    arm_bus.map_ram(armmap::scratch_alias, scratch, 0, scratch->bytes().size(), "scratch buffer (0x1F000000)");
    arm_bus.map_ram(armmap::dram, dram, 0, dram->bytes().size(), "dram");
    if (options.dram2_bytes)
        dram2_ = options.kept.dram2 ? options.kept.dram2 : std::make_shared<Ram>(options.dram2_bytes, Ram::Kind::Gated);
    if (dram2_)
        arm_bus.map_ram(armmap::dram2, dram2_, 0, dram2_->bytes().size(), "dram, second bank");
    compat_ram_ = std::make_shared<Ram>(armmap::compat_ram_size);
    arm_bus.map_ram(armmap::compat_ram, compat_ram_, 0, armmap::compat_ram_size, "compat ram");
    video_ram_ = options.kept.video_ram ? options.kept.video_ram
                                        : std::make_shared<Ram>(armmap::video_ram_size, Ram::Kind::Gated);
    options_.kept = {};  // they are the machine's now
    arm_bus.map_ram(armmap::video_ram, video_ram_, 0, armmap::video_ram_size, "video ram");
    const std::shared_ptr<Ram> venezia_ram = cmep.secure_ram1();
    arm_bus.map_ram(armmap::venezia_ram, venezia_ram, 0, venezia_ram->bytes().size(), "venezia ram");
    for (Addr n = 0; n < core_watch_.size(); n++) {
        core_watch_[n] = std::make_shared<CoreWatch>();
        arm_bus.map_device(armmap::vfp_interrupts + 0x1000 * n, 0x1000, core_watch_[n]);
        core_watch_[n]->on_interrupt = [this, n](bool level) { gic_->set_line(kFloatInterrupt + n, level); };
    }
    scu_ = std::make_shared<Scu>();
    scu_->coherent_cores = [this] {
        std::uint32_t out = 0;
        for (unsigned n = 0; n < cores_.size(); n++)
            out |= (cores_[n]->sysreg(15, 0, 1, 0, 1, true) >> 6 & 1) << n;  // SMP of the auxiliary control register
        return out;
    };
    pl310_ = std::make_shared<Pl310>();
    gic_ = std::make_unique<Gic>(cmep.diag);
    arm_bus.map_device(armmap::scu, 0x100, scu_);
    arm_bus.map_device(armmap::pl310, 0x1000, pl310_);
    arm_bus.map_device(armmap::gpio0, 0x100, cmep.gpio_ptr(0));
    for (unsigned port = 0; port < cmepmap::uart_ports; port++)
        arm_bus.map_device(armmap::uart0 + 0x10000 * port, 0x100, cmep.uart_ptr(port));
    arm_bus.map_device(armmap::pervasive, 0x11000, cmep.pervasive_ptr());
    arm_bus.map_device(armmap::ddrc0, 0x10000, cmep.ddrc_ptr());
    if (dram2_) {
        arm_bus.map_device(armmap::ddrc1, 0x10000,
                           std::make_shared<Ddrc>(std::uint8_t{0x01}, std::uint8_t{0x14}, "ddrc 1"));
    }
    // The eMMC's controller goes on writing through the Cmep's bus. The other two, for the
    // game card and the Wi-Fi chip, have nothing in them.
    arm_bus.map_device(armmap::sdif0, 0x100, cmep.sdif_ptr());
    cmep.sdif().take_time(scheduler, [this] { return now(); }, [this] { wake_ends_slice(); });
    cmep.bignum().take_time(
        scheduler, [this] { return now(); }, [this] { return cmep.cpu.clock_hz(); }, [this] { wake_ends_slice(); });
    const std::shared_ptr<Sdif> sdif[] = {cmep.sdif_ptr(), std::make_shared<Sdif>(arm_bus, cmep.diag, "sdif1"),
                                          std::make_shared<Sdif>(arm_bus, cmep.diag, "sdif2")};
    for (unsigned n = 0; n < 3; n++)
        sdif[n]->on_interrupt = [this, n](bool level) { gic_->set_line(220 + n, level); };
    arm_bus.map_device(armmap::sdif1, 0x100, sdif[1]);
    arm_bus.map_device(armmap::sdif2, 0x100, sdif[2]);
    wifi_slot_ = sdif[2];
    map_msif();
    arm_bus.map_device(armmap::gic_cpu, 0x100, gic_->cpu_interface());
    private_timers_ = std::make_shared<PrivateTimers>(scheduler, [this] { return now(); });
    private_timers_->core = [this] { return is_arm(running_) ? running_ - kArm0 : 0; };
    private_timers_->on_zero = [this](unsigned core, unsigned id) { gic_->raise_private(core, id); };
    private_timers_->on_reset_request = [this](unsigned core) {
        cmep.diag.stop("arm watchdog",
                       "core " + std::to_string(core) +
                           "'s watchdog has come to 0 and asks for a reset: what the console does then is not known");
    };
    private_timers_->on_alarm_set = [this] { wake_ends_slice(); };
    arm_bus.map_device(armmap::private_timers, 0x100, private_timers_);
    arm_bus.map_device(armmap::gic_distributor, 0x1000, gic_->distributor());
    // An access is the running core's, with the view of the world it is in; the host's
    // own are core 0's, secure.
    gic_->who = [this] {
        const bool arm = is_arm(running_);
        const unsigned core = arm ? running_ - kArm0 : 0;
        return Gic::Who{core, !arm || cores_[core]->secure()};
    };
    gic_->on_trace = [this](const std::string& what) { cmep.diag.event(Channel::Irq, "irq: " + what); };
    cmep.mailbox().on_message_line = [this](bool level) { gic_->set_line(kMailboxInterrupt, level); };
    cmep.mailbox().on_second_message_line = [this](bool level) { gic_->set_line(kMailboxInterrupt + 1, level); };
    arm_bus.map_device(armmap::mailbox, 0x60, cmep.mailbox().arm_side());
    cmep.mailbox().on_arm_post = [this] { on_arm_post(); };
    const auto control = std::make_shared<CmepControl>(cmep.diag, [this] { return cmep.boot_status().value(); });
    control->on_reset = [this](bool held) { on_cmep_reset(held); };
    arm_bus.map_device(armmap::cmep_control, 0x10, control);
    map_settings_blocks(arm_bus);
    map_timers();
    map_lowio();
    map_display();
    map_gpu();
    map_devkit();
    map_psp();
    map_usb();
    wire_resets();
    arm_bus.set_observer(&cmep.diag);

    cmep.diag.name_processor(kCmep, "cmep");
    if (options.two_threads) {
        two_ = std::make_unique<TwoThreads>(*this);
        two_->quantum = std::max<Picoseconds>(options.two_threads_apart, 1);
    }
    for (unsigned n = 0; n < cores_.size(); n++) {
        const bool own_code = n == 0 || (two_ && n == TwoThreads::kCore);
        cores_[n] = std::make_unique<ArmCore>(n, arm_bus, cmep.diag, own_code ? nullptr : cores_[0].get());
        if (two_ && own_code && !cores_[n]->set_parallel())
            throw std::invalid_argument("VitaMachine: two threads are not possible in this build");
        cores_[n]->map_ram(armmap::scratch, scratch->bytes().data(), scratch->bytes().size());
        cores_[n]->map_ram(armmap::scratch_alias, scratch->bytes().data(), scratch->bytes().size());
        cores_[n]->map_ram(armmap::dram, dram->bytes().data(), dram->bytes().size());
        if (dram2_)
            cores_[n]->map_ram(armmap::dram2, dram2_->bytes().data(), dram2_->bytes().size());
        cores_[n]->map_ram(armmap::compat_ram, compat_ram_->bytes().data(), compat_ram_->bytes().size());
        cores_[n]->map_ram(armmap::video_ram, video_ram_->bytes().data(), video_ram_->bytes().size());
        cores_[n]->map_ram(armmap::venezia_ram, venezia_ram->bytes().data(), venezia_ram->bytes().size());
        cores_[n]->set_fresh(options.arm_fresh);
        cores_[n]->on_sev = [this, n] { on_sev(kArm0 + n); };
        cores_[n]->on_shared_maintenance = [this, n](const ArmMaintenance& what) {
            if (two_) {
                drop_everywhere(n, what);
                return;
            }
            if (what.what == ArmMaintenance::What::Code)
                return;  // they share it
            for (unsigned other = 0; other < cores_.size(); other++) {
                if (other != n)
                    cores_[other]->apply(what);
            }
        };
        cmep.diag.name_processor(kArm0 + n, "core " + std::to_string(n));
    }
    // Another core's line, raised by the one that is running: that one's slice ends, so
    // the other sees the line when it was raised.
    gic_->on_line = [this](unsigned core, ArmLine line, bool level) {
        if (apart_ones_ && two_->set_line(core, line == ArmLine::Irq ? 0 : 1, level))
            return;
        cores_[core]->set_irq(line == ArmLine::Irq ? 0 : 1, level);
        look_ = true;
        if (level && running_ != kArm0 + core)
            wake_ends_slice();
    };
    cmep.annotate = [this](MachineEvent& event) { annotate(event); };
}

ArmCore& VitaMachine::core(unsigned n) { return *cores_.at(n); }

void VitaMachine::map_timers() {
    const auto add = [this](SocTimer::Kind kind, const char* name, unsigned n, Addr first, unsigned interrupt) {
        const auto timer =
            std::make_shared<SocTimer>(name + std::to_string(n), kind, cmep.diag, scheduler, [this] { return now(); });
        timer->on_interrupt = [this, line = interrupt + n](bool level) { gic_->set_line(line, level); };
        timer->on_alarm_set = [this] { wake_ends_slice(); };
        arm_bus.map_device(first + 0x1000 * n, 0x1000, timer);
    };
    for (unsigned n = 0; n < 6; n++)
        add(SocTimer::Kind::Long, "long timer ", n, armmap::long_timer0, kLongTimerInterrupt);
    for (unsigned n = 0; n < 8; n++)
        add(SocTimer::Kind::Word, "word timer ", n, armmap::word_timer0, kWordTimerInterrupt);
}

void VitaMachine::map_lowio() {
    const auto line = [this](unsigned interrupt) {
        return [this, interrupt](bool level) { gic_->set_line(interrupt, level); };
    };
    static constexpr unsigned kGpioInterrupt[2][5] = {{248, 249, 250, 251, 252}, {253, 254, 49, 50, 51}};
    for (unsigned port = 0; port < 2; port++) {
        cmep.gpio(port).on_interrupt = [this, port](unsigned word, bool level) {
            gic_->set_line(kGpioInterrupt[port][word], level);
        };
    }
    arm_bus.map_device(armmap::gpio1, 0x100, cmep.gpio_ptr(1));
    cmep.gpio(0).set_input(kCableLine, true);  // nothing is in the connector
    arm_bus.map_device(armmap::spi0, 0x100, cmep.spi_ptr());
    // Which interrupt controller 1 has is not known, and nobody asks for it.
    motion_spi_ = std::make_shared<SpiMaster>(1, 8, cmep.diag);
    panel_spi_ = std::make_shared<SpiMaster>(2, 16, cmep.diag);
    panel_spi_->on_interrupt = line(234);
    oled_ = std::make_shared<OledPanel>(cmep.diag);
    panel_spi_->attach(oled_);
    cmep.on_board_pin = [this](unsigned pin, bool level) {
        if (pin == 0)
            oled_->power(level);
        if (pin == kMotionSelect && motion_) {
            run_motion(now());
            motion_->set_program_select(level);
        }
    };
    arm_bus.map_device(armmap::spi0 + 0x10000, 0x100, motion_spi_);
    arm_bus.map_device(armmap::spi0 + 0x20000, 0x100, panel_spi_);
    for (unsigned n = 0; n < i2c_.size(); n++) {
        i2c_[n] = std::make_shared<I2c>(n, cmep.diag);
        i2c_[n]->on_interrupt = line(142 + n);
        i2c_[n]->take_time(scheduler, [this] { return now(); }, [this] { wake_ends_slice(); });
        arm_bus.map_device(armmap::i2c0 + 0x10000 * n, 0x1000, i2c_[n]);
    }
    std::vector<Venezia::Memory> of_venezia = drams<Venezia::Memory>();
    of_venezia.insert(of_venezia.begin(), {armmap::venezia_ram, cmep.secure_ram1()});
    venezia_ = std::make_shared<Venezia>(std::move(of_venezia), cmep.diag, kVenezia0);
    venezia_->on_interrupt = [this](unsigned slot, bool level) { gic_->set_line(80 + slot, level); };
    venezia_->on_work = [this] { wake_ends_slice(); };
    venezia_->clock = [this] { return venezia_count(now()); };
    venezia_->windows = [this] {
        const auto word = [this](Addr offset) { return cmep.pervasive().peek(0x10000 + offset); };
        VeneziaWindows w;
        w.image = word(0x380);
        for (unsigned n = 0; n < 4; n++) {
            w.uncached[n] = word(0x390 + 4 * n);
            w.public_memory[n] = word(0x3A0 + 4 * n);
        }
        return w;
    };
    for (unsigned n = 0; n < Venezia::kCores; n++)
        cmep.diag.name_processor(kVenezia0 + n, "venezia " + std::to_string(n));
    cmep.pervasive().venezia = venezia_;
    cmep.pervasive().on_venezia_reset = [this](bool held) {
        venezia_->hold(held);
        set_asleep(kVenezia, false);
        time_[kVenezia] = now();
    };
    map_vip();
    const auto codec = codec_ = std::make_shared<AudioCodec>();
    const auto clocks = audio_clocks();
    const auto speakers = speaker_port();
    i2c_[0]->attach(AudioCodec::kAddress, codec);
    arm_bus.map_device(0xE04DC000, 0x1000, clocks);
    arm_bus.map_device(0xE0490000, 0x1000, speakers);
    const auto sound = sound_ = std::make_shared<AudioPath>(cmep.diag, codec, clocks, speakers);
    sound->on_sound = [this](Picoseconds from, ByteSpan samples) {
        if (on_sound)
            on_sound(from, samples);
    };
    sound->on_digital_sound = [this](Picoseconds from, ByteSpan samples) {
        if (on_hdmi_sound)
            on_hdmi_sound(from, samples);
    };
    sound->digital_is_heard = [this] { return !hdmi_dark(); };
    // The codec sends to I2S port 1 while bit 0 of the port's 0x04 is set. Bluetooth's port and the modem's bring
    // nothing.
    sound->on_record = [this, codec](Addr port, std::uint64_t at, std::size_t count) {
        std::uint32_t control = 0;
        if (port != 0xE0430100 || !arm_bus.read(0xE0430004, 4, control) || !(control & 1))
            return std::vector<SoundFrame>(count);
        std::vector<std::int16_t> heard(count);
        for (std::size_t n = 0; microphone && n < count; n++)
            heard[n] = microphone(sound_time(at + n));
        return codec->record(heard);
    };
    for (Addr n = 0; n < sound->mixers.size(); n++)
        arm_bus.map_device(0xE04A0000 + 0x10000 * n, 0x1000, sound->mixers[n]);
    i2c_[0]->attach(ClockGenerator::kAddress, std::make_shared<ClockGenerator>());
    // On this board the camera at the back is on bus 0 and port 0, the one at the front on 1.
    for (unsigned n = 0; n < 2; n++) {
        const auto sensor = std::make_shared<CameraSensor>(n == 1);
        i2c_[n]->attach(CameraSensor::kAddress, sensor);
        if (options_.scene) {
            sensor->look_at(options_.scene, [this] {
                if (!motion_)
                    return ConsoleAxes(MotionPose{}.axes());
                run_motion(now());
                return motion_->axes();
            });
        }
        const auto receiver = make_csi_receiver();
        const auto port = std::make_shared<CameraPort>(n, receiver, arm_bus, cmep.diag, scheduler);
        port->period = [sensor]() -> std::optional<Picoseconds> {
            return sensor->sends() ? std::optional(sensor->period()) : std::nullopt;
        };
        port->see = [sensor](std::uint64_t number, unsigned width, unsigned height) {
            return sensor->see(number, width, height);
        };
        port->on_interrupt = line(166 + 2 * n);
        port->on_alarm_set = [this] { wake_ends_slice(); };
        arm_bus.map_device(armmap::cif0 + 0x10000 * n, 0x1000, port);
        arm_bus.map_device(armmap::csi0 + 0x10000 * n, 0x1000, receiver);
    }
    arm_bus.map_device(cmepmap::dmac5_keyring, 0x1000, cmep.dma_keyring->arm_side());
    for (unsigned n = 0; n < std::size(kDmac); n++) {
        const auto dmac = std::make_shared<Dmac>(
            n, arm_bus, cmep.diag, scheduler, [this] { return now(); }, n == 5 ? &random_ : nullptr);
        dmac->takes_time = n < 4;
        if (n == 5)
            dmac->keys = cmep.dma_keyring;
        if (n == 4) {
            dmac->sound = sound;
            const auto catch_up = [all = dmac.get(), path = sound.get()] {
                all->catch_up_sound();
                path->finish();
            };
            catch_up_sound_ = codec->before_change = clocks->before_write = speakers->before_write = catch_up;
            for (const auto& mixer : sound->mixers)
                mixer->before_change = catch_up;
        }
        if (n == 6 && options_.kit_debug_links) {
            dmac->on_fifo_write = [this](Addr at, ByteSpan data) {
                if (at != armmap::debug_sdio1)  // the FIFO of function 1, at offset 0
                    return false;
                debug_sdio_[1]->fifo_write(data);
                return true;
            };
        }
        if (n == 6 && options_.kit_debug_links) {
            dmac->on_fifo_read = [this](Addr at, std::size_t size) {
                return at == armmap::debug_sdio1 ? debug_sdio_[1]->fifo_read(size) : std::nullopt;
            };
        }
        dmac->on_alarm_set = [this] { wake_ends_slice(); };
        dmac->on_interrupt = [this, first = 112 + 2 * n + (n > 4 ? 2 : 0)](unsigned l, bool level) {
            gic_->set_line(first + l, level);
        };
        arm_bus.map_device(kDmac[n], 0x1000, dmac);
        dmacs_.push_back(dmac.get());
    }
}

void VitaMachine::map_display() {
    // Each head's clock is made by its words in pervasive. Nothing is connected to HDMI before attach_hdmi.
    static constexpr unsigned kDsiInterrupt[2] = {213, 210};
    static constexpr unsigned kIftuInterrupt[2] = {204, 206};
    for (unsigned head = 0; head < 2; head++) {
        iftu_[head] = std::make_shared<IftuHead>(head, arm_bus, cmep.diag);
        dsi_[head] = std::make_shared<Dsi>(head, 0, cmep.diag, scheduler, [this] { return now(); });
        iftu_[head]->on_interrupt = [this, head](unsigned plane, bool level) {
            gic_->set_line(kIftuInterrupt[head] + plane, level);
        };
        iftu_[head]->scanning = [dsi = dsi_[head].get()] { return dsi->scanning(); };
        dsi_[head]->on_interrupt = [this, head](bool level) { gic_->set_line(kDsiInterrupt[head], level); };
        dsi_[head]->on_fetch = [this, head](Lines lines) {
            iftu_[head]->fetch(lines);
            if (now() >= keep_pictures_from)
                keep(head, lines);
            if (head == 0)
                gpu_->frame();
            if (head == 0)
                sound_->hand_out(sound_frame(now()));
            if (const auto& begins = head ? on_monitor_picture : on_picture)
                begins();
        };
        dsi_[head]->on_alarm_set = [this] { wake_ends_slice(); };
        arm_bus.map_device(armmap::iftu0 + 0x10000 * head, 0x3000, iftu_[head]);
        arm_bus.map_device(armmap::dsi0 + 0x10000 * head, 0x1000, dsi_[head]);
    }
    set_pixel_clock(0);
    const auto converter = std::make_shared<IftuConverter>(arm_bus, cmep.diag);
    const VipMemory pictures = [this](unsigned space) {
        return Addr{cmep.pervasive().peek(space ? 0x10F60 : 0x10F64)};
    };
    converter->vip_memory = iftu_[0]->vip_memory = iftu_[1]->vip_memory = pictures;
    converter->on_interrupt = [this](bool level) { gic_->set_line(255, level); };
    arm_bus.map_device(armmap::iftu0 + 0x20000, 0x1000, converter);
}

void VitaMachine::map_vip() {
    vip_ = std::make_shared<Vip>(drams<Vip::Memory>(), cmep.diag, kVip0);
    Pervasive& p = cmep.pervasive();
    vip_->on_interrupt = [this](unsigned core, bool level) { gic_->set_line(56 + core, level); };
    vip_->on_work = [this] { wake_ends_slice(); };
    vip_->clock = [this] { return static_cast<std::uint64_t>(now() / vip_instruction_at_most()); };
    vip_->windows = [&p] { return VipWindows{p.peek(0x10100), {p.peek(0x10114), p.peek(0x10110)}}; };
    for (unsigned n = 0; n < Vip::kCores; n++)
        cmep.diag.name_processor(kVip0 + n, "vip " + std::to_string(n));
    p.vip = vip_;
    p.vip_locks = vip_->locks();
    p.on_vip_reset = [this](bool held) {
        vip_->hold(held);
        set_asleep(kVip, false);
        time_[kVip] = now();
    };
    p.on_arm_clock = [this](unsigned hz) {
        std::optional<TwoThreads::Alone> alone;
        if (on_two_threads())
            alone.emplace(*two_);
        if (is_arm(running_)) {  // what it has run so far took the old time
            time_[running_] = now();
            slice_start_ = spent(running_);
            wake_ends_slice();
        }
        if (alone)
            two_->clock_changes();
        arm_clock_ = kSecond / hz;
        arm_instruction_ = kArmClocks * arm_clock_;
        price_arm();
    };
    p.on_venezia_clock = [this](unsigned mhz) {
        const Picoseconds at = std::max(time_[kVenezia], now());
        venezia_count_ = venezia_count(at);
        venezia_since_ = time_[kVenezia] = at;
        venezia_instruction_ = mhz ? kSecond * venezia_->clocks_of_16() / (std::uint64_t{mhz} * 16'000'000) : 0;
    };
    p.on_vip_clock = [this](unsigned level) {
        vip_instruction_ = level ? kSecond * vip_->clocks_of_16() / (kVipMhz[level] * 16'000'000) : 0;
        time_[kVip] = std::max(time_[kVip], now());
    };
}

void VitaMachine::model_gpu_microkernel() { gpu_->run_microkernel(false); }
void VitaMachine::model_mixers() { sound_->run_programs(false); }

void VitaMachine::time_devices() {
    timed_devices_ = true;
    cmep.take_time();
    if (usb_host_)
        usb_host_->time_packets();
    for (const auto& ports : usb_ports_)
        ports->count_bytes();
    if (motion_)
        motion_->take_time();
    if (EmmcCard* const card = cmep.emmc_card())
        card->take_time();
    cmep.sdif().time_commands();
    for (SpiMaster* const spi : {motion_spi_.get(), panel_spi_.get()})
        spi->take_time(scheduler, [this] { return now(); }, [this] { wake_ends_slice(); });
    for (unsigned port = 0; port < cmepmap::uart_ports; port++) {
        cmep.uart(port).take_time([this] { return now(); },
                                  [this, port]() -> Picoseconds {
                                      // 48 MHz by 16 and by the lower half: 26 makes 115,200 baud. A start, eight bits,
                                      // a stop.
                                      const std::uint32_t clock = cmep.pervasive().peek(0x5000 + 4 * port);
                                      return clock >> 16 & 1 ? 10 * kSecond * 16 * (clock & 0xFFFF) / 48'000'000 : 0;
                                  });
    }
}

std::array<Picoseconds, 3> VitaMachine::gpu_worked() const { return gpu_->worked(); }

void VitaMachine::price_arm() {
    if (arm_caches_)
        arm_caches_->set_clock(arm_clock_);
    for (const auto& core : cores_) {
        core->set_cost(arm_caches_ ? &arm_work_hinted : &arm_cost, static_cast<unsigned>(kDeviceRead / arm_clock_));
        core->set_caches(arm_caches_.get());
        core->set_waits(arm_waits_.get());
    }
}

void VitaMachine::time_arm_caches() {
    if (arm_caches_)
        return;
    stand_still();
    arm_caches_ = std::make_unique<ArmCaches>();
    ArmCaches* const caches = arm_caches_.get();
    pl310_->on_control = [caches](bool on) { caches->set_shared(on); };
    pl310_->on_clean_ways = [caches](std::uint32_t ways) { caches->clean_shared(ways); };
    pl310_->on_drop_ways = [caches](std::uint32_t ways) { caches->drop_shared(ways); };
    pl310_->on_drop_line = [caches](std::uint32_t line) { caches->drop_shared_line(line); };
    pl310_->on_clean_line = [caches](std::uint32_t line) { caches->clean_shared_line(line); };
    pl310_->on_drop_entry = [caches](unsigned set, unsigned way) { caches->drop_shared_entry(set, way); };
    pl310_->on_clean_entry = [caches](unsigned set, unsigned way) { caches->clean_shared_entry(set, way); };
    pl310_->on_lock = [caches](std::uint32_t data, std::uint32_t code) { caches->lock_shared(data, code); };
    pl310_->count = [caches](unsigned event) { return caches->shared(event); };
    if (arm_clock_ != options_.arm_ps_per_instruction) {  // it runs already: else the clock's first change does it
        pl310_->report();
        price_arm();
    }
}

void VitaMachine::check_arm_caches(std::function<void(const ArmCacheCheck::Report&)> found) {
    class Devices final : public BlockObserver {
    public:
        explicit Devices(ArmCaches& caches) : caches_(caches) {}
        void on_block(Addr addr, std::size_t size, bool write, Via via, const std::source_location& who) override {
            caches_.past_the_caches(addr, size, write, via, {who.file_name(), 0, 0});
        }

    private:
        ArmCaches& caches_;
    };
    stand_still();
    arm_cache_check_ = std::make_unique<ArmCacheCheck>(arm_bus);
    arm_cache_check_->on_report = std::move(found);
    arm_caches_->set_check(arm_cache_check_.get());
    past_the_caches_ = std::make_unique<Devices>(*arm_caches_);
    for (Bus* const bus : {&arm_bus, &cmep.bus, &usb_memory_})
        bus->set_block_observer(past_the_caches_.get());
}

void VitaMachine::have_arm_waits(std::shared_ptr<ArmWaits> waits) { arm_waits_ = std::move(waits); }

void VitaMachine::watch_arm() {
    for (std::size_t n = 0; n < cores_.size(); n++) {
        ArmCore* const core = cores_[n].get();
        CoreWatch* const watch = core_watch_[n].get();
        core->set_watch(true);
        core->on_float = [watch](std::uint32_t flags) { watch->float_flags(flags); };
        watch->watch_float = [core](std::uint32_t flags) { return core->watch_float(flags); };
        watch->watch_ways = [core](bool on) { core->watch_ways(on); };
        watch->ways = [core] { return core->ways(); };
    }
}

void VitaMachine::report_bus_errors() {
    bus_errors_ = std::make_unique<BusErrors>();
    BusErrors* const errors = bus_errors_.get();
    errors->on_interrupt = [this](bool secure, bool level) { gic_->set_line(BusErrors::kInterrupt + secure, level); };
    const auto lost = [this, errors](const BusErrors::Master& who, const std::string& name, Addr at, bool write,
                                     bool secure) {
        if (cmep.diag.wants(Channel::Event)) {
            cmep.diag.event(Channel::Event, std::format("bus error: {}, {} at {:08x} ({})", name,
                                                        write ? "write" : "read", at, arm_bus.region_name(at)));
        }
        errors->note(who, at, write, secure);
    };
    for (std::size_t n = 0; n < cores_.size(); n++) {
        const auto number = static_cast<unsigned>(n);
        ArmCore* const core = cores_[n].get();
        core->on_unanswered = [errors, core, lost, who = BusErrors::arm(number),
                               name = "core " + std::to_string(number)](const BusFault& f, std::uint32_t& value) {
            const bool write = f.access == Access::Write;
            if (write ? errors->write(f.addr, f.size, value) : errors->read(f.addr, f.size, value))
                return true;
            lost(who, name, f.addr, write, core->secure());
            if (!write)
                value = 0;
            return true;
        };
    }
    for (std::size_t n = 0; n < dmacs_.size(); n++) {
        const auto number = static_cast<unsigned>(n);
        dmacs_[n]->on_unanswered = [lost, who = BusErrors::dmac(number), name = std::string(dmacs_[n]->name())](
                                       Addr at, bool write) { lost(who, name, at, write, false); };
    }
    cmep.bigmac().report_bus_errors();  // in words of its own: whether the ARM hears of it is not known
}

void VitaMachine::time_media() {
    venezia_->take_time();
    vip_->take_time();
}

void VitaMachine::time_psp() { kermit_->take_time(); }
void VitaMachine::exact_psp() { kermit_->be_exact(); }

// At its highest clock, of which its own count of time is.
Picoseconds VitaMachine::vip_instruction_at_most() const {
    return kSecond * vip_->clocks_of_16() / (Vip::kClockHz * 16);
}

void VitaMachine::map_gpu() {
    gpu_ = std::make_shared<Sgx>(arm_bus, cmep.diag, scheduler, [this] { return now(); });
    gpu_->run_microkernel();
    if (!options_.dram2_bytes)  // a console from a shop
        gpu_->have_retail_memory();
    gpu_->on_interrupt = [this](bool level) { gic_->set_line(52, level); };
    gpu_->draw_apart(true);
    cmep.pervasive().on_gpu_clock = [this](unsigned mhz) { gpu_->set_clock(std::uint64_t{mhz} * 1'000'000); };
    arm_bus.map_device(armmap::gpu, 0x20000, gpu_);
}

// A development kit's communication processor at the other end of the two
// debug SDIO functions: a channel for each core, and two.
void VitaMachine::map_devkit() {
    // Nothing takes a second memory controller that is not there out of its reset: the kernel looks before it uses it.
    if (!options_.dram2_bytes)
        cmep.pervasive().hold_from_reset(0x1164);
    static constexpr Addr kAt[2] = {armmap::debug_sdio0, armmap::debug_sdio1};
    cp_ = std::make_unique<Cp>(options_.cp_clock, scheduler, cmep.diag, [this] { return now(); }, options_.cp_firmware);
    // Keep clock bookkeeping across resets without exposing the kit's SDIO links.
    if (!options_.kit_debug_links)
        return;
    cp_->send = [this](unsigned link, unsigned channel, Bytes packet) {
        debug_sdio_[link]->send(channel, std::move(packet));
    };
    cp_->on_alarm_set = [this] { wake_ends_slice(); };
    cp_->on_power = [this](bool restart) { power_from_cp(restart); };
    cp_->waiting = [this] { return debug_sdio_[0]->waiting() + debug_sdio_[1]->waiting(); };
    for (unsigned function = 0; function < 2; function++) {
        const auto block = std::make_shared<DebugSdio>(function, function ? 2 : 4, cmep.diag);
        debug_sdio_[function] = block;
        block->on_message = [this, function](unsigned channel, const Bytes& packet) {
            cp_->receive(function, channel, packet);
        };
        block->on_interrupt = [this, function](unsigned channel, bool level) {
            gic_->set_line(kDebugSdioInterrupt[function] + channel, level);
        };
        arm_bus.map_device(kAt[function], DebugSdio::kSize, block);
        // What goes through the windows has the kernel's text in it.
        cmep.diag.mask_range(kAt[function] + 0x800, 0x800);
    }
    // DTrace starts the private region's global timer from 0 and reads its time from it.
    const auto global = std::make_shared<GlobalTimer>(scheduler, [this] { return now(); });
    global->core = [this] { return is_arm(running_) ? running_ - kArm0 : 0; };
    global->on_match = [this](unsigned core) { gic_->raise_private(core, GlobalTimer::kInterrupt); };
    global->on_alarm_set = [this] { wake_ends_slice(); };
    arm_bus.map_device(armmap::global_timer, 0x100, global);
    // ScePamgr starts the performance monitor's timebase. Nothing is traced or counted else.
    arm_bus.map_device(0xE50D0000, 0x2000, std::make_shared<PerfMonitor>([this] { return now(); }));
}

// The PSP side: src/hw/psp. Its video RAM is the compatibility RAM; its banks and its
// LCD DMA reach into the video memory and the DRAM.
// Port 2 is the connector's: a console on a PC's cable, or a host with the network's adapter.
// The device controller of port 1 is not modelled.
// The hosts reach the memories of the normal world. Address 0 is not among them: it is the secure world's.
void VitaMachine::map_usb() {
    const std::shared_ptr<Ram> dram = cmep.dram();
    usb_memory_.map_ram(armmap::dram, dram, 0, dram->bytes().size(), "dram");
    if (dram2_)
        usb_memory_.map_ram(armmap::dram2, dram2_, 0, dram2_->bytes().size(), "dram, second bank");
    usb_memory_.map_ram(armmap::compat_ram, compat_ram_, 0, armmap::compat_ram_size, "compat ram");
    usb_memory_.map_ram(armmap::video_ram, video_ram_, 0, armmap::video_ram_size, "video ram");
    for (unsigned n = 0; n < 3; n++) {
        const auto host = usb_ports_[n] = std::make_shared<UsbHostPorts>(
            "usb host " + std::to_string(n), usb_memory_, cmep.diag, scheduler, [this] { return now(); });
        host->on_ohci_interrupt = [this, n](bool level) { gic_->set_line(145 + 2 * n, level); };
        host->on_ehci_interrupt = [this, n](bool level) { gic_->set_line(146 + 2 * n, level); };
        host->on_alarm_set = [this] { wake_ends_slice(); };
        arm_bus.map_device(armmap::usb_host[n], UsbHostPorts::kSize, host);
    }
    udc_ = std::make_shared<Udc>(arm_bus, cmep.diag);
    udc_->on_interrupt = [this](bool level) { gic_->set_line(155, level); };
    udc_->on_dma_interrupt = [this](bool level) { gic_->set_line(156, level); };
    arm_bus.map_device(armmap::usb_device, Udc::kSize, udc_);
    Pervasive& p = cmep.pervasive();
    p.on_vbus_interrupt = [this](unsigned port, bool level) {
        if (port == kUsbPort)
            gic_->set_line(171, level);
    };
    p.on_usb_host = [this](unsigned port, bool held) {
        if (held)
            usb_ports_[port]->reset();
        if (held || port != kUsbPort || !network_drivers_)
            return;
        // The kernel's USB driver starts before those of the adapters.
        scheduler.schedule(now() - scheduler.now(), [this] { let_network_in(); });  // when no core is running
        wake_ends_slice();
    };
    p.on_usb_device = [this](unsigned port, bool held, bool) {
        if (port == kUsbPort && held)
            udc_->reset();
    };
    udc_->on_pull_up = [this] { cable_waits(false); };
}

// The controller's driver has the pin interrupt for as long as it is low, looks at it when the cable comes, and never
// masks it. So it is high without a cable, and once the driver has done what there is to do: STANDINS row 405.
void VitaMachine::cable_waits(bool waits) { cmep.gpio(0).set_input(kCableLine, !waits); }

void VitaMachine::attach_usb(std::unique_ptr<UsbDriver> driver, UsbLog log) {
    if (usb_host_)
        throw std::logic_error("VitaMachine: there is a PC already");
    usb_driver_ = std::move(driver);
    usb_host_ = std::make_unique<UsbHost>(*udc_, scheduler, *usb_driver_, std::move(log),
                                          UsbHost::Turn{[this] { return now(); }, [this] { wake_ends_slice(); }});
}

void VitaMachine::set_usb_cable(bool in) {
    if (in && !usb_host_)
        throw std::logic_error("VitaMachine: nothing at the other end of the USB cable");
    if (in && (adapter_ || plugged_[kUsbPort]))
        throw std::logic_error("VitaMachine: another device is in the connector");
    if (std::exchange(usb_cable_, in) != in)
        cable_waits(in);
    cmep.pervasive().set_vbus(kUsbPort, in);
    udc_->set_cable(in);
}

void VitaMachine::attach_network(NetLink& network, const NetAdapter::Mac& mac, bool through_hub,
                                 NetAdapter::Kind kind) {
    if (network_)
        throw std::logic_error("VitaMachine: there is a network already");
    network_ = &network;
    mac_ = mac;
    through_hub_ = through_hub;
    adapter_kind_ = kind;
}

VitaMachine::Adapter::Adapter(VitaMachine& machine, UsbHostPorts& in, NetLink& to)
    : port(in), network(to), chip(make_net_adapter(machine.adapter_kind_, machine.mac_, machine.cmep.diag)) {
    chip->on_send = [this](ByteSpan frame) { network.send(frame); };
    network.on_frame = [this](ByteSpan frame) { chip->receive(frame); };
    network.attached(machine.scheduler,
                     {[&machine] { return machine.now(); }, [&machine] { machine.wake_ends_slice(); }});
    if (machine.timed_devices_) {
        chip->take_time(
            machine.scheduler, [&machine] { return machine.now(); }, [&machine] { machine.wake_ends_slice(); });
    }
    chip->set_cable(true);
    chip->set_powered(true);
    if (machine.through_hub_) {
        hub = std::make_unique<UsbHub>(machine.cmep.diag, machine.scheduler);
        hub->plug(1, chip.get());
        port.plug(hub.get());
    } else {
        port.plug(chip.get());
    }
}

VitaMachine::Adapter::~Adapter() {
    port.plug(nullptr);
    network.detached();
    network.on_frame = nullptr;
}

void VitaMachine::set_network_adapter(bool in) {
    if (in == (adapter_ != nullptr))
        return;
    if (in && !network_)
        throw std::logic_error("VitaMachine: no network for the adapter");
    if (in && (usb_cable_ || plugged_[kUsbPort]))
        throw std::logic_error("VitaMachine: the USB cable or another device is in the connector");
    adapter_.reset();
    if (in)
        adapter_ = std::make_unique<Adapter>(*this, *usb_ports_[kUsbPort], *network_);
}

void VitaMachine::map_psp() {
    kermit_ = std::make_unique<Kermit>(scheduler, cmep.diag, compat_ram_, drams<PspBus::Memory>());
    arm_bus.map_device(armmap::sonyregbus, 0x1000, kermit_->arm_regbus());
    arm_bus.map_device(armmap::grab, 0x1000, kermit_->arm_grab());
    arm_bus.map_device(armmap::grab + 0x1000, 0x1000, kermit_->arm_grab_ports());
    arm_bus.map_device(armmap::psp_lines, 0x1000, kermit_->arm_lines());
    arm_bus.map_device(armmap::psp_lcd_dma, 0x1000, kermit_->lcd_dma());
    arm_bus.map_device(armmap::psp_sram, 0x1000, kermit_->arm_sram());
    // The secure module that puts the boot program there runs on the Cmep.
    cmep.bus.map_device(armmap::sonyregbus, 0x1000, kermit_->arm_regbus());
    cmep.bus.map_device(armmap::psp_sram, 0x1000, kermit_->arm_sram());
    // What is in the SRAM and in the core's scratchpad is Sony's boot program.
    cmep.diag.mask_range(armmap::psp_sram, pspmap::sram_size);
    cmep.diag.mask_range(pspmap::sram, pspmap::sram_size);
    cmep.diag.mask_range(pspmap::scratchpad, pspmap::scratchpad_size);
    cmep.diag.name_processor(kPsp0, "psp");
    kermit_->on_arm_interrupt = [this](unsigned line) {
        if (line >= kPspArmLines) {
            cmep.diag.stop("unknown line", "the PSP raised line " + std::to_string(line) +
                                               " to the ARM, whose interrupt would be one of Venezia's");
            return;
        }
        gic_->set_line(kPspInterrupt + line, true);  // a pulse
        gic_->set_line(kPspInterrupt + line, false);
    };
    kermit_->on_work = [this] { wake_ends_slice(); };
    kermit_->on_let_go = [this] {
        psp_started_ = true;
        set_asleep(kPsp, false);  // it may have slept when it was switched off
        time_[kPsp] = std::max(time_[kPsp], now());
    };
    cmep.pervasive().on_psp = [this] { on_psp_words(); };
    on_psp_words();
}

void VitaMachine::on_psp_words() {
    const Pervasive& p = cmep.pervasive();
    const bool held = p.peek(Pervasive::kPspReset) & 1;
    const bool still = (p.peek(Pervasive::kPspHold) & 1) || (p.peek(Pervasive::kPspGate) & 3) != 3 ||
                       !(p.peek(Pervasive::kPspClockOn) & 1) || !(p.peek(Pervasive::kPspBusClockOn) & 1);
    if (!held) {  // while it is held the GPU's drivers may do with the clock what they like
        const std::uint32_t select = p.peek(Pervasive::kCompatClock);
        if (select != 0 && select != 2) {
            cmep.diag.stop("unknown clock setting", "the compatibility clock register holds " + std::to_string(select));
            return;
        }
        kermit_->set_compat_clock(select ? 222'000'000 : Kermit::kCompatHz);
    }
    kermit_->set_hold(still);
    kermit_->set_reset(held);
    kermit_->set_regbus_reset(p.peek(Pervasive::kRegbusReset) & 1);
}

// The memory card slot: its controller, and what pervasive has of it, which are the reset, the
// gate, the clock, and whether something is in the slot.
void VitaMachine::map_msif() {
    msif_ =
        std::make_shared<Msif>(arm_bus, cmep.diag, scheduler, [this] { return now(); }, [this] { wake_ends_slice(); });
    msif_->on_interrupt = [this](bool level) { gic_->set_line(kMsifInterrupt, level); };
    msif_->card_clock = [&p = std::as_const(cmep.pervasive())] {
        return p.peek(0x10B0) & 1 || !p.peek(0x20B0) ? 0 : Msif::clock_of(p.peek(0x30B0));
    };
    cmep.pervasive().on_msif_reset = [this](bool held) {
        if (held)
            msif_->reset();
    };
    cmep.pervasive().on_memory_card = [this](bool level) { gic_->set_line(kCardInterrupt, level); };
    arm_bus.map_device(armmap::msif, 0x1000, msif_);
}

// The blocks behind pervasive's reset words (docs/hardware/pervasive.md, "The reset lines"); those with a rule of their
// own are wired where they are made. The firewalls and a few blocks whose word is not certain are left out.
void VitaMachine::wire_resets() {
    std::map<Addr, std::vector<Addr>> behind = {
        {0x1010, {armmap::gpu}},
        {0x1070, {armmap::csi0}},
        {0x1074, {armmap::csi0 + 0x10000}},
        {0x1080, {armmap::dsi0}},
        {0x1084, {armmap::dsi0 + 0x10000}},
        {0x1088, {armmap::iftu0, armmap::iftu0 + 0x10000, armmap::iftu0 + 0x20000}},
        {0x10A0, {armmap::sdif0}},
        {0x10A4, {armmap::sdif1}},
        {0x10A8, {armmap::sdif2}},
        {0x10DC, {0xE0490000}},
        {0x10F0, {0xE04D0000, 0xE04D2000}},
        {0x1100, {armmap::gpio0}},
        {0x1110, {armmap::i2c0}},
        {0x1114, {armmap::i2c0 + 0x10000}},
        {0x1160, {armmap::ddrc0}},
        {0x1164, {armmap::ddrc1}},
    };
    for (Addr n = 0; n < std::size(kDmac); n++)
        behind[0x1050 + 4 * n] = {kDmac[n]};
    for (Addr n = 0; n < 4; n++)
        behind[0x10C0 + 4 * n] = {0xE0420000 + 0x10000 * n};
    for (Addr n = 0; n < 3; n++) {
        behind[0x10E0 + 4 * n] = {0xE04A0000 + 0x10000 * n};
        behind[0x1104 + 4 * n] = {armmap::spi0 + 0x10000 * n};
    }
    for (Addr n = 0; n < cmepmap::uart_ports; n++)
        behind[0x1120 + 4 * n] = {armmap::uart0 + 0x10000 * n};
    // NOLINTNEXTLINE(bugprone-exception-escape): MSVC's std::map allocates when moved
    cmep.pervasive().on_block_reset = [this, behind = std::move(behind)](Addr word) {
        const auto it = behind.find(word);
        if (it == behind.end())
            return;
        if (word == 0x1060 || (word >= 0x10C0 && word <= 0x10F0))
            catch_up_sound_();
        for (const Addr at : it->second) {
            if (Device* const block = arm_bus.device(at))
                block->reset();
        }
    };
}

void VitaMachine::slot_is_free() const {
    if (stick_ || sd_adapter_)
        throw std::logic_error("VitaMachine: there is something for the memory card slot already");
}

void VitaMachine::attach_memory_stick(std::shared_ptr<BlockDevice> storage) {
    slot_is_free();
    stick_ = std::make_unique<MemoryStick>(std::move(storage), cmep.diag);
}

void VitaMachine::attach_memory_card(std::shared_ptr<BlockDevice> storage, CardAuth card) {
    slot_is_free();
    stick_ = std::make_unique<MemoryStick>(std::move(storage), cmep.diag, card);
}

void VitaMachine::attach_sd_card(const std::shared_ptr<BlockDevice>& storage) {
    slot_is_free();
    stick_ = std::make_unique<MemoryStick>(storage, cmep.diag, MemoryStick::SdCard{});
    sd_card_ = true;
}

void VitaMachine::attach_sd_adapter(std::shared_ptr<BlockDevice> storage, const std::string& wiring, bool driver) {
    slot_is_free();
    sd_adapter_ = std::make_unique<SlotAdapter>(std::move(storage), cmep.diag, wiring);
    sd_driver_ = driver;
}

// The driver is there by the time it gives the slot its supply, and the card is not ready yet.
void VitaMachine::let_sd_card_in() {
    stand_still();
    const std::span<std::uint8_t> dram = cmep.dram()->bytes();
    const auto stands = [&](std::size_t at) {
        const std::size_t end = std::min(at + 0x200, dram.size());
        return !skip_card_check(dram.subspan(at, end - at)).empty();
    };
    if (card_check_.empty() || !std::ranges::all_of(card_check_, stands))
        card_check_ = skip_card_check(dram);
    for (const std::size_t at : card_check_) {
        for (const auto& core : cores_)
            core->apply({ArmMaintenance::What::Code, static_cast<Addr>(armmap::dram + (at & ~std::size_t{31}))});
    }
    if (!std::exchange(sd_card_said_, true)) {
        cmep.event("sd card",
                   card_check_.empty()
                       ? "this firmware's memory card driver is not the one of 3.65 or 4.00: it will refuse the card"
                       : "the firmware's memory card driver takes it");
    }
}

void VitaMachine::put_driver_in() {
    stand_still();
    const bool in = !put_adapter_driver(cmep.dram()->bytes()).empty();
    if (in) {
        for (const auto& core : cores_)
            core->apply({ArmMaintenance::What::Code, std::nullopt});
    }
    if (!std::exchange(sd_driver_said_, true)) {
        cmep.event(
            "sd adapter",
            in ? "its driver is in the place of the firmware's memory card driver"
               : "this firmware's memory card driver is not like the one of 3.65: the adapter's cannot take its place");
    }
}

void VitaMachine::let_network_in() {
    stand_still();
    if (let_network_drivers_stay(cmep.dram()->bytes()).empty())
        return;
    for (const auto& core : cores_)
        core->apply({ArmMaintenance::What::Code, std::nullopt});
    cmep.event("network", "the firmware's drivers for the adapters stay on this shop console");
}

void VitaMachine::set_memory_stick(bool in) {
    if (in && !stick_ && !sd_adapter_)
        throw std::logic_error("VitaMachine: there is no memory stick to put in");
    msif_->plug(in ? stick_.get() : nullptr);
    msif_->plug_adapter(in ? sd_adapter_.get() : nullptr);
    cmep.pervasive().set_memory_card(in);
}

void VitaMachine::no_radio_yet() const {
    if (radio_ || !ernie_)
        throw std::logic_error("VitaMachine: the Wi-Fi chip needs a syscon, and there is one of it");
}

void VitaMachine::attach_wifi(const WifiChip::Mac& mac, NetLink* network, const std::string& password) {
    no_radio_yet();
    auto chip =
        std::make_unique<WifiChip>(cmep.diag, scheduler, mac, network,
                                   NetLink::Turn{[this] { return now(); }, [this] { wake_ends_slice(); }}, password);
    chip->on_alarm_set = [this] { wake_ends_slice(); };
    wifi_ = chip.get();
    plug_radio(std::move(chip));
}

void VitaMachine::attach_radio(Bytes rom, NetLink* network, const std::string& password) {
    no_radio_yet();
    cmep.diag.name_processor(kRadio, "radio chip");
    cmep.diag.set_apart(kRadio);
    plug_radio(std::make_unique<RadioChip>(
        std::move(rom), cmep.diag,
        RadioChip::Console{scheduler, [this] { return now(); }, [this] { wake_ends_slice(); }, kRadio}, network,
        password));
}

void VitaMachine::plug_radio(std::unique_ptr<RadioCard> chip) {
    radio_ = std::move(chip);
    radio_->on_interrupt = [slot = wifi_slot_.get()](bool level) { slot->card_interrupt(level); };
    wifi_slot_->attach(radio_.get());
    ernie_->on_wifi_power([this](bool on) {
        // when no core is running
        scheduler.schedule(now() - scheduler.now(), [this, on] { radio_->set_power(on); });
        wake_ends_slice();
    });
    radio_->set_power(ernie_->wifi_power());
}

void VitaMachine::attach_keyboard() {
    if (!wifi_)
        throw std::logic_error("VitaMachine: a Bluetooth keyboard needs the chip that is made up");
    wifi_->bluetooth.add_keyboard();
}

void VitaMachine::attach_hdmi(bool pretend_hdcp) {
    if (hdmi_)
        throw std::logic_error("VitaMachine: there is an HDMI transmitter already");
    hdmi_ = std::make_unique<HdmiTransmitter>(cmep.diag, scheduler);
    hdmi_->pretends_hdcp = pretend_hdcp;
    hdmi_->attach(*i2c_[1]);
    hdmi_->on_interrupt = [this](bool level) { cmep.gpio(0).set_input(kHdmiLine, level); };
    hdmi_->on_alarm_set = [this] { wake_ends_slice(); };
    hdmi_->stream = [dsi = dsi_[1].get()] { return dsi->running(); };
    set_pixel_clock(1);
}

void VitaMachine::plug_usb(unsigned port, std::unique_ptr<UsbLink> device) {
    if (port == kUsbPort && (adapter_ || usb_cable_))
        throw std::logic_error("VitaMachine: something is in the connector already");
    std::unique_ptr<Plugged>& there = plugged_.at(port);
    if (!there)
        there = std::make_unique<Plugged>(*usb_ports_[port]);
    there->add(std::move(device), cmep.diag, scheduler);
}

void VitaMachine::Plugged::add(std::unique_ptr<UsbLink> device, Diagnostics& diag, Scheduler& scheduler) {
    if (devices.size() == UsbHub::kPorts)
        throw std::logic_error("VitaMachine: the hub in this USB port is full");
    devices.push_back(std::move(device));
    if (devices.size() == 1) {
        port.plug(devices[0].get());
        return;
    }
    if (!hub) {
        port.plug(nullptr);
        hub = std::make_unique<UsbHub>(diag, scheduler);
        hub->plug(1, devices[0].get());
        port.plug(hub.get());
    }
    hub->plug(static_cast<unsigned>(devices.size()), devices.back().get());
}

void VitaMachine::attach_controller() {
    if (controller_)
        throw std::logic_error("VitaMachine: there is a controller already");
    auto pad = std::make_unique<DualShock3>(cmep.diag);
    DualShock3* const controller = pad.get();
    plug_usb(0, std::move(pad));
    controller_ = controller;
}

void VitaMachine::set_pixel_clock(unsigned head) {
    dsi_[head]->count_clock = [&p = std::as_const(cmep.pervasive()), begin = Addr{head ? 0x3100u : 0x3180u}] {
        const auto word = [&](Addr offset) { return p.peek(begin + offset); };
        return count_time({{word(0x00), word(0x04), word(0x08)},
                           word(0x24),
                           {word(0x30), word(0x34), word(0x38)},
                           {word(0x40), word(0x44), word(0x48)}});
    };
}

void VitaMachine::set_hdmi_cable(bool in) {
    if (in && !hdmi_)
        throw std::logic_error("VitaMachine: no HDMI transmitter for the cable");
    if (in) {
        hdmi_->plug(hdmi_monitor_edid());
    } else if (hdmi_) {
        hdmi_->unplug();
    }
}

const char* VitaMachine::hdmi_dark() const { return hdmi_ ? hdmi_->dark() : "there is no HDMI transmitter"; }

bool VitaMachine::hdmi_picture(Picture& out) {
    if (hdmi_dark() || !shown_by(1, out))
        return false;
    hdmi_->colours().show(out.pixels);
    return true;
}

std::function<bool(Picture&)> VitaMachine::hdmi_later() const {
    if (hdmi_dark())
        return nullptr;
    // A head of its own, with the registers as they are now, and only the memory that they name.
    struct Drawing {
        struct Part {
            Addr at;
            std::size_t size;
            std::shared_ptr<const std::uint8_t> bytes;
        };
        std::vector<Part> parts;
        std::shared_ptr<ram_gate::Turn> turn;
        Bus bus;
        Diagnostics diag;
        IftuHead head{1, bus, diag};
        HdmiColours colours;
    };
    const auto it = std::make_shared<Drawing>();
    it->head.vip_memory = [begins = std::array{iftu_[1]->vip_memory(0), iftu_[1]->vip_memory(1)}](unsigned space) {
        return begins[space];
    };
    std::vector<Stretch> parts = it->head.take(*iftu_[1]);
    std::ranges::sort(parts, {}, &Stretch::at);
    for (std::size_t n = 0; n < parts.size();) {
        const Addr at = parts[n].at;
        std::uint64_t size = 0;
        for (; n < parts.size() && parts[n].at - at <= size; n++)  // those that overlap are one
            size = std::max(size, parts[n].at - at + parts[n].size);
        if (auto bytes = arm_bus.kept_ram(at, static_cast<std::size_t>(size)))  // otherwise the drawing says so
            it->parts.push_back({at, static_cast<std::size_t>(size), std::move(bytes)});
    }
    it->colours = hdmi_->colours();
    std::vector<std::span<const std::uint8_t>> all;
    for (const Drawing::Part& part : it->parts)
        all.emplace_back(part.bytes.get(), part.size);
    it->turn = gpu_->turn(all);
    return [it](Picture& out) {
        // To scale it takes a while, and the machine soon draws the next one there. It is copied here
        // because the GPU may still be at it, which the machine need not wait for.
        for (const Drawing::Part& part : it->parts) {
            const auto copy = std::make_shared<Ram>(part.size);
            if (it->turn) {
                it->turn->copy(copy->bytes().data(), part.bytes.get(), part.size);
            } else {
                std::memcpy(copy->bytes().data(), part.bytes.get(), part.size);
            }
            it->bus.map_ram(part.at, copy, 0, part.size, "picture");
        }
        it->parts.clear();
        it->turn.reset();  // the GPU can go on there
        if (!it->head.picture(out))
            return false;
        it->colours.show(out.pixels);
        return true;
    };
}

bool VitaMachine::picture(Picture& out) { return oled_->shown() && dsi_[0]->running() && shown_by(0, out); }

bool VitaMachine::glance(Glance& out) const {
    if (!oled_->shown() || !dsi_[0]->running() || !sent_[0].pixels.empty() || !iftu_[0]->glance(out))
        return false;
    // The firmware soon has the next picture drawn there, the background first.
    std::vector<std::span<const std::uint8_t>> all;
    for (const Glance::Layer* const layer : {&out.lower, &out.upper}) {
        if (layer->pixels)
            all.emplace_back(layer->pixels.get(), layer->step * (out.height - 1) + std::size_t{out.width} * 4);
    }
    out.turn = gpu_->turn(all);
    return true;
}

// Of a field only its own lines are new.
void VitaMachine::keep(unsigned head, Lines lines) {
    Picture& kept = sent_[head];
    if (lines == Lines::All) {
        if (!iftu_[head]->picture(kept))
            kept = {};
        return;
    }
    Picture now;
    if (!iftu_[head]->picture(now)) {
        kept = {};
    } else if (kept.width != now.width || kept.height != now.height) {
        kept = std::move(now);
    } else {
        for (std::size_t row = lines == Lines::Lower; row < now.height; row += 2) {
            std::copy_n(now.pixels.begin() + static_cast<std::ptrdiff_t>(row * now.width), now.width,
                        kept.pixels.begin() + static_cast<std::ptrdiff_t>(row * now.width));
        }
    }
}

bool VitaMachine::shown_by(unsigned head, Picture& out) {
    if (sent_[head].pixels.empty())
        return iftu_[head]->picture(out);
    out = sent_[head];
    return true;
}

void VitaMachine::attach_ernie(ErnieConfig config) {
    attach_ernie(std::make_unique<ErnieBoard>(std::move(config), cmep.diag));
}

void VitaMachine::attach_ernie(std::unique_ptr<ErnieBoard> board) {
    if (ernie_)
        throw std::logic_error("VitaMachine: there is a syscon already");
    ernie_ = std::move(board);
    cmep.diag.name_processor(kSyscon, "syscon");
    cmep.diag.set_apart(kSyscon);
    cmep.on_syscon_request = [this](bool level) { on_syscon_request(level); };
    ernie_->on_byte([this](std::uint8_t from_syscon) -> std::uint8_t {
        if (!cmep.spi().enabled()) {
            cmep.diag.stop("syscon", "it clocks a byte, and SPI 0 is off");
            return 0xFF;
        }
        return cmep.spi().swap(from_syscon);
    });
    ernie_->on_frame_done([this](bool done) {
        frame_open_ = frame_open_ && !done;
        if (done)
            ernie_told_ = ernie_->instructions();
        cmep.gpio(0).set_input(4, !done);  // the board inverts the line (docs/STANDINS.md)
    });
    ernie_->on_soc([this](bool on) { powered_off_ = powered_off_ || !on; });
    ernie_->on_card_power([this](bool on) {
        msif_->set_power(on);
        if (const std::string heard = !on && sd_adapter_ ? sd_adapter_->report() : std::string(); !heard.empty())
            cmep.event("sd adapter", heard);
        if (!on || !(sd_card_ || sd_driver_))
            return;
        scheduler.schedule(now() - scheduler.now(),
                           [this] { sd_card_ ? let_sd_card_in() : put_driver_in(); });  // when no core is running
        wake_ends_slice();
    });
    msif_->set_power(ernie_->card_power());
    cmep.gpio(0).set_input(4, !ernie_->drives_high(5, 7));
}

std::unique_ptr<ErnieBoard> VitaMachine::take_ernie() {
    if (ernie_) {
        ernie_->on_byte([](std::uint8_t) { return std::uint8_t{0xFF}; });
        ernie_->on_frame_done([](bool) {});
        ernie_->on_soc([](bool) {});
        ernie_->on_card_power([](bool) {});
        ernie_->on_wifi_power([](bool) {});
        ernie_->on_motion([](bool, bool) {});
        ernie_->request(false);
        cmep.on_syscon_request = nullptr;
    }
    return std::move(ernie_);
}

// What the ARM's controller has at its other end. The chip is caught up at both ends of a frame, and
// at each byte if those take time (time_devices).
class VitaMachine::MotionLink : public SpiDevice {
public:
    explicit MotionLink(VitaMachine& machine) : machine_(machine) {}
    void begin() override {
        machine_.run_motion(machine_.now());
        machine_.motion_->host().begin();
    }
    std::uint32_t exchange(std::uint32_t word) override {
        if (machine_.timed_devices_)
            machine_.run_motion(machine_.now());
        return machine_.motion_->host().exchange(word);
    }
    void end() override {
        machine_.run_motion(machine_.now());
        machine_.motion_->host().end();
    }

private:
    VitaMachine& machine_;
};

void VitaMachine::attach_motion(std::unique_ptr<MotionBoard> board) {
    if (!ernie_ || motion_)
        throw std::logic_error("VitaMachine: the motion sensor chip needs a syscon, and there is one of it");
    motion_ = std::move(board);
    if (timed_devices_)
        motion_->take_time();
    cmep.diag.name_processor(kMotion, "motion");
    cmep.diag.set_apart(kMotion);
    ernie_->on_motion([this](bool power, bool reset) {
        catch_up_motion(ernie_->now());
        motion_->set_power(power);
        motion_->set_reset(reset);
    });
    motion_->set_program_select(cmep.gpio(0).level(kMotionSelect));
    motion_->set_power(ernie_->motion_power());
    motion_->set_reset(ernie_->motion_reset());
    motion_->on_host_line([this](bool level) { cmep.gpio(0).set_input(kMotionLine, level); });
    cmep.gpio(0).set_input(kMotionLine, motion_->host_line());
    cmep.gpio(0).on_look = [this] { run_motion(now()); };
    motion_spi_->attach(std::make_shared<MotionLink>(*this));
}

std::unique_ptr<MotionBoard> VitaMachine::take_motion() {
    if (motion_) {
        motion_->on_host_line([](bool) {});
        if (ernie_)
            ernie_->on_motion([](bool, bool) {});
        cmep.gpio(0).on_look = nullptr;
        motion_spi_->attach(nullptr);
    }
    return std::move(motion_);
}

void VitaMachine::catch_up_motion(Picoseconds until) {
    if (cmep.diag.stopped())
        return;
    look_ = true;
    const unsigned processor = cmep.diag.selected_processor();
    const std::uint32_t pc = cmep.diag.pc();
    cmep.diag.select_processor(kMotion);
    motion_->run_until(until);
    cmep.diag.select_processor(processor);
    cmep.diag.set_pc(pc);
}

void VitaMachine::run_motion(Picoseconds until) {
    if (!motion_ || !ernie_ready_)
        return;
    run_syscon(until);
    catch_up_motion(ernie_start_ + until);
}

KeptMemory VitaMachine::kept_memory() const {
    if (!powered_off_ || !ernie_ || !ernie_->memory_kept())
        return {};
    return {cmep.dram(), dram2_, video_ram_};
}

void VitaMachine::power_from_cp(bool restart) {
    if (!ernie_) {
        cmep.diag.stop("cp", std::string("the kit has its communication processor ") +
                                 (restart ? "restart it" : "switch it off") + ": that takes --syscon firmware");
        return;
    }
    if (ernie_ready_)
        run_syscon(now());
    cmep.event("cp", restart ? "it restarts the kit" : "it switches the kit off");
    ernie_ = take_ernie()->anew(restart);
    powered_off_ = true;
}

bool VitaMachine::stay_off(Picoseconds time) {
    if (!powered_off_)
        throw std::logic_error("VitaMachine: it is on");
    return wait_for_soc(*ernie_, cmep.diag, time);
}

bool VitaMachine::wait_for_soc(ErnieBoard& board, Diagnostics& diagnostics, Picoseconds time) {
    const Picoseconds until = board.now() + time;
    diagnostics.select_processor(kSyscon);
    while (!board.soc_on() && board.now() < until && board.step()) {
    }
    diagnostics.select_processor(kCmep);
    return board.soc_on();
}

// The syscon alone, until the SoC's first code of ours runs. The machine's clock stands.
void VitaMachine::power_on_syscon() {
    ernie_ready_ = true;
    cmep.diag.select_processor(kSyscon);
    while (!ernie_->soc_on() && ernie_->step()) {
        if (ernie_->now() > kSocPatience) {
            const Battery& battery = ernie_->battery();
            const bool flat = battery.percent < 15 && !battery.charger && !battery.usb;  // 3.65's syscon wants about 12
            cmep.diag.stop(
                "syscon",
                std::string("it did not power the console on: the SoC is still in reset after 5 s") +
                    (flat ? ". With so little in the battery it waits for the charger: `0 charger in` in the input"
                          : ""));
        }
    }
    ernie_->run_until(ernie_->now() + options_.boot_rom_ps);
    cmep.diag.select_processor(kCmep);
    ernie_start_ = ernie_->now();
}

// Between slices, or from inside the slice of the processor that needs it.
void VitaMachine::run_syscon(Picoseconds until) {
    if (!ernie_ || cmep.diag.stopped())
        return;
    look_ = true;
    const unsigned processor = cmep.diag.selected_processor();
    const std::uint32_t pc = cmep.diag.pc();
    cmep.diag.select_processor(kSyscon);
    ernie_->run_until(ernie_start_ + until);
    cmep.diag.select_processor(processor);
    cmep.diag.set_pc(pc);
}

void VitaMachine::set_controls(const Controls& controls) {
    if (!ernie_)
        throw std::logic_error("VitaMachine: no syscon that could see the controls");
    if (ernie_ready_)
        run_syscon(now());
    Controls own = controls;
    if (controller_) {
        controller_->set_controls(controls);
        own.buttons &= button::power;
        own.sticks = Controls{}.sticks;
    }
    if (plugged_[kUsbPort])
        own.network_adapter = true;  // the same plug, which makes the console the host
    ernie_->set_controls(own);
    if (motion_) {
        run_motion(now());
        motion_->set_motion(controls.motion);
    }
    // One plug goes out before the other goes in.
    if (!controls.network_adapter)
        set_network_adapter(false);
    set_usb_cable(controls.usb_cable);
    set_network_adapter(controls.network_adapter);
    set_hdmi_cable(controls.hdmi_cable);
    set_memory_stick(controls.memory_stick);
    set_jack(controls.jack);
    if (wifi_ && std::exchange(keys_, controls.keys) != controls.keys) {
        scheduler.schedule(now() - scheduler.now(), [this, keys = keys_] { wifi_->bluetooth.set_keys(keys); });
        wake_ends_slice();
    }
}

void VitaMachine::set_jack(Jack jack) { codec_->plug(jack); }

void VitaMachine::on_syscon_request(bool level) {
    run_syscon(now());
    frame_open_ = frame_open_ || level;
    ernie_->request(level);
}

// Everybody sleeps, and the end of a frame may wake one of them: the clock goes to it, or
// to what is due before.
void VitaMachine::finish_frame() {
    const Picoseconds start = scheduler.now();
    const Picoseconds next = scheduler.until_next_event();
    const Picoseconds limit = start + std::min(next, kSecond);
    while (frame_open_ && !cmep.diag.stopped() && ernie_->now() - ernie_start_ < limit)
        run_syscon(std::min(limit, ernie_->now() - ernie_start_ + 1'000'000));
    if (frame_open_ && next > kSecond)
        cmep.diag.stop("syscon", "a frame that does not end");
    look_ = true;
    scheduler.advance(std::clamp(ernie_->now() - ernie_start_, start, limit) - start);
}

std::uint64_t VitaMachine::instructions(unsigned processor) {
    switch (processor) {
    case kPsp: return kermit_->cpu().instructions();
    case kCmep: return cmep.cpu.instructions();
    case kVenezia: return venezia_->instructions();
    case kVip: return vip_->instructions();
    default: return cores_[processor - kArm0]->instructions();
    }
}

// What `elapsed` turns into time: an ARM core's clocks, the instructions of any other.
std::uint64_t VitaMachine::spent(unsigned processor) {
    return is_arm(processor) ? cores_[processor - kArm0]->clocks() : instructions(processor);
}

// Whether an ARM core that is awake has not looked yet what the last event was about.
bool VitaMachine::stays_close() const {
    return std::ranges::any_of(std::views::iota(unsigned{kArm0}, unsigned{kArmEnd}),
                               [this](unsigned p) { return unlooked_[p - kArm0] && !asleep(p); });
}

// Not much further than the one that is behind.
std::uint64_t VitaMachine::close(unsigned processor) const {
    Picoseconds first = UINT64_MAX;
    for (const unsigned p : Ones{kArms & ~asleep_ones_ & ~apart_ones_ & ~(1u << processor)})
        first = std::min(first, time_[p]);
    const std::uint64_t behind = first > time_[processor] ? (first - time_[processor]) / arm_instruction_ : 0;
    return std::min(std::min(behind, options_.arm_together) + kClose, std::max(options_.arm_together, kClose));
}

std::uint64_t VitaMachine::slice(unsigned processor) const {
    if (processor == kCmep)
        return options_.cmep_slice;
    if (processor == kVenezia || processor == kVip)
        return kVeneziaSlice;
    if (processor == kPsp)
        return kPspSlice;
    if (kArms & ~asleep_ones_ & ~apart_ones_ & ~(1u << processor))
        return stays_close() ? close(processor) : options_.arm_together;
    return awake(kCmep) || awake(kVenezia) || awake(kVip) || awake(kPsp) || frame_open_ ? kSharedSlice
                                                                                        : options_.arm_slice;
}

std::uint64_t VitaMachine::until_event(unsigned processor) const {
    const Picoseconds next = scheduler.until_next_event();
    if (next == UINT64_MAX)
        return UINT64_MAX;
    const Picoseconds at = scheduler.now() + next;
    if (at <= time_[processor])
        return 1;
    const Picoseconds each = [&]() -> Picoseconds {
        switch (processor) {
        case kCmep: return kSecond / std::max<std::uint64_t>(cmep.cpu.clock_hz(), 1);
        case kVenezia: return std::max<Picoseconds>(venezia_instruction_, 1);
        case kVip: return std::max<Picoseconds>(vip_instruction_, 1);
        case kPsp: return kermit_->cycle_time();
        default: return arm_clock_;
        }
    }();
    return (at - time_[processor] + each - 1) / each;
}

// A media processor that is the only one awake would get one turn after the other. It gets them as
// one, to the end of the turn in which the loop would find something else to do; what wakes another
// processor ends it at the end of a turn too (wake_ends_slice).
std::uint64_t VitaMachine::turns_alone(unsigned processor) const {
    if (frame_open_ ||
        (processor == kVip && vip_instruction_ != vip_instruction_at_most()))  // else its turns begin by the clock
        return kVeneziaSlice;
    for (unsigned p = 0; p < kProcessors; p++) {
        if (p != processor && awake(p))
            return kVeneziaSlice;
    }
    Picoseconds until = next_second_;
    if (ernie_)
        until = std::min(until, ernie_->now() - ernie_start_ + kIdleSyscon);
    if (motion_ && !motion_->idle())
        until = std::min(until, motion_->now() + kIdleSyscon - ernie_start_);
    if (until <= time_[processor])
        return kVeneziaSlice;
    const Picoseconds turn = kVeneziaSlice * (processor == kVip ? vip_instruction_at_most() : venezia_instruction_);
    return (until - time_[processor] + turn - 1) / turn * kVeneziaSlice;
}

// Inside the sender's run. With the others asleep, and none of them for an event, only their event registers
// are set, and the sender runs on.
void VitaMachine::on_sev(unsigned sender) {
    if (apart_ones_) {
        two_threads_sev(sender);
        return;
    }
    for (unsigned p = kArm0; p < kArmEnd; p++) {
        if (p != sender && (!asleep(p) || cores_[p - kArm0]->awaits_event())) {
            sev_ = true;
            return;
        }
    }
    for (unsigned p = kArm0; p < kArmEnd; p++) {
        if (p != sender)
            cores_[p - kArm0]->signal_event();
    }
    cores_[sender - kArm0]->sev_ends_nothing();
}

// After a sev, with nobody running. The core that ran it has set its own register.
void VitaMachine::deliver_event() {
    if (!std::exchange(sev_, false))
        return;
    const unsigned sender = running_;
    for (unsigned p = kArm0; p < kArmEnd; p++) {
        if (p == sender || apart_ones_ >> p & 1)
            continue;
        if (cores_[p - kArm0]->signal_event() && asleep(p)) {
            set_asleep(p, false);
            time_[p] = std::max(time_[p], time_[sender]);
        }
        unlooked_[p - kArm0] = asleep(p) ? 0 : kLook;
    }
}

Picoseconds VitaMachine::now() {
    if (running_ == kNobody)
        return scheduler.now();
    if (running_ == kPsp)
        return kermit_->now();
    std::uint64_t remainder = cmep_remainder_;
    const Picoseconds at = time_[running_] + elapsed(running_, spent(running_) - slice_start_, remainder);
    return apart_ones_ ? std::max(at, scheduler.now()) : at;  // the clock may have gone on without who is behind
}

void VitaMachine::wake_ends_slice() {
    if (apart_ones_ >> running_ & 1)
        return;  // the others see it as it is
    if (is_arm(running_)) {
        cores_[running_ - kArm0]->end_run();
    } else if (running_ == kCmep) {
        cmep.cpu.end_run();
    } else if (running_ == kVenezia) {
        venezia_->end_turn();
    } else if (running_ == kVip) {
        vip_->end_turn();
    }
}

void VitaMachine::on_cmep_reset(bool held) {
    if (held) {
        if (!verdict_)
            verdict_ = Verdict{cmep.mailbox().wrote_release(), cmep.mailbox().wrote_hold()};
        cmep_state_ = CmepState::Held;
        set_asleep(kCmep, false);
        cmep.cmep_reset();
        return;
    }
    cmep_state_ = CmepState::Waiting;
    cmep.boot_status().set(0x80000005);
    on_arm_post();  // an address may be there already
}

// The ARM has written one of its mailbox words, or let the Cmep go.
void VitaMachine::on_arm_post() {
    if (cmep_state_ == CmepState::Running) {
        if (asleep(kCmep))
            wake_ends_slice();
        return;
    }
    if (cmep_state_ == CmepState::Held || !(cmep.mailbox().from_arm() & 1))
        return;
    if (!first_loader) {
        cmep.diag.stop("no first loader",
                       "the ARM posted an image for the Cmep, and this machine was given "
                       "nothing that does what the Cmep's boot ROM does with it");
        return;
    }
    // What the ROM says of an image it refuses is 2; then it does nothing until the next
    // reset (docs/boot/secure-kernel.md).
    const auto refused = [this](const std::exception& e) {
        cmep_state_ = CmepState::Held;
        cmep.mailbox().set_to_arm(2);
        cmep.event("first loader", std::string("refused the image: ") + e.what());
    };
    try {
        first_loader(cmep);
    } catch (const FormatError& e) {
        refused(e);
        return;
    } catch (const Stage0Error& e) {
        refused(e);
        return;
    }
    cmep.event("first loader", "loaded the image the ARM posted");
    cmep_state_ = CmepState::Running;
    set_asleep(kCmep, false);
    time_[kCmep] = std::max(time_[kCmep], now());
    wake_ends_slice();
}

// The one place a processor's instructions become time. An ARM core counts its clocks
// (ArmCore::clocks), and one takes arm_clock_. A Cmep instruction takes one cycle of its clock (MepCpu:
// "one cycle is one instruction"), 10^12 / clock_hz picoseconds, which is not a whole
// number: the part of a picosecond left over is carried in `cmep_remainder` (in units
// of 1/clock_hz ps), so the Cmep's time does not depend on how its run was cut into
// slices. The rate used is the one in force when this is asked: a slice in which the
// guest changes the Cmep's clock is counted at the new rate throughout.
Picoseconds VitaMachine::elapsed(unsigned processor, std::uint64_t count, std::uint64_t& cmep_remainder) const {
    if (processor == kVenezia)
        return count * venezia_instruction_;
    if (processor == kVip)
        return count * vip_instruction_;
    if (processor != kCmep)
        return count * arm_clock_;
    const std::uint64_t hz = cmep.cpu.clock_hz();
    if (hz == 0)
        throw std::logic_error("VitaMachine: the Cmep's clock rate is 0");
    const std::uint64_t carried = cmep_remainder + count * (kSecond % hz);
    cmep_remainder = carried % hz;
    return count * (kSecond / hz) + carried / hz;
}

// Every event of the machine comes through here before it is listed, from inside the
// slice of the processor that caused it, or from the host between runs.
void VitaMachine::annotate(MachineEvent& event) {
    if (running_ == kNobody) {
        event.time = scheduler.now();  // the host did it: the Cmep's count stands, as before
    } else {
        switch (running_) {
        case kCmep: event.source = "cmep"; break;
        case kVenezia: event.source = "venezia"; break;
        case kVip: event.source = "vip"; break;
        case kPsp: event.source = "psp"; break;
        default: event.source = "arm" + std::to_string(running_ - kArm0); break;
        }
        event.instruction = instructions(running_);
        event.time = now();
    }
    if (event.kind == "progress") {
        const auto code = number_of(event);
        progress_.push_back(Progress{event.source, code, event.instruction, event.time});
        if (until_ && code == *until_)
            reached_ = true;
    } else if (event.kind == "arm reset") {
        // Acted on when the slice is over: a core cannot be reset from inside its own
        // run, and the ARM can reach this register too.
        const auto value = number_of(event);
        if (value == kHoldValue) {
            reset_write_ = ResetWrite::Hold;
        } else if (value != 0) {
            cmep.diag.stop("unknown reset setting",
                           "ARM reset register written with " + event.text +
                               ": only all four cores held (0x0001000f) and all released (0) are modelled");
        } else if (reset_word_ == kHoldValue) {
            reset_write_ = ResetWrite::Release;
        }
        reset_word_ = value;
    }
}

// One write holds or releases all four cores (docs/STANDINS.md), their interrupt
// controller with them. The reset makes them anew: held, they show their reset state;
// released, what they execute is what is in memory now.
void VitaMachine::apply_reset_write(Picoseconds at) {
    const ResetWrite write = reset_write_;
    reset_write_ = ResetWrite::None;
    if (write == ResetWrite::None)
        return;
    released_ = write == ResetWrite::Release;
    released_at_ = at;
    gic_->reset();
    // The timers of the private region go with it: the global timer's driver writes it anew after a sleep.
    private_timers_->reset();
    if (Device* const global = arm_bus.device(armmap::global_timer))
        global->reset();
    for (unsigned p = kArm0; p < kArmEnd; p++) {
        set_asleep(p, false);
        cores_[p - kArm0]->reset();
        core_watch_[p - kArm0]->reset();
        if (released_)
            time_[p] = std::max(time_[p], at);
    }
    cmep.diag.event(Channel::Arm, released_ ? "arm: the four cores leave reset, at pc 00000000"
                                            : "arm: the four cores are held in reset");
}

// `count` instructions, or clocks for an ARM core, which goes on from there to the next branch, but not beyond `most`.
RunResult VitaMachine::run_slice(unsigned processor, std::uint64_t count, std::uint64_t most) {
    running_ = processor;
    sev_ = false;
    slice_start_ = spent(processor);
    cmep.diag.select_processor(diagnostics_number(processor));
    constexpr std::uint32_t kFirst = (1u << kArmEnd) - 1;  // the Cmep and the four ARM cores
    cmep.diag.set_processors_running(kFirst, kFirst & ~asleep_ones_ & runnable_ones());
    if (psp_started_)
        cmep.diag.set_processor_running(kPsp0, awake(kPsp));
    RunResult result;
    Picoseconds psp_time = 0;  // its cycles are not all the same length
    try {
        switch (processor) {
        case kPsp: {
            const Kermit::Slice ran = kermit_->run_core(time_[kPsp], count);
            result = {ran.cycles, ran.reason};
            psp_time = ran.time;
            break;
        }
        case kCmep: result = cmep.cpu.run(count); break;
        case kVenezia: result = venezia_->run(count); break;
        case kVip: result = vip_->run(count); break;
        default:
            if (arm_caches_)  // the others are no further behind
                arm_caches_->reach(time_[processor]);
            result = cores_[processor - kArm0]->run_to_branch(count, most);
            break;
        }
    } catch (...) {
        running_ = kNobody;
        cmep.diag.select_processor(0);
        throw;
    }
    const std::uint64_t clocks = is_arm(processor) ? spent(processor) - slice_start_ : result.cycles;
    const Picoseconds took = processor == kPsp ? psp_time : elapsed(processor, clocks, cmep_remainder_);
    time_[processor] += took;
    work_.turns[processor]++;
    work_.instructions[processor] += result.cycles;
    work_.clocks[processor] += clocks;
    work_.busy[processor] += took;
    if (is_arm(processor)) {
        std::uint64_t& left = unlooked_[processor - kArm0];
        left = result.reason == StopReason::Sleep ? 0 : left - std::min(left, result.cycles);
    }
    look_ = look_ || !is_arm(processor) || sev_ || cores_[processor - kArm0]->reached_bus();
    deliver_event();
    running_ = kNobody;
    cmep.diag.select_processor(0);
    return result;
}

// The machine's clock is the time every awake processor has reached. With none awake
// it is the latest time any of them got to before it slept.
void VitaMachine::advance_clock() {
    Picoseconds awake = UINT64_MAX;
    Picoseconds latest = 0;
    const std::uint32_t can_run = runnable_ones();
    for (const unsigned p : Ones{can_run & ~asleep_ones_})
        awake = std::min(awake, time_[p]);
    if (awake == UINT64_MAX) {
        for (const unsigned p : Ones{can_run})
            latest = std::max(latest, time_[p]);
    }
    const Picoseconds target = awake != UINT64_MAX ? awake : latest;
    if (target > scheduler.now()) {
        look_ = look_ || target - scheduler.now() >= scheduler.until_next_event();
        scheduler.advance(target - scheduler.now());
    }
}

VitaMachine::End VitaMachine::run(std::uint64_t max_instructions, std::optional<unsigned> until) {
    until_ = until;
    reached_ = ended_ = false;
    // The host may have put a value there without a write (stage 0 does).
    reset_word_ = cmep.pervasive().peek(Pervasive::kArmReset);
    End end = End::Stopped;
    try {
        end = run_loop(max_instructions);
    } catch (...) {
        until_.reset();
        throw;
    }
    until_.reset();
    if (end != End::Budget) {
        gpu_->finish();
        sound_->finish();
    }
    return cmep.diag.stopped() ? End::Stopped : end;
}

void VitaMachine::pause() { pause_ = true; }

void VitaMachine::step(unsigned core) {
    ArmCore& on = *cores_.at(core);
    const unsigned p = kArm0 + core;
    running_ = p;
    slice_start_ = on.clocks();
    cmep.diag.select_processor(diagnostics_number(p));
    const auto over = [&] {
        running_ = kNobody;
        cmep.diag.select_processor(0);
    };
    try {
        const RunResult result = on.step();
        time_[p] += elapsed(p, on.clocks() - slice_start_, cmep_remainder_);
        set_asleep(p, result.reason == StopReason::Sleep);
        deliver_event();
    } catch (...) {
        over();
        throw;
    }
    over();
    apply_reset_write(time_[p]);
    look_ = true;
}

bool VitaMachine::stays_asleep(unsigned p) const {
    switch (p) {
    case kCmep: return cmep.cpu.stays_asleep();
    case kVenezia: return venezia_->stays_asleep();
    case kVip: return vip_->stays_asleep();
    case kPsp: return kermit_->stays_asleep();
    default: return cores_[p - kArm0]->stays_asleep();
    }
}

void VitaMachine::wake(Picoseconds at, std::uint32_t but) {
    if (!look_)
        return;
    look_ = but != 0;  // they are still to be looked at
    const std::uint32_t can_run = runnable_ones() & ~but;
    for (const unsigned p : Ones{asleep_ones_}) {
        time_[p] = std::max(time_[p], at);
        if (can_run >> p & 1 && !stays_asleep(p)) {
            set_asleep(p, false);
            woken_ |= 1u << p;
        }
    }
}

// Between two frames nobody sees the syscon, unless it takes the power away.
bool VitaMachine::syscon_until(Picoseconds time) {
    if (ernie_ && (frame_open_ || ernie_->now() - ernie_start_ + kIdleSyscon <= time))
        run_syscon(frame_open_ ? time : time - time % kIdleSyscon);
    if (motion_ && !motion_->idle() && motion_->now() + kIdleSyscon <= ernie_start_ + time)
        run_motion(time - time % kIdleSyscon);
    return !cmep.diag.stopped() && !powered_off_;
}

VitaMachine::End VitaMachine::run_loop(std::uint64_t max_instructions) {
    std::uint64_t done = 0;
    bool ticked = false;  // nothing has run since the clock went to an event
    if (ernie_ && !ernie_ready_)
        power_on_syscon();
    // The host may have done anything since the last run.
    look_ = true;
    apply_reset_write(scheduler.now());  // written by the host since the last run
    for (;;) {
        if (cmep.diag.stopped())
            return End::Stopped;
        if (reached_)
            return End::Reached;
        if (powered_off_)
            return End::PoweredOff;
        if (ended_)
            return End::Ended;
        if (std::exchange(pause_, false) && on_pause) {
            on_pause();
            look_ = true;  // whoever looks may have changed anything
            continue;
        }
        if (done >= max_instructions)
            return End::Budget;
        if (scheduler.now() >= next_second_) {
            next_second_ = (scheduler.now() / kSecond + 1) * kSecond;
            if (on_second)
                on_second();
            look_ = true;
        }
        if (two_threads_now()) {
            if (const auto end = run_two_threads(max_instructions, done))
                return *end;
            ticked = false;
            continue;
        }

        // Smallest time first; at equal times one that was woken, before the one that woke it goes
        // on, and then the lowest number.
        const Picoseconds now = scheduler.now();
        std::uint32_t asleep_still = 0;  // a bit for each
        bool ran = false;
        bool on = syscon_until(now);
        while (on) {
            wake(now, asleep_still);
            unsigned p = kNobody;
            for (const unsigned n : Ones{runnable_ones() & ~asleep_ones_}) {
                if ((p == kNobody || time_[n] < time_[p] ||
                     (time_[n] == time_[p] && (woken_ >> n & 1) > (woken_ >> p & 1))))
                    p = n;
            }
            if (p == kNobody)
                break;
            // It has been brought to `now` already, and only an open frame has more to do there.
            if (time_[p] != now || frame_open_) {
                if (!syscon_until(time_[p]))
                    break;
                wake(time_[p], asleep_still);
            }
            woken_ &= ~(1u << p);
            // What is due on the clock comes after the same instruction however long the turns are.
            // An ARM core's turn is so many clocks, those of the instructions that it is to have.
            const std::uint64_t each = is_arm(p) ? arm_instruction_ / arm_clock_ : 1;
            const std::uint64_t allowed = max_instructions - done;
            const std::uint64_t wanted =
                each * ((p == kVenezia || p == kVip) && !asleep_still ? turns_alone(p) : slice(p));
            const std::uint64_t left =
                std::min(until_event(p), each == 1 ? allowed : std::max<std::uint64_t>(allowed / 2, 1));
            const Picoseconds before = time_[p];
            const RunResult result =
                run_slice(p, std::min(left, wanted),
                          is_arm(p) && stays_close() ? std::min(wanted + each * TwoThreads::kCloseOn, left) : left);
            if (result.reason == StopReason::Sleep && result.cycles == 0) {
                set_asleep(p, true);  // still asleep: nothing woke it
                asleep_still |= 1u << p;
                continue;
            }
            if (result.reason == StopReason::Budget && result.cycles == 0 && time_[p] == before &&
                !pause_)  // it may have waited for its memory
                cmep.diag.stop("cpu error", "a processor was run and did nothing");  // or this loop would not end
            set_asleep(p, result.reason == StopReason::Sleep);
            done += result.cycles;
            apply_reset_write(time_[p]);
            ran = true;
            break;
        }
        if (ran) {
            ticked = false;
            advance_clock();
            continue;
        }
        if (cmep.diag.stopped() || powered_off_)
            continue;
        if (frame_open_) {
            finish_frame();
            continue;
        }
        // Everything is asleep. Only something due on the clock can change that; the
        // last such thing has not, and costs an instruction.
        if (std::exchange(ticked, true) && ++done >= max_instructions)
            return End::Budget;
        const Picoseconds next = scheduler.until_next_event();
        if (next == UINT64_MAX)
            return End::Asleep;
        work_.sleeps++;
        work_.slept += next;
        look_ = true;
        scheduler.advance(next);
    }
}

std::vector<ByteSpan> VitaMachine::memory() const {
    const auto bytes = [](const Ram& ram) { return ram.bytes(); };
    std::vector<ByteSpan> out = {bytes(*cmep.secure_ram0()), bytes(*cmep.secure_ram1()), bytes(*cmep.dram())};
    if (dram2_)
        out.push_back(bytes(*dram2_));
    out.push_back(bytes(*compat_ram_));
    out.push_back(bytes(*video_ram_));
    if (psp_started_) {  // until then it holds nothing that a run could differ in
        out.push_back(bytes(*kermit_->bus().sram()));
        out.push_back(bytes(*kermit_->bus().scratchpad()));
    }
    return out;
}

std::string VitaMachine::where() const {
    std::string psp;
    if (kermit_->running())
        psp = std::format(", the PSP's core at {:08x}", kermit_->cpu().pc());
    if (!released_)
        return "the ARM cores are in reset" + psp;
    std::string out;
    for (unsigned n = 0; n < cores_.size(); n++) {
        out += std::format("{}core {} {} {:08x}", n ? ", " : "", n, cores_[n]->halted() ? "asleep at" : "at",
                           cores_[n]->pc());
    }
    return out + psp;
}

std::string VitaMachine::digest() const {
    std::string out;
    for (const Progress& p : progress_) {
        out += std::format("{} 0x{:02x} {} {}\n", p.source, p.code, p.instruction, p.time);
    }
    if (ernie_)
        out += "syscon " + std::to_string(ernie_told_) + "\n";
    if (motion_)
        out += "motion " + std::to_string(motion_->instructions()) + "\n";
    return out;
}

}  // namespace vitaemu
