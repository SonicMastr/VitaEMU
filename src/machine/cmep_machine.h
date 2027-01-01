// The security processor's machine: the MeP core, its memory and its devices.
// docs/hardware/cmep-io.md has the memory map.
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "core/bus.h"
#include "core/diagnostics.h"
#include "cpu/mep/mep.h"
#include "cpu/mep/mep_clock.h"
#include "crypto/crypto.h"
#include "hw/board/scene.h"
#include "hw/cmep/bigmac.h"
#include "hw/cmep/bignum.h"
#include "hw/cmep/cmep_io.h"
#include "hw/cmep/keyring.h"
#include "hw/devkit/cp.h"
#include "hw/emmc/card.h"
#include "hw/soc/ddrc.h"
#include "hw/soc/dma_keyring.h"
#include "hw/soc/gpio.h"
#include "hw/soc/pervasive.h"
#include "hw/soc/sdif.h"
#include "hw/soc/spi.h"
#include "hw/soc/uart.h"
#include "hw/syscon/syscon_model.h"

namespace vitaemu {

namespace cmepmap {
inline constexpr Addr sram = 0x00040000, sram_cached = 0x00800000, sram_size = 0x20000;
inline constexpr Addr cache_tags = 0x00310000, cache_tags_size = 0x10000;
inline constexpr Addr secure_ram0 = 0x1F000000, secure_ram0_size = 0x8000;
inline constexpr Addr secure_ram1 = 0x1F840000, secure_ram1_size = 0x20000;
inline constexpr Addr dram = 0x40000000;
inline constexpr Addr mailbox = 0xE0000000, boot_status = 0xE0010000, status_block = 0xE0020000;
inline constexpr Addr keyring = 0xE0030000, bigmac = 0xE0050000, keyring_readout = 0xE0060000;
inline constexpr Addr emmc_engine = 0xE0070000, gpio1 = 0xE0100000, sdif0 = 0xE0B00000;
inline constexpr Addr uart0 = 0xE2030000, gpio0 = 0xE20A0000, pervasive = 0xE3100000;
inline constexpr unsigned uart_ports = 7;

inline constexpr Addr spi0 = 0xE0A00000;
inline constexpr Addr ddrc = 0xE6000000;
inline constexpr Addr bignum = 0xE0040000;
inline constexpr Addr dmac5 = 0xE0410000;          // on the ARM's bus only
inline constexpr Addr dmac5_keyring = 0xE04E0000;  // 32 slots of 0x20 bytes, then two settings
}  // namespace cmepmap

// What keeps its power while the console sleeps. Empty pointers: nothing did.
struct KeptMemory {
    std::shared_ptr<Ram> dram, dram2, video_ram;
};

struct MachineOptions {
    std::uint64_t seed = 0;                   // of the hardware random number generator
    std::size_t dram_bytes = 0x40000000;      // 1 GiB, a development kit's; what Ddrc's part reports
    std::uint32_t pervasive_revision = 0x42;  // a profile value (docs/STANDINS.md)
    // For VitaMachine, which runs the ARM beside the Cmep (docs/STANDINS.md):
    // The time one ARM instruction takes, in picoseconds, until the guest selects a clock:
    // then it is one cycle of that.
    std::uint64_t arm_ps_per_instruction = 1000;
    // Instructions an ARM core runs before the machine looks again, when nothing else is
    // awake. The rules for when something is: VitaMachine::run.
    std::uint64_t arm_slice = 256;
    std::uint64_t arm_together = 64;      // the same with another core awake
    // Core 1 can be let run on a thread of its own (VitaMachine::set_two_threads); it has translations of its own then
    // from the start. Not with ArmCaches, CoreWatch or arm_fresh.
    bool two_threads = false;
    std::uint64_t two_threads_apart = 8'000'000;           // how far the two may be from each other, in picoseconds
    std::uint64_t two_threads_after = 10'000'000'000'000;  // not before so long after the ARM's start
    std::uint64_t cmep_slice = 1000;      // the same for the Cmep, always
    std::size_t dram2_bytes = 0x1000000;  // the second bank, at 0x80000000 for the ARM: 16 MiB
    // A console from a shop (docs/hardware/ddrc.md): its chip says that it has two channels of the same memory part,
    // and that there is no second controller, whose bank is the kit's.
    void have_retail_memory() {
        dram_bytes = 0x20000000;
        dram2_bytes = 0;
        pervasive_revision = 0x80000042;
    }
    // And one that is a handheld: nobody is at the debug links of the kit's communication processor.
    bool kit_debug_links = true;
    void have_retail_handheld() {
        have_retail_memory();
        kit_debug_links = false;
    }
    // From the SoC's reset to its first instruction here: what its boot ROM and first loader take.
    std::uint64_t boot_rom_ps = 100'000'000'000;
    bool arm_fresh = false;                     // ArmCore::set_fresh, on every core: slow, for checking
    std::shared_ptr<const Scene> scene;         // what the cameras see; without it, a test card
    CpClock cp_clock;                           // the communication processor's, as the machine begins
    std::uint32_t cp_firmware = Cp::kFirmware;  // the version of its program
    // Where the machine reports; one of its own without this. Machines that follow each other
    // (VitaMachine::stay_off) share one, which begins anew with each.
    std::shared_ptr<Diagnostics> diagnostics;
    // The memory of the machine before this one (VitaMachine::kept_memory), of the same sizes.
    KeptMemory kept;
};

struct MachineEvent {
    std::string kind, text;
    std::uint64_t instruction = 0;  // how many the processor that caused it had run
    // The clock when it happened, in picoseconds, as that processor had it. 0 in a
    // CmepMachine on its own, which keeps no clock.
    std::uint64_t time = 0;
    std::string source = "cmep";  // the processor that was running: "cmep", "arm0"...
};

// The number that the text of an event is, of those that tell one: "progress", "arm reset".
std::uint32_t number_of(const MachineEvent& event);

class CmepMachine {
public:
    explicit CmepMachine(const MachineOptions& options = {});
    CmepMachine(const CmepMachine&) = delete;
    CmepMachine& operator=(const CmepMachine&) = delete;
    CmepMachine(CmepMachine&&) = delete;
    CmepMachine& operator=(CmepMachine&&) = delete;
    ~CmepMachine() = default;

    Bus bus;
    const std::shared_ptr<Diagnostics> diagnostics;
    Diagnostics& diag;
    MepCpu cpu;
    Keyring keyring;
    const std::shared_ptr<DmaKeyring> dma_keyring = std::make_shared<DmaKeyring>();  // of DMA controller 5

    Uart& uart(unsigned port) { return *uarts_.at(port); }
    Gpio& gpio(unsigned port) { return *gpios_.at(port); }
    Pervasive& pervasive() { return *pervasive_; }
    Bigmac& bigmac() { return *bigmac_; }
    // The same objects, for a second address space to map (VitaMachine's ARM bus).
    std::shared_ptr<Uart> uart_ptr(unsigned port) const { return uarts_.at(port); }
    std::shared_ptr<Gpio> gpio_ptr(unsigned port) const { return gpios_.at(port); }
    std::shared_ptr<Spi> spi_ptr() const { return spi_; }
    std::shared_ptr<Pervasive> pervasive_ptr() const { return pervasive_; }
    std::shared_ptr<Ddrc> ddrc_ptr() const { return ddrc_; }
    std::shared_ptr<Sdif> sdif_ptr() const { return sdif_; }
    std::shared_ptr<Ram> secure_ram0() const { return secure_ram0_; }  // the scratch buffer
    std::shared_ptr<Ram> secure_ram1() const { return secure_ram1_; }  // Venezia's, once the ARM runs
    std::shared_ptr<Ram> dram() const { return dram_; }
    Mailbox& mailbox() { return *mailbox_; }
    const Mailbox& mailbox() const { return *mailbox_; }
    BootStatus& boot_status() { return *boot_status_; }
    StatusBlock& status_block() { return *status_block_; }
    EmmcEngine& emmc_engine() { return *emmc_engine_; }
    Sdif& sdif() { return *sdif_; }

    // Puts an eMMC card over this storage behind SDIF 0. The storage must outlive the
    // machine. Without one the controller reports an empty socket.
    void attach_emmc(BlockDevice& storage);
    EmmcCard* emmc_card() { return card_.get(); }

    Spi& spi() { return *spi_; }
    Ddrc& ddrc() { return *ddrc_; }
    Bignum& bignum() { return *bignum_; }
    // Puts a syscon behind SPI 0 (request on GPIO 0 pin 3, "answer ready" on pin 4).
    // Without one a transfer finds nobody there, which stops the run.
    void attach_syscon(SysconInputs inputs);
    SysconModel* syscon() { return syscon_.get(); }
    // Another syscon in place of the model (VitaMachine::attach_ernie): told of every
    // change of the request line, it works SPI 0 and pin 4 itself.
    std::function<void(bool level)> on_syscon_request;
    std::function<void(unsigned pin, bool level)> on_board_pin;  // GPIO 0's other outputs
    // Rail voltages the program asked the syscon for, in order: rail, code.
    const std::vector<std::pair<unsigned, unsigned>>& voltages() const { return voltages_; }

    // "uart", "progress", "arm reset": in the order they happened.
    const std::vector<MachineEvent>& events() const { return events_; }
    std::function<void(const MachineEvent&)> on_event;  // called as each one happens
    // For a machine this one is part of (VitaMachine): called with each event before it
    // is listed, to say which processor caused it and when. Not for anyone else.
    std::function<void(MachineEvent&)> annotate;

    enum class End {
        Budget,   // ran the instructions it was given
        Idle,     // asleep, and nothing in the machine can wake it
        Waiting,  // asleep with an interrupt channel enabled: a device can wake it
        Stopped,  // diagnostics stopped the run: diag.report() says why
    };
    End run(std::uint64_t max_instructions);
    // Before it runs: the core waits for its results and for what is not its own memory, and is interpreted.
    void take_time();

    // Power-on: every device and the processor reset, the keyring empty, no events.
    // Memory keeps what it has.
    void power_on();
    // The ARM side resets the Cmep: the processor and the Cmep's own blocks start again
    // (keyring flags, Bigmac, the big-number unit, the status block, the boot status and
    // the Cmep's mailbox word). Memory, keyring contents, the ARM's mailbox word and
    // every other part of the system keep their state.
    void cmep_reset();
    // Lists an event, as this machine does for its own. For VitaMachine.
    void event(const std::string& kind, const std::string& text);

private:
    void set_clock(std::uint64_t hz);

    Random random_;
    std::vector<MachineEvent> events_;
    std::shared_ptr<Ram> secure_ram0_, secure_ram1_, dram_;
    std::shared_ptr<Mailbox> mailbox_;
    std::shared_ptr<BootStatus> boot_status_;
    std::shared_ptr<StatusBlock> status_block_;
    std::shared_ptr<EmmcEngine> emmc_engine_;
    std::shared_ptr<Sdif> sdif_;
    std::unique_ptr<MepClock> clock_;
    std::unique_ptr<EmmcCard> card_;
    std::shared_ptr<Spi> spi_;
    std::shared_ptr<Ddrc> ddrc_;
    std::shared_ptr<Bignum> bignum_;
    std::optional<SysconInputs> syscon_inputs_;
    std::unique_ptr<SysconModel> syscon_;
    std::vector<std::pair<unsigned, unsigned>> voltages_;
    void build_syscon();
    std::shared_ptr<Bigmac> bigmac_;
    std::shared_ptr<Pervasive> pervasive_;
    std::array<std::shared_ptr<Gpio>, 2> gpios_;
    std::array<std::shared_ptr<Uart>, cmepmap::uart_ports> uarts_;
};

}  // namespace vitaemu
