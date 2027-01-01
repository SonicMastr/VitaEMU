// vitaemu: runs the emulated console. So far: the security processor, from the first
// loader's hand-over into second_loader, and the ARM cores once second_loader lets them go.
#ifdef _MSC_VER
#include <windows.h>

#include <crtdbg.h>
#include <cstdlib>
#endif
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <format>
#include <map>
#include <memory>
#include <optional>
#include <ranges>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "boot/install.h"
#include "common/crash_report.h"
#include "common/held_file.h"
#include "common/io.h"
#include "common/numbers.h"
#include "common/processor.h"
#include "console/console.h"
#include "firmware/installer.h"
#include "firmware/keys.h"
#include "firmware/keys_page.h"
#include "host/debug/gdb_port.h"
#include "host/kit/kit_port.h"
#include "host/net/net_record.h"
#include "host/net/outside.h"
#include "host/net/router.h"
#include "host/usb/folder_host.h"
#include "host/usb/mtp_driver.h"
#include "host/usb/qcma_bridge.h"
#include "host/usb/usbip_device.h"
#include "host/usb/usbip_server.h"
#include "hw/board/slot_adapter.h"
#include "hw/radio/radio_chip.h"
#include "hw/usb/usb_hub.h"
#include "machine/pace.h"
#include "machine/plugs.h"
#include "machine/run_command.h"
#include "storage/folder_card.h"

#include "speaker.h"
#include "window.h"

namespace vitaemu {
namespace {

void usage(std::FILE* to) {
    std::fprintf(
        to,
        "usage:\n"
        "  vitaemu run --console <dir> (--image <file> | --pup <PUP> --overlay <file>)\n"
        "              [--keys <dir>] [--trace <channels>] [--max-instructions <n>]\n"
        "              [--until <code>] [--arm-slice <n>] [--arm-fresh]\n"
        "              [--two-threads <second>|key]\n"
        "              [--syscon firmware|model] [--window] [--picture <file>] [--sound <file>]\n"
        "              [--microphone <file>]\n"
        "              [--seconds <n>] [--input <file>] [--usb usbip[:<port>]|qcma|<folder>]\n"
        "              [--usb-device <0|1|2>:<bus id>[@<port>][,...]]\n"
        "              [--network test|internet|<recording> [--wifi [--wifi-password <text>] [--bluetooth-keyboard]]\n"
        "               [--network-lan] [--network-imported] [--network-record <file>]\n"
        "               [--network-adapter smsc|realtek] [--usb-hub] [--retail-network] | --wifi --wifi-rom <file>]\n"
        "              [--hdmi [<file>]] [--pretend-hdcp]\n"
        "              [--sd-card <file or folder> | --memory-stick <file> [--memory-card <file>] |\n"
        "               --sd-adapter <file> [--sd-driver] [--sd-wiring <wires>]]\n"
        "              [--scene room] [--keep-writes] [--resume <file>]\n"
        "              [--cp-time <seconds>] [--kit-port <n>] [--gdb <port>] [--battery <percent>]\n"
        "              [--gpu-model] [--mixer-model] [--arm-caches] [--cache-check] [--arm-waits <file>] [--arm-watch] "
        "[--bus-errors] [--device-times] "
        "[--media-times] [--psp-times] [--psp-exact] [--accurate]\n"
        "              [--retail-memory | --retail-handheld | --retail-tv] [--interpreter <processors>] [--measure]\n"
        "\n"
        "run    starts the security processor where its boot ROM would hand over to\n"
        "       second_loader, goes on into the four ARM cores when second_loader releases them, and\n"
        "       runs until a processor reaches hardware the emulator does not have yet, every\n"
        "       processor sleeps, or the instruction limit. Progress codes and serial text are\n"
        "       printed with the processor they came from (cmep, arm0 to arm3). Exit status 0\n"
        "       means ARM core 0 showed progress code 0x%02x, the last one this build is known to\n"
        "       reach, and second_loader did not report failure.\n"
        "--until <code> ends the run when any processor shows that progress code (0x82, or\n"
        "       130); exit status 0 then means it was shown, whatever else happened.\n"
        "--arm-slice <n> is how many instructions an ARM core runs at a time while no other\n"
        "       processor is awake (default 256). Beside the Cmep a lone core always runs 256,\n"
        "       and cores that are awake together 64 each in turn, or 8 just after an event.\n"
        "--two-threads gives core 1, which a game's main thread is on, a thread of the PC's of its own from\n"
        "       that second on, but not in the first ten after a start. No run is like another one any more,\n"
        "       so take no figures from it. With --window, Y goes over to two threads and back, and `key`\n"
        "       leaves it all to that. While GDB is there (--gdb) there is one thread. Not in a build of MSVC's,\n"
        "       and not with --arm-caches, --cache-check, --arm-watch, --arm-fresh or --accurate.\n"
        "--arm-fresh makes the cores forget translated code and addresses before every turn.\n"
        "       A check, and slow: a run that goes differently with it depends on something\n"
        "       the guest did not invalidate.\n"
        "--syscon says who answers as the power and settings chip: firmware (the default) runs\n"
        "       the chip's own firmware, which `vitaemu-fw install` puts into the console's\n"
        "       directory; model is a quicker stand-in, and works for older consoles.\n"
        "--seconds ends the run after so many seconds on the machine's own clock.\n"
        "--window shows the panel's picture as it changes. Closing the window ends the run, and\n"
        "       without --max-instructions nothing else limits it. Its title has the pictures of the last\n"
        "       second, and the console's speed: at 100%% its clock goes as fast as the PC's.\n"
        "       Keys: arrows; X, C, V, Z for cross, circle, triangle, square; Q and E for L and R;\n"
        "       for a PS TV 1, 2, 3, 4 for L2, L3, R3, R2;\n"
        "       Enter start, Backspace select, H the PS button, P power, + and - volume; WASD and\n"
        "       IJKL the sticks; U puts the USB cable in and out, N the network's adapter, O headphones.\n"
        "       With --hdmi, M goes over to the monitor's picture and back.\n"
        "       The mouse is a finger on the front, or with Shift on the back; Ctrl makes a second one, opposite,\n"
        "       to zoom. A game controller works too. F11, or Alt and Enter, fills the screen.\n"
        "--input presses buttons and touches the screen as a file says, one action a line:\n"
        "       <milliseconds> press|release|push <button>, touch|tap <x> <y>, lift, all three with\n"
        "       back or finger <n> behind for another finger, or\n"
        "       stick left|right <x> <y>, cable in|out, network in|out, hdmi in|out, charger in|out, memory stick "
        "in|out,\n"
        "       headphones in|out, headset in|out (it has a microphone),\n"
        "       battery <percent>, tilt <pitch> <roll>, turn <yaw>, both in degrees and slowly with\n"
        "       in <milliseconds> behind, shake or still. The keys work when it is over.\n"
        "--usb says what is at the other end of the USB cable. usbip is this PC itself: a USB/IP\n"
        "       client on it (usbip attach -r 127.0.0.1 -b 1-1) makes the console one of its USB\n"
        "       devices, for any program. Its port is 3240, or the one given. The other two are for\n"
        "       Content Manager: qcma is a QCMA that runs on this PC; a folder is offered as it is,\n"
        "       with Videos, Music and Photos in it. The cable is out until U or the input puts it in.\n"
        "--usb-device puts a USB device of this PC into a port of the console, 0, 1 or 2: the one that a\n"
        "       USB/IP server on this PC (usbipd, usbipd-win) gives under that bus id. Its port is 3240, or\n"
        "       the one given. The console uses it as it would a real one, and can write to it. Several,\n"
        "       with commas between, may share a port through a hub, which has no high speed. Port 2 is the\n"
        "       connector, so not with --usb or --network. Port 0 is the socket of a PS TV, whose emulated\n"
        "       controller then goes, unless 0:controller is among them.\n"
        "--network gives the console a USB network adapter, and a network behind it. Without it there\n"
        "       is none. test is a small network inside the emulator and reaches nothing outside.\n"
        "       internet goes on from there through this PC to the internet, but not to this PC, to\n"
        "       PlayStation Network, or, without --network-lan, to other machines of the home network.\n"
        "       Such a run is not repeatable. A recording plays an earlier run's network again, and\n"
        "       the run stops if the console sends anything else than it did then. The\n"
        "       adapter is in from the start; N or the input takes it out and puts it in again. It and\n"
        "       the USB cable share one connector: with --usb too, it begins out.\n"
        "       A console with an imported identity gets internet only with --network-imported as well:\n"
        "       the real console has the same ConsoleID.\n"
        "--network-record keeps all that passes over the network in a new file, to give to --network\n"
        "       later. It holds what the console sent and got: pages, names, passwords typed.\n"
        "--network-adapter is the chip in the adapter, of the two the console has drivers for:\n"
        "       smsc, a LAN9500 (the default), or realtek, an RTL8152 (that of a PS TV, whose drivers\n"
        "       take no other). A recording needs the one it was made with.\n"
        "--usb-hub puts a USB 1.1 hub between the console and the network adapter, which then runs\n"
        "       at full speed, 12 Mbit/s, over the console's other host controller. Not with realtek,\n"
        "       which the console's own drivers cannot use at that speed.\n"
        "--wifi puts the console's Wi-Fi chip in, made up, and the network behind an access point,\n"
        "       VitaEMU, in place of the adapter. Without --network there is the chip alone.\n"
        "--wifi-rom puts the chip itself in instead, which runs the firmware's program for it. It needs a copy\n"
        "       of the chip's own ROM, 288 KB, which no update has, and is unfinished: the program does not get\n"
        "       far, and there is no air around it, so --network and --bluetooth-keyboard do not go with it.\n"
        "--wifi-password gives that access point a password (WPA2), of 8 to 63 characters: made up for this,\n"
        "       not one of yours, for other programs of the PC see it. Without it the access point is open.\n"
        "--bluetooth-keyboard puts a keyboard in reach of that chip. Pair it once in Settings, Devices, Bluetooth\n"
        "       Devices; the number shown there need not be typed. In the window Ctrl and K (Cmd and K on a Mac)\n"
        "       gives it the PC's keys, and back; --input has \"type\" and \"key\" for it.\n"
        "--retail-network has a shop console's own drivers for the adapter stay, which leave there\n"
        "       otherwise. They are changed in the machine's memory; the storage stays as it is.\n"
        "--sound writes what the machine plays to a WAV file, on the machine's own clock.\n"
        "--microphone is what the console's own microphone and a headset's hear: a WAV file of 16 bits, from the\n"
        "       start of the run on the machine's clock, and silence after it. Without it the\n"
        "       console hears silence. The PC's microphone is never used.\n"
        "--gdb lets GDB debug the programs on the console, at that port of 127.0.0.1: target remote\n"
        "       :<port>. It sees the program's threads, stops where and when it likes, and is there when\n"
        "       the program crashes; monitor help says what else there is. Nothing in the console's\n"
        "       memory is changed, and no time passes while it is held. docs/debugging.md has more.\n"
        "--picture writes what the panel shows at the end of the run to a PNG file.\n"
        "--hdmi connects a monitor to the kit's HDMI socket: with --window, M shows its picture in\n"
        "       place of the panel's, and with a file, that gets what it shows at the end of the run\n"
        "       as PNG. The cable is in from the start; the input's hdmi in|out moves it. The sound then\n"
        "       goes there, and is heard like any other. Without it there is no HDMI.\n"
        "--sd-card puts an ordinary SD card into the memory card slot, in place of Sony's own card: a\n"
        "       file with all of the card's sectors, up to 2 TB. Its memory card driver checks for Sony's\n"
        "       cards; the run leaves that check out, in memory (3.65 and 4.00). A card that no console\n"
        "       has formatted yet, also a file of zeros, it offers to format; give --keep-writes too. It\n"
        "       is in from the start; the input's sd card in|out moves it. A folder in place of the file\n"
        "       is a card with what is in the folder, without an image: files are read as they are at\n"
        "       that moment, and with --keep-writes the console writes, renames and deletes in the\n"
        "       folder itself. What the PC changes there is on the card about a second later.\n"
        "--sd-adapter puts an SD card into that slot on a passive adapter: wires, resistors and diodes.\n"
        "       The controller speaks to the card's contacts as to a Memory Stick's, and the firmware's\n"
        "       own driver finds no card. --sd-driver puts a driver for the adapter in its place, in\n"
        "       memory (3.65), and then the card is used like the one of --sd-card. The run says what the\n"
        "       card saw. --sd-wiring gives other wires than \"CMD=DATA1 DAT0=DATA0 DATA0~CMD\": = is a wire\n"
        "       from a contact of the card to a line of the slot (BS, DATA0 to DATA3), GND or VCC;\n"
        "       ~ is a diode, through which the second pulls the first low.\n"
        "--memory-stick puts an ordinary Memory Stick PRO into the memory card slot, as large as the\n"
        "       file it is given, up to 32 GB. It is in from the start; the input moves it. Without it\n"
        "       the slot is empty. The console's 3.65 firmware finds such a stick and refuses it: it\n"
        "       takes only the Vita's own memory cards, which prove themselves with a certificate.\n"
        "--memory-card makes such a card of --memory-stick's file. It is given what was read from a\n"
        "       card of your own: its media id, parameters and capacity (24 bytes), then its\n"
        "       certificate (512 bytes). Without the certificate the console asks for it and turns\n"
        "       the card away. The file is your card's identity: do not pass it on.\n"
        "--image is an eMMC image made by `vitaemu-fw install --image`; --pup with --overlay\n"
        "       rebuilds the storage from the update and applies the overlay file.\n"
        "--resume lets the console sleep between two runs, which saves its start: if it sleeps as the\n"
        "       run ends, it is kept in that file, and the next run with the same options wakes it.\n"
        "       Closing the window puts it to sleep first, which takes some seconds. It needs --syscon\n"
        "       firmware and --keep-writes. A file that does not go with the storage any more is not\n"
        "       used. It holds the console's memory, with whatever secrets are in there.\n"
        "--keep-writes puts what the console writes to its storage into the image or the overlay,\n"
        "       and what it writes to a memory card into the file of --sd-card, --sd-adapter or\n"
        "       --memory-stick.\n"
        "       Without it the writes last as long as the run.\n"
        "--cp-time is the time on the clock of the kit's communication processor as the run\n"
        "       begins, in seconds since 1970; without it, the PC's. A console that has no time\n"
        "       of its own yet takes this one. Give it to have two runs alike.\n"
        "--battery is how full the battery is as the run begins, from 1 to 100. It then empties, and\n"
        "       charges while the charger or the USB cable is in, on the machine's own clock. Without\n"
        "       it, and without charger or battery in the input, it stays at 80 for the whole run.\n"
        "--kit-port opens the development kit's network plug as a TCP port of this PC alone, for\n"
        "       vitaemu-kit, which shows the console's text. It sets the kit's switch 195, so\n"
        "       such a run is not the same as one without it.\n"
        "--scene room puts a made-up room round the console. Its cameras look into it from where\n"
        "       the console points; without it they see a test card.\n"
        "--gpu-model lets a model answer in the place of the GPU's microkernel, the firmware's program\n"
        "       that runs on the GPU itself. It knows less than the program does: use it only if a run\n"
        "       stops in the program.\n"
        "--mixer-model does the same for the program of the audio mixers. The program needs a thread\n"
        "       of the PC for each mixer, the model next to nothing.\n"
        "--arm-caches has the ARM cores wait for their caches, their memory and wrongly guessed\n"
        "       branches as the console's do, instead of a flat share for each instruction. Programs\n"
        "       then take the time they take there; the run takes the PC longer.\n"
        "--cache-check is --arm-caches, and tells of programs that forget to clean or to drop a cache: who\n"
        "       reads something else on a console than here, and who wrote it. What the GPU draws with and\n"
        "       the processors for sound and films read is not looked at.\n"
        "--arm-waits notes in a file what each piece of code waited for on the average, if it is given with\n"
        "       --arm-caches, and adds to what is in the file already. Without --arm-caches it takes the\n"
        "       waits from there: a program then takes nearly the time it takes with --arm-caches, and\n"
        "       the run no longer than any other.\n"
        "--arm-watch has the ARM cores remember their last 32 branches, which the report of a crash\n"
        "       shows, and tell of floating-point exceptions, which a program can ask for. That is\n"
        "       a little slower.\n"
        "--bus-errors has the firmware told, as the console's buses tell it, when a processor or a\n"
        "       copying engine asks for an address that nothing answers. Its kernel then reports a\n"
        "       crash. The run stops there otherwise, which finds what is missing here.\n"
        "--device-times has what the smaller buses and the USB cable send take the time that their\n"
        "       clocks say, and so do the oscillators, dividers and converters of the two small\n"
        "       controllers, the system controller's flash memory, commands and what is written to\n"
        "       the storage, a network adapter's link, and the security processor's waits. It is all\n"
        "       done at once otherwise.\n"
        "--media-times has the processors for sound, pictures and films wait for memory and for\n"
        "       their results as the console's do. They then take the time they take there; a film\n"
        "       takes the PC nearly twice as long.\n"
        "--psp-times has the PSP's processor, which runs with a PSP title, wait for memory and for\n"
        "       its results as a PSP's does, and its graphics and copies take their time too. It has\n"
        "       its caches then, with what is in them, and is interpreted.\n"
        "--psp-exact has the PSP's graphics and vector unit work with its own rounding and rules, to\n"
        "       the bit where they are known. That is slower.\n"
        "--accurate is --arm-caches, --arm-watch, --device-times, --media-times, --psp-times and\n"
        "       --psp-exact together.\n"
        "--retail-handheld is for a console from a shop (vitaemu-fw console new --retail): its 512 MiB,\n"
        "       and nobody at the kit's debug links.\n"
        "--retail-tv is for a PS TV (vitaemu-fw console new --retail-tv): the same, with a monitor on\n"
        "       its HDMI socket and a DualShock 3 in its USB socket, which has the buttons and sticks.\n"
        "       --hdmi <file> writes the monitor's picture.\n"
        "--pretend-hdcp has the monitor on the HDMI socket pass for one with HDCP, which a PS TV wants\n"
        "       before it shows a picture. Only the answer is made up: there is no key, and nothing is\n"
        "       encrypted. Without it the console is told that nobody answers.\n"
        "--retail-memory gives the console the 512 MiB of one from a shop instead of the gigabyte of\n"
        "       a development kit. The consumer firmware needs a console made with --release for it.\n"
        "--interpreter has these processors interpreted instead of translated into the PC's own code,\n"
        "       which is slower and otherwise the same: mep (the security processor and those for\n"
        "       sound and video), syscon (the system controller), mixers (those of the sound),\n"
        "       motion (the motion sensors' chip), psp (the PSP's processor), gpu (the GPU's\n"
        "       microkernel and shader programs) or all, separated by commas.\n"
        "--measure says what each second on the machine's clock took to run, and at the end\n"
        "       gives a hash of the machine's memory, to compare two runs by. With --window it\n"
        "       runs as fast as it can; without --measure a window keeps to the PC's clock.\n"
        "--trace prints device activity as it happens: any of mmio, uart, mailbox, emmc,\n"
        "       syscon, event, arm, irq, cp, net, separated by commas. arm is what a core does:\n"
        "       leaving reset, exceptions, changes of world, sleep and wake. irq is what the\n"
        "       interrupt controller does: interrupts sent, taken and ended, and the cores'\n"
        "       lines. cp is each packet between the kit and its communication processor: link,\n"
        "       protocol, code and size. net is each frame on the network: kind, addresses and\n"
        "       size. Key material is never printed.\n"
        "--keys names the directory with the sceutils key files and keys_page.txt.\n"
        "       Without it, VITAEMU_KEYS is used.\n",
        kLastKnownProgress);
}

// An option given a value it cannot take: exit status 2, as for any misuse.
struct UsageError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

using Options = std::map<std::string, std::string>;

// Every option there is, and whether it takes a value.
const std::map<std::string, bool> kOptions = {{"console", true},
                                              {"image", true},
                                              {"pup", true},
                                              {"overlay", true},
                                              {"keys", true},
                                              {"trace", true},
                                              {"syscon", true},
                                              {"picture", true},
                                              {"sound", true},
                                              {"microphone", true},
                                              {"seconds", true},
                                              {"keep-writes", false},
                                              {"resume", true},
                                              {"window", false},
                                              {"input", true},
                                              {"max-instructions", true},
                                              {"until", true},
                                              {"arm-slice", true},
                                              {"two-threads", true},
                                              {"arm-fresh", false},
                                              {"measure", false},
                                              {"mixer-model", false},
                                              {"arm-caches", false},
                                              {"cache-check", false},
                                              {"arm-waits", true},
                                              {"arm-watch", false},
                                              {"bus-errors", false},
                                              {"device-times", false},
                                              {"media-times", false},
                                              {"psp-times", false},
                                              {"psp-exact", false},
                                              {"accurate", false},
                                              {"retail-memory", false},
                                              {"retail-handheld", false},
                                              {"retail-tv", false},
                                              {"interpreter", true},
                                              {"usb", true},
                                              {"usb-device", true},
                                              {"cp-time", true},
                                              {"kit-port", true},
                                              {"gdb", true},
                                              {"network", true},
                                              {"network-lan", false},
                                              {"network-imported", false},
                                              {"network-record", true},
                                              {"usb-hub", false},
                                              {"retail-network", false},
                                              {"network-adapter", true},
                                              {"battery", true},
                                              {"hdmi", true},
                                              {"pretend-hdcp", false},
                                              {"wifi", false},
                                              {"wifi-rom", true},
                                              {"wifi-password", true},
                                              {"bluetooth-keyboard", false},
                                              {"memory-stick", true},
                                              {"sd-card", true},
                                              {"sd-adapter", true},
                                              {"sd-wiring", true},
                                              {"sd-driver", false},
                                              {"memory-card", true},
                                              {"scene", true},
                                              {"gpu-model", false}};

const std::string& need(const Options& options, const char* name) {
    const auto it = options.find(name);
    if (it == options.end())
        throw std::runtime_error(std::string("missing --") + name);
    return it->second;
}

// What a console's memory relies on while it sleeps between two runs: this console, its storage
// and the card in its slot as they are now, and the hardware that these options give it. A
// file is known by its size and the time it was last written, down to the clock's tick.
SleepsOver sleeps_over(const Options& options, const Console& console) {
    Bytes all = console.fingerprint();
    if (options.contains("retail-tv"))
        all.push_back(2);
    if (options.contains("retail-handheld"))
        all.push_back(1);  // distinct from snapshots with kit links
    const auto number = [&all](std::uint64_t v) {
        const std::size_t at = all.size();
        all.resize(at + 8);
        wr64(all, at, v);
    };
    const auto bytes = [&](ByteSpan data) {
        number(data.size());
        all.insert(all.end(), data.begin(), data.end());
    };
    number(console.installed_version());
    bytes(console.nvs());
    bytes(console.scratchpad());
    bytes(console.motion_flash());
    if (const auto& clock = console.clock()) {
        number(clock->half_seconds);
        number(clock->stopped);
    }
    for (const char* name : {"image", "overlay", "memory-stick", "sd-card", "sd-adapter", "memory-card"}) {
        const auto it = options.find(name);
        number(it != options.end());
        if (it == options.end())
            continue;
        number(std::filesystem::file_size(it->second));
        number(static_cast<std::uint64_t>(std::filesystem::last_write_time(it->second).time_since_epoch().count()));
    }
    for (const char* name : {"hdmi", "kit-port", "sd-driver"})
        number(options.count(name));
    const auto wiring = options.find("sd-wiring");
    const std::string pins = wiring == options.end() ? std::string() : wiring->second;
    bytes(bytes_in(pins));
    const Bytes hash = sha256(all);
    SleepsOver over;
    std::copy_n(hash.begin(), over.size(), over.begin());
    return over;
}

std::string key_dir(const Options& options) {
    std::string dir = options.contains("keys") ? options.at("keys") : "";
    if (dir.empty()) {
        if (const char* env = std::getenv("VITAEMU_KEYS"))
            dir = env;
    }
    if (dir.empty())
        throw std::runtime_error("no key directory: pass --keys <dir> or set VITAEMU_KEYS");
    return dir;
}

// A count of instructions, at least 1; in hex with 0x in front if `hex`.
std::uint64_t instruction_count(const std::string& option, const std::string& text, bool hex) {
    const auto count = hex && marked_as_hex(text) ? read_hex<std::uint64_t>(text) : read_number<std::uint64_t>(text);
    if (!count || *count == 0)
        throw UsageError(option + " takes a whole number, at least 1");
    return *count;
}

// The port in "usbip" and "usbip:<port>"; none if the text is neither.
std::optional<std::uint16_t> usbip_port(std::string_view text) {
    constexpr std::string_view kName = "usbip";
    if (text == kName)
        return usbip::kPort;
    if (!text.starts_with(kName) || text[kName.size()] != ':')
        return std::nullopt;
    const auto number = read_number<std::uint16_t>(text.substr(kName.size() + 1));
    if (!number || *number == 0)
        throw UsageError("--usb usbip:<port> takes a port, from 1 to 65535");
    return number;
}

// "0:controller,0:1-4,2:3-1@3241": which ports of the console have which devices of the PC's, and whether the emulated
// controller stays beside them.
struct UsbDevices {
    struct OfThePc {
        unsigned port = 0;
        UsbipDevice::Source source;
    };
    std::vector<OfThePc> of_the_pc;
    bool controller = false;
    std::size_t at(unsigned port) const {
        const auto of_the_pc_there = std::ranges::count(of_the_pc, port, &OfThePc::port);
        return static_cast<std::size_t>(of_the_pc_there) + (port == 0 && controller ? 1 : 0);
    }
};

UsbDevices usb_devices(std::string_view text) {
    UsbDevices out;
    for (const auto part : std::views::split(text, ',')) {
        const std::string_view one(part.begin(), part.end());
        if (one == "0:controller") {
            if (std::exchange(out.controller, true))
                throw UsageError("--usb-device: there is one emulated controller");
            continue;
        }
        const std::size_t colon = one.find(':');
        const std::size_t at = one.find('@');
        const auto port = read_number<unsigned>(one.substr(0, colon));
        const auto server =
            at == std::string_view::npos ? usbip::kPort : read_number<std::uint16_t>(one.substr(at + 1)).value_or(0);
        UsbipDevice::Source source{.port = server};
        if (colon < at)
            source.bus_id = one.substr(colon + 1, at - colon - 1);
        if (!port || *port > 2 || source.bus_id.empty() || source.bus_id == "controller" || !server) {
            throw UsageError(
                "--usb-device takes <port>:<bus id>[@<TCP port>], with a port of the console from 0 to 2, "
                "or 0:controller");
        }
        out.of_the_pc.push_back({.port = *port, .source = std::move(source)});
    }
    for (auto& [port, source] : out.of_the_pc) {
        if (out.at(port) > UsbHub::kPorts)
            throw UsageError(std::format("--usb-device: a hub has room for {} devices", UsbHub::kPorts));
        source.behind_hub = out.at(port) > 1;
    }
    return out;
}

// What the options ask of the run. Opens nothing: a mistake in them is reported before
// anything is read or written.
RunRequest request_from(const Options& options) {
    RunRequest request;
    const bool television = options.contains("retail-tv");
    if (options.contains("retail-handheld") || television) {
        const std::string shop = television ? "--retail-tv" : "--retail-handheld";
        for (const char* name : {"kit-port", "cp-time", "retail-memory", television ? "retail-handheld" : "hdmi"}) {
            if (options.contains(name))
                throw UsageError(shop + " cannot be combined with --" + name);
        }
        request.machine.have_retail_handheld();
        request.hdmi = request.controller = television;
    }
    if (const auto it = options.find("trace"); it != options.end()) {
        try {
            request.trace = parse_trace_channels(it->second);
        } catch (const std::invalid_argument& e) {
            throw UsageError(std::string("--trace: ") + e.what());
        }
    }
    if (const auto it = options.find("interpreter"); it != options.end()) {
        try {
            request.interpreted = parse_interpreted(it->second);
        } catch (const std::invalid_argument& e) {
            throw UsageError(std::string("--interpreter: ") + e.what());
        }
    }
    if (const auto it = options.find("max-instructions"); it != options.end())
        request.max_instructions = instruction_count("--max-instructions", it->second, true);
    if (const auto it = options.find("until"); it != options.end()) {
        try {
            request.until = parse_progress_code(it->second);
        } catch (const std::invalid_argument& e) {
            throw UsageError(std::string("--until: ") + e.what());
        }
    }
    if (const auto it = options.find("arm-slice"); it != options.end()) {
        request.arm_slice = instruction_count("--arm-slice", it->second, false);
    }
    if (const auto it = options.find("two-threads"); it != options.end()) {
        for (const char* const other : {"arm-caches", "cache-check", "arm-watch", "arm-fresh", "accurate"}) {
            if (options.contains(other))
                throw UsageError("--two-threads does not go with --" + std::string(other));
        }
        if (!ArmCore::can_be_parallel())
            throw UsageError("--two-threads is not possible in a VitaEMU built with MSVC, only with GCC or Clang");
        request.machine.two_threads = true;
        if (it->second != "key") {
            constexpr std::uint64_t kLongest = 1'000'000;
            const std::uint64_t second = instruction_count("--two-threads", it->second, false);
            if (second > kLongest)
                throw UsageError("--two-threads takes a second of the machine's clock, or key");
            request.two_threads_from = second * 1'000'000'000'000;
        } else if (!options.contains("window")) {
            throw UsageError("--two-threads key needs --window");
        }
    }
    if (const auto it = options.find("seconds"); it != options.end()) {
        const std::uint64_t seconds = instruction_count("--seconds", it->second, false);
        if (seconds > 86400)
            throw UsageError("--seconds takes at most a day");
        request.time_limit = seconds * 1'000'000'000'000;
        request.max_instructions = UINT64_MAX;
    }
    if (const auto it = options.find("network"); it != options.end()) {
        const bool internet = it->second == "internet";
        const bool lan = options.contains("network-lan");
        if (lan && !internet)
            throw UsageError("--network-lan needs --network internet");
        request.imported_online = options.contains("network-imported");
        if (request.imported_online && !internet)
            throw UsageError("--network-imported needs --network internet");
        request.internet = internet;
        if (internet || it->second == "test") {
            request.network = [internet, lan](RunRequest::Say log, RunRequest::Say trace,
                                              const RunRequest::Say&) -> std::unique_ptr<NetLink> {
                return std::make_unique<Router>(std::move(log), std::move(trace),
                                                internet ? make_outside(lan) : nullptr);
            };
        } else {
            std::filesystem::path file = it->second;
            std::error_code ec;
            if (!std::filesystem::is_regular_file(file, ec))
                throw UsageError("--network takes test, internet or a recording: there is no file " + it->second);
            request.network = [file = std::move(file)](const RunRequest::Say&, RunRequest::Say trace,
                                                       RunRequest::Say stop) {
                return make_net_replay(file, std::move(stop), std::move(trace));
            };
        }
        if (const auto record = options.find("network-record"); record != options.end()) {
            request.network = [inside = request.network, file = std::filesystem::path(record->second)](
                                  RunRequest::Say log, RunRequest::Say trace, RunRequest::Say stop) {
                return make_net_recorder(inside(std::move(log), std::move(trace), std::move(stop)), file);
            };
        }
        request.usb_hub = options.contains("usb-hub");
        request.retail_network = options.contains("retail-network");
        if (request.retail_network && !options.contains("retail-handheld"))
            throw UsageError("--retail-network is for --retail-handheld: a kit's drivers and a PS TV's need no help");
        if (options.contains("retail-tv"))  // the one that its own drivers take
            request.network_adapter = NetAdapter::Kind::Realtek;
        if (const auto adapter = options.find("network-adapter"); adapter != options.end()) {
            if (adapter->second == "realtek") {
                request.network_adapter = NetAdapter::Kind::Realtek;
            } else if (adapter->second == "smsc") {
                request.network_adapter = NetAdapter::Kind::Smsc;
            } else {
                throw UsageError("--network-adapter takes smsc or realtek");
            }
        }
        // On a console too: its driver asks this adapter for 16 KB at a time, and at full speed its
        // USB driver ends such a request only with every second frame (kernel_finds_realtek_hub).
        if (request.usb_hub && request.network_adapter == NetAdapter::Kind::Realtek) {
            throw UsageError(
                "--usb-hub does not go with --network-adapter realtek: at full speed the console's own "
                "drivers get each frame from it only when the next one comes");
        }
    } else if (options.contains("network-lan") || options.contains("network-imported") ||
               options.contains("network-record") || options.contains("network-adapter") ||
               options.contains("usb-hub") || options.contains("retail-network")) {
        throw UsageError(
            "--network-lan, --network-imported, --network-record, --network-adapter, --usb-hub and --retail-network "
            "need --network");
    }
    if (const auto it = options.find("input"); it != options.end()) {
        Controls start;
        start.network_adapter =
            Plugs(options.contains("usb"), options.contains("network") && !options.contains("wifi")).network_at_first();
        start.hdmi_cable = options.contains("hdmi") || options.contains("retail-tv");
        start.memory_stick =
            options.count("memory-stick") + options.count("sd-card") + options.count("sd-adapter") != 0;
        const Bytes text = read_file(it->second);
        try {
            request.input = parse_input_script(std::string(text.begin(), text.end()), start);
        } catch (const std::invalid_argument& e) {
            throw UsageError("--input " + it->second + ", " + e.what());
        }
    }
    if (const auto it = options.find("usb"); it != options.end()) {
        if (const std::optional<std::uint16_t> port = usbip_port(it->second)) {
            const auto listener = std::make_shared<NetListener>();
            if (!listener->listen_loopback(*port)) {
                throw std::runtime_error(std::format(
                    "port {} of 127.0.0.1 cannot be opened: something else has it; --usb usbip:<port> takes another",
                    *port));
            }
            request.usb = [listener](Scheduler& scheduler, UsbLog log, std::int64_t) {
                return std::make_unique<UsbipServer>(scheduler, std::move(log), listener);
            };
        } else if (it->second == "qcma") {
            request.usb = [](Scheduler& scheduler, const UsbLog& log, std::int64_t) {
                return std::make_unique<MtpDriver>(std::make_unique<QcmaBridge>(scheduler, log), log);
            };
        } else {
            std::filesystem::path folder = it->second;
            std::error_code ec;
            if (!std::filesystem::is_directory(folder, ec))
                throw UsageError("--usb takes usbip, qcma, or a folder: there is none at " + it->second);
            request.usb = [folder = std::move(folder)](Scheduler& scheduler, const UsbLog& log, std::int64_t from) {
                auto program = std::make_unique<FolderHost>(folder, scheduler, log, [from, &scheduler] {
                    return from + static_cast<std::int64_t>(scheduler.now() / 1'000'000'000'000);
                });
                return std::make_unique<MtpDriver>(std::move(program), log);
            };
        }
    }
    if (const auto it = options.find("usb-device"); it != options.end()) {
        const UsbDevices devices = usb_devices(it->second);
        if (devices.controller && !request.controller)
            throw UsageError("--usb-device: only a PS TV (--retail-tv) has an emulated controller");
        if (devices.at(2) && (options.contains("usb") || options.contains("network")))
            throw UsageError("--usb-device: port 2 is the connector, which --usb and --network need");
        if (devices.at(0) && !devices.controller)
            request.controller = false;
        for (const auto& [port, source] : devices.of_the_pc) {
            request.usb_devices.emplace(port, [source = source](Scheduler& scheduler, UsbLog log) {
                return std::make_unique<UsbipDevice>(scheduler, std::move(log), source);
            });
        }
    }
    // The communication processor has a clock of its own: the PC's.
    if (const auto it = options.find("cp-time"); it != options.end()) {
        const std::uint64_t seconds = instruction_count("--cp-time", it->second, false);
        if (seconds < 1'262'304'000 || seconds >= 2'145'916'800)
            throw UsageError("--cp-time takes seconds since 1970, from the years 2010 to 2037");
        request.machine.cp_clock.seconds = static_cast<std::uint32_t>(seconds);
    } else {
        request.machine.cp_clock.seconds = static_cast<std::uint32_t>(std::time(nullptr));
    }
    if (const auto it = options.find("kit-port"); it != options.end()) {
        const std::uint64_t port = instruction_count("--kit-port", it->second, false);
        if (port < 1 || port > 65535)
            throw UsageError("--kit-port takes a port, from 1 to 65535");
        request.kit = std::make_shared<KitPort>(static_cast<std::uint16_t>(port), [](const std::string& line) {
            std::printf("%s\n", line.c_str());
            std::fflush(stdout);
        });
    }
    if (const auto it = options.find("gdb"); it != options.end()) {
        const std::uint64_t port = instruction_count("--gdb", it->second, false);
        if (port < 1 || port > 65535)
            throw UsageError("--gdb takes a port, from 1 to 65535");
        request.debugger = std::make_shared<GdbPort>(static_cast<std::uint16_t>(port), [](const std::string& line) {
            std::printf("%s\n", line.c_str());
            std::fflush(stdout);
        });
    }
    if (const auto it = options.find("scene"); it != options.end()) {
        if (it->second != "room")
            throw UsageError("--scene takes room");
        request.machine.scene = make_room();
    }
    if (options.contains("window") && !options.contains("max-instructions"))
        request.max_instructions = UINT64_MAX;
    if (const auto it = options.find("picture"); it != options.end())
        request.picture_file = it->second;
    if (const auto it = options.find("hdmi"); it != options.end()) {
        request.hdmi = true;
        if (!it->second.empty())
            request.hdmi_file = it->second;
    }
    if (const auto it = options.find("sound"); it != options.end())
        request.sound_file = it->second;
    if (const auto it = options.find("microphone"); it != options.end())
        request.microphone = std::make_shared<Microphone>(read_file(it->second));
    request.measure = options.contains("measure");
    request.arm_fresh = options.contains("arm-fresh");
    return request;
}

// The option that names the file for the memory card slot.
const char* slot_option(const RunRequest& request) {
    if (request.sd_card)
        return "sd-card";
    return request.sd_adapter ? "sd-adapter" : "memory-stick";
}

int run(const Options& options) {
    // With --keep-writes one run at a time has the console. The one before may still be putting it
    // to sleep, with its window closed already. The sign is a file that nothing changes.
    std::optional<HeldFile> console_is_ours;
    if (const auto it = options.find("console"); it != options.end() && options.contains("keep-writes")) {
        const std::filesystem::path sign = std::filesystem::path(it->second) / "keyring.bin";
        if (std::filesystem::exists(sign)) {
            console_is_ours.emplace(sign, std::chrono::seconds(60), [] {
                std::printf("another run still has this console: waiting for its end\n");
                std::fflush(stdout);
            });
        }
    }
    RunRequest request = request_from(options);
    const auto syscon = options.find("syscon");
    const bool syscon_firmware = syscon == options.end() || syscon->second == "firmware";
    if (!syscon_firmware && syscon->second != "model")
        throw UsageError("--syscon takes firmware or model");
    if (!syscon_firmware && options.contains("input"))
        throw UsageError("--input needs --syscon firmware: the model has no buttons");
    if (!syscon_firmware && options.contains("usb"))
        throw UsageError("--usb needs --syscon firmware");
    if (!syscon_firmware && options.contains("usb-device"))
        throw UsageError("--usb-device needs --syscon firmware: the model has no connector");
    if (!syscon_firmware && options.contains("network"))
        throw UsageError("--network needs --syscon firmware: the model has no connector");
    const auto battery = options.find("battery");
    if (!syscon_firmware && battery != options.end())
        throw UsageError("--battery needs --syscon firmware: the model has no battery");
    const std::uint64_t percent = battery == options.end() ? 0 : instruction_count("--battery", battery->second, false);
    if (percent > 100)
        throw UsageError("--battery takes a percentage, from 1 to 100");
    request.pretend_hdcp = options.contains("pretend-hdcp");
    request.wifi = options.contains("wifi");
    if (request.wifi && !syscon_firmware)
        throw UsageError("--wifi needs --syscon firmware");
    if (const auto rom = options.find("wifi-rom"); rom != options.end()) {
        if (!request.wifi)
            throw UsageError("--wifi-rom needs --wifi");
        if (options.contains("network") || options.contains("bluetooth-keyboard"))
            throw UsageError("--wifi-rom has no air around it yet: no --network and no --bluetooth-keyboard with it");
        request.wifi_rom = read_file(rom->second);
        if (request.wifi_rom.size() != RadioChip::kRomSize)
            throw UsageError("--wifi-rom takes a file of " + std::to_string(RadioChip::kRomSize) + " bytes");
    }
    request.keyboard = options.contains("bluetooth-keyboard");
    if (request.keyboard && !request.wifi)
        throw UsageError("--bluetooth-keyboard needs --wifi, whose chip has Bluetooth too");
    if (const auto password = options.find("wifi-password"); password != options.end()) {
        if (!request.wifi || !options.contains("network"))
            throw UsageError("--wifi-password needs --network and --wifi");
        request.wifi_password = password->second;
        if (request.wifi_password.size() < 8 || request.wifi_password.size() > 63 ||
            !std::ranges::all_of(request.wifi_password, [](char c) { return c >= 0x20 && c < 0x7F; }))
            throw UsageError("--wifi-password takes 8 to 63 characters without accents");
    }
    if (request.wifi &&
        (options.contains("network-adapter") || options.contains("usb-hub") || options.contains("retail-network"))) {
        throw UsageError(
            "--network-adapter, --usb-hub and --retail-network are for the adapter, which --wifi replaces");
    }
    if (request.pretend_hdcp && !request.hdmi)
        throw UsageError("--pretend-hdcp needs --hdmi or --retail-tv");
    if (!syscon_firmware && request.hdmi)
        throw UsageError("--hdmi and --retail-tv need --syscon firmware");
    if (!syscon_firmware && options.contains("memory-stick"))
        throw UsageError("--memory-stick needs --syscon firmware");
    if (!syscon_firmware && options.contains("sd-card"))
        throw UsageError("--sd-card needs --syscon firmware");
    if (!syscon_firmware && options.contains("sd-adapter"))
        throw UsageError("--sd-adapter needs --syscon firmware");
    if (options.contains("resume") && !syscon_firmware)
        throw UsageError("--resume needs --syscon firmware");
    if (options.contains("resume") && !options.contains("keep-writes"))
        throw UsageError("--resume needs --keep-writes: a sleeping system counts on what it wrote to its storage");
    request.sd_card = options.contains("sd-card");
    request.gpu_model = options.contains("gpu-model");
    const bool accurate = options.contains("accurate");
    if (options.contains("retail-memory"))
        request.machine.have_retail_memory();
    request.cache_check = options.contains("cache-check");
    request.arm_caches = accurate || request.cache_check || options.contains("arm-caches");
    if (const auto it = options.find("arm-waits"); it != options.end())
        request.arm_waits = it->second;
    request.arm_watch = accurate || options.contains("arm-watch");
    request.bus_errors = options.contains("bus-errors");
    request.device_times = accurate || options.contains("device-times");
    request.media_times = accurate || options.contains("media-times");
    request.psp_times = accurate || options.contains("psp-times");
    request.psp_exact = accurate || options.contains("psp-exact");
    request.mixer_model = options.contains("mixer-model");
    if (options.count("sd-card") + options.count("sd-adapter") + options.count("memory-stick") > 1)
        throw UsageError("--sd-card, --sd-adapter and --memory-stick are for the same slot: it takes one of them");
    if (options.contains("sd-wiring") && !options.contains("sd-adapter"))
        throw UsageError("--sd-wiring needs --sd-adapter, the file with what is on the card");
    request.sd_driver = options.contains("sd-driver");
    if (request.sd_driver && !options.contains("sd-adapter"))
        throw UsageError("--sd-driver needs --sd-adapter, the file with what is on the card");
    if (options.contains("sd-adapter")) {
        const auto wiring = options.find("sd-wiring");
        request.sd_adapter = wiring == options.end() ? SlotAdapter::kWiring : wiring->second;
        try {
            Diagnostics nobody;
            SlotAdapter(std::make_shared<MemoryBlockDevice>(1024), nobody, *request.sd_adapter);
        } catch (const std::invalid_argument& e) {
            throw UsageError(std::string("--sd-wiring: ") + e.what());
        }
    }
    if (const auto it = options.find(slot_option(request)); it != options.end()) {
        const bool keep = options.contains("keep-writes");
        if (request.sd_card && std::filesystem::is_directory(it->second)) {
            if (options.contains("resume")) {
                throw UsageError(
                    "--resume needs a card that is a file: a sleeping system counts on where all of it lies");
            }
            request.memory_stick = std::make_shared<FolderCard>(it->second, keep, [](const std::string& text) {
                std::printf("sd card: %s\n", text.c_str());
                std::fflush(stdout);
            });
        } else {
            request.memory_stick = FileBlockDevice::open(it->second, keep);
            if (!keep)
                request.memory_stick = std::make_shared<ScratchBlockDevice>(request.memory_stick);
        }
    }
    if (options.contains("memory-card") && !options.contains("memory-stick"))
        throw UsageError("--memory-card needs --memory-stick, the file with what is on the card");
    Console console = Console::load(need(options, "console"));
    if (console.television() != options.contains("retail-tv")) {
        throw UsageError(console.television() ? "this console is a PS TV: run it with --retail-tv"
                                              : "--retail-tv is for a console of vitaemu-fw console new --retail-tv");
    }
    if (console.from_shop() && !console.television() && !options.contains("retail-handheld"))
        throw UsageError("this console is one from a shop: run it with --retail-handheld");
    if (options.contains("retail-handheld") && !console.from_shop())
        console.set_development_mode(false);
    const std::filesystem::path keys_at = key_dir(options);
    const KeysPage page = KeysPage::load(keys_at / "keys_page.txt");
    const MachineKeys keys = machine_keys_from(page);
    if (syscon_firmware) {
        ErnieConfig& chip = request.syscon.emplace(ernie_config_for(console, page));
        if (battery != options.end())
            chip.battery_percent = static_cast<unsigned>(percent);
        const auto& clock = console.clock();
        if (options.contains("keep-writes")) {
            const auto now = [] { return static_cast<std::uint64_t>(std::time(nullptr)); };
            if (clock)
                chip.clock = clock->at(now());
            request.keep_syscon = [&console, &options, now](const ErnieBoard::Memory& memory) {
                console.nvs().assign(memory.nvs.begin(), memory.nvs.begin() + kNvsSize);
                console.scratchpad() = memory.scratchpad;
                console.clock() = Console::Clock{memory.clock, now()};
                console.save_syscon(options.at("console"));
            };
        } else if (clock) {
            chip.clock = clock->half_seconds;  // the same run every time
        }
    }
    if (syscon_firmware && console.motion_flash().empty())
        std::printf("this console has no motion sensor chip: vitaemu-fw console motion gives it one\n");
    if (request.network && !console.development_mode()) {
        std::printf(
            "this console is in release mode, whose Settings do not offer the network's adapter: vitaemu-fw console "
            "mode changes that\n");
    }
    if (syscon_firmware)
        request.motion_flash = console.motion_flash();
    if (request.machine.scene && request.motion_flash.empty()) {
        throw UsageError(
            "--scene needs --syscon firmware and a console with a motion sensor chip, which knows how it is held");
    }
    if (console.cp_firmware())
        request.machine.cp_firmware = *console.cp_firmware();
    if (options.contains("keep-writes")) {
        request.keep_cp = [&console, &options](std::uint32_t version) {
            console.cp_firmware() = version;
            console.save_cp(options.at("console"));
        };
    }
    if (options.contains("keep-writes")) {
        request.keep_motion = [&console, &options](ByteSpan flash) {
            console.motion_flash().assign(flash.begin(), flash.end());
            console.save_motion(options.at("console"));
        };
    }
    try {
        request.psp_keys = KeyStore::load_sceutils_dir(keys_at.string());
    } catch (const std::runtime_error&) {
        // No sceutils files there: nothing but the PSP side's crypto engine would miss them.
        request.psp_keys.reset();
    }
    request.out = [](const std::string& line) {
        std::printf("%s\n", line.c_str());
        std::fflush(stdout);
    };

    std::shared_ptr<BlockDevice> storage;
    if (options.contains("image") && !options.contains("pup") && !options.contains("overlay")) {
        storage = FileBlockDevice::open(options.at("image"), options.contains("keep-writes"));
    } else if (options.contains("pup") && options.contains("overlay") && !options.contains("image")) {
        std::vector<std::string> warnings;
        const PupImages pup =
            unpack_pup_to_memory(options.at("pup"), KeyStore::load_sceutils_dir(keys_at.string(), &warnings));
        for (const auto& w : warnings)
            std::fprintf(stderr, "warning: %s\n", w.c_str());
        if (!pup.report.failures.empty()) {
            for (const auto& f : pup.report.failures)
                std::fprintf(stderr, "  - %s\n", f.c_str());
            throw std::runtime_error("the update could not be unpacked completely");
        }
        storage = open_overlay(pup, console, keys.loader, options.at("overlay"));
    } else {
        throw std::runtime_error("give --image <file>, or --pup <PUP> with --overlay <file>");
    }
    if (const auto it = options.find("memory-card"); it != options.end()) {
        // The card shares a secret with the console, which is read from the console's own firmware.
        const auto seed = rmauth_seed_from_emmc(*storage, KeyStore::load_sceutils_dir(keys_at.string()));
        request.memory_card = CardAuth::from_file(seed, read_file(it->second));
    }
    if (!options.contains("keep-writes"))
        storage = std::make_shared<ScratchBlockDevice>(storage);
    std::unique_ptr<Window> window;
    std::unique_ptr<Speaker> speaker;
    if (options.contains("window")) {
        // Nobody touches the panel of a kit that does as a PS TV, and the monitor is where one looks.
        window = std::make_unique<Window>(request.hdmi, request.hdmi && (console.plays_ps_tv() || console.television()),
                                          request.keyboard);
        request.monitor_wanted = [&window] { return window->monitor(); };
        request.picture_wanted = [&window] { return window->wants_more(); };
        request.show = [&window](const Picture& picture) { window->show(picture); };
        request.show_later = [&window](RunRequest::Draw draw) { window->show_later(std::move(draw)); };
        request.pace = [&window, pace = Pace(), held = !request.measure](Picoseconds time) mutable {
            if (held)
                std::this_thread::sleep_for(pace.wait(time, std::chrono::steady_clock::now().time_since_epoch()));
            window->tell_time(time);
        };
        if (syscon_firmware)
            request.controls = [&window] { return window->controls(); };
        speaker = std::make_unique<Speaker>();
        request.play = [&speaker](const std::vector<std::int16_t>& samples) { speaker->play(samples); };
        request.quit = [&window] { return window->closed(); };
        request.two_threads_turned = [&window] { return window->threads_turned(); };
    }
    if (!options.contains("resume"))
        return run_second_loader(*storage, console, keys, request);

    const std::filesystem::path sleeps_in = options.at("resume");
    if (std::filesystem::exists(sleeps_in)) {
        try {
            request.sleeping =
                std::make_shared<SleepingConsole>(read_sleeping_console(sleeps_in, sleeps_over(options, console)));
            // From now on the storage changes, and the file no longer goes with it.
            std::filesystem::remove(sleeps_in);
        } catch (const FormatError& e) {
            std::printf("%s: %s; the console starts instead\n", sleeps_in.string().c_str(), e.what());
        }
    }
    std::optional<SleepingConsole> sleeps;
    request.keep_sleeping = [&sleeps](SleepingConsole it) { sleeps = std::move(it); };
    const int status = run_second_loader(*storage, console, keys, request);
    if (sleeps) {
        // What it relies on is what is in the files once they are closed.
        storage.reset();
        request.memory_stick.reset();
        write_sleeping_console(sleeps_in, *sleeps, sleeps_over(options, console));
        std::printf("it is in %s\n", sleeps_in.string().c_str());
    }
    return status;
}

int program(int argc, char** argv) {
#ifdef _MSC_VER
    // A failure ends with a message and an exit status, never a dialog box.
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX |
                 SEM_NOOPENFILEERRORBOX);  // nor the system's own fault box
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    _set_error_mode(_OUT_TO_STDERR);
    for (int kind : {_CRT_WARN, _CRT_ERROR, _CRT_ASSERT}) {
        (void)kind;  // these do nothing in a Release build
        _CrtSetReportMode(kind, _CRTDBG_MODE_FILE);
        _CrtSetReportFile(kind, _CRTDBG_FILE_STDERR);
    }
#endif
    vitaemu::report_crashes();
    std::vector<std::string> positional;
    Options options;
    for (int i = 1; i < argc; i++) {
        const std::string_view argument = argv[i];
        if (argument == "--help" || argument == "-h") {
            usage(stdout);
            return 0;
        }
        if (argument.starts_with("--") && argument != "--") {
            const auto known = kOptions.find(argv[i] + 2);
            if (known == kOptions.end()) {
                std::fprintf(stderr, "error: unknown option %s\n", argv[i]);
                return 2;
            }
            if (!known->second) {
                options[known->first] = "";
                continue;
            }
            // A monitor without a file for its last picture.
            if (known->first == "hdmi" && (i + 1 >= argc || std::string_view(argv[i + 1]).starts_with("--"))) {
                options["hdmi"] = "";
                continue;
            }
            if (i + 1 >= argc) {
                std::fprintf(stderr, "error: %s needs a value\n", argv[i]);
                return 2;
            }
            options[known->first] = argv[++i];
        } else {
            positional.emplace_back(argv[i]);
        }
    }
    if (positional.size() != 1 || positional[0] != "run") {
        usage(stderr);
        return 2;
    }
    try {
        return run(options);
    } catch (const UsageError& e) {
        std::fprintf(stderr, "error: %s\n", e.what());
        return 2;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "error: %s\n", e.what());
        return 1;
    }
}

}  // namespace
}  // namespace vitaemu

int main(int argc, char** argv) {
    vitaemu::check_processor();
    const bool window = std::any_of(argv + 1, argv + argc, [](std::string_view a) { return a == "--window"; });
    return beside_the_window(window, [&] { return vitaemu::program(argc, argv); });
}
