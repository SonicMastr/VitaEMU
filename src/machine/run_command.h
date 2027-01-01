// What `vitaemu run` does once its inputs are open: stage 0, then the machine (the
// Cmep and, once second_loader releases them, the ARM cores) until it stops, with a report
// a person can read.
#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "console/console.h"
#include "core/diagnostics.h"
#include "firmware/keys_page.h"
#include "host/usb/usb_driver.h"
#include "hw/board/card_auth.h"
#include "hw/board/microphone.h"
#include "hw/display/iftu.h"
#include "hw/display/picture.h"
#include "hw/syscon/ernie_board.h"
#include "hw/usb/net_adapter.h"
#include "hw/usb/net_link.h"
#include "hw/usb/usb_link.h"
#include "machine/debugger.h"
#include "machine/input_script.h"
#include "machine/sleeping_console.h"
#include "machine/stage0.h"
#include "storage/block_device.h"

namespace vitaemu {

struct RunRequest {  // NOLINT(bugprone-exception-escape): MSVC's std::map allocates when moved
    std::uint64_t max_instructions = 2'000'000'000;
    std::optional<Picoseconds> time_limit;  // on the machine's clock
    std::vector<Channel> trace;             // channels to print as they happen
    bool swap_smi_modulus = true;           // STANDINS 6
    MachineOptions machine;
    // End the run when this progress code is shown; the exit status then says only
    // whether it was.
    std::optional<unsigned> until;
    // With `machine.two_threads`: core 1 is on a thread of its own from here on, by the machine's clock; none: not
    // until the user says so. And whether the user wants it the other way round, looked at as each picture begins.
    std::optional<Picoseconds> two_threads_from;
    std::function<bool()> two_threads_turned;
    // In place of MachineOptions::arm_slice; at least 1.
    std::optional<std::uint64_t> arm_slice;
    // MachineOptions::arm_fresh: a check, and slow.
    bool arm_fresh = false;
    // The syscon's own firmware (ernie_config_for). Without it, the model answers.
    std::optional<ErnieConfig> syscon;
    // The motion sensor chip's flash (Console::motion_flash); empty: the console has no such
    // chip. It needs `syscon`. The second takes the flash when the run is over and the chip has
    // changed it.
    Bytes motion_flash;
    std::function<void(ByteSpan flash)> keep_motion;
    // The communication processor has another program when the run is over, of this version.
    std::function<void(std::uint32_t version)> keep_cp;
    // The key files' keys, for the PSP side's crypto engine. Without them a command of it
    // that needs a key stops the run with the key's name.
    std::optional<KeyStore> psp_keys;
    std::function<void(const std::string& line)> out;  // every line of the report
    // What the syscon holds when the run is over, to be kept with the storage's writes.
    std::function<void(const ErnieBoard::Memory&)> keep_syscon;
    // A console that an earlier run left asleep, over the same storage: its button is pressed in
    // place of a start. It is taken out. One that does not wake is dropped, and the console starts.
    std::shared_ptr<SleepingConsole> sleeping;
    // Takes the console if it sleeps when the run is over. With it, `quit` puts it to sleep first,
    // as its user would, and then the run ends. Both need `syscon`.
    std::function<void(SleepingConsole)> keep_sleeping;
    // The communication processor's clock as the console is switched on is `machine.cp_clock`.
    // The panel. A new picture begins: is it wanted; here it is; and does the user want
    // the run to end.
    std::function<bool()> picture_wanted;
    std::function<void(const Picture&)> show;
    // If it is there, it gets what can be drawn without the machine in place of `show`, and may do so
    // on another thread while the run goes on.
    using Draw = std::function<void(Picture&)>;
    std::function<void(Draw)> show_later;
    // With `hdmi` and `show_later`: is the monitor's picture wanted in place of the panel's? A dark
    // monitor's is black.
    std::function<bool()> monitor_wanted;
    std::function<bool()> quit;
    // The machine's clock, told with each picture and each second, and 60 times a second while the console is off: it
    // may wait, to hold the machine to the PC's clock (machine/pace.h). What the run does stays the same.
    std::function<void(Picoseconds time)> pace;
    // What the user does, in time and by hand, looked at as each picture begins. Both need
    // `syscon`; the second is asked once the steps are over.
    std::vector<InputStep> input;
    std::function<Controls()> controls;
    // What the PC at the other end of the USB cable does with the console, which `Controls::usb_cable`
    // plugs in; it speaks through `out`. A new one for each start of the console. Without
    // it, std::invalid_argument for an `input` that plugs the cable in.
    // The PC's clock agrees with `machine.cp_clock`: the number is its time as this scheduler begins, in seconds since
    // 1970.
    std::function<std::unique_ptr<UsbDriver>(Scheduler&, UsbLog, std::int64_t)> usb;
    // Devices that stay in the console's USB ports, by the port, 0 to 2: new ones for each start, which speak through
    // `out`. Several at one port, `controller` among them, share it through a USB 1.1 hub. One at port 2 leaves no room
    // for `usb` and `network`. They need `syscon`.
    std::multimap<unsigned, std::function<std::unique_ptr<UsbLink>(Scheduler&, UsbLog)>> usb_devices;
    // The network that the adapter in the connector leads to; one for the whole run. It speaks
    // through the first, tells the second of each frame, and ends the run through the third with
    // why. None: there is no adapter. It needs
    // `syscon`. One connector: the adapter is in from the start, but not when there is `usb` too.
    // An `input` says for itself what is in, from its first step on (machine/plugs.h).
    using Say = std::function<void(const std::string& line)>;
    std::function<std::unique_ptr<NetLink>(Say log, Say trace, Say stop)> network;
    // That network reaches beyond this PC. std::invalid_argument for a console with an imported
    // identity, which the real one has too, unless the user has said that it may.
    bool internet = false;
    bool imported_online = false;
    NetAdapter::Kind network_adapter = NetAdapter::Kind::Smsc;  // the chip in that adapter
    bool usb_hub = false;         // the adapter is behind a USB 1.1 hub: full speed, over the OHCI controller
    bool retail_network = false;  // a shop console's own drivers for the adapter are made to stay
    // The cable of the kit's communication processor to a PC; none: nothing is plugged in. With
    // it the kit is told to keep its files and programs on that way (console.h, kKitPortSwitch).
    std::shared_ptr<CpNetwork> kit;
    std::shared_ptr<Debugger> debugger;  // none: nobody looks
    // Where the last picture goes when the run is over, as a PNG file.
    std::optional<std::filesystem::path> picture_file;
    // A DualShock 3 in the USB socket of a PS TV has the buttons and sticks (VitaMachine::attach_controller).
    bool controller = false;
    bool wifi = false;          // VitaMachine::attach_wifi
    Bytes wifi_rom;             // with wifi: the chip itself and not one that is made up (VitaMachine::attach_radio)
    std::string wifi_password;  // of its access point; empty: an open one
    bool keyboard = false;      // with wifi: VitaMachine::attach_keyboard
    // A monitor on HDMI, in from the start. Without it there is no transmitter either, and the firmware
    // finds none. It needs `syscon`. And where the last picture on it goes, if anywhere.
    bool hdmi = false;
    bool pretend_hdcp = false;  // with hdmi: HdmiTransmitter::pretends_hdcp
    std::optional<std::filesystem::path> hdmi_file;
    // What an ordinary Memory Stick holds, in the memory card slot from the start; none: the slot
    // is empty. It needs `syscon`. An `input` may take it out and put it in.
    std::shared_ptr<BlockDevice> memory_stick;
    // Makes a Vita memory card of `memory_stick`, which holds what is on it.
    std::optional<CardAuth> memory_card;
    // `memory_stick` is what an ordinary SD card holds, and the firmware is made to take it there.
    bool sd_card = false;
    // `memory_stick` is what an SD card on a passive adapter holds; this is the adapter's wiring
    // (slot_adapter.h).
    std::optional<std::string> sd_adapter;
    // And the firmware gets a driver for it.
    bool sd_driver = false;
    // A model answers in the place of the GPU's own control program.
    bool gpu_model = false;
    // The same for the program of the audio mixers.
    bool mixer_model = false;
    // The ARM cores wait for their caches and their memory (VitaMachine::time_arm_caches).
    bool arm_caches = false;
    // And whoever forgets to clean or to drop them is told of (VitaMachine::check_arm_caches).
    bool cache_check = false;
    // What they wait for is learnt then, and goes into this file as the run ends; without that, it is taken from there.
    std::optional<std::filesystem::path> arm_waits;
    // They remember their last branches, and tell of floating-point exceptions (VitaMachine::watch_arm).
    bool arm_watch = false;
    // What nothing answers is told to the firmware (VitaMachine::report_bus_errors).
    bool bus_errors = false;
    // Transfers of the smaller devices take their time (VitaMachine::time_devices).
    bool device_times = false;
    // The media processors wait for memory and for their results (VitaMachine::time_media).
    bool media_times = false;
    // The PSP's core does (VitaMachine::time_psp).
    bool psp_times = false;
    // The PSP's graphics and vector unit are right to the bit (VitaMachine::exact_psp).
    bool psp_exact = false;
    // Which processors are interpreted an instruction at a time, instead of translated for the PC.
    // What a run does is the same (docs/translators.md).
    struct Interpreted {
        bool mep = false, syscon = false, mixers = false, motion = false, psp = false, gpu = false;
        bool operator==(const Interpreted&) const = default;
    } interpreted;
    // What the machine plays (SoundTrack), a little at a time: to a WAV file, and to whoever
    // listens.
    std::optional<std::filesystem::path> sound_file;
    std::function<void(const std::vector<std::int16_t>&)> play;
    // What the console's own microphone hears, from the first start on.
    std::shared_ptr<const Microphone> microphone;
    // Says what each second of the machine's clock cost, and at the end a hash of its memory.
    bool measure = false;
};

// The last progress code ARM core 0 is known to reach in this build on the real
// firmware (the others show the same ones, some earlier): without `until`, a run in
// which core 0 does not show it has failed. Each stage raises it.
inline constexpr unsigned kLastKnownProgress = 0xA9;

// Channel names as --trace takes them: mmio, uart, mailbox, emmc, syscon, event, arm,
// irq, cp, net, separated by commas. Throws std::invalid_argument naming an unknown one.
std::vector<Channel> parse_trace_channels(const std::string& list);
// Processors as --interpreter takes them: mep, or all, separated by commas. Throws
// std::invalid_argument naming an unknown one.
RunRequest::Interpreted parse_interpreted(const std::string& list);
// A progress code as --until takes it: one byte, in decimal or in hex with 0x in front.
// Throws std::invalid_argument for anything else.
unsigned parse_progress_code(const std::string& text);

// What the syscon model needs from a console: its stores and the handshake keys.
SysconInputs syscon_inputs_for(const Console& console, const MachineKeys& keys);

// The syscon chip of a console: the firmware it was installed with, decrypted in memory
// only, its settings in the journal, its scratchpad, and the power button pressed. Throws
// FormatError when the console has no syscon firmware, KeyError when the key does not fit.
ErnieConfig ernie_config_for(const Console& console, const KeysPage& page);

// Returns the process exit status.
// The machine runs (VitaMachine) until a diagnostic stop, max_instructions, every
// processor asleep, or `until`. Each event line of the report begins with the processor
// it came from ("cmep: ", "arm0: "); the last line says how the run ended. With `until`:
// 0 if that code was shown, else 1. Without: 0 if core 0 showed kLastKnownProgress and
// second_loader did not write its failure word, else 1; a stop after kLastKnownProgress
// is printed as information.
// Throws what stage 0 throws, and std::invalid_argument for an arm_slice of 0, before
// anything runs.
int run_second_loader(BlockDevice& storage, const Console& console, const MachineKeys& keys, const RunRequest& request);

}  // namespace vitaemu
