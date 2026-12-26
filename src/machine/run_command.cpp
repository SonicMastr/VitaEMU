#include "machine/run_command.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#undef ERROR
#endif

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <memory>
#include <stdexcept>
#include <thread>

#include "boot/install.h"
#include "common/io.h"
#include "common/png.h"
#include "crypto/crypto.h"
#include "firmware/syscon_update.h"
#include "hw/board/sound_track.h"
#include "hw/syscon/nvs_journal.h"
#include "machine/cmep_machine.h"
#include "machine/plugs.h"
#include "machine/vita_machine.h"

namespace vitaemu {

namespace {
std::string hex32(std::uint32_t v) {
    char text[16];
    std::snprintf(text, sizeof text, "%08x", v);
    return text;
}
std::string hex2(unsigned v) {
    char text[8];
    std::snprintf(text, sizeof text, "0x%02x", v);
    return text;
}

// The processor time of this thread, which other programs change less than the time that passes.
double thread_seconds() {
#ifdef _WIN32
    FILETIME created, ended, kernel, user;
    GetThreadTimes(GetCurrentThread(), &created, &ended, &kernel, &user);
    const auto ticks = [](const FILETIME& t) { return static_cast<double>(std::uint64_t{t.dwHighDateTime} << 32 | t.dwLowDateTime); };
    return (ticks(kernel) + ticks(user)) * 1e-7;
#else
    timespec t{};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
    return static_cast<double>(t.tv_sec) + static_cast<double>(t.tv_nsec) * 1e-9;
#endif
}

// The cost of a run by seconds of the machine's clock, against the host's.
class Meter {
public:
    std::string second(VitaMachine& vm, Picoseconds time) {
        const auto host = std::chrono::steady_clock::now();
        const double busy = thread_seconds();
        const VitaMachine::Work& work = vm.work();
        std::uint64_t arm = 0, arm_turns = 0;
        for (unsigned p = 1; p < 5; p++) {
            arm += work.instructions[p] - last_.instructions[p];
            arm_turns += work.turns[p] - last_.turns[p];
        }
        const std::uint64_t motion = vm.motion() ? vm.motion()->instructions() : 0;
        char text[320];
        std::snprintf(text, sizeof text,
                      "measure: %4llu s took %7.2f s, %7.2f s of this thread; ARM %7.1f M in %6.2f M turns, cmep %6.1f M in %5.2f M, venezia %6.1f M in %5.2f M, vip %5.1f M, motion %5.1f M; all asleep %7.2f ms",
                      static_cast<unsigned long long>(time / 1'000'000'000'000), std::chrono::duration<double>(host - host_).count(), busy - busy_, arm / 1e6,
                      arm_turns / 1e6, (work.instructions[0] - last_.instructions[0]) / 1e6, (work.turns[0] - last_.turns[0]) / 1e6,
                      (work.instructions[5] - last_.instructions[5]) / 1e6, (work.turns[5] - last_.turns[5]) / 1e6, (work.instructions[6] - last_.instructions[6]) / 1e6, (motion - motion_) / 1e6, (work.slept - last_.slept) / 1e9);
        host_ = host;
        busy_ = busy;
        last_ = work;
        motion_ = motion;
        return text;
    }
    void another_machine() { last_ = {}; }

private:
    std::chrono::steady_clock::time_point host_ = std::chrono::steady_clock::now();
    double busy_ = thread_seconds();
    VitaMachine::Work last_;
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
        text += hex2(all[n]).substr(2);
    return text;
}
}  // namespace

std::vector<Channel> parse_trace_channels(const std::string& list) {
    static const std::pair<const char*, Channel> names[] = {
        {"mmio", Channel::Mmio},   {"uart", Channel::Uart},     {"mailbox", Channel::Mailbox},
        {"emmc", Channel::Emmc},   {"syscon", Channel::Syscon}, {"event", Channel::Event},
        {"arm", Channel::Arm},     {"irq", Channel::Irq},
        {"cp", Channel::Cp},       {"net", Channel::Net},
    };
    std::vector<Channel> out;
    std::size_t start = 0;
    while (start <= list.size()) {
        const std::size_t comma = std::min(list.find(',', start), list.size());
        const std::string name = list.substr(start, comma - start);
        start = comma + 1;
        if (name.empty())
            continue;
        bool found = false;
        for (const auto& [text, channel] : names)
            if (name == text) {
                out.push_back(channel);
                found = true;
            }
        if (!found)
            throw std::invalid_argument("unknown trace channel \"" + name +
                                        "\": use mmio, uart, mailbox, emmc, syscon, event, arm, irq, cp or net");
    }
    return out;
}

namespace {
std::string date_text(std::uint32_t seconds) {
    using namespace std::chrono;
    const sys_seconds time{std::chrono::seconds(seconds)};
    const auto day = floor<days>(time);
    const year_month_day date{day};
    const hh_mm_ss clock{time - day};
    char text[40];
    std::snprintf(text, sizeof text, "%04d-%02u-%02u %02d:%02d:%02d UTC", static_cast<int>(date.year()), static_cast<unsigned>(date.month()),
                  static_cast<unsigned>(date.day()), static_cast<int>(clock.hours().count()), static_cast<int>(clock.minutes().count()),
                  static_cast<int>(clock.seconds().count()));
    return text;
}
}  // namespace

unsigned parse_progress_code(const std::string& text) {
    const bool hex = text.size() > 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X');
    const std::string digits = hex ? text.substr(2) : text;
    bool ok = !digits.empty() && digits.size() <= 3;
    unsigned value = 0;
    for (char c : digits) {
        int digit = -1;
        if (c >= '0' && c <= '9')
            digit = c - '0';
        else if (hex && c >= 'a' && c <= 'f')
            digit = c - 'a' + 10;
        else if (hex && c >= 'A' && c <= 'F')
            digit = c - 'A' + 10;
        ok = ok && digit >= 0;
        value = value * (hex ? 16 : 10) + static_cast<unsigned>(digit < 0 ? 0 : digit);
    }
    if (!ok || value > 0xFF)
        throw std::invalid_argument("\"" + text + "\" is not a progress code: one byte, written as 0x83 or 131");
    return value;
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
    if (console.syscon_update().empty())
        throw FormatError("this console has no syscon firmware: install its update again with vitaemu-fw install, "
                          "or run with --syscon model");
    ErnieConfig config;
    config.flash = syscon_flash_image(decrypt_syscon_update(console.syscon_update(), page.syscon_update_key(kSysconBoard)));
    const Bytes journal = make_nvs_journal(console.nvs(), factory_own_nvs());
    std::copy(journal.begin(), journal.end(), config.flash.begin() + kNvsJournalBase);
    config.scratchpad = console.scratchpad();
    return config;
}

int run_second_loader(BlockDevice& storage, const Console& console, const MachineKeys& keys, const RunRequest& request) {
    if (request.arm_slice && *request.arm_slice == 0)
        throw std::invalid_argument("--arm-slice takes a number of instructions, at least 1");
    const auto say = [&](const std::string& line) {
        if (request.out)
            request.out(line);
    };
    if ((!request.input.empty() || request.controls) && !request.syscon)
        throw std::invalid_argument("the syscon's model has no buttons: use its firmware");
    if (request.internet && console.imported() && !request.imported_online)
        throw std::invalid_argument("this console has the identity of a real one: it goes on the internet only with --network-imported");
    if (request.network && !request.syscon)
        throw std::invalid_argument("the syscon's model has no connector for the network's adapter: use its firmware");
    if (request.hdmi_file && !request.syscon)
        throw std::invalid_argument("the monitor needs the syscon's firmware");
    if (request.memory_stick && !request.syscon)
        throw std::invalid_argument("the memory stick needs the syscon's firmware");
    if (request.sd_adapter && (request.sd_card || request.memory_card || !request.memory_stick))
        throw std::invalid_argument("the SD card on the adapter needs a file, and the slot takes one card");
    if (request.sd_card && (request.memory_card || !request.memory_stick))
        throw std::invalid_argument("the SD card needs a file, and is no memory card of the Vita's");
    if (request.memory_card && !request.memory_stick)
        throw std::invalid_argument("the memory card has nothing on it: it needs a memory stick's file");
    Plugs plugs(request.usb != nullptr, request.network != nullptr, request.hdmi_file.has_value(), request.memory_stick != nullptr);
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
    const auto traced = [&](Channel c) {
        for (Channel t : request.trace)
            if (t == c)
                return true;
        return false;
    };

    std::unique_ptr<NetLink> network;
    if (request.network)
        network = request.network(say, [&diag](const std::string& line) { diag.event(Channel::Net, line); },
                                  [&diag](const std::string& why) { diag.stop("network", why); });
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

    // The console can switch itself off and on. Each time the SoC gets its power there is a new
    // machine; what goes on is the storage, the syscon and the time.
    std::unique_ptr<VitaMachine> on;
    struct LetGo {
        CpNetwork* kit;
        ~LetGo() {
            if (kit)
                kit->detached();
        }
    } let_go{request.kit.get()};  // before the machine goes, however the run ends
    Picoseconds before = 0;  // from the first start to the last one, or to now while it is off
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
    constexpr Picoseconds kGoingToSleep = 60'000'000'000'000, kStarting = 24'000'000'000'000, kWakingUp = 5'000'000'000'000;
    // Just after the SoC went off, for 0.4 s, the syscon does not hear its button.
    constexpr Picoseconds kDeafAfterwards = 1'000'000'000'000;
    constexpr Picoseconds kWaking = 5'000'000'000'000, kComingToRest = 5'000'000'000'000;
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
            const Controls keys = request.controls(), was = std::exchange(next, keys);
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
        if (next.network_adapter != user.network_adapter)
            say(next.network_adapter ? "network: the adapter is in" : "network: the adapter is out");
        if (next.charger != user.charger)
            say(next.charger ? "charger: it is in" : "charger: it is out");
        if (next.hdmi_cable != user.hdmi_cable)
            say(next.hdmi_cable ? "hdmi: the cable is in" : "hdmi: the cable is out");
        if (next.jack != user.jack)
            say(next.jack == Jack::empty ? "headphones: they are out" : next.jack == Jack::headset ? "headphones: a headset is in" : "headphones: they are in");
        if (next.memory_stick != user.memory_stick)
            say(std::string(request.sd_adapter ? "sd adapter" : request.sd_card ? "sd card" : "memory stick") + (next.memory_stick ? ": it is in" : ": it is out"));
        if (next != user)
            on->set_controls(user = next);
    };
    Meter meter;
    Picture shown;  // kept from one frame to the next: it is 2 MB
    bool time_is_up = false;
    // The communication processor goes on while the console is off. It says the time when the
    // console first gets its power; a restart finds what it said then (docs/STANDINS.md).
    CpClock cp_clock = request.machine.cp_clock;
    std::uint32_t cp_ahead = 0;  // seconds from the first start to this machine's
    const std::uint32_t told_time = cp_clock.seconds + cp_clock.difference;

    const auto switch_on = [&](std::unique_ptr<ErnieBoard> syscon, std::unique_ptr<MotionBoard> motion, KeptMemory kept) {
        const LoadedLoader loader = run_stage0(storage, console, keys.loader);
        if (on) {
            cp_clock = on->cp_clock();
            cp_clock.seconds -= cp_ahead;
        }
        if (request.kit)
            request.kit->detached();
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
        if (syscon)
            on->attach_ernie(std::move(syscon));
        else if (request.syscon) {
            ErnieConfig config = *request.syscon;
            Console::give_cp_words(config.scratchpad, told_time, cp_clock.seconds);
            if (request.kit)
                Console::set_switch(config.scratchpad, kKitPortSwitch, true);
            on->attach_ernie(std::move(config));
        } else {
            SysconInputs inputs = syscon_inputs_for(console, keys);
            Console::give_cp_words(inputs.scratchpad, told_time, cp_clock.seconds);
            if (request.kit)
                Console::set_switch(inputs.scratchpad, kKitPortSwitch, true);
            on->cmep.attach_syscon(std::move(inputs));
        }
        if (!motion && !request.motion_flash.empty() && request.syscon)
            motion = std::make_unique<MotionBoard>(request.motion_flash, on->cmep.diag);
        if (motion)
            on->attach_motion(std::move(motion));
        if (request.kit)
            on->attach_kit(*request.kit);
        if (request.usb) {
            on->attach_usb(request.usb(on->scheduler, say, std::int64_t{cp_clock.seconds} + cp_ahead), say);
            on->set_usb_cable(user.usb_cable);  // it stays in over a restart
        }
        on->set_jack(user.jack);  // and so do the headphones
        if (request.gpu_model)
            on->model_gpu_microkernel();
        if (request.hdmi_file) {
            on->attach_hdmi();
            on->set_hdmi_cable(user.hdmi_cable);
        }
        if (request.memory_stick) {
            if (request.memory_card)
                on->attach_memory_card(request.memory_stick, *request.memory_card);
            else if (request.sd_adapter)
                on->attach_sd_adapter(request.memory_stick, *request.sd_adapter, request.sd_driver);
            else if (request.sd_card)
                on->attach_sd_card(request.memory_stick);
            else
                on->attach_memory_stick(request.memory_stick);
            on->set_memory_stick(user.memory_stick);
        }
        if (network) {
            on->attach_network(*network, mac, request.usb_hub, request.network_adapter);
            on->set_controls(user);  // and so does the adapter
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
        for (unsigned n = 0; n < 4 && traced(Channel::Arm); n++)
            on->core(n).on_trace = [&diag, n](const std::string& what) {
                const std::string own = "core " + std::to_string(n) + ": ";
                diag.event(Channel::Arm, "arm" + std::to_string(n) + ": " +
                                             (what.rfind(own, 0) == 0 ? what.substr(own.size()) : what));
            };
        if (sound_file || request.play)
            on->on_sound = on->on_hdmi_sound = [&](Picoseconds from, ByteSpan samples) { track.add(before + from, samples); };
        if (request.microphone)
            on->microphone = [&](Picoseconds at) { return request.microphone->at(before + at); };
        // The files get the picture that was on its way last. Kept only near the end, if that is
        // known: before, nobody asks for it.
        if (request.picture_file || request.hdmi_file)
            on->keep_pictures_from = std::max(request.time_limit.value_or(0), before + kLastPictures) - before - kLastPictures;
        const auto give_up = [&] {
            say("it did not go to sleep");
            on->end_run();
        };
        if (leaving)
            on->scheduler.schedule(*leaving + kGoingToSleep - std::min(before, *leaving + kGoingToSleep), give_up);
        on->on_picture = [&, give_up] {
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
            if (request.show && !leaving && (!request.picture_wanted || request.picture_wanted())) {
                if (Glance it; request.show_later && on->glance(it))
                    request.show_later(std::move(it));
                else if (on->picture(shown))
                    request.show(shown);
            }
        };
        if (request.time_limit)
            on->scheduler.schedule(*request.time_limit - std::min(before, *request.time_limit), [&] {
                time_is_up = true;
                on->end_run();
            });
        if (request.measure || request.pace)
            on->on_second = [&] {
                if (request.measure)
                    say(meter.second(*on, time()));
                if (request.pace && !leaving)
                    request.pace(time());
            };
    };
    bool reached_last_known = false;
    // Its syscon goes on where it was, a little later on its clock, and somebody presses its button.
    const auto wake = [&](SleepingConsole it) {
        const auto same = [](const std::shared_ptr<Ram>& ram, std::size_t size) { return ram && ram->bytes().size() == size; };
        if (!same(it.memory.dram, options.dram_bytes) || !same(it.memory.dram2, options.dram2_bytes) || !same(it.memory.video_ram, armmap::video_ram_size))
            throw FormatError("it has another memory");
        const std::uint32_t slept = cp_clock.seconds - std::min(cp_clock.seconds, it.cp_clock.seconds);
        auto syscon = std::make_unique<ErnieBoard>(*request.syscon, it.syscon, diag);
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
        constexpr Picoseconds kEach = 1'000'000'000'000 / 60, kPatience = 5'000'000'000'000;
        before = time();
        is_off = true;
        say(on->kept_memory().dram ? "the console sleeps: the syscon put the SoC into reset, its memory keeps its power"
                                   : "the syscon put the SoC into reset");
        for (Picoseconds off = 0;;) {
            take_input();
            const Picoseconds start = on->ernie()->now();
            const bool back = on->stay_off(kEach);
            const Picoseconds passed = on->ernie()->now() - start;
            before += passed;
            off += passed;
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
            if (!request.controls && step == request.input.size() && off >= kPatience)
                return false;  // there is nobody who could switch it on
            if (request.controls)
                std::this_thread::sleep_for(std::chrono::milliseconds(1000 / 60));
        }
    };

    // Whether the loaders have come to the end of what this build knows of them. A console
    // that wakes does not go through them again.
    const auto booted = [&] {
        const auto& events = on->cmep.events();
        return std::any_of(events.begin(), events.end(), [](const MachineEvent& e) {
            return e.kind == "progress" && e.source == "arm0" && std::stoul(e.text, nullptr, 16) == kLastKnownProgress;
        });
    };
    // What is kept of a console that sleeps. It may be in the middle of something small.
    const auto keep = [&] {
        Controls nothing;
        nothing.battery = user.battery;
        on->ernie()->set_controls(nothing);
        const Picoseconds give_up = on->ernie()->now() + kComingToRest;
        for (;;)
            try {
                CpClock clock = on->cp_clock();
                clock.seconds += static_cast<std::uint32_t>(before / 1'000'000'000'000) - cp_ahead;
                request.keep_sleeping({on->kept_memory(), on->ernie()->state(), clock});
                return say("the console sleeps until the next run");
            } catch (const NotAtRest& e) {
                if (on->ernie()->now() >= give_up || on->stay_off(1'000'000'000) || diag.stopped())
                    return say(std::string("the sleeping console was not kept: ") + e.what());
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
        say("measure: memory " + memory_hash(vm));
    }

    const std::uint64_t on_cmep = machine.cpu.instructions();
    std::uint64_t on_arm = 0;
    for (unsigned n = 0; n < 4; n++)
        on_arm += vm.core(n).instructions();
    std::string count = std::to_string(on_cmep + on_arm) + " instructions";
    std::string where = "cmep pc " + hex32(machine.cpu.pc());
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
        const unsigned code = static_cast<unsigned>(std::stoul(e.text, nullptr, 16));
        reached_until = reached_until || (request.until && code == *request.until);
        last_code = "the last progress code shown was " + e.text + ", by " + e.source;
    }
    // second_loader's last act (docs/boot/second-loader.md): it ORs 0x604 into the
    // mailbox word to release the ARM, or 0x608 to hold it. Failure anywhere wins.
    const bool released = vm.second_loader_released(), held = vm.second_loader_held();
    // A stop after the last code this build is known to reach is where the model ends,
    // not a failure of the run.
    const bool beyond = !request.until && !held && reached_last_known;

    std::string how;  // the ending, for the last line
    switch (end) {
    case VitaMachine::End::Reached:
        how = "the run ended there";
        break;
    case VitaMachine::End::Budget:
        say("still running after " + count + " (" + where + (on_arm ? ", " + vm.where() : "") + "); raise --max-instructions to go on");
        how = "still running at the instruction limit";
        break;
    case VitaMachine::End::Ended:
        say(std::string(time_is_up ? "still running at the time limit" : "ended by the user") + " after " + count + " (" + where + (on_arm ? ", " + vm.where() : "") + ")");
        how = time_is_up ? "still running at the time limit" : "the user ended the run";
        break;
    case VitaMachine::End::PoweredOff:
        say(diag.stopped() ? "stopped while the SoC was off: " + diag.report().kind + ": " + diag.report().detail : "the console is off, after " + count);
        how = diag.stopped() ? "the run stopped" : "the console switched itself off";
        break;
    case VitaMachine::End::Asleep:
        say("every processor is asleep after " + count + " (" + where + ", mailbox word " +
            hex32(machine.mailbox().to_arm()) + "); " + vm.where());
        how = "every processor is asleep";
        break;
    case VitaMachine::End::Stopped: {
        const StopReport& report = machine.diag.report();
        const std::string what = report.kind + " at pc " + hex32(report.pc) + ": " + report.detail;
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
    if (request.hdmi_file) {
        Picture picture;
        if (vm.hdmi_picture(picture)) {
            write_file(*request.hdmi_file, png_file(picture.width, picture.height, picture.pixels));
            say("the monitor's picture is in " + request.hdmi_file->string());
        } else {
            say(std::string("the monitor is dark, no picture was written: ") + (vm.hdmi_dark() ? vm.hdmi_dark() : "nothing is sent to the transmitter"));
        }
    }
    if (const MotionBoard* motion = on->motion(); motion && motion->flash_written() && request.keep_motion)
        request.keep_motion(motion->flash());
    if (request.keep_syscon)
        if (const auto syscon = on->take_ernie()) {
            try {
                request.keep_syscon(syscon->memory());
            } catch (const FormatError& e) {
                say(std::string("the syscon's settings and clock were not kept: ") + e.what());
            }
        }
    if (released && !held)
        say("second_loader reported success: the ARM is released to run the kernel boot loader");
    else if (!held && end == VitaMachine::End::Asleep)
        say("the loader went to sleep without reporting success or failure");

    if (request.until) {
        const std::string code = hex2(*request.until);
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
    const std::string target = hex2(kLastKnownProgress) + ", the last progress code this build is known to reach";
    if (reached_last_known) {
        say("reached " + target + ": " + how);
        return 0;
    }
    say("did not reach " + target + ": " + how + "; " + last_code);
    return 1;
}

}  // namespace vitaemu
