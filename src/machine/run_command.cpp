#include "machine/run_command.h"

#ifdef _WIN32
#include <windows.h>
#undef ERROR
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <ctime>
#include <format>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>
#include <thread>
#include <tuple>
#include <utility>

#include "boot/install.h"
#include "common/io.h"
#include "common/numbers.h"
#include "common/png.h"
#include "cpu/allegrex/allegrex.h"
#include "cpu/cortexm/cortex_m3.h"
#include "cpu/mep/mep.h"
#include "cpu/rl78/k0r.h"
#include "crypto/crypto.h"
#include "firmware/syscon_update.h"
#include "hw/board/sound_track.h"
#include "hw/devkit/pc_controller.h"
#include "hw/gpu/event_core.h"
#include "hw/gpu/usse_translator.h"
#include "hw/soc/mixer_core.h"
#include "hw/syscon/nvs_journal.h"
#include "machine/cmep_machine.h"
#include "machine/plugs.h"
#include "machine/vita_machine.h"

namespace vitaemu {

namespace {

// The processor time of this thread, which other programs change less than the time that passes.
double thread_seconds() {
#ifdef _WIN32
    FILETIME created;
    FILETIME ended;
    FILETIME kernel;
    FILETIME user;
    GetThreadTimes(GetCurrentThread(), &created, &ended, &kernel, &user);
    const auto ticks = [](const FILETIME& t) {
        return static_cast<double>(std::uint64_t{t.dwHighDateTime} << 32 | t.dwLowDateTime);
    };
    return (ticks(kernel) + ticks(user)) * 1e-7;
#else
    timespec t{};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
    return static_cast<double>(t.tv_sec) + static_cast<double>(t.tv_nsec) * 1e-9;
#endif
}

// What the check of the caches finds: each pair of places once, and how often at the end.
class CacheReports {
public:
    explicit CacheReports(std::function<void(const std::string&)> say) : say_(std::move(say)) {}
    void add(const ArmCacheCheck::Report& report) {
        all_++;
        if (known_.insert({report.what, report.reader, report.writer}).second)
            say_("cache check: " + report.text());
    }
    void finish() const {
        say_(all_ ? std::format("cache check: {} times something else than on a console, in {} different ways", all_,
                                known_.size())
                  : "cache check: everything was as on a console");
    }

private:
    std::function<void(const std::string&)> say_;
    std::set<std::tuple<ArmCacheCheck::What, ArmCacheCheck::Who, ArmCacheCheck::Who>> known_;
    std::uint64_t all_ = 0;
};

// The cost of a run by seconds of the machine's clock, against the host's.
class Meter {
public:
    std::string second(VitaMachine& vm, Picoseconds time) {
        const auto host = std::chrono::steady_clock::now();
        const double busy = thread_seconds();
        const VitaMachine::Work& work = vm.work();
        std::uint64_t arm = 0;
        std::uint64_t arm_turns = 0;
        std::uint64_t arm_clocks = 0;
        std::array<double, 4> load{};
        const auto millions = [](std::uint64_t n) { return static_cast<double>(n) / 1e6; };
        for (unsigned p = 1; p < 5; p++) {
            arm += work.instructions[p] - last_.instructions[p];
            arm_turns += work.turns[p] - last_.turns[p];
            arm_clocks += work.clocks[p] - last_.clocks[p];
            load[p - 1] = static_cast<double>(work.busy[p] - last_.busy[p]) / 1e10;
        }
        const std::array<Picoseconds, 3> worked = vm.gpu_worked();
        std::array<double, 3> gpu{};
        for (unsigned n = 0; n < 3; n++)
            gpu[n] = static_cast<double>(worked[n] - gpu_[n]) / 1e9;
        gpu_ = worked;
        const std::uint64_t motion = vm.motion() ? vm.motion()->instructions() : 0;
        const std::string text = std::format(
            "measure: {:4} s took {:7.2f} s, {:7.2f} s of this thread; ARM {:7.1f} M in {:6.2f} M turns, {:5.2f} "
            "clocks each, cores {:3.0f} {:3.0f} {:3.0f} {:3.0f} % busy, cmep {:6.1f} M in {:5.2f} M, venezia {:6.1f} M "
            "in {:5.2f} M, vip {:5.1f} M, motion {:5.1f} M; all asleep {:7.2f} ms; gpu geometry {:5.1f} ms, pixels "
            "{:6.1f} ms, "
            "transfers {:5.1f} ms",
            time / 1'000'000'000'000, std::chrono::duration<double>(host - host_).count(), busy - busy_, millions(arm),
            millions(arm_turns), arm ? static_cast<double>(arm_clocks) / static_cast<double>(arm) : 0.0, load[0],
            load[1], load[2], load[3], millions(work.instructions[0] - last_.instructions[0]),
            millions(work.turns[0] - last_.turns[0]), millions(work.instructions[5] - last_.instructions[5]),
            millions(work.turns[5] - last_.turns[5]), millions(work.instructions[6] - last_.instructions[6]),
            millions(motion - motion_), static_cast<double>(work.slept - last_.slept) / 1e9, gpu[0], gpu[1], gpu[2]);
        std::string caches;
        if (vm.arm_caches()) {
            for (unsigned n = 0; n < 4; n++) {
                caches += core_line(n, vm.arm_caches()->counts(n), waits_[n],
                                    work.instructions[n + 1] - last_.instructions[n + 1],
                                    work.clocks[n + 1] - last_.clocks[n + 1]);
                waits_[n] = vm.arm_caches()->counts(n);
            }
        }
        host_ = host;
        busy_ = busy;
        last_ = work;
        motion_ = motion;
        return text + caches;
    }
    void another_machine() {
        last_ = {};
        waits_ = {};
        gpu_ = {};
    }

private:
    // What the console's performance monitor would say of a core, by a thousand instructions.
    static std::string core_line(unsigned n, const ArmCaches::Counts& now, const ArmCaches::Counts& last,
                                 std::uint64_t instructions, std::uint64_t clocks) {
        if (instructions == 0 || clocks == 0)
            return "";
        const auto each = [&](std::uint64_t a, std::uint64_t b) {
            return static_cast<double>(a - b) * 1e3 / static_cast<double>(instructions);
        };
        const auto part = [&](std::uint64_t a, std::uint64_t b) {
            return static_cast<double>(a - b) * 100 / ArmCore::kParts / static_cast<double>(clocks);
        };
        return std::format(
            "\nmeasure:        core {}: {:6.1f} M instructions, {:6.1f} M clocks, ipc {:.3f}; for 1000 instructions "
            "l1i "
            "{:5.2f}, l1d {:5.2f}, itlb {:5.2f}, dtlb {:5.2f}, wrong branches {:5.2f}; waits for code {:4.1f} %, loads "
            "{:4.1f} %, stores {:4.1f} %",
            n, static_cast<double>(instructions) / 1e6, static_cast<double>(clocks) / 1e6,
            static_cast<double>(instructions) / static_cast<double>(clocks), each(now.code_misses, last.code_misses),
            each(now.data_misses, last.data_misses), each(now.near_code_misses, last.near_code_misses),
            each(now.near_data_misses, last.near_data_misses), each(now.mispredicted, last.mispredicted),
            part(now.code_waits, last.code_waits), part(now.load_waits, last.load_waits),
            part(now.store_waits, last.store_waits));
    }

    std::array<ArmCaches::Counts, 4> waits_{};
    std::chrono::steady_clock::time_point host_ = std::chrono::steady_clock::now();
    double busy_ = thread_seconds();
    VitaMachine::Work last_;
    std::array<Picoseconds, 3> gpu_{};
    std::uint64_t motion_ = 0;  // the chip outlives a machine
};

std::string memory_hash(const VitaMachine& vm) {
    Bytes hashes;
    for (const ByteSpan memory : vm.memory()) {
        const Bytes one = sha256(memory);
        hashes.insert(hashes.end(), one.begin(), one.end());
    }
    std::string text;
    const Bytes all = sha256(hashes);
    for (unsigned n = 0; n < 8; n++)
        text += hex_number(all[n], 2).substr(2);
    return text;
}
}  // namespace

namespace {
const char* headphones_text(Jack jack) {
    switch (jack) {
    case Jack::empty: return "headphones: they are out";
    case Jack::headset: return "headphones: a headset is in";
    default: return "headphones: they are in";
    }
}

// What the run has for the memory card slot.
const char* slot_name(const RunRequest& request) {
    if (request.sd_adapter)
        return "sd adapter";
    return request.sd_card ? "sd card" : "memory stick";
}

// The names in a list with commas.
std::vector<std::string> names_in(const std::string& list) {
    std::vector<std::string> out;
    for (std::size_t start = 0; start <= list.size();) {
        const std::size_t comma = std::min(list.find(',', start), list.size());
        if (comma != start)
            out.push_back(list.substr(start, comma - start));
        start = comma + 1;
    }
    return out;
}
}  // namespace

std::vector<Channel> parse_trace_channels(const std::string& list) {
    static const std::map<std::string, Channel> channels{
        {"mmio", Channel::Mmio},     {"uart", Channel::Uart},   {"mailbox", Channel::Mailbox}, {"emmc", Channel::Emmc},
        {"syscon", Channel::Syscon}, {"event", Channel::Event}, {"arm", Channel::Arm},         {"irq", Channel::Irq},
        {"cp", Channel::Cp},         {"net", Channel::Net},
    };
    std::vector<Channel> out;
    for (const std::string& name : names_in(list)) {
        const auto it = channels.find(name);
        if (it == channels.end()) {
            throw std::invalid_argument("unknown trace channel \"" + name +
                                        "\": use mmio, uart, mailbox, emmc, syscon, event, arm, irq, cp or net");
        }
        out.push_back(it->second);
    }
    return out;
}

RunRequest::Interpreted parse_interpreted(const std::string& list) {
    RunRequest::Interpreted out;
    for (const std::string& name : names_in(list)) {
        const bool all = name == "all";
        const bool mep = name == "mep";
        const bool syscon = name == "syscon";
        const bool mixers = name == "mixers";
        const bool motion = name == "motion";
        const bool psp = name == "psp";
        const bool gpu = name == "gpu";
        if (!(all || mep || syscon || mixers || motion || psp || gpu)) {
            throw std::invalid_argument("unknown processor \"" + name +
                                        "\": use mep, syscon, mixers, motion, psp, gpu or all");
        }
        out.mep |= all || mep;
        out.syscon |= all || syscon;
        out.mixers |= all || mixers;
        out.motion |= all || motion;
        out.psp |= all || psp;
        out.gpu |= all || gpu;
    }
    return out;
}

namespace {
std::string date_text(std::uint32_t seconds) {
    using std::chrono::days, std::chrono::floor, std::chrono::hh_mm_ss, std::chrono::sys_days, std::chrono::sys_seconds,
        std::chrono::year_month_day;
    const sys_seconds time{std::chrono::seconds(seconds)};
    const auto day = floor<days>(time);
    const year_month_day date{day};
    const hh_mm_ss clock{time - day};
    return std::format("{:04}-{:02}-{:02} {:02}:{:02}:{:02} UTC", int(date.year()), unsigned(date.month()),
                       unsigned(date.day()), clock.hours().count(), clock.minutes().count(), clock.seconds().count());
}

Picture black(unsigned width, unsigned height) {
    return {width, height, std::vector<std::uint32_t>(std::size_t{width} * height, 0xFF00'0000)};
}
// What a monitor shows without a signal.
void black_picture(Picture& out) { out = black(1280, 720); }
}  // namespace

unsigned parse_progress_code(const std::string& text) {
    const bool hex = marked_as_hex(text);
    const auto code = hex ? read_hex<std::uint8_t>(text) : read_number<std::uint8_t>(text);
    if (!code || text.size() > (hex ? 5 : 3))
        throw std::invalid_argument("\"" + text + "\" is not a progress code: one byte, written as 0x83 or 131");
    return *code;
}

SysconInputs syscon_inputs_for(const Console& console, const MachineKeys& keys) {
    SysconInputs in;
    in.nvs = console.nvs();
    in.scratchpad = console.scratchpad();
    in.keyset_b = keys.syscon_b;
    in.keyset_f = keys.syscon_f;
    return in;
}

ErnieConfig ernie_config_for(const Console& console, const KeysPage& page) {
    if (console.syscon_update().empty()) {
        throw FormatError(
            "this console has no syscon firmware: install its update again with vitaemu-fw install, "
            "or run with --syscon model");
    }
    ErnieConfig config;
    const std::uint32_t board = syscon_update_header(console.syscon_update()).hardware_info;
    config.flash = syscon_flash_image(decrypt_syscon_update(console.syscon_update(), page.syscon_update_key(board)));
    const Bytes journal = make_nvs_journal(console.nvs(), factory_own_nvs(), nvs_layout_of(config.flash));
    std::ranges::copy(journal, config.flash.begin() + kNvsJournalBase);
    config.scratchpad = console.scratchpad();
    return config;
}

int run_second_loader(BlockDevice& storage, const Console& console, const MachineKeys& keys,
                      const RunRequest& request) {
    MepCpu::translated_by_default = !request.interpreted.mep;
    K0rCpu::translated_by_default = !request.interpreted.syscon;
    MixerCore::translated_by_default = !request.interpreted.mixers;
    CortexM3::translated_by_default = !request.interpreted.motion;
    Allegrex::translated_by_default = !request.interpreted.psp;
    EventCore::translated_by_default = UsseMachine::translated_by_default = PdsProgram::together_by_default =
        !request.interpreted.gpu;
    if (request.arm_slice && *request.arm_slice == 0)
        throw std::invalid_argument("--arm-slice takes a number of instructions, at least 1");
    const auto say = [&](const std::string& line) {
        if (request.out)
            request.out(line);
    };
    if (request.cache_check && !request.arm_caches)
        throw std::invalid_argument("the check of the caches needs the caches");
    if ((!request.input.empty() || request.controls) && !request.syscon)
        throw std::invalid_argument("the syscon's model has no buttons: use its firmware");
    if (request.internet && console.imported() && !request.imported_online) {
        throw std::invalid_argument(
            "this console has the identity of a real one: it goes on the internet only with --network-imported");
    }
    if (!request.usb_devices.empty() && !request.syscon)
        throw std::invalid_argument("a USB device needs the syscon's firmware, which looks at the connector");
    if (request.network && !request.syscon)
        throw std::invalid_argument("the syscon's model has no connector for the network's adapter: use its firmware");
    if (request.hdmi && !request.syscon)
        throw std::invalid_argument("the monitor needs the syscon's firmware");
    if (request.memory_stick && !request.syscon)
        throw std::invalid_argument("the memory stick needs the syscon's firmware");
    if (request.sd_adapter && (request.sd_card || request.memory_card || !request.memory_stick))
        throw std::invalid_argument("the SD card on the adapter needs a file, and the slot takes one card");
    if (request.sd_card && (request.memory_card || !request.memory_stick))
        throw std::invalid_argument("the SD card needs a file, and is no memory card of the Vita's");
    if (request.memory_card && !request.memory_stick)
        throw std::invalid_argument("the memory card has nothing on it: it needs a memory stick's file");
    // Made to do as a PS TV does, the kit does not hear its own buttons. Without another PC on its cable
    // there is one that has a controller, and what is held here is held on that.
    if (request.machine.two_threads && (request.arm_caches || request.arm_watch || request.arm_fresh))
        throw std::invalid_argument("--two-threads does not go with --arm-caches, --arm-watch or --arm-fresh");
    std::shared_ptr<CpNetwork> kit = request.kit;
    if (console.plays_ps_tv()) {
        if (!kit)
            kit = std::make_shared<PcController>(say);
        say(request.kit ? "controller: the kit does as a PS TV and does not hear its own buttons; the PC on --kit-port "
                          "has to press them"
                        : "controller: the kit does as a PS TV; the buttons and sticks come from a controller on a PC");
    }
    Plugs plugs(request.usb != nullptr, request.network != nullptr && !request.wifi, request.hdmi,
                request.memory_stick != nullptr);
    plugs.check(request.input);
    MachineOptions options = request.machine;
    if (request.arm_slice)
        options.arm_slice = *request.arm_slice;
    options.arm_fresh = options.arm_fresh || request.arm_fresh;
    options.diagnostics = std::make_shared<Diagnostics>();
    Diagnostics& diag = *options.diagnostics;
    diag.set_sink([&](const std::string& line) { say("  " + line); });
    for (Channel channel : request.trace)
        diag.enable(channel, true);
    const auto traced = [&](Channel c) { return std::ranges::find(request.trace, c) != request.trace.end(); };

    std::unique_ptr<NetLink> network;
    if (request.network) {
        network = request.network(
            say, [&diag](const std::string& line) { diag.event(Channel::Net, line); },
            [&diag](const std::string& why) { diag.stop("network", why); });
    }
    // An address of its own for each console, always the same: one that nobody was given
    // (bit 1 of the first byte), of a single station (bit 0 clear).
    const NetAdapter::Mac mac = [&] {
        Bytes from = console.fingerprint();
        for (const char c : std::string("network adapter"))
            from.push_back(static_cast<std::uint8_t>(c));
        const Bytes digest = sha256(from);
        NetAdapter::Mac out;
        std::copy_n(digest.begin(), out.size(), out.begin());
        out[0] = static_cast<std::uint8_t>((out[0] | 2) & ~1);
        return out;
    }();

    CacheReports cache_reports(say);
    std::shared_ptr<ArmWaits> arm_waits;
    if (request.arm_waits) {
        arm_waits = std::make_shared<ArmWaits>();
        if (!request.arm_caches || std::filesystem::exists(*request.arm_waits))
            arm_waits->load(*request.arm_waits);
    }
    // The console can switch itself off and on. Each time the SoC gets its power there is a new
    // machine; what goes on is the storage, the syscon and the time.
    std::unique_ptr<VitaMachine> on;
    struct LetGo {
        CpNetwork* kit;
        Debugger* debugger;
        LetGo(CpNetwork* network, Debugger* looks) : kit(network), debugger(looks) {}
        LetGo(const LetGo&) = delete;
        LetGo& operator=(const LetGo&) = delete;
        LetGo(LetGo&&) = delete;
        LetGo& operator=(LetGo&&) = delete;
        ~LetGo() {
            if (kit)
                kit->detached();
            if (debugger)
                debugger->detached();
        }
    } let_go{kit.get(), request.debugger.get()};  // before the machine goes, however the run ends
    Picoseconds before = 0;                       // from the first start to the last one, or to now while it is off
    bool is_off = false;
    const auto time = [&] { return is_off ? before : before + on->scheduler.now(); };
    std::uint64_t instructions_before = 0;
    const auto instructions = [&] {
        std::uint64_t all = 0;
        for (unsigned p = 0; p < 5; p++)
            all += p ? on->core(p - 1).instructions() : on->cmep.cpu.instructions();
        return all;
    };

    // The user wants to leave: when the console's power button is pressed for that. Once: while it
    // goes to sleep, on its own from the lock screen too, another press would wake it.
    std::optional<Picoseconds> leaving;
    Picoseconds started = 0;  // the last time the SoC was let go
    bool woken = false;       // and it was after a sleep
    SoundTrack track;
    std::unique_ptr<SoundFile> sound_file;
    if (request.sound_file)
        sound_file = std::make_unique<SoundFile>(*request.sound_file);
    const auto listen = [&](Picoseconds until) {
        if (!sound_file && !request.play)
            return;
        const std::vector<std::int16_t> samples = track.take(until);
        if (sound_file)
            sound_file->add(samples);
        if (request.play && !leaving)
            request.play(samples);
    };
    // A piece is known once it is over, so the track is taken as it was this long ago.
    constexpr Picoseconds kLongestPiece = 1'000'000'000'000;
    // The firmware sleeps 16 s after the button. It passes over it for 3 s after it woke. Before its
    // shell is ready, after 19 s, it does take it, but its drivers do not come back from such a sleep
    // (docs/hardware/board-power.md).
    constexpr Picoseconds kGoingToSleep = 60'000'000'000'000;
    constexpr Picoseconds kStarting = 24'000'000'000'000;
    constexpr Picoseconds kWakingUp = 5'000'000'000'000;
    // Just after the SoC went off, for 0.4 s, the syscon does not hear its button.
    constexpr Picoseconds kDeafAfterwards = 1'000'000'000'000;
    constexpr Picoseconds kWaking = 5'000'000'000'000;
    constexpr Picoseconds kComingToRest = 5'000'000'000'000;
    constexpr Picoseconds kBeat = 16'666'666'667;
    constexpr Picoseconds kLastPictures = 40'000'000'000;  // more than two of any screen here
    std::size_t step = 0;
    Controls user;
    user.network_adapter = plugs.network_at_first();
    user.hdmi_cable = plugs.hdmi_at_first();
    user.memory_stick = plugs.stick_at_first();
    const auto take_input = [&] {
        Controls next = user;
        while (step < request.input.size() && request.input[step].at <= time())
            next = request.input[step++].controls;
        if (request.controls && step == request.input.size()) {
            const Controls keys = request.controls();
            const Controls was = std::exchange(next, keys);
            next.usb_cable = was.usb_cable;  // the keys move them from where the steps left them
            next.network_adapter = was.network_adapter;
            next.charger = was.charger;
            next.battery = was.battery;
            next.hdmi_cable = was.hdmi_cable;
            next.memory_stick = was.memory_stick;
            next.jack = was.jack;
            if (const std::string why = plugs.press(keys, next); !why.empty())
                say(why);
        }
        if (leaving) {  // pressed for a fifth of a second
            next = user;
            next.buttons = time() >= *leaving && time() - *leaving < 200'000'000'000 ? button::power : 0;
        }
        if (!request.controller)
            next.buttons = button::on_handheld(next.buttons);
        if (next.network_adapter != user.network_adapter)
            say(next.network_adapter ? "network: the adapter is in" : "network: the adapter is out");
        if (next.charger != user.charger)
            say(next.charger ? "charger: it is in" : "charger: it is out");
        if (next.hdmi_cable != user.hdmi_cable)
            say(next.hdmi_cable ? "hdmi: the cable is in" : "hdmi: the cable is out");
        if (next.jack != user.jack)
            say(headphones_text(next.jack));
        if (next.memory_stick != user.memory_stick) {
            if (next.memory_stick && request.memory_stick)
                request.memory_stick->goes_in();
            say(std::string(slot_name(request)) + (next.memory_stick ? ": it is in" : ": it is out"));
        }
        if (next != user)
            on->set_controls(user = next);
        if (kit)
            kit->controls(user);
    };
    Meter meter;
    Picture shown;  // kept from one frame to the next: it is 2 MB
    const auto picture_wanted = [&] {
        return request.show && !leaving && (!request.picture_wanted || request.picture_wanted());
    };
    const auto monitor_wanted = [&] {
        return request.hdmi && request.show_later && request.monitor_wanted && request.monitor_wanted();
    };
    // A panel that gets no more pictures is dark, while the window would go on showing the last one.
    std::optional<Picoseconds> last_picture;  // none: it is dark
    const auto go_dark = [&] {
        if (std::exchange(last_picture, std::nullopt) && request.show && !leaving && !monitor_wanted())
            request.show(black(960, 544));
    };
    bool time_is_up = false;
    bool two_threads = false;  // as it was said last
    // The communication processor goes on while the console is off. It says the time when the
    // console first gets its power; a restart finds what it said then (docs/STANDINS.md).
    CpClock cp_clock = request.machine.cp_clock;
    std::uint32_t cp_ahead = 0;  // seconds from the first start to this machine's
    const std::uint32_t told_time = cp_clock.seconds + cp_clock.difference;

    const auto switch_on = [&](std::unique_ptr<ErnieBoard> syscon, std::unique_ptr<MotionBoard> motion,
                               KeptMemory kept) {
        const LoadedLoader loader = run_stage0(storage, console, keys.loader);
        if (on) {
            cp_clock = on->cp_clock();
            cp_clock.seconds -= cp_ahead;
            options.cp_firmware = on->cp_firmware();
        }
        if (kit)
            kit->detached();
        if (request.debugger)
            request.debugger->detached();
        on.reset();  // its memory, before there is another
        started = before;
        woken = kept.dram != nullptr;
        cp_ahead = static_cast<std::uint32_t>(before / 1'000'000'000'000);
        options.cp_clock = cp_clock;
        options.cp_clock.seconds += cp_ahead;
        options.kept = std::move(kept);
        on = std::make_unique<VitaMachine>(options);
        options.kept = {};
        is_off = false;
        meter.another_machine();
        machine_stage0(on->cmep, Stage0Inputs{console, keys, loader, request.swap_smi_modulus});
        on->first_loader = [&keys](CmepMachine& m) { machine_stage0_reload(m, keys); };
        on->cmep.attach_emmc(storage);
        if (request.psp_keys)
            on->psp().set_keys(*request.psp_keys, console.fingerprint());
        if (syscon) {
            on->attach_ernie(std::move(syscon));
        } else if (request.syscon) {
            ErnieConfig config = *request.syscon;
            config.device_times = request.device_times;
            if (!console.from_shop())
                Console::give_cp_words(config.scratchpad, told_time, cp_clock.seconds);
            if (kit)
                Console::set_switch(config.scratchpad, kKitPortSwitch, true);
            on->attach_ernie(std::move(config));
        } else {
            SysconInputs inputs = syscon_inputs_for(console, keys);
            if (!console.from_shop())
                Console::give_cp_words(inputs.scratchpad, told_time, cp_clock.seconds);
            if (kit)
                Console::set_switch(inputs.scratchpad, kKitPortSwitch, true);
            on->cmep.attach_syscon(std::move(inputs));
        }
        if (!motion && !request.motion_flash.empty() && request.syscon)
            motion = std::make_unique<MotionBoard>(request.motion_flash, on->cmep.diag);
        if (motion)
            on->attach_motion(std::move(motion));
        if (kit)
            on->attach_kit(*kit);
        if (request.usb) {
            on->attach_usb(request.usb(on->scheduler, say, std::int64_t{cp_clock.seconds} + cp_ahead), say);
            on->set_usb_cable(user.usb_cable);  // it stays in over a restart
        }
        on->set_jack(user.jack);  // and so do the headphones
        if (request.gpu_model)
            on->model_gpu_microkernel();
        if (request.mixer_model)
            on->model_mixers();
        if (request.arm_caches)
            on->time_arm_caches();
        if (request.cache_check)
            on->check_arm_caches([&](const ArmCacheCheck::Report& report) { cache_reports.add(report); });
        if (arm_waits)
            on->have_arm_waits(arm_waits);
        if (request.arm_watch)
            on->watch_arm();
        if (request.bus_errors)
            on->report_bus_errors();
        if (request.device_times)
            on->time_devices();
        if (request.media_times)
            on->time_media();
        if (request.psp_times)
            on->time_psp();
        if (request.psp_exact)
            on->exact_psp();
        if (request.hdmi) {
            on->attach_hdmi(request.pretend_hdcp);
            on->set_hdmi_cable(user.hdmi_cable);
        }
        if (request.controller)
            on->attach_controller();
        if (!request.wifi_rom.empty()) {
            on->attach_radio(request.wifi_rom, network.get(), request.wifi_password);
        } else if (request.wifi) {
            on->attach_wifi(mac, network.get(), request.wifi_password);
        }
        if (request.keyboard)
            on->attach_keyboard();
        if (request.memory_stick) {
            if (request.memory_card) {
                on->attach_memory_card(request.memory_stick, *request.memory_card);
            } else if (request.sd_adapter) {
                on->attach_sd_adapter(request.memory_stick, *request.sd_adapter, request.sd_driver);
            } else if (request.sd_card) {
                on->attach_sd_card(request.memory_stick);
            } else {
                on->attach_memory_stick(request.memory_stick);
            }
            on->set_memory_stick(user.memory_stick);
        }
        if (request.retail_network)
            on->let_network_drivers_in();
        if (network && !request.wifi) {
            on->attach_network(*network, mac, request.usb_hub, request.network_adapter);
            on->set_controls(user);  // and so does the adapter
        }
        if (!request.usb_devices.empty()) {
            for (const auto& [port, make] : request.usb_devices)
                on->plug_usb(port, make(on->scheduler, say));
            on->set_controls(user);  // the connector may have one
        }
        say("stage 0: second_loader passed the first loader's checks; " + std::to_string(loader.body.size()) +
            " bytes at 00040000");
        if (before == 0)
            say("the communication processor's clock is at " + date_text(told_time));

        // Events are always shown, each with the processor that caused it; with their trace
        // channel on they arrive through the sink, tagged the same way (CmepMachine::event).
        on->cmep.on_event = [&](const MachineEvent& e) {
            if (!traced(e.kind == "uart" ? Channel::Uart : Channel::Event))
                say(e.source + ": " + e.kind + ": " + e.text);
        };
        // What a core says of itself begins "core N: "; here it is tagged as its events are.
        // With nobody to hear it, it is not even put into words.
        if (!traced(Channel::Irq))
            on->gic().on_trace = nullptr;
        for (unsigned n = 0; n < 4 && traced(Channel::Arm); n++) {
            on->core(n).on_trace = [&diag, n](const std::string& what) {
                const std::string own = "core " + std::to_string(n) + ": ";
                diag.event(Channel::Arm,
                           "arm" + std::to_string(n) + ": " + (what.starts_with(own) ? what.substr(own.size()) : what));
            };
        }
        if (sound_file || request.play) {
            on->on_sound =
                on->on_hdmi_sound = [&](Picoseconds from, ByteSpan samples) { track.add(before + from, samples); };
        }
        if (request.microphone)
            on->microphone = [&](Picoseconds at) { return request.microphone->at(before + at); };
        // The files get the picture that was on its way last. Kept only near the end, if that is
        // known: before, nobody asks for it.
        if (request.picture_file || request.hdmi_file) {
            on->keep_pictures_from =
                std::max(request.time_limit.value_or(0), before + kLastPictures) - before - kLastPictures;
        }
        const auto give_up = [&] {
            say("it did not go to sleep");
            on->end_run();
        };
        if (leaving)
            on->scheduler.schedule(*leaving + kGoingToSleep - std::min(before, *leaving + kGoingToSleep), give_up);
        const auto look_at_threads = [&] {
            if (!options.two_threads)
                return;
            if (const bool now = on->on_two_threads(); std::exchange(two_threads, now) != now) {
                say(now ? "two threads: core 1 has one of its own, and this run is like no other one from here on"
                        : "two threads: one again");
            }
            on->set_two_threads((request.two_threads_from && time() >= *request.two_threads_from) !=
                                (request.two_threads_turned && request.two_threads_turned()));
        };
        if (options.two_threads && request.two_threads_from) {
            on->scheduler.schedule(*request.two_threads_from - std::min(before, *request.two_threads_from),
                                   look_at_threads);
        }
        // What the user does is looked at with each picture.
        const auto look = [&, give_up, look_at_threads] {
            look_at_threads();
            if (request.pace && !leaving)
                request.pace(time());
            if (time() > kLongestPiece)
                listen(time() - kLongestPiece);
            if (!leaving && request.quit && request.quit()) {
                if (request.keep_sleeping && (woken || time() - started >= kStarting)) {
                    say("the console is put to sleep");
                    leaving = std::max(time(), started + kWakingUp);
                    on->scheduler.schedule(kGoingToSleep, give_up);
                } else {
                    if (request.keep_sleeping)
                        say("the console is still starting: it ends, and does not sleep until the next run");
                    on->end_run();
                }
            }
            take_input();
        };
        on->on_picture = [&, look] {
            last_picture = time();
            look();
            if (picture_wanted()) {
                if (monitor_wanted()) {
                    if (on->hdmi_dark())  // otherwise it has its own beat
                        request.show_later(black_picture);
                } else if (Glance it; request.show_later && on->glance(it)) {
                    request.show_later([it = std::move(it)](Picture& out) { it.draw(out); });
                } else if (on->picture(shown)) {
                    request.show(shown);
                }
            }
        };
        on->on_monitor_picture = [&, unknown_there = std::make_shared<std::atomic<bool>>(false)] {
            if (!monitor_wanted() || !picture_wanted() || on->hdmi_dark())
                return;
            if (unknown_there->exchange(false))  // from the thread that draws
                on->hdmi_picture(shown);         // which says what it is
            request.show_later([draw = on->hdmi_later(), unknown_there](Picture& out) {
                if (draw(out))
                    return;
                *unknown_there = true;
                black_picture(out);
            });
        };
        if (request.controller) {  // a PS TV has no panel, and its monitor may be dark
            const auto beat = std::make_shared<std::function<void()>>();
            *beat = [&, look, again = std::weak_ptr(beat)] {
                look();
                if (const auto next = again.lock())
                    on->scheduler.schedule(kBeat, [next] { (*next)(); });
            };
            on->scheduler.schedule(kBeat, [beat] { (*beat)(); });
        }
        if (request.debugger) {
            request.debugger->quit = request.quit;
            request.debugger->attached(*on);
        }
        if (request.time_limit) {
            on->scheduler.schedule(*request.time_limit - std::min(before, *request.time_limit), [&] {
                time_is_up = true;
                on->end_run();
            });
        }
        if (request.measure || request.pace) {
            on->on_second = [&] {
                if (request.measure)
                    say(meter.second(*on, time()));
                if (request.pace && !leaving)
                    request.pace(time());
                constexpr Picoseconds kDark = 500'000'000'000;
                if (last_picture && time() - *last_picture >= kDark)
                    go_dark();
            };
        }
    };
    bool reached_last_known = false;
    // Its syscon goes on where it was, a little later on its clock, and somebody presses its button.
    const auto wake = [&](SleepingConsole it) {
        const auto same = [](const std::shared_ptr<Ram>& ram, std::size_t size) {
            return (ram ? ram->bytes().size() : 0) == size;
        };
        if (!same(it.memory.dram, options.dram_bytes) || !same(it.memory.dram2, options.dram2_bytes) ||
            !same(it.memory.video_ram, armmap::video_ram_size))
            throw FormatError("it has another memory");
        const std::uint32_t slept = cp_clock.seconds - std::min(cp_clock.seconds, it.cp_clock.seconds);
        ErnieConfig config = *request.syscon;
        config.device_times = request.device_times;
        auto syscon = std::make_unique<ErnieBoard>(std::move(config), it.syscon, diag);
        const Picoseconds start = syscon->now();
        syscon->set_controls(user);
        syscon->run_until(start + kDeafAfterwards);
        syscon->press_power();
        if (!VitaMachine::wait_for_soc(*syscon, diag, kWaking))
            throw FormatError("its syscon does not switch it on");
        syscon->time_passes(2 * slept);  // only now: an alarm that is over would have been before the button
        before = syscon->now() - start;
        cp_clock.difference = it.cp_clock.difference;
        say("the console has slept for " + std::to_string(slept) + " s and wakes");
        reached_last_known = true;
        switch_on(std::move(syscon), nullptr, std::move(it.memory));
    };
    // The SoC is in reset. True once the syscon has let it go: at once for a restart, or
    // when somebody presses the button.
    const auto stays_off = [&] {
        constexpr Picoseconds kEach = 1'000'000'000'000 / 60;
        constexpr Picoseconds kPatience = 5'000'000'000'000;
        before = time();
        is_off = true;
        go_dark();
        say(on->kept_memory().dram ? "the console sleeps: the syscon put the SoC into reset, its memory keeps its power"
                                   : "the syscon put the SoC into reset");
        for (Picoseconds off = 0, idle = 0;;) {
            const std::size_t step_before = step;
            take_input();
            if (step != step_before)
                idle = 0;
            const Picoseconds start = on->ernie()->now();
            const bool back = on->stay_off(kEach);
            const Picoseconds passed = on->ernie()->now() - start;
            before += passed;
            off += passed;
            idle += passed;
            if (diag.stopped())
                return false;
            if (back) {
                say("the syscon let the SoC go again after " + std::to_string(off / 1'000'000'000) + " ms");
                return true;
            }
            if (request.time_limit && before >= *request.time_limit) {
                time_is_up = true;
                return false;
            }
            if (request.quit && request.quit())
                return false;
            if (!request.controls && step == request.input.size() && idle >= kPatience)
                return false;  // there is nobody who could switch it on
            if (request.pace && !leaving) {
                request.pace(before);
            } else if (request.controls) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1000 / 60));
            }
        }
    };

    // Whether the loaders have come to the end of what this build knows of them. A console
    // that wakes does not go through them again.
    const auto booted = [&] {
        const auto& events = on->cmep.events();
        return std::ranges::any_of(events, [](const MachineEvent& e) {
            return e.kind == "progress" && e.source == "arm0" && number_of(e) == kLastKnownProgress;
        });
    };
    // What is kept of a console that sleeps. It may be in the middle of something small.
    const auto keep = [&] {
        Controls nothing;
        nothing.battery = user.battery;
        on->ernie()->set_controls(nothing);
        const Picoseconds give_up = on->ernie()->now() + kComingToRest;
        for (;;) {
            try {
                CpClock clock = on->cp_clock();
                clock.seconds += static_cast<std::uint32_t>(before / 1'000'000'000'000) - cp_ahead;
                request.keep_sleeping({on->kept_memory(), on->ernie()->state(), clock});
                say("the console sleeps until the next run");
                return;
            } catch (const NotAtRest& e) {
                if (on->ernie()->now() >= give_up || on->stay_off(1'000'000'000) || diag.stopped()) {
                    say(std::string("the sleeping console was not kept: ") + e.what());
                    return;
                }
            }
        }
    };

    if (request.sleeping && request.sleeping->memory.dram) {
        try {
            wake(std::exchange(*request.sleeping, {}));
        } catch (const FormatError& e) {
            say(std::string("the sleeping console does not wake, and the console starts: ") + e.what());
        }
    }
    if (!on)
        switch_on(nullptr, nullptr, {});
    take_input();  // what is held as the console is switched on: its syscon looks at once
    VitaMachine::End end;
    for (;;) {
        end = on->run(request.max_instructions - instructions_before, request.until);
        if (end != VitaMachine::End::PoweredOff || !stays_off())
            break;
        instructions_before += instructions();
        KeptMemory kept = on->kept_memory();
        reached_last_known = kept.dram && (reached_last_known || booted());
        std::unique_ptr<MotionBoard> motion = on->take_motion();
        switch_on(on->take_ernie(), std::move(motion), std::move(kept));
        if (instructions_before >= request.max_instructions) {
            end = VitaMachine::End::Budget;
            break;
        }
    }
    if (end == VitaMachine::End::PoweredOff && request.keep_sleeping && !diag.stopped() && on->kept_memory().dram)
        keep();
    VitaMachine& vm = *on;
    CmepMachine& machine = vm.cmep;
    if (end == VitaMachine::End::PoweredOff && time_is_up)
        end = VitaMachine::End::Ended;
    listen(time());
    if (const std::string heard = vm.sd_adapter() ? vm.sd_adapter()->report() : std::string(); !heard.empty())
        say("sd adapter: " + heard);
    if (request.measure) {
        say(meter.second(vm, time()));
        if (const auto made = UsseTranslator::made(); made.programs) {
            say("measure: " + std::to_string(made.programs) + " shader programs translated, " +
                std::to_string(made.bytes / 1024) + " KB");
        }
        say("measure: memory " + memory_hash(vm));
    }

    const std::uint64_t on_cmep = machine.cpu.instructions();
    std::uint64_t on_arm = 0;
    for (unsigned n = 0; n < 4; n++)
        on_arm += vm.core(n).instructions();
    std::string count = std::to_string(on_cmep + on_arm) + " instructions";
    std::string where = "cmep pc " + hex_digits(machine.cpu.pc());
    if (vm.arm_released() || on_arm != 0) {
        count += " (" + std::to_string(on_cmep) + " on the Cmep, " + std::to_string(on_arm) + " on the ARM cores)";
    }
    // The progress codes shown, by whichever processor.
    reached_last_known = reached_last_known || booted();
    bool reached_until = false;
    std::string last_code = "no progress code was shown";
    for (const MachineEvent& e : machine.events()) {
        if (e.kind != "progress")
            continue;
        reached_until = reached_until || (request.until && number_of(e) == request.until);
        last_code = "the last progress code shown was " + e.text + ", by " + e.source;
    }
    // second_loader's last act (docs/boot/second-loader.md): it ORs 0x604 into the
    // mailbox word to release the ARM, or 0x608 to hold it. Failure anywhere wins.
    const bool released = vm.second_loader_released();
    const bool held = vm.second_loader_held();
    // A stop after the last code this build is known to reach is where the model ends,
    // not a failure of the run.
    const bool beyond = !request.until && !held && reached_last_known;

    std::string how;  // the ending, for the last line
    switch (end) {
    case VitaMachine::End::Reached: how = "the run ended there"; break;
    case VitaMachine::End::Budget:
        say("still running after " + count + " (" + where + (on_arm ? ", " + vm.where() : "") +
            "); raise --max-instructions to go on");
        how = "still running at the instruction limit";
        break;
    case VitaMachine::End::Ended:
        say(std::string(time_is_up ? "still running at the time limit" : "ended by the user") + " after " + count +
            " (" + where + (on_arm ? ", " + vm.where() : "") + ")");
        how = time_is_up ? "still running at the time limit" : "the user ended the run";
        break;
    case VitaMachine::End::PoweredOff:
        say(diag.stopped() ? "stopped while the SoC was off: " + diag.report().kind + ": " + diag.report().detail
                           : "the console is off, after " + count);
        how = diag.stopped() ? "the run stopped" : "the console switched itself off";
        break;
    case VitaMachine::End::Asleep:
        say("every processor is asleep after " + count + " (" + where + ", mailbox word " +
            hex_digits(machine.mailbox().to_arm()) + "); " + vm.where());
        how = "every processor is asleep";
        break;
    case VitaMachine::End::Stopped: {
        const StopReport& report = machine.diag.report();
        const std::string what = report.kind + " at pc " + hex_digits(report.pc) + ": " + report.detail;
        say(beyond ? "stopped beyond what this build models: " + what + ", after " + count
                   : "stopped after " + count + ": " + what);
        if (!report.recent.empty()) {
            say("last device accesses:");
            for (const MmioRecord& record : report.recent)
                say("  " + machine.diag.describe(record));
        }
        how = beyond ? "then it stopped, beyond what this build models" : "the run stopped";
        break;
    }
    }
    if (request.cache_check)
        cache_reports.finish();
    if (arm_waits && request.arm_caches) {
        arm_waits->learn();
        const auto mean = [&](bool privileged) {
            const ArmWaits::Mean m = arm_waits->all(privileged);
            const std::uint64_t parts = std::max<std::uint64_t>(m.ran, 1) * ArmCore::kParts;
            return std::format("{:.2f}", static_cast<double>(m.waited) / static_cast<double>(parts));
        };
        try {
            arm_waits->save(*request.arm_waits);
            say("what the ARM cores waited for is in " + request.arm_waits->string() + ": " +
                std::to_string(arm_waits->size()) + " instructions, for a mean of " + mean(false) +
                " clocks in programs and " + mean(true) + " in the kernel");
        } catch (const std::runtime_error& e) {
            say(std::string("what the ARM cores waited for was not kept: ") + e.what());
        }
    }
    if (request.sound_file)
        say("what was played is in " + request.sound_file->string());
    if (request.picture_file) {
        Picture picture;
        if (vm.picture(picture)) {
            write_file(*request.picture_file, png_file(picture.width, picture.height, picture.pixels));
            say("the panel's picture is in " + request.picture_file->string());
        } else {
            say("the panel shows nothing: no picture was written");
        }
    }
    if (request.hdmi && request.hdmi_file) {
        Picture picture;
        if (vm.hdmi_picture(picture)) {
            write_file(*request.hdmi_file, png_file(picture.width, picture.height, picture.pixels));
            say("the monitor's picture is in " + request.hdmi_file->string());
        } else {
            say(std::string("the monitor is dark, no picture was written: ") +
                (vm.hdmi_dark() ? vm.hdmi_dark() : "nothing is sent to the transmitter"));
        }
    }
    if (const MotionBoard* motion = on->motion(); motion && motion->flash_written() && request.keep_motion)
        request.keep_motion(motion->flash());
    if (const std::uint32_t version = on->cp_firmware(); version != request.machine.cp_firmware && request.keep_cp)
        request.keep_cp(version);
    if (request.keep_syscon) {
        if (const auto syscon = on->take_ernie()) {
            try {
                request.keep_syscon(syscon->memory());
            } catch (const FormatError& e) {
                say(std::string("the syscon's settings and clock were not kept: ") + e.what());
            }
        }
    }
    if (released && !held) {
        say("second_loader reported success: the ARM is released to run the kernel boot loader");
    } else if (!held && end == VitaMachine::End::Asleep) {
        say("the loader went to sleep without reporting success or failure");
    }

    if (request.until) {
        const std::string code = hex_number(*request.until, 2);
        if (reached_until) {
            say(code + " appeared: " + how);
            return 0;
        }
        say(code + " never appeared: " + how + "; " + last_code);
        return 1;
    }
    if (held) {
        say("the loader reported failure");
        return 1;
    }
    const std::string target =
        hex_number(kLastKnownProgress, 2) + ", the last progress code this build is known to reach";
    if (reached_last_known) {
        say("reached " + target + ": " + how);
        return 0;
    }
    say("did not reach " + target + ": " + how + "; " + last_code);
    return 1;
}

}  // namespace vitaemu
