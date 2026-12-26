// vitaemu: runs the emulated console. So far: the security processor, from the first
// loader's hand-over into second_loader, and the ARM cores once second_loader lets them go.
#ifdef _MSC_VER
#ifdef _MSC_VER
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif
#include <crtdbg.h>
#include <cstdlib>
#endif
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "boot/install.h"
#include "common/crash_report.h"
#include "common/held_file.h"
#include "common/io.h"
#include "console/console.h"
#include "firmware/installer.h"
#include "firmware/keys.h"
#include "firmware/keys_page.h"
#include "host/kit/kit_port.h"
#include "host/net/net_record.h"
#include "host/net/outside.h"
#include "host/net/router.h"
#include "host/usb/folder_host.h"
#include "host/usb/qcma_bridge.h"
#include "hw/board/slot_adapter.h"
#include "machine/pace.h"
#include "machine/plugs.h"
#include "machine/run_command.h"

#include "speaker.h"
#include "window.h"

using namespace vitaemu;

namespace {

void usage(std::FILE* to) {
    std::fprintf(
        to,
        "usage:\n"
        "  vitaemu run --console <dir> (--image <file> | --pup <PUP> --overlay <file>)\n"
        "              [--keys <dir>] [--trace <channels>] [--max-instructions <n>]\n"
        "              [--until <code>] [--arm-slice <n>] [--arm-fresh]\n"
        "              [--syscon firmware|model] [--window] [--picture <file>] [--sound <file>]\n"
        "              [--microphone <file>]\n"
        "              [--seconds <n>] [--input <file>] [--usb qcma|<folder>]\n"
        "              [--network test|internet|<recording> [--network-lan] [--network-imported]\n"
        "               [--network-record <file>]\n"
        "               [--network-adapter smsc|realtek] [--usb-hub]]\n"
        "              [--hdmi <file>] [--sd-card <file> | --memory-stick <file> [--memory-card <file>] |\n"
        "               --sd-adapter <file> [--sd-driver] [--sd-wiring <wires>]]\n"
        "              [--scene room] [--keep-writes] [--resume <file>]\n"
        "              [--cp-time <seconds>] [--kit-port <n>] [--battery <percent>]\n"
        "              [--gpu-model] [--measure]\n"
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
        "--arm-fresh makes the cores forget translated code and addresses before every turn.\n"
        "       A check, and slow: a run that goes differently with it depends on something\n"
        "       the guest did not invalidate.\n"
        "--syscon says who answers as the power and settings chip: firmware (the default) runs\n"
        "       the chip's own firmware, which `vitaemu-fw install` puts into the console's\n"
        "       directory; model is a quicker stand-in, and works for older consoles.\n"
        "--seconds ends the run after so many seconds on the machine's own clock.\n"
        "--window shows the panel's picture as it changes. Closing the window ends the run, and\n"
        "       without --max-instructions nothing else limits it.\n"
        "       Keys: arrows; X, C, V, Z for cross, circle, triangle, square; Q and E for L and R;\n"
        "       Enter start, Backspace select, H the PS button, P power, + and - volume; WASD and\n"
        "       IJKL the sticks; U puts the USB cable in and out, N the network's adapter, O headphones.\n"
        "       The mouse is a finger on the front, or with Shift on the back; Ctrl makes a second one, opposite,\n"
        "       to zoom. A game controller works too. F11, or Alt and Enter, fills the screen.\n"
        "--input presses buttons and touches the screen as a file says, one action a line:\n"
        "       <milliseconds> press|release|push <button>, touch|tap <x> <y>, lift, all three with\n"
        "       back or finger <n> behind for another finger, or\n"
        "       stick left|right <x> <y>, cable in|out, network in|out, hdmi in|out, charger in|out, memory stick in|out,\n"
        "       headphones in|out, headset in|out (it has a microphone),\n"
        "       battery <percent>, tilt <pitch> <roll>, turn <yaw>, both in degrees and slowly with\n"
        "       in <milliseconds> behind, shake or still. The keys work when it is over.\n"
        "--usb says what is at the other end of the USB cable, for Content Manager: qcma is a\n"
        "       QCMA that runs on this PC; a folder is offered as it is, with Videos, Music and\n"
        "       Photos in it. The cable is out until U or the input puts it in.\n"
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
        "       smsc, a LAN9500 (the default), or realtek, an RTL8152. A recording needs the one it was\n"
        "       made with.\n"
        "--usb-hub puts a USB 1.1 hub between the console and the network adapter, which then runs\n"
        "       at full speed, 12 Mbit/s, over the console's other host controller. Not with realtek,\n"
        "       which the console's own drivers cannot use at that speed.\n"
        "--sound writes what the machine plays to a WAV file, on the machine's own clock.\n"
        "--microphone is what the console's own microphone and a headset's hear: a WAV file of 16 bits, from the\n"
        "       start of the run on the machine's clock, and silence after it. Without it the\n"
        "       console hears silence. The PC's microphone is never used.\n"
        "--picture writes what the panel shows at the end of the run to a PNG file.\n"
        "--hdmi connects a monitor to the kit's HDMI socket, and writes what it shows at the end of\n"
        "       the run to a PNG file. The cable is in from the start; the input's hdmi in|out moves\n"
        "       it. The sound then goes there, and is heard like any other. Without it there is no HDMI.\n"
        "--sd-card puts an ordinary SD card into the memory card slot, in place of Sony's own card: a\n"
        "       file with all of the card's sectors, up to 2 TB. Its memory card driver checks for Sony's\n"
        "       cards; the run leaves that check out, in memory (3.65 and 4.00). A card that no console\n"
        "       has formatted yet, also a file of zeros, it offers to format; give --keep-writes too. It\n"
        "       is in from the start; the input's sd card in|out moves it.\n"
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
const std::map<std::string, bool> kOptions = {
    {"console", true}, {"image", true},     {"pup", true},        {"overlay", true},   {"keys", true}, {"trace", true},
    {"syscon", true}, {"picture", true}, {"sound", true}, {"microphone", true}, {"seconds", true}, {"keep-writes", false}, {"resume", true}, {"window", false}, {"input", true},
    {"max-instructions", true}, {"until", true}, {"arm-slice", true}, {"arm-fresh", false}, {"measure", false}, {"usb", true}, {"cp-time", true}, {"kit-port", true}, {"network", true}, {"network-lan", false}, {"network-imported", false}, {"network-record", true}, {"usb-hub", false}, {"network-adapter", true}, {"battery", true}, {"hdmi", true}, {"memory-stick", true}, {"sd-card", true}, {"sd-adapter", true}, {"sd-wiring", true}, {"sd-driver", false}, {"memory-card", true}, {"scene", true}, {"gpu-model", false}
};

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
    if (console.clock()) {
        number(console.clock()->half_seconds);
        number(console.clock()->stopped);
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
    bytes(ByteSpan(reinterpret_cast<const std::uint8_t*>(pins.data()), pins.size()));
    const Bytes hash = sha256(all);
    SleepsOver over;
    std::copy_n(hash.begin(), over.size(), over.begin());
    return over;
}

std::string key_dir(const Options& options) {
    std::string dir = options.count("keys") ? options.at("keys") : "";
    if (dir.empty())
        if (const char* env = std::getenv("VITAEMU_KEYS"))
            dir = env;
    if (dir.empty())
        throw std::runtime_error("no key directory: pass --keys <dir> or set VITAEMU_KEYS");
    return dir;
}

// A count of instructions, at least 1; in hex with 0x in front if `hex`.
std::uint64_t instruction_count(const std::string& option, const std::string& text, bool hex) {
    char* end = nullptr;
    errno = 0;
    const unsigned long long n = std::strtoull(text.c_str(), &end, hex && text.size() > 1 && (text[1] | 0x20) == 'x' ? 16 : 10);
    // strtoull takes a sign and leading spaces, and makes a huge number of -1.
    if (text.empty() || text[0] < '0' || text[0] > '9' || *end != 0 || n == 0 || errno != 0)
        throw UsageError(option + " takes a whole number, at least 1");
    return n;
}

// What the options ask of the run. Opens nothing: a mistake in them is reported before
// anything is read or written.
RunRequest request_from(const Options& options) {
    RunRequest request;
    if (const auto it = options.find("trace"); it != options.end()) {
        try {
            request.trace = parse_trace_channels(it->second);
        } catch (const std::invalid_argument& e) {
            throw UsageError(std::string("--trace: ") + e.what());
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
    if (const auto it = options.find("seconds"); it != options.end()) {
        const std::uint64_t seconds = instruction_count("--seconds", it->second, false);
        if (seconds > 86400)
            throw UsageError("--seconds takes at most a day");
        request.time_limit = seconds * 1'000'000'000'000;
        request.max_instructions = UINT64_MAX;
    }
    if (const auto it = options.find("network"); it != options.end()) {
        const bool internet = it->second == "internet", lan = options.count("network-lan") != 0;
        if (lan && !internet)
            throw UsageError("--network-lan needs --network internet");
        request.imported_online = options.count("network-imported") != 0;
        if (request.imported_online && !internet)
            throw UsageError("--network-imported needs --network internet");
        request.internet = internet;
        if (internet || it->second == "test") {
            request.network = [internet, lan](RunRequest::Say log, RunRequest::Say trace, RunRequest::Say) -> std::unique_ptr<NetLink> {
                return std::make_unique<Router>(std::move(log), std::move(trace), internet ? make_outside(lan) : nullptr);
            };
        } else {
            const std::filesystem::path file = it->second;
            std::error_code ec;
            if (!std::filesystem::is_regular_file(file, ec))
                throw UsageError("--network takes test, internet or a recording: there is no file " + it->second);
            request.network = [file](RunRequest::Say, RunRequest::Say trace, RunRequest::Say stop) {
                return make_net_replay(file, std::move(stop), std::move(trace));
            };
        }
        if (const auto record = options.find("network-record"); record != options.end())
            request.network = [inside = request.network, file = std::filesystem::path(record->second)](
                                  RunRequest::Say log, RunRequest::Say trace, RunRequest::Say stop) {
                return make_net_recorder(inside(std::move(log), std::move(trace), std::move(stop)), file);
            };
        request.usb_hub = options.count("usb-hub") != 0;
        if (const auto adapter = options.find("network-adapter"); adapter != options.end()) {
            if (adapter->second == "realtek")
                request.network_adapter = NetAdapter::Kind::Realtek;
            else if (adapter->second != "smsc")
                throw UsageError("--network-adapter takes smsc or realtek");
        }
        // On a console too: its driver asks this adapter for 16 KB at a time, and at full speed its
        // USB driver ends such a request only with every second frame (kernel_finds_realtek_hub).
        if (request.usb_hub && request.network_adapter == NetAdapter::Kind::Realtek)
            throw UsageError("--usb-hub does not go with --network-adapter realtek: at full speed the console's own "
                             "drivers get each frame from it only when the next one comes");
    } else if (options.count("network-lan") || options.count("network-imported") || options.count("network-record") || options.count("network-adapter") || options.count("usb-hub")) {
        throw UsageError("--network-lan, --network-imported, --network-record, --network-adapter and --usb-hub need --network");
    }
    if (const auto it = options.find("input"); it != options.end()) {
        Controls start;
        start.network_adapter = Plugs(options.count("usb") != 0, options.count("network") != 0).network_at_first();
        start.hdmi_cable = options.count("hdmi") != 0;
        start.memory_stick = options.count("memory-stick") + options.count("sd-card") + options.count("sd-adapter") != 0;
        const Bytes text = read_file(it->second);
        try {
            request.input = parse_input_script(std::string(text.begin(), text.end()), start);
        } catch (const std::invalid_argument& e) {
            throw UsageError("--input " + it->second + ", " + e.what());
        }
    }
    if (const auto it = options.find("usb"); it != options.end()) {
        if (it->second == "qcma") {
            request.usb = [](Scheduler& scheduler, UsbLog log, std::int64_t) { return std::make_unique<QcmaBridge>(scheduler, std::move(log)); };
        } else {
            const std::filesystem::path folder = it->second;
            std::error_code ec;
            if (!std::filesystem::is_directory(folder, ec))
                throw UsageError("--usb takes qcma, or a folder: there is none at " + it->second);
            request.usb = [folder](Scheduler& scheduler, UsbLog log, std::int64_t from) {
                return std::make_unique<FolderHost>(folder, scheduler, std::move(log), [from, &scheduler] {
                    return from + static_cast<std::int64_t>(scheduler.now() / 1'000'000'000'000);
                });
            };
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
    if (const auto it = options.find("scene"); it != options.end()) {
        if (it->second != "room")
            throw UsageError("--scene takes room");
        request.machine.scene = make_room();
    }
    if (options.count("window") && !options.count("max-instructions"))
        request.max_instructions = UINT64_MAX;
    if (const auto it = options.find("picture"); it != options.end())
        request.picture_file = it->second;
    if (const auto it = options.find("hdmi"); it != options.end())
        request.hdmi_file = it->second;
    if (const auto it = options.find("sound"); it != options.end())
        request.sound_file = it->second;
    if (const auto it = options.find("microphone"); it != options.end())
        request.microphone = std::make_shared<Microphone>(read_file(it->second));
    request.measure = options.count("measure") != 0;
    request.arm_fresh = options.count("arm-fresh") != 0;
    return request;
}

int run(const Options& options) {
    // With --keep-writes one run at a time has the console. The one before may still be putting it
    // to sleep, with its window closed already. The sign is a file that nothing changes.
    std::optional<HeldFile> console_is_ours;
    if (const auto it = options.find("console"); it != options.end() && options.count("keep-writes")) {
        const std::filesystem::path sign = std::filesystem::path(it->second) / "keyring.bin";
        if (std::filesystem::exists(sign))
            console_is_ours.emplace(sign, std::chrono::seconds(60), [] {
                std::printf("another run still has this console: waiting for its end\n");
                std::fflush(stdout);
            });
    }
    RunRequest request = request_from(options);
    const auto syscon = options.find("syscon");
    const bool syscon_firmware = syscon == options.end() || syscon->second == "firmware";
    if (!syscon_firmware && syscon->second != "model")
        throw UsageError("--syscon takes firmware or model");
    if (!syscon_firmware && options.count("input"))
        throw UsageError("--input needs --syscon firmware: the model has no buttons");
    if (!syscon_firmware && options.count("usb"))
        throw UsageError("--usb needs --syscon firmware");
    if (!syscon_firmware && options.count("network"))
        throw UsageError("--network needs --syscon firmware: the model has no connector");
    const auto battery = options.find("battery");
    if (!syscon_firmware && battery != options.end())
        throw UsageError("--battery needs --syscon firmware: the model has no battery");
    const std::uint64_t percent = battery == options.end() ? 0 : instruction_count("--battery", battery->second, false);
    if (percent > 100)
        throw UsageError("--battery takes a percentage, from 1 to 100");
    if (!syscon_firmware && options.count("hdmi"))
        throw UsageError("--hdmi needs --syscon firmware");
    if (!syscon_firmware && options.count("memory-stick"))
        throw UsageError("--memory-stick needs --syscon firmware");
    if (!syscon_firmware && options.count("sd-card"))
        throw UsageError("--sd-card needs --syscon firmware");
    if (!syscon_firmware && options.count("sd-adapter"))
        throw UsageError("--sd-adapter needs --syscon firmware");
    if (options.count("resume") && !syscon_firmware)
        throw UsageError("--resume needs --syscon firmware");
    if (options.count("resume") && !options.count("keep-writes"))
        throw UsageError("--resume needs --keep-writes: a sleeping system counts on what it wrote to its storage");
    request.sd_card = options.count("sd-card") != 0;
    request.gpu_model = options.count("gpu-model") != 0;
    if (options.count("sd-card") + options.count("sd-adapter") + options.count("memory-stick") > 1)
        throw UsageError("--sd-card, --sd-adapter and --memory-stick are for the same slot: it takes one of them");
    if (options.count("sd-wiring") && !options.count("sd-adapter"))
        throw UsageError("--sd-wiring needs --sd-adapter, the file with what is on the card");
    request.sd_driver = options.count("sd-driver") != 0;
    if (request.sd_driver && !options.count("sd-adapter"))
        throw UsageError("--sd-driver needs --sd-adapter, the file with what is on the card");
    if (options.count("sd-adapter")) {
        const auto wiring = options.find("sd-wiring");
        request.sd_adapter = wiring == options.end() ? SlotAdapter::kWiring : wiring->second;
        try {
            Diagnostics nobody;
            SlotAdapter(std::make_shared<MemoryBlockDevice>(1024), nobody, *request.sd_adapter);
        } catch (const std::invalid_argument& e) {
            throw UsageError(std::string("--sd-wiring: ") + e.what());
        }
    }
    if (const auto it = options.find(request.sd_card ? "sd-card" : request.sd_adapter ? "sd-adapter" : "memory-stick"); it != options.end()) {
        const bool keep = options.count("keep-writes") != 0;
        request.memory_stick = FileBlockDevice::open(it->second, keep);
        if (!keep)
            request.memory_stick = std::make_shared<ScratchBlockDevice>(request.memory_stick);
    }
    if (options.count("memory-card") && !options.count("memory-stick"))
        throw UsageError("--memory-card needs --memory-stick, the file with what is on the card");
    Console console = Console::load(need(options, "console"));
    const std::filesystem::path keys_at = key_dir(options);
    const KeysPage page = KeysPage::load(keys_at / "keys_page.txt");
    const MachineKeys keys = machine_keys_from(page);
    if (syscon_firmware)
        request.syscon = ernie_config_for(console, page);
    if (battery != options.end())
        request.syscon->battery_percent = static_cast<unsigned>(percent);
    if (syscon_firmware && options.count("keep-writes")) {
        const auto now = [] { return static_cast<std::uint64_t>(std::time(nullptr)); };
        if (console.clock())
            request.syscon->clock = console.clock()->at(now());
        request.keep_syscon = [&console, &options, now](const ErnieBoard::Memory& memory) {
            console.nvs().assign(memory.nvs.begin(), memory.nvs.begin() + kNvsSize);
            console.scratchpad() = memory.scratchpad;
            console.clock() = Console::Clock{memory.clock, now()};
            console.save_syscon(options.at("console"));
        };
    } else if (syscon_firmware && console.clock()) {
        request.syscon->clock = console.clock()->half_seconds;  // the same run every time
    }
    if (syscon_firmware && console.motion_flash().empty())
        std::printf("this console has no motion sensor chip: vitaemu-fw console motion gives it one\n");
    if (syscon_firmware)
        request.motion_flash = console.motion_flash();
    if (request.machine.scene && request.motion_flash.empty())
        throw UsageError("--scene needs --syscon firmware and a console with a motion sensor chip, which knows how it is held");
    if (options.count("keep-writes"))
        request.keep_motion = [&console, &options](ByteSpan flash) {
            console.motion_flash().assign(flash.begin(), flash.end());
            console.save_motion(options.at("console"));
        };
    try {
        request.psp_keys = KeyStore::load_sceutils_dir(keys_at.string());
    } catch (const std::runtime_error&) {
        // No sceutils files there: nothing but the PSP side's crypto engine would miss them.
    }
    request.out = [](const std::string& line) {
        std::printf("%s\n", line.c_str());
        std::fflush(stdout);
    };

    std::shared_ptr<BlockDevice> storage;
    if (options.count("image") && !options.count("pup") && !options.count("overlay")) {
        storage = FileBlockDevice::open(options.at("image"), options.count("keep-writes") != 0);
    } else if (options.count("pup") && options.count("overlay") && !options.count("image")) {
        std::vector<std::string> warnings;
        const PupImages pup = unpack_pup_to_memory(options.at("pup"), KeyStore::load_sceutils_dir(keys_at.string(), &warnings));
        for (const auto& w : warnings)
            std::fprintf(stderr, "warning: %s\n", w.c_str());
        if (!pup.report.failures.empty()) {
            for (const auto& f : pup.report.failures)
                std::fprintf(stderr, "  - %s\n", f.c_str());
            throw std::runtime_error("the update could not be unpacked completely");
        }
        if (console.installed_version() != pup.version)
            throw std::runtime_error("this console does not have that firmware installed; run vitaemu-fw install first");
        std::error_code ec;
        if (!std::filesystem::exists(options.at("overlay"), ec))
            throw std::runtime_error("no overlay file " + options.at("overlay") +
                                     "; vitaemu-fw install with --overlay creates it");
        auto base = std::make_shared<MemoryBlockDevice>(required_sectors(pup));
        const InstallResult installed = write_firmware(pup, console, keys.loader, *base);
        storage = std::make_shared<OverlayBlockDevice>(base, options.at("overlay"), base_fingerprint(installed, console));
    } else {
        throw std::runtime_error("give --image <file>, or --pup <PUP> with --overlay <file>");
    }
    if (const auto it = options.find("memory-card"); it != options.end()) {
        // The card shares a secret with the console, which is read from the console's own firmware.
        const auto seed = rmauth_seed_from_emmc(*storage, KeyStore::load_sceutils_dir(keys_at.string()));
        request.memory_card = CardAuth::from_file(seed, read_file(it->second));
    }
    if (!options.count("keep-writes"))
        storage = std::make_shared<ScratchBlockDevice>(storage);
    std::unique_ptr<Window> window;
    std::unique_ptr<Speaker> speaker;
    if (options.count("window")) {
        window = std::make_unique<Window>();
        request.picture_wanted = [&window] { return window->wants_more(); };
        request.show = [&window](const Picture& picture) { window->show(picture); };
        request.show_later = [&window](Glance picture) { window->show_later(std::move(picture)); };
        if (!request.measure)
            request.pace = [pace = Pace()](Picoseconds time) mutable {
                std::this_thread::sleep_for(pace.wait(time, std::chrono::steady_clock::now().time_since_epoch()));
            };
        if (syscon_firmware)
            request.controls = [&window] { return window->controls(); };
        speaker = std::make_unique<Speaker>();
        request.play = [&speaker](const std::vector<std::int16_t>& samples) { speaker->play(samples); };
        request.quit = [&window] { return window->closed(); };
    }
    if (!options.count("resume"))
        return run_second_loader(*storage, console, keys, request);

    const std::filesystem::path sleeps_in = options.at("resume");
    if (std::filesystem::exists(sleeps_in)) {
        try {
            request.sleeping = std::make_shared<SleepingConsole>(read_sleeping_console(sleeps_in, sleeps_over(options, console)));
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

}  // namespace

int main(int argc, char** argv) {
#ifdef _MSC_VER
    // A failure ends with a message and an exit status, never a dialog box.
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);  // nor the system's own fault box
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
        if (std::strcmp(argv[i], "--help") == 0 || std::strcmp(argv[i], "-h") == 0) {
            usage(stdout);
            return 0;
        }
        if (std::strncmp(argv[i], "--", 2) == 0 && argv[i][2] != 0) {
            const auto known = kOptions.find(argv[i] + 2);
            if (known == kOptions.end()) {
                std::fprintf(stderr, "error: unknown option %s\n", argv[i]);
                return 2;
            }
            if (!known->second) {
                options[known->first] = "";
                continue;
            }
            if (i + 1 >= argc) {
                std::fprintf(stderr, "error: %s needs a value\n", argv[i]);
                return 2;
            }
            options[argv[i] + 2] = argv[i + 1];
            i++;
        } else {
            positional.push_back(argv[i]);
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
