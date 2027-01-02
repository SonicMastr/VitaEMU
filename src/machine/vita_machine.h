// The console as one machine. Eight take turns on one clock: the security processor with its
// devices (CmepMachine, which can also run alone), the four ARM cores, Venezia, the VIP, and the
// PSP side's core. The syscon and the motion sensors' chip are boards with clocks of their own,
// brought up to a processor's time when it may see them. The GPU, the displays, the USB ports,
// the kit's communication processor and the rest are devices on the ARM's bus with events in the
// scheduler. What is plugged in (storage, syscon, sensors, a PC, a network) comes from the
// owner through attach_*; a console that sleeps or restarts is a new VitaMachine with the same boards.
// The first design: docs/superpowers/specs/2026-12-22-milestone-4-arm-design.md, "Machine".
#pragma once

#include <array>
#include <bit>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "core/bus.h"
#include "core/scheduler.h"
#include "cpu/arm/arm_caches.h"
#include "cpu/arm/arm_core.h"
#include "cpu/arm/arm_cost.h"
#include "cpu/arm/arm_waits.h"
#include "host/usb/usb_host.h"
#include "hw/arm/core_watch.h"
#include "hw/arm/gic.h"
#include "hw/arm/pl310.h"
#include "hw/arm/private_timers.h"
#include "hw/arm/scu.h"
#include "hw/board/audio_codec.h"
#include "hw/board/card_auth.h"
#include "hw/board/hdmi_transmitter.h"
#include "hw/board/oled_panel.h"
#include "hw/board/radio_card.h"
#include "hw/board/wifi_chip.h"
#include "hw/devkit/cp.h"
#include "hw/devkit/debug_sdio.h"
#include "hw/display/dsi.h"
#include "hw/display/iftu.h"
#include "hw/gpu/sgx.h"
#include "hw/motion/motion_board.h"
#include "hw/psp/kermit.h"
#include "hw/soc/bus_errors.h"
#include "hw/soc/cmep_control.h"
#include "hw/soc/i2c.h"
#include "hw/soc/msif.h"
#include "hw/soc/spi_master.h"
#include "hw/syscon/ernie_board.h"
#include "hw/usb/dualshock3.h"
#include "hw/usb/host_ports.h"
#include "hw/usb/net_adapter.h"
#include "hw/usb/net_link.h"
#include "hw/usb/udc.h"
#include "hw/usb/usb_hub.h"
#include "hw/venezia/venezia.h"
#include "hw/vip/vip.h"
#include "machine/audio_path.h"
#include "machine/cmep_machine.h"

namespace vitaemu {

// The ARM's address space, as far as this stage maps it.
namespace armmap {
inline constexpr Addr scratch = 0x00000000, scratch_alias = 0x1F000000;  // secure_ram0, 0x8000 bytes
inline constexpr Addr dram = 0x40000000;
inline constexpr Addr mailbox = 0xE0000000, cmep_control = 0xE0010000;
inline constexpr Addr gic_cpu = 0x1A000100, gic_distributor = 0x1A001000;
inline constexpr Addr global_timer = 0x1A000200, private_timers = 0x1A000600;
inline constexpr Addr scu = 0x1A000000, pl310 = 0x1A002000;
inline constexpr Addr dram2 = 0x80000000;                                  // a second bank, on development hardware
inline constexpr Addr video_ram = 0x20000000, video_ram_size = 0x8000000;  // 128 MiB, beside the GPU
inline constexpr Addr ddrc0 = 0xE6000000, ddrc1 = 0xE5880000;
inline constexpr Addr venezia_ram = 0x1F840000;  // the Cmep's second secure RAM: one memory
inline constexpr Addr gpio1 = 0xE0100000, spi0 = 0xE0A00000, i2c0 = 0xE0500000, dmac5 = 0xE0410000, iftu0 = 0xE5020000,
                      cif0 = 0xE3020000, csi0 = 0xE3050000, dsi0 = 0xE5050000, gpu = 0xE8400000;
inline constexpr Addr gpio0 = 0xE20A0000, uart0 = 0xE2030000, pervasive = 0xE3100000;
inline constexpr Addr sdif0 = 0xE0B00000, sdif1 = 0xE0C00000, sdif2 = 0xE0C10000, msif = 0xE0900000;
inline constexpr Addr long_timer0 = 0xE20B1000, long_timer5 = 0xE20B6000,
                      word_timer0 = 0xE20B7000;     // a page each: 0-5 and 0-7
inline constexpr Addr vfp_interrupts = 0xE3320000;  // a page for each core
// The debug SDIO's two functions: a development kit's links to its communication processor.
inline constexpr Addr debug_sdio0 = 0xE5800000, debug_sdio1 = 0xE5810000;
inline constexpr Addr compat_ram = 0x1C000000, compat_ram_size = 0x200000;  // the PSP side's, 2 MiB
// The PSP side's words, its lines and its picture's DMA, and the SRAM it starts from.
inline constexpr Addr sonyregbus = 0xE8000000, grab = 0xE8300000, psp_lines = 0xE5070000, psp_lcd_dma = 0xE5071000,
                      psp_sram = 0xE8100000,
                      usb_device = 0xE40D0000;                            // of port 2, the one a PC is plugged into
inline constexpr Addr usb_host[] = {0xE40E0000, 0xE40B0000, 0xE4020000};  // of ports 0 to 2
}  // namespace armmap

class VitaMachine {
public:
    // std::invalid_argument for a slice or an instruction time of 0.
    explicit VitaMachine(const MachineOptions& options = {});
    VitaMachine(const VitaMachine&) = delete;
    VitaMachine& operator=(const VitaMachine&) = delete;
    VitaMachine(VitaMachine&&) = delete;
    VitaMachine& operator=(VitaMachine&&) = delete;
    ~VitaMachine();

    CmepMachine cmep;     // everything that existed before, unchanged
    Scheduler scheduler;  // before the bus, whose devices have events in it
    Bus arm_bus;
    ArmCore& core(unsigned n);  // 0-3; std::out_of_range above
    Scu& scu() { return *scu_; }
    Pl310& pl310() { return *pl310_; }
    Gic& gic() { return *gic_; }

    // The reset register went from the hold value to 0, and has not been given the
    // hold value since. Until then no core runs. All four start, and stop, together.
    bool arm_released() const { return released_; }

    // What the Cmep's boot ROM does with an image the ARM has posted, after the ARM has
    // reset the Cmep: machine_stage0_reload with the console's keys. If it throws
    // FormatError or Stage0Error the image is refused. Without one, an image posted
    // stops the run.
    std::function<void(CmepMachine&)> first_loader;
    // second_loader's last word (Mailbox::wrote_release, wrote_hold), also after the
    // ARM has reset the Cmep and the mailbox has forgotten it.
    bool second_loader_released() const { return verdict_ ? verdict_->released : cmep.mailbox().wrote_release(); }
    bool second_loader_held() const { return verdict_ ? verdict_->held : cmep.mailbox().wrote_hold(); }

    // Puts the real syscon behind SPI 0 (request on GPIO 0 pin 3, "busy" on pin 4) in
    // place of CmepMachine's model. Before the first `run`. Throws what ErnieBoard throws.
    //
    // The first `run` begins with it alone: from its power-on until it lets the
    // SoC go, which is when the Cmep starts and the machine's clock is 0. From then on it
    // is brought up to a processor's time before that processor's slice, and up to the
    // moment its request line changes; so what a processor sees of it does not depend on
    // the slices of another. Its instructions do not count against max_instructions. When
    // it puts the SoC into reset, for a restart or to switch it off, the run ends with PoweredOff.
    void attach_ernie(ErnieConfig config);
    // The syscon goes on then. `stay_off` runs it alone for so long, or until it lets
    // the SoC go again: true if it did, and the SoC starts from the beginning, with nothing in
    // its memory. That is another VitaMachine: it is given the board that `take_ernie` takes out
    // of this one, and must have the same MachineOptions::diagnostics. After a sleep the memory
    // is not empty: `kept_memory`, before the board is taken out, is for MachineOptions::kept.
    bool stay_off(Picoseconds time);
    // The same of a board that is in no machine yet.
    static bool wait_for_soc(ErnieBoard& board, Diagnostics& diagnostics, Picoseconds time);
    KeptMemory kept_memory() const;
    // The communication processor takes the kit's power away, as its updater asks it to: the run ends with
    // PoweredOff, nothing keeps its memory, and the syscon begins anew. With `restart` the CP switches it on again;
    // without, it waits for the button. Without attach_ernie the run stops. From an event, or between two runs.
    void power_from_cp(bool restart);
    std::unique_ptr<ErnieBoard> take_ernie();
    void attach_ernie(std::unique_ptr<ErnieBoard> board);

    // The motion sensor chip, on SPI 1 and GPIO 0's pins 27 and 28, with its reset and its
    // supply at the syscon: std::logic_error without attach_ernie. Its time is the syscon's. It
    // is caught up before anybody sees something of it, and as the syscon goes over to the
    // next machine, this board does. Without it nobody is on SPI 1.
    void attach_motion(std::unique_ptr<MotionBoard> board);
    std::unique_ptr<MotionBoard> take_motion();
    const MotionBoard* motion() const { return motion_.get(); }

    // What the user holds from this moment on (ErnieBoard::set_controls). std::logic_error
    // without attach_ernie: only the real syscon has pins.
    void set_controls(const Controls& controls);

    // A PC at the end of the USB cable, and what it does with the console. Before the first `run`.
    void attach_usb(std::unique_ptr<UsbDriver> driver, UsbLog log);
    // The cable to it, which set_controls moves too. std::logic_error if it is put in without
    // attach_usb: there is nothing at its other end.
    void set_usb_cable(bool in);

    // The network that an adapter in the connector leads to, and the address in the adapter's
    // memory. Before the first `run`; the network outlives this machine. `through_hub`: a USB
    // 1.1 hub is between the connector and the adapter, which then runs at full speed. `kind`:
    // the chip in the adapter.
    void attach_network(NetLink& network, const NetAdapter::Mac& mac, bool through_hub = false,
                        NetAdapter::Kind kind = NetAdapter::Kind::Smsc);
    // The adapter, which set_controls moves too; a new one each time it goes in. std::logic_error
    // if it goes in without attach_network, or while the cable to the PC is in.
    void set_network_adapter(bool in);
    // A shop console's drivers for the two adapters leave as they start. From the next start of its USB ports on they
    // are changed in memory so that they stay (network_drivers.h). Before the first `run`.
    void let_network_drivers_in() { network_drivers_ = true; }

    // A model answers in the place of the GPU's own control program, its microkernel. Before the first `run`.
    void model_gpu_microkernel();
    // The same for the program of the three audio mixers.
    void model_mixers();
    // The ARM cores wait for their caches, their memory and their wrong guesses as those of the console do
    // (ArmCaches), instead of a flat share for each instruction. They start empty: at any time between two runs, or
    // from what the scheduler calls.
    void time_arm_caches();
    // What the cores wait is learnt with that, and known beforehand without it (ArmWaits). Before the first `run`.
    void have_arm_waits(std::shared_ptr<ArmWaits> waits);
    const ArmCaches* arm_caches() const { return arm_caches_.get(); }  // null without that
    // And it is looked for what the guest forgets to clean or to drop (ArmCacheCheck). After `time_arm_caches`.
    void check_arm_caches(std::function<void(const ArmCacheCheck::Report&)> found);
    // The ARM cores remember their last branches, and their floating-point exceptions interrupt, as the
    // kernel's crash reports have them (CoreWatch). Before the first `run`.
    void watch_arm();
    // What an ARM core or a DMA controller asks for and nothing answers is told to the firmware as a bus error,
    // where the run stops otherwise (BusErrors). Before the first `run`.
    void report_bus_errors();
    const BusErrors* bus_errors() const { return bus_errors_.get(); }  // null without that
    // What the SPI controllers 1 and 2 and the UARTs send takes the time that their clocks say, where it
    // is done at once otherwise. Before the first `run`.
    void time_devices();
    // The cores of Venezia and of the VIP wait for memory and for their results (MepClock), instead of a flat
    // share for each instruction. Before the first `run`.
    void time_media();
    // The PSP's side takes its time (Kermit::take_time), instead of a clock for each instruction. Before the
    // first `run`.
    void time_psp();
    // Its graphics and vector unit are a PSP's to the bit where that is known (Kermit::be_exact). Before the first
    // `run`.
    void exact_psp();

    // A chip for Wi-Fi and Bluetooth on the third SD controller, made up. Before the first `run`.
    void attach_wifi(const WifiChip::Mac& mac, NetLink* network, const std::string& password = {});
    // Or the chip itself, which runs the program that the kernel sends it, with a copy of its ROM (RadioChip).
    void attach_radio(Bytes rom, NetLink* network, const std::string& password = {});
    // A Bluetooth keyboard in reach of the chip that is made up, to be paired in Settings; Controls::keys are its.
    void attach_keyboard();
    // The HDMI transmitter on I2C 1, with its line on GPIO 0's pin 13, and a monitor for its cable.
    // Before the first `run`; without it nobody answers there, and the firmware does without HDMI.
    // `pretend_hdcp` is HdmiTransmitter::pretends_hdcp.
    void attach_hdmi(bool pretend_hdcp = false);
    // A device in USB port 0, 1 or 2, for good; it finds out by itself when it is there to be seen. Several share a
    // port through a USB 1.1 hub, up to UsbHub::kPorts: std::logic_error for more. Port 2 is the connector's: neither
    // the cable nor the network's adapter goes in then, and the next set_controls tells the console. Before the first
    // `run`.
    void plug_usb(unsigned port, std::unique_ptr<UsbLink> device);
    const UsbHub* usb_hub(unsigned port) const { return plugged_.at(port) ? plugged_[port]->hub.get() : nullptr; }
    // A DualShock 3 in a PS TV's USB socket, port 0, for good. From then on it has the buttons and sticks of
    // set_controls; the console keeps its power button. Before the first `run`. std::logic_error for a second one.
    void attach_controller();
    // The cable, which set_controls moves too. std::logic_error if it goes in without attach_hdmi.
    void set_hdmi_cable(bool in);
    // The codec's side of the headphones' socket; set_controls does both sides.
    void set_jack(Jack jack);
    // What the monitor shows: see keep_pictures_from. False: nothing.
    bool hdmi_picture(Picture& out);
    // The same, to be drawn later, once and on any thread, from the memory as it is then; of a picture
    // in two fields all lines of the buffer that is being sent. Empty: the monitor is dark. The drawing
    // gives false where hdmi_picture would stop the run.
    std::function<bool(Picture&)> hdmi_later() const;
    const char* hdmi_dark() const;  // why nothing, as far as it is the cable's or the transmitter's doing; or null

    // An ordinary Memory Stick for the memory card slot, as large as `storage`. Before the first
    // `run`; without it the slot stays empty. FormatError for a size that no stick has.
    void attach_memory_stick(std::shared_ptr<BlockDevice> storage);
    // The same with a Vita memory card, which `card` proves itself as.
    void attach_memory_card(std::shared_ptr<BlockDevice> storage, CardAuth card);
    // An ordinary SD card in that slot. Whenever the slot gets its supply the firmware's driver is
    // changed in memory so that it takes the card (card_check.h).
    void attach_sd_card(const std::shared_ptr<BlockDevice>& storage);
    // An SD card on a passive adapter in that slot: the controller has to manage with what comes over
    // the wires. With `driver` the firmware's own driver becomes one for such an adapter, in memory
    // (adapter_driver.h); otherwise the firmware stays as it is. std::invalid_argument for the wiring
    // (slot_adapter.h).
    void attach_sd_adapter(std::shared_ptr<BlockDevice> storage, const std::string& wiring = SlotAdapter::kWiring,
                           bool driver = false);
    SlotAdapter* sd_adapter() { return sd_adapter_.get(); }  // null: none
    // In or out, which set_controls does too. std::logic_error if it goes in and there is none.
    void set_memory_stick(bool in);
    Msif& msif() { return *msif_; }

    // The cable of the kit's communication processor. Before the first `run`; its owner says
    // CpNetwork::detached before this machine goes.
    void attach_kit(CpNetwork& network) { network.attached(*cp_, scheduler); }

    // What the panel shows: see keep_pictures_from. False: it is off, or nothing is sent to it.
    bool picture(Picture& out);
    // The same, to be drawn later and wherever the caller likes. False: it is for picture() to say.
    bool glance(Glance& out) const;
    // From this time on the two pictures above give the last picture that was sent, as it was then. Before,
    // they give what its memory holds now: between two pictures the firmware may be drawing there.
    Picoseconds keep_pictures_from = std::numeric_limits<Picoseconds>::max();
    std::function<void(Picoseconds from, ByteSpan samples)> on_sound;       // AudioPath::on_sound
    std::function<void(Picoseconds from, ByteSpan samples)> on_hdmi_sound;  // while the monitor shows something
    // How strong the sound at the console's own microphone is at a time; none: silence.
    std::function<std::int16_t(Picoseconds at)> microphone;
    std::function<void()> on_picture;          // the next one begins, about 60 times a second
    std::function<void()> on_monitor_picture;  // the same for HDMI, which has a beat of its own; or the next field
    // What a run has cost so far, for whoever measures it: turns and instructions of the
    // Cmep, the four cores, Venezia, the VIP and the PSP's, and how often and how long every processor slept.
    struct Work {
        std::array<std::uint64_t, 8> turns = {}, instructions = {}, clocks = {};
        std::array<Picoseconds, 8> busy = {};  // awake, by the machine's clock
        std::uint64_t sleeps = 0;
        Picoseconds slept = 0;
    };
    const Work& work() const { return work_; }
    // How long the GPU has worked on geometry, on pixels and on transfers
    std::array<Picoseconds, 3> gpu_worked() const;
    // The clock has passed another whole second. Called between turns, and not by an event
    // on the clock: that would end a turn, and the run would be another one.
    std::function<void()> on_second;
    // For a debugger. From inside a turn: it ends now, and before anybody has another one, `run` calls on_pause, which
    // may keep the machine as it is for as long as it likes. Nothing goes on meanwhile, and no time passes.
    void pause();
    std::function<void()> on_pause;
    // With MachineOptions::two_threads: from now on core 1 has a thread of its own, or no more (two_threads.h). It is
    // faster, and no run is like another one. From any callback; std::logic_error without the option.
    void set_two_threads(bool on);
    bool on_two_threads() const;
    void keep_one_thread(bool keep);  // for a debugger, whatever set_two_threads says; it stands still at once
    void stand_still();  // from an event on the clock: no core is in the middle of a turn until that is over
    // One instruction of an ARM core, with the time it takes. From on_pause.
    void step(unsigned core);
    // Everything in memory, for comparing two runs.
    std::vector<ByteSpan> memory() const;
    void end_run() { ended_ = true; }  // from a callback: `run` returns after this slice
    // The PSP side. Its core is off until pervasive lets its reset go.
    Kermit& psp() { return *kermit_; }
    ErnieBoard* ernie() { return ernie_.get(); }
    std::uint32_t cp_firmware() const { return cp_->firmware(); }
    const CpClock& cp_clock() const { return cp_->clock(); }  // as it is set now, for the start of this machine

    enum class End {
        Budget,      // ran the instructions it was given
        Asleep,      // every processor that could run is asleep and nothing is due on the clock;
                     // the syscon, between two frames, wakes nobody
        Stopped,     // diagnostics stopped the run: cmep.diag.report() says why
        Reached,     // the progress code asked for was shown
        Ended,       // end_run was called
        PoweredOff,  // the syscon put the SoC into reset; nothing here runs again
    };
    // Runs until: `max_instructions` in total (Cmep + ARM), every processor asleep with
    // nothing able to wake it, a diagnostic stop, or `until` (a progress code) appears.
    //
    // The rules. The processor that runs next is the one whose own time is smallest
    // (when they are equal the Cmep, then the core with the lowest number); it runs for
    // its slice, or for what is left of max_instructions, or until it sleeps or stops.
    // An ARM core's slice is short while another core is awake too, so that
    // cores working together stay as close as they do on hardware (the secure kernel boot
    // loader's barriers follow each other after 30 instructions, and count on it). When it is the only one its slice is
    // 256 instructions while the Cmep is awake, so that what it sees of the Cmep does not depend on the options, and
    // options.arm_slice when nothing else is awake at all. These are numbers of average
    // instructions: an ARM core is given so many clocks (ArmCore::run). As an instruction may
    // take only half of one, the total can pass max_instructions by one.
    // A processor's time advances by what it ran. One that is asleep, or an ARM core in
    // reset, has the machine's time, and is looked at again before each slice of
    // another. `scheduler` is advanced to the smallest time of the processors that are
    // awake (when none is, to the largest), firing what falls due. With every processor
    // asleep and something scheduled, the clock goes to that event without an
    // instruction being run; an event that wakes nobody counts as one instruction of
    // max_instructions, so one that comes back for ever does not keep `run` from
    // returning.
    //
    // A sev ends the slice and sets the event register of every core at once. A core
    // asleep at a wfe goes on from its own time or that of the sev, whichever is later.
    // With all others asleep, and none at a wfe, the slice goes on: nobody has to look.
    // What a core invalidates for all of them (ArmCore::on_shared_maintenance) is
    // dropped on the others at once.
    //
    // An access of an ARM core's or the Cmep's that gives another processor something to do,
    // an interrupt line it raises for one, ends its slice, so the other goes on from the time
    // of the access. A core that was already ahead of the Cmep sees the line where it is.
    //
    // The Cmep runs from the start. The ARM can reset it (CmepControl): held, it runs
    // nothing; let go, its boot ROM waits for an address in the mailbox with bit 0 set,
    // and what the ROM does with the image there (first_loader) takes no time.
    //
    // A slice also ends at the next thing due on the clock, for every processor, and when
    // a core has set a timer: so an interrupt comes at one place in the program whatever
    // the slices are. Beside an open frame of the syscon's a core runs 256 at a time.
    //
    // What a slice hides: `until` and a write of the reset register take effect when
    // the slice of the processor that caused them ends. When the code asked for and a
    // diagnostic stop fall in the same slice, the answer is Stopped; events() has the code.
    End run(std::uint64_t max_instructions, std::optional<unsigned> until = std::nullopt);

    // One line for each progress code shown since construction: the processor that
    // showed it, the code, how many instructions that processor had run and the clock
    // as it had it (MachineEvent::time). Two runs of the same machine with the same
    // settings give the same text.
    std::string digest() const;

    // Where the ARM cores are, for a message: "core 0 asleep at 40036d7c, core 1 at ...".
    std::string where() const;

private:
    // Venezia's eight cores have one turn together, and so have the VIP's two.
    enum : unsigned {
        kCmep = 0,
        kArm0 = 1,
        kArmEnd = 5,
        kVenezia = 5,
        kVip = 6,
        kPsp = 7,
        kProcessors = 8,
        kNobody = kProcessors
    };
    static constexpr unsigned kSyscon = 5, kVenezia0 = 6, kVip0 = kVenezia0 + Venezia::kCores,
                              kPsp0 = kVip0 + Vip::kCores, kMotion = kPsp0 + 1,
                              kRadio = kMotion + 1;  // for diagnostics, where each core counts
    static_assert(kRadio + 1 == Diagnostics::kProcessors);
    static_assert(std::tuple_size_v<decltype(Work::turns)> == kProcessors);
    static constexpr bool is_arm(unsigned processor) { return processor >= kArm0 && processor < kArmEnd; }
    // The first of the processor's numbers in the diagnostics.
    static constexpr unsigned diagnostics_number(unsigned processor) {
        switch (processor) {
        case kVenezia: return kVenezia0;
        case kVip: return kVip0;
        case kPsp: return kPsp0;
        default: return processor;
        }
    }
    static constexpr std::uint32_t kArms = 15u << kArm0;
    // Goes through the places of the bits that are set, the lowest first
    struct Ones {
        std::uint32_t of;
        const Ones& begin() const { return *this; }
        static std::uint32_t end() { return 0; }
        unsigned operator*() const { return static_cast<unsigned>(std::countr_zero(of)); }
        void operator++() { of &= of - 1; }
        bool operator!=(std::uint32_t none) const { return of != none; }
    };
    enum class ResetWrite { None, Release, Hold };
    struct Progress {
        std::string source;
        unsigned code = 0;
        std::uint64_t instruction = 0;
        Picoseconds time = 0;
    };

    void annotate(MachineEvent& event);
    void apply_reset_write(Picoseconds at);
    bool runnable(unsigned processor) const {
        switch (processor) {
        case kCmep: return cmep_state_ == CmepState::Running;
        case kVenezia: return !venezia_->held() && venezia_instruction_ != 0;
        case kVip: return !vip_->held() && vip_instruction_ != 0;
        case kPsp: return psp_started_ && kermit_->running();
        default: return released_;
        }
    }
    std::uint32_t runnable_ones() const {  // a bit for each, for the loops that ask for all at every turn
        return (cmep_state_ == CmepState::Running ? 1u << kCmep : 0) | (released_ ? kArms : 0) |
               (venezia_->held() || !venezia_instruction_ ? 0 : 1u << kVenezia) |
               (vip_->held() || !vip_instruction_ ? 0 : 1u << kVip) |
               (psp_started_ && kermit_->running() ? 1u << kPsp : 0);
    }
    bool stays_asleep(unsigned processor) const;  // one that is asleep: nothing can have woken it
    // Those that something has woken are awake from `at` on, before their first turn: the turns of
    // the others depend on who is. Not those in `but`, a bit for each. It looks only if `look_` says so.
    void wake(Picoseconds at, std::uint32_t but);
    bool awake(unsigned processor) const { return runnable(processor) && !asleep(processor); }
    bool asleep(unsigned processor) const { return asleep_ones_ >> processor & 1; }
    void set_asleep(unsigned processor, bool is) {
        asleep_ones_ = (asleep_ones_ & ~(1u << processor)) | std::uint32_t{is} << processor;
        look_ = look_ || is;
    }
    // The time of the processor that is running, as it has it; between slices, the clock.
    Picoseconds now();
    void wake_ends_slice();
    void on_cmep_reset(bool held);
    void on_arm_post();
    std::uint64_t instructions(unsigned processor);
    std::uint64_t spent(unsigned processor);
    std::uint64_t slice(unsigned processor) const;
    std::uint64_t close(unsigned processor) const;
    std::uint64_t turns_alone(unsigned processor) const;
    std::uint64_t until_event(unsigned processor) const;  // in its instructions, at least 1
    void map_timers();
    void map_lowio();
    void map_display();
    void set_pixel_clock(unsigned head);  // from now on it has one
    void map_gpu();
    void map_vip();
    void map_devkit();
    void map_usb();
    void cable_waits(bool waits);  // for the driver of the device controller
    void map_msif();
    void wire_resets();
    void map_psp();
    void on_psp_words();  // pervasive's words for the PSP's core
    void on_sev(unsigned sender);
    class TwoThreads;
    bool two_threads_now() const;  // there are to be two
    std::optional<End> run_two_threads(std::uint64_t max_instructions, std::uint64_t& done);
    void two_threads_sev(unsigned sender);
    void drop_everywhere(unsigned sender, const ArmMaintenance& what);
    bool syscon_until(Picoseconds time);  // false: the run is over
    void price_arm();                     // tells the cores what an instruction takes
    void deliver_event();
    bool stays_close() const;
    Picoseconds elapsed(unsigned processor, std::uint64_t count, std::uint64_t& cmep_remainder) const;
    RunResult run_slice(unsigned processor, std::uint64_t count, std::uint64_t most);
    void advance_clock();
    End run_loop(std::uint64_t max_instructions);
    void power_on_syscon();
    void run_syscon(Picoseconds until);  // in the machine's time
    class MotionLink;
    void run_motion(Picoseconds until);       // the same, the syscon first
    void catch_up_motion(Picoseconds until);  // in the syscon's
    void finish_frame();
    void on_syscon_request(bool level);

    struct Verdict {
        bool released = false, held = false;
    };
    std::optional<Verdict> verdict_;  // from when the ARM first resets the Cmep

    std::unique_ptr<ErnieBoard> ernie_;
    Picoseconds ernie_start_ = 0;   // its time when the machine's was 0
    bool ernie_ready_ = false;      // the SoC has been let go
    bool frame_open_ = false;       // asked for, and not over
    std::uint64_t ernie_told_ = 0;  // its instructions at the end of the last frame
    std::unique_ptr<MotionBoard> motion_;
    std::shared_ptr<SpiMaster> motion_spi_, panel_spi_;
    bool timed_devices_ = false;

    MachineOptions options_;
    std::shared_ptr<Scu> scu_;
    std::shared_ptr<Pl310> pl310_;
    std::array<std::shared_ptr<CoreWatch>, 4> core_watch_;
    std::unique_ptr<BusErrors> bus_errors_;
    std::vector<Dmac*> dmacs_;
    std::unique_ptr<ArmCacheCheck> arm_cache_check_;
    std::unique_ptr<ArmCaches> arm_caches_;  // the cores go before it
    std::unique_ptr<BlockObserver> past_the_caches_;
    std::shared_ptr<ArmWaits> arm_waits_;  // and before it
    std::unique_ptr<Gic> gic_;
    std::shared_ptr<PrivateTimers> private_timers_;
    std::shared_ptr<Ram> dram2_, compat_ram_, video_ram_;  // the first is null where there is no second bank
    // The memory that everybody shares, as a list of what a processor's class calls memory.
    template <class Memory>
    std::vector<Memory> drams() const {
        std::vector<Memory> out{{armmap::dram, cmep.dram()}, {armmap::video_ram, video_ram_}};
        if (dram2_)
            out.push_back({armmap::dram2, dram2_});
        return out;
    }
    Random random_;  // DMA controller 5's
    std::array<std::shared_ptr<I2c>, 2> i2c_;
    std::shared_ptr<OledPanel> oled_;
    std::shared_ptr<AudioCodec> codec_;
    std::shared_ptr<AudioPath> sound_;
    std::function<void()> catch_up_sound_;  // all that has been heard until now is made
    std::unique_ptr<HdmiTransmitter> hdmi_;
    std::shared_ptr<Sdif> wifi_slot_;
    std::unique_ptr<RadioCard> radio_;
    WifiChip* wifi_ = nullptr;  // the same, if it is the one that is made up
    void plug_radio(std::unique_ptr<RadioCard> chip);
    void no_radio_yet() const;  // std::logic_error if there is one, or cannot be one
    Controls::Keys keys_{};
    std::shared_ptr<Msif> msif_;
    void slot_is_free() const;  // std::logic_error if it is not
    void let_sd_card_in();
    void put_driver_in();
    bool sd_card_ = false;                 // what is in the slot is one
    std::vector<std::size_t> card_check_;  // where in DRAM the driver was changed for it
    bool sd_card_said_ = false;
    std::unique_ptr<MemoryStick> stick_;
    std::unique_ptr<SlotAdapter> sd_adapter_;
    bool sd_driver_ = false, sd_driver_said_ = false;
    void let_network_in();
    bool network_drivers_ = false;
    std::shared_ptr<Venezia> venezia_;
    std::shared_ptr<Vip> vip_;
    Picoseconds vip_instruction_ = 0;  // 0: it has no clock
    Picoseconds vip_instruction_at_most() const;
    Picoseconds venezia_instruction_ = 0, venezia_since_ = 0;  // the same; since when
    std::uint64_t venezia_count_ = 0;                          // how many of them had passed by then
    std::uint64_t venezia_count(Picoseconds at) const {
        return venezia_count_ +
               (venezia_instruction_ && at > venezia_since_ ? (at - venezia_since_) / venezia_instruction_ : 0);
    }
    // Instructions that an ARM core still has to run after an event before it counts as having looked
    // what the event was about. Until all have, they stay close to each other.
    std::array<std::uint64_t, 4> unlooked_{};
    Picoseconds arm_clock_, arm_instruction_;  // these change with the clock the guest selects
    std::unique_ptr<Kermit> kermit_;
    bool psp_started_ = false;  // its core has been let go at least once
    std::array<std::shared_ptr<IftuHead>, 2> iftu_;
    void keep(unsigned head, Lines lines);
    bool shown_by(unsigned head, Picture& out);
    std::array<Picture, 2> sent_;  // the last of each head, if it is kept
    std::shared_ptr<Sgx> gpu_;
    std::array<std::shared_ptr<Dsi>, 2> dsi_;
    std::array<std::shared_ptr<DebugSdio>, 2> debug_sdio_;
    std::unique_ptr<Cp> cp_;
    std::array<std::unique_ptr<ArmCore>, 4> cores_;

    Picoseconds time_[kProcessors] = {};  // each processor's own time
    std::uint32_t asleep_ones_ = 0;       // a bit for each
    std::uint32_t woken_ = 0;             // a bit for each that `wake` found and that has had no turn since
    std::uint64_t cmep_remainder_ = 0;    // of the Cmep's time: see elapsed
    unsigned running_ = kNobody;          // whose slice it is
    std::uint64_t slice_start_ = 0;       // that processor's `spent` when the slice began

    // Something has happened since `wake` found that all who sleep stay asleep: an ARM core has reached the
    // bus or sent an event, another processor has had a turn, something was due on the clock, the syscon
    // has run, or somebody has fallen asleep. Nothing else wakes a processor.
    bool look_ = true;

    // Held: in reset, or its boot ROM has given up. Waiting: let go, and its boot ROM
    // polls the mailbox for an image's address. In neither does it run an instruction.
    enum class CmepState { Running, Held, Waiting } cmep_state_ = CmepState::Running;
    bool released_ = false;
    Picoseconds released_at_ = 0;
    std::uint32_t reset_word_ = 0;               // what the reset register last held
    ResetWrite reset_write_ = ResetWrite::None;  // written since it was last acted on
    bool sev_ = false;                           // the slice that is ending ended with a sev
    std::optional<unsigned> until_;
    bool reached_ = false;
    bool ended_ = false;
    bool pause_ = false;  // see pause
    bool powered_off_ = false;
    std::vector<Progress> progress_;
    Work work_;
    Picoseconds next_second_ = 1'000'000'000'000;

    Bus usb_memory_;  // what the USB hosts reach
    std::array<std::shared_ptr<UsbHostPorts>, 3> usb_ports_;
    std::shared_ptr<Udc> udc_;
    std::unique_ptr<UsbDriver> usb_driver_;
    bool usb_cable_ = false;
    NetLink* network_ = nullptr;
    NetAdapter::Mac mac_{};
    bool through_hub_ = false;
    NetAdapter::Kind adapter_kind_ = NetAdapter::Kind::Smsc;
    // These let go of what is above, and of the clock, so they are last.
    std::unique_ptr<UsbHost> usb_host_;
    struct Adapter {
        Adapter(VitaMachine& machine, UsbHostPorts& in, NetLink& to);
        ~Adapter();
        Adapter(const Adapter&) = delete;
        Adapter& operator=(const Adapter&) = delete;
        Adapter(Adapter&&) = delete;
        Adapter& operator=(Adapter&&) = delete;
        UsbHostPorts& port;
        NetLink& network;
        std::unique_ptr<NetAdapter> chip;
        std::unique_ptr<UsbHub> hub;  // between the two, or nullptr
    };
    std::unique_ptr<Adapter> adapter_;  // while it is in
    struct Plugged {
        explicit Plugged(UsbHostPorts& in) : port(in) {}
        ~Plugged() { port.plug(nullptr); }
        void add(std::unique_ptr<UsbLink> device, Diagnostics& diag, Scheduler& scheduler);
        Plugged(const Plugged&) = delete;
        Plugged& operator=(const Plugged&) = delete;
        Plugged(Plugged&&) = delete;
        Plugged& operator=(Plugged&&) = delete;
        UsbHostPorts& port;
        std::vector<std::unique_ptr<UsbLink>> devices;
        std::unique_ptr<UsbHub> hub;  // for more than one
    };
    std::array<std::unique_ptr<Plugged>, 3> plugged_;
    DualShock3* controller_ = nullptr;  // one of them

    bool want_two_ = false, one_thread_ = false;  // set_two_threads, keep_one_thread
    std::uint32_t apart_ones_ = 0;                // a bit for core 1 while it is on a thread of its own
    std::unique_ptr<TwoThreads> two_;             // before everything that it uses
};

}  // namespace vitaemu
