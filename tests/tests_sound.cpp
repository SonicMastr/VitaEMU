// The way of a sound from memory to what is heard: docs/hardware/audio.md.
#include <cmath>
#include <cstdlib>
#include <memory>
#include <numbers>
#include <vector>

#include "core/bus.h"
#include "crypto/crypto.h"
#include "hw/board/audio_codec.h"
#include "hw/soc/audio_mixer.h"
#include "hw/soc/dmac.h"
#include "hw/soc/sound_line.h"
#include "machine/audio_path.h"
#include "machine/vita_machine.h"
#include "mixer_code.h"
#include "test_util.h"

namespace vitaemu {

namespace {

using Frames = std::vector<SoundFrame>;
constexpr std::uint32_t kUnity = AudioMixer::kUnity;
constexpr Picoseconds kMillisecond = 1'000'000'000;

Frames counted(std::size_t count, int from = 1) {
    Frames out;
    for (std::size_t n = 0; n < count; n++) {
        out.push_back({static_cast<std::int16_t>(from + static_cast<int>(n)),
                       static_cast<std::int16_t>(-from - static_cast<int>(n))});
    }
    return out;
}

TEST(sound_line_is_a_fifo) {
    for (std::uint64_t n : {0, 1, 47, 48'000, 12'345'678})
        CHECK(sound_frame(sound_time(n)) == n);
    CHECK(sound_time(48'000) == 1000 * kMillisecond && sound_time(1) * 48'000 >= 1000 * kMillisecond);
    SoundLine line;
    CHECK((line.take(5) == SoundFrame{}));
    line.put(10, {}, false, counted(3));
    CHECK((line.take(9) == SoundFrame{}) && (line.take(10) == SoundFrame{1, -1}));
    // Taken later than it came, it is late from then on, and nothing of it is lost.
    CHECK((line.take(15) == SoundFrame{2, -2}));
    line.put(13, {}, true, counted(1, 4));
    line.put(17, {}, false, counted(2, 50));
    CHECK((line.take(16) == SoundFrame{3, -3}) && (line.take(17) == SoundFrame{4, -4}) &&
          (line.take(18) == SoundFrame{50, -50}));
    CHECK((line.take(19) == SoundFrame{51, -51}) && (line.take(20) == SoundFrame{}));
    // What waited for too long is gone.
    line.put(100, {}, false, counted(200));
    CHECK((line.take(100 + SoundLine::kDepth) == SoundFrame{1, -1}) &&
          (line.take(110 + SoundLine::kDepth) == SoundFrame{11, -11}));
}

TEST(sound_line_changes_the_rate) {
    // 44,100 a second, given in pieces: the same tone comes out at 48,000.
    constexpr double kTone = 1000;
    SoundLine line;
    Frames in;
    for (int n = 0; n < 44'100 / 10; n++) {
        in.push_back(
            {static_cast<std::int16_t>(std::lround(20'000 * std::sin(2 * std::numbers::pi * kTone * n / 44'100))),
             10'000});
    }
    for (std::size_t n = 0; n < in.size(); n += 441) {
        line.put(
            1000, {147, 160}, n != 0,
            Frames(in.begin() + static_cast<std::ptrdiff_t>(n), in.begin() + static_cast<std::ptrdiff_t>(n) + 441));
    }
    Frames out;
    for (std::uint64_t at = 1000; at < 1000 + 5000; at++)
        out.push_back(line.take(at));
    const std::size_t begins = 9 * 160 / 147 + 2;  // as many as it needs to see ahead
    CHECK((out[begins - 1] == SoundFrame{}));
    double worst = 0;
    for (std::size_t n = 100; n < 4700; n++) {
        const double ideal = 20'000 * std::sin(2 * std::numbers::pi * kTone * static_cast<double>(n - begins) / 48'000);
        worst = std::max(worst, std::abs(ideal - out[n][0]));
        CHECK(std::abs(out[n][1] - 10'000) <= 1);
    }
    CHECK(worst < 60);
    CHECK((out[4900] == SoundFrame{}));
}

// A program that only this test's model of a mixer takes.
constexpr std::uint32_t kProgram[] = {0x120060, 11, 22, 33};
Bytes program_digest() {
    Bytes all;
    for (const std::uint32_t word : kProgram) {
        for (unsigned n = 0; n < 4; n++)
            all.push_back(static_cast<std::uint8_t>(word >> 8 * n));
    }
    return sha256(all);
}

void packet(AudioMixer& mixer, const std::vector<std::uint32_t>& words) {
    mixer.write(0x80, 4, 0);
    for (const std::uint32_t word : words)
        mixer.write(0x00, 4, word);
    mixer.write(0x80, 4, 1);
    CHECK(mixer.read(0x84, 4) == 0);
}

void start(AudioMixer& mixer) {
    packet(mixer, {0x20});
    packet(mixer, {std::begin(kProgram), std::end(kProgram)});
    packet(mixer, {0x00});
    packet(mixer, {0x201206, kUnity, kUnity, 1, 2, 0x80000, 4, 5});
    packet(mixer, {0x201A07, kUnity, kUnity, kUnity, 6, 7, 8, 9, 10});
    packet(mixer, {0x202206, 1, 2, 3, 4, 5, 6, 0x7FFFFF});
    packet(mixer, {0x201001, 1, 0});
    packet(mixer, {0x201900, 1});
    for (const Addr port : {0x90, 0x94, 0x98})
        mixer.write(port, 4, 0x10001);
}

// The first of two parts of a program that runs, as the driver's comes: this one's second part is empty.
std::vector<std::uint32_t> loaded(std::vector<std::uint32_t> program) {
    program.insert(program.begin(), 0x000060);
    return program;
}

// A mixer that runs a program, with all of it on.
void start_program(AudioMixer& mixer, const std::vector<std::uint32_t>& program = mixer_code::sum()) {
    packet(mixer, {0x20});
    packet(mixer, loaded(program));
    packet(mixer, {0x00});
    for (const Addr port : {0x90, 0x94, 0x98})
        mixer.write(port, 4, 0x10001);
}

struct Mixer {
    Diagnostics diag;
    AudioMixer mixer{1, diag, program_digest()};
    Mixer() { mixer.run_program(false); }
    std::uint64_t at = 100;
    // One frame into each input, and what comes out.
    SoundFrame play(SoundFrame a, SoundFrame b) {
        mixer.put(0, at, {}, false, {a});
        mixer.put(1, at, {}, false, {b});
        return mixer.take(at++, 1)[0];
    }
};

TEST(audio_mixer_gains) {
    Mixer m;
    int changes = 0;
    m.mixer.before_change = [&] { changes++; };
    CHECK((m.play({100, 200}, {1, 2}) == SoundFrame{}));  // no program yet
    start(m.mixer);
    CHECK(!m.diag.stopped() && changes > 0);
    CHECK((m.play({100, 200}, {1, 2}) == SoundFrame{101, 202}));
    CHECK((m.play({30'000, -30'000}, {30'000, -30'000}) == SoundFrame{32'767, -32'768}));
    // Two gains for each input, and two for the sum.
    packet(m.mixer, {0x201A01, kUnity / 2, kUnity / 4});
    CHECK((m.play({1000, 2000}, {400, 800}) == SoundFrame{600, 1200}));
    packet(m.mixer, {0x201201, kUnity / 2, 0});
    CHECK((m.play({1000, 2000}, {400, 800}) == SoundFrame{250, 500}));
    packet(m.mixer, {0x201201, 0, kUnity});
    CHECK((m.play({1000, 2000}, {400, 800}) == SoundFrame{100, 200}));
    packet(m.mixer, {0x201A01, kUnity, kUnity});
    packet(m.mixer, {0x201201, kUnity, kUnity});
    packet(m.mixer, {0x201600, 0x40000});
    CHECK((m.play({1000, 2000}, {400, 800}) == SoundFrame{700, 1400}));
    packet(m.mixer, {0x202800, 0x400000});
    CHECK((m.play({1000, 2000}, {400, 800}) == SoundFrame{350, 700}));
    packet(m.mixer, {0x201600, 0x80000});
    packet(m.mixer, {0x202800, 0x7FFFFF});
    // The second input is off by a word of the program's, and each port by a register.
    packet(m.mixer, {0x201100, 1});
    CHECK((m.play({1000, 2000}, {400, 800}) == SoundFrame{1000, 2000}));
    packet(m.mixer, {0x201100, 0});
    m.mixer.write(0x90, 4, 0);
    CHECK((m.play({1000, 2000}, {400, 800}) == SoundFrame{400, 800}) && m.mixer.read(0x90, 4) == 0 &&
          m.mixer.read(0x94, 4) == 0x10001);
    m.mixer.write(0x90, 4, 0x10001);
    m.mixer.write(0x94, 4, 0);
    CHECK((m.play({1000, 2000}, {400, 800}) == SoundFrame{1000, 2000}));
    m.mixer.write(0x98, 4, 0);
    CHECK((m.play({1000, 2000}, {400, 800}) == SoundFrame{}));
    m.mixer.write(0x98, 4, 0x10001);
    packet(m.mixer, {0x201900, 0});
    CHECK((m.play({1000, 2000}, {400, 800}) == SoundFrame{}) && !m.diag.stopped());
    // Loaded anew, it knows nothing of what it was told.
    packet(m.mixer, {0x20});
    CHECK((m.play({1000, 2000}, {400, 800}) == SoundFrame{}));
}

TEST(audio_mixer_unknown) {
    const auto stops = [](const std::function<void(AudioMixer&)>& what) {
        Mixer m;
        start(m.mixer);
        CHECK(!m.diag.stopped());
        what(m.mixer);
        return m.diag.stopped() && m.diag.report().detail.find("audio mixer 1") != std::string::npos;
    };
    CHECK(stops([](AudioMixer& m) {
        packet(m, {0x20});
        packet(m, {0x60, 1});
        packet(m, {0x00});
    }));                                                            // another program
    CHECK(stops([](AudioMixer& m) { packet(m, {0x120060, 1}); }));  // loaded while it runs
    CHECK(stops([](AudioMixer& m) { packet(m, {0x100F00, 1}); }));
    CHECK(stops([](AudioMixer& m) { packet(m, {0x200F00, 1}); }));         // words before those that are known
    CHECK(stops([](AudioMixer& m) { packet(m, {0x202800 | 1, 1, 1}); }));  // and behind them
    CHECK(stops([](AudioMixer& m) { packet(m, {0x201201, 1}); }));         // fewer than it says
    CHECK(stops([](AudioMixer& m) { packet(m, {0x201000, 0}); }));         // another rate
    CHECK(stops([](AudioMixer& m) { packet(m, {0x201200, kUnity + 1}); }));
    CHECK(stops([](AudioMixer& m) { packet(m, {0x201600, 0x80001}); }));
    CHECK(stops([](AudioMixer& m) { packet(m, {0x201C00, kUnity / 2}); }));  // the limiter's
    CHECK(stops([](AudioMixer& m) { m.write(0x80, 4, 1); }));                // nothing in it
    CHECK(stops([](AudioMixer& m) { m.write(0x80, 4, 2); }));
    CHECK(stops([](AudioMixer& m) { m.write(0x90, 4, 1); }));
    Mixer m;
    packet(m.mixer, {0x20});
    for (const Addr nowhere : {0x04, 0x84, 0x88, 0x8C, 0xA0, 0x100})
        CHECK(throws<UnmappedOffset>([&] { m.mixer.write(nowhere, 4, 0); }));
    CHECK(throws<UnmappedOffset>([&] { m.mixer.read(0x00, 4); }) &&
          throws<UnmappedOffset>([&] { m.mixer.read(0x80, 2); }));
    // A packet that was given up is forgotten.
    m.mixer.write(0x00, 4, 0x77);
    m.mixer.write(0x80, 4, 0x100);
    packet(m.mixer, {std::begin(kProgram), std::end(kProgram)});
    packet(m.mixer, {0x00});
    CHECK(!m.diag.stopped());
}

// The clocks of both inputs, at the rate of the output.
constexpr AudioMixer::Clocks kClocks{SoundRate{}, SoundRate{}};

TEST(audio_mixer_runs_a_program) {
    Diagnostics diag;
    AudioMixer mixer(1, diag);
    std::uint64_t at = 100;
    const auto play = [&](SoundFrame a, SoundFrame b) {
        mixer.put(0, at, {}, false, {a});
        mixer.put(1, at, {}, false, {b});
        return mixer.take(at++, 1, kClocks)[0];
    };
    CHECK((play({100, 200}, {1, 2}) == SoundFrame{}));  // no program yet
    packet(mixer, {0x20});
    packet(mixer, loaded(mixer_code::sum()));
    packet(mixer, {0x00});
    CHECK((play({100, 200}, {1, 2}) == SoundFrame{}));  // it runs, and nothing asks it for sound
    for (const Addr port : {0x90, 0x94, 0x98})
        mixer.write(port, 4, 0x10001);
    // What came while it did not listen is what it hears first. It waits for its turn, and nothing of it is lost.
    CHECK((play({3, 30}, {4, 40}) == SoundFrame{101, 202}));
    CHECK((play({5, 50}, {6, 60}) == SoundFrame{101, 202}));
    CHECK((play({}, {}) == SoundFrame{7, 70}));
    CHECK((play({}, {}) == SoundFrame{11, 110}));
    CHECK((mixer.take(at, 5, kClocks) == Frames(5)));
    at += 5;
    // Words for the program, which knows what they are about.
    packet(mixer, {0x201000, 0xFF0F00});
    CHECK((play({0x1234, -1}, {}) == SoundFrame{0x1204, -241}));
    packet(mixer, {0x201000, 0});
    CHECK((play({100, 200}, {1, 2}) == SoundFrame{}));
    // Loaded anew it knows nothing of what it was told.
    start_program(mixer);
    CHECK((play({100, 200}, {1, 2}) == SoundFrame{101, 202}) && !diag.stopped() && mixer.trouble().empty());
    mixer.write(0x90, 4, 0);  // a port that is off
    mixer.take(at++, 1, kClocks);
    CHECK((play({1000, 2000}, {7, 8}) == SoundFrame{107, 208}));
    mixer.write(0x98, 4, 0);
    CHECK((play({}, {7, 8}) == SoundFrame{}) && !diag.stopped());
}

TEST(audio_mixer_clocks) {
    Diagnostics diag;
    AudioMixer mixer(1, diag);
    start_program(mixer);
    // At 32,000 a second two frames come in the time of three, and each of them is there when it has come as a whole.
    mixer.put(0, 300, {2, 3}, false, {{1, 1}, {2, 2}});
    mixer.put(0, 300, {2, 3}, true, {{3, 3}, {4, 4}, {5, 5}, {6, 6}});
    const Frames slow = mixer.take(300, 9, {SoundRate{2, 3}, std::nullopt});
    CHECK((slow == Frames{{0, 0}, {1, 1}, {2, 2}, {2, 2}, {3, 3}, {4, 4}, {4, 4}, {5, 5}, {6, 6}}));
    CHECK((mixer.take(309, 3, kClocks) == Frames(3)));  // nothing more comes: silence
    // Twice as fast as the output: this program hears each second one.
    mixer.put(1, 312, {2, 1}, false, counted(8));
    CHECK((mixer.take(312, 4, {std::nullopt, SoundRate{2, 1}}) == Frames{{2, -2}, {4, -4}, {6, -6}, {8, -8}}));
    // Without a clock nothing is read, and what the program had stays.
    mixer.put(1, 316, {}, false, counted(2, 50));
    CHECK((mixer.take(316, 2, {}) == Frames{{8, -8}, {8, -8}}));
    CHECK((mixer.take(318, 1, kClocks) == Frames{{50, -50}}));
    // Time without a transfer passes for the program all the same: what waited was read in it.
    CHECK((mixer.take(400, 2, kClocks) == Frames(2)));
    // Asked for a time that is over, it goes on where it is.
    mixer.put(0, 401, {}, false, counted(2, 7));
    CHECK((mixer.take(401, 2, kClocks) == Frames{{7, -7}, {8, -8}}));
    CHECK((mixer.take(100, 1, kClocks) == Frames{{0, 0}}));
    // What waits for too long is lost, a long time without anything is passed over, and it goes on.
    mixer.put(0, 1000, {}, false, counted(10));
    CHECK((mixer.take(1'000'000, 1, {}) == Frames(1)));
    mixer.put(0, 1'000'001, {}, false, counted(1, 77));
    CHECK((mixer.take(1'000'001, 1, kClocks) == Frames{{77, -77}}) && !diag.stopped());
}

TEST(audio_mixer_program_unknown) {
    const auto stops = [](const std::function<void(AudioMixer&)>& what) {
        Diagnostics diag;
        AudioMixer mixer(1, diag);
        start_program(mixer);
        CHECK(!diag.stopped());
        what(mixer);
        return diag.stopped() && diag.report().detail.find("audio mixer 1") != std::string::npos;
    };
    CHECK(stops([](AudioMixer& m) { packet(m, {0x000060, 1}); }));  // loaded while it runs
    CHECK(stops([](AudioMixer& m) {
        packet(m, {0x20});
        packet(m, {0x100060, 1});
    }));  // to somewhere else
    CHECK(stops([](AudioMixer& m) {
        packet(m, {0x20});
        packet(m, loaded(std::vector<std::uint32_t>(0x801)));
    }));  // more than there is room for
    CHECK(stops([](AudioMixer& m) {
        packet(m, {0x20});
        packet(m, {0x000060, 0xe500});
        packet(m, {0x00});
    }));                                                         // an unknown instruction
    CHECK(stops([](AudioMixer& m) { packet(m, {0x201000}); }));  // it reads one word more
    // What goes wrong while it plays is for whoever asked for the sound to tell: that may be another thread.
    using namespace mixer_code;
    Diagnostics diag;
    AudioMixer mixer(2, diag);
    start_program(mixer, words(branch(kAlways, kBegin) + Code{0xe500, 0, 0xe500, 0, 0xe500, 0} + set(enables, 0x77) +
                               branch(kNoCommand, kBegin + 2)));
    CHECK(!diag.stopped() && mixer.trouble().empty());
    CHECK((mixer.take(0, 2, {}) == Frames(2)) && !diag.stopped() &&
          mixer.trouble().find("audio mixer 2") != std::string::npos);
    CHECK(mixer.trouble().find("0xe500") != std::string::npos);
    // The tables behind the program: words of y memory.
    AudioMixer other(0, diag);
    packet(other, {0x20});
    packet(other, loaded(words(branch(kAlways, kBegin) + Code{0xea00, 0} + Code{0xea00, 0} + Code{0xea00, 0} +
                               load(r02, 0x401, true) + load(r03, 0x801, true) + alu(kAdd, kX, kY) +
                               set(enables, 0x44) + branch(kAlways, 0x200))));
    // The second part of the program goes behind the first 256 words.
    packet(other, {0x120060, words(branch(kNoCommand, 0x200))[0]});
    packet(other, {0x280060, 1, 20});
    packet(other, {0x300060, 1, 300});
    packet(other, {0x00});
    CHECK(other.trouble().empty() && other.program_value(r08) == 320);
}

void tell(AudioCodec& codec, unsigned at, unsigned value) {
    codec.start(false);
    for (const unsigned byte : {at >> 8, at & 0xFF, value >> 8, value & 0xFF})
        codec.write(static_cast<std::uint8_t>(byte));
}

TEST(audio_codec_volumes) {
    AudioCodec codec;
    const auto play = [&](int left, int right) {
        return codec.play({{static_cast<std::int16_t>(left), static_cast<std::int16_t>(right)}})[0];
    };
    CHECK((play(1000, 1000) == SoundFrame{}));  // all is off
    tell(codec, 0x1A, 0x19B);                   // converters and speakers, headphones mute
    tell(codec, 0x31, 0xC0);
    CHECK((play(1000, 1000) == SoundFrame{}));  // no volume yet
    tell(codec, 0x28, 0xF9);
    CHECK((play(1000, 1000) == SoundFrame{}));  // the left one waits for the right one
    tell(codec, 0x29, 0x1F9);
    CHECK((play(1000, -2000) == SoundFrame{1000, -2000}));
    // Steps of one decibel, and nothing below -73.
    for (const int step : {1, 6, 20, 40, 73}) {
        tell(codec, 0x28, 0x80u | (0x79u - step));
        tell(codec, 0x29, 0x180u | (0x79u - step));
        CHECK(std::abs(play(30'000, 0)[0] - 30'000 * std::pow(10, -step / 20.0)) <= 1);
    }
    tell(codec, 0x29, 0x12F);
    CHECK(play(30'000, 30'000)[1] == 0 && play(30'000, 0)[0] != 0);
    tell(codec, 0x28, 0xFF);
    tell(codec, 0x29, 0x1F9);
    CHECK((play(30'000, 100) == SoundFrame{32'767, 100}) && std::abs(play(1000, 0)[0] - 1995) <= 1);
    tell(codec, 0x28, 0x1F9);
    // The converter: mute, its own volume in steps of three eighths, its power.
    tell(codec, 0x05, 0x18);
    CHECK((play(1000, 1000) == SoundFrame{}));
    tell(codec, 0x05, 0x10);
    tell(codec, 0x0A, 0xC0 - 16);
    tell(codec, 0x0B, 0x100 | (0xC0 - 32));
    CHECK(std::abs(play(10'000, 0)[0] - 5012) <= 1 && std::abs(play(0, 10'000)[1] - 2512) <= 1);
    tell(codec, 0x0B, 0x100);
    CHECK((play(1000, 1000) != SoundFrame{}) && play(1000, 1000)[1] == 0);
    tell(codec, 0x0B, 0x1C0);
    tell(codec, 0x0A, 0x1C0);
    tell(codec, 0x1A, 0x09B);
    CHECK((play(1000, 1000) == SoundFrame{0, 1000}));
    tell(codec, 0x1A, 0x193);
    CHECK((play(1000, 1000) == SoundFrame{1000, 0}));
    tell(codec, 0x1A, 0x19B);
    tell(codec, 0x31, 0x40);
    CHECK((play(1000, 1000) == SoundFrame{1000, 0}));
    // The speakers off: the headphones, with a volume of their own.
    tell(codec, 0x02, 0xF9 - 20);
    tell(codec, 0x03, 0x1F9 - 40);
    tell(codec, 0x31, 0);
    CHECK((play(1000, 1000) == SoundFrame{}));
    tell(codec, 0x1A, 0x1E0);
    CHECK((play(1000, 1000) == SoundFrame{}));  // on their way to be on
    tell(codec, 0x45, 0xFF);
    CHECK((play(10'000, 10'000) == SoundFrame{1000, 100}));
    tell(codec, 0x45, 0x0F);
    CHECK((play(10'000, 10'000) == SoundFrame{0, 100}));
    tell(codec, 0x45, 0xFF);
    tell(codec, 0x1A, 0x1E2);
    CHECK((play(10'000, 10'000) == SoundFrame{0, 100}));
    int changes = 0;
    codec.before_change = [&] { changes++; };
    tell(codec, 0x05, 0x18);
    CHECK(changes == 1);
}

// Controller 4 with all that is at its ends, set up as the audio driver does it.
struct Way {
    static constexpr std::uint32_t kAsks = 1u << 19, kIn = 0x5000'0000, kOut = 0x0500'0000, kThrough = 0x5500'0000,
                                   kEnd = 0xFFFF'FFFF;
    Diagnostics diag;
    Bus bus;
    Scheduler scheduler;
    std::shared_ptr<Ram> ram = std::make_shared<Ram>(0x20000);
    std::shared_ptr<AudioCodec> codec = std::make_shared<AudioCodec>();
    std::shared_ptr<RegisterList> clocks, port;
    std::shared_ptr<AudioPath> path;
    Dmac dmac{4, bus, diag, scheduler, [this] { return scheduler.now(); }};
    std::vector<std::pair<std::uint64_t, SoundFrame>> heard;  // all but silence
    explicit Way(bool programs = false) {
        using Kind = RegisterList::Kind;
        std::map<Addr, Kind> of_clocks = {{0, Kind::ReadWrite}};
        for (Addr at = 0x08; at <= 0x4C; at += 4)
            of_clocks.emplace(at, Kind::ReadWrite);
        clocks = std::make_shared<RegisterList>("clocks", of_clocks);
        port = std::make_shared<RegisterList>("port",
                                              std::map<Addr, Kind>{{0x04, Kind::ReadWrite}, {0x24, Kind::ReadWrite}});
        path = std::make_shared<AudioPath>(diag, codec, clocks, port, program_digest());
        path->run_programs(programs);
        bus.map_ram(0x1000'0000, ram, 0, 0x20000, "ram");
        dmac.sound = path;
        const auto catch_up = codec->before_change = clocks->before_write =
            port->before_write = [this] { catch_up_all(); };
        path->on_sound = [this](Picoseconds from, ByteSpan samples) {
            for (std::size_t n = 0; n < samples.size(); n += 4) {
                const std::uint32_t both = rd32(samples, n);
                if (both) {
                    heard.emplace_back(sound_frame(from) + n / 4, SoundFrame{static_cast<std::int16_t>(both),
                                                                             static_cast<std::int16_t>(both >> 16)});
                }
            }
        };
        for (const auto& mixer : path->mixers) {
            mixer->before_change = catch_up;
            if (programs) {
                start_program(*mixer);
            } else {
                start(*mixer);
            }
        }
        for (unsigned input = 0; input < 9; input++)
            clock(input, 512 | 1 << 16, 512 | 1 << 16);
        clocks->write(0, 4, 0x1FF);
        port->write(0x04, 4, 1);
        port->write(0x24, 4, 1);
        tell(*codec, 0x1A, 0x19B);
        tell(*codec, 0x31, 0xC0);
        volume(0);
    }
    void catch_up_all() {
        dmac.catch_up_sound();
        path->finish();
    }
    void clock(unsigned input, std::uint32_t one, std::uint32_t other) const {
        clocks->write(0x08 + 8 * input, 4, one);
        clocks->write(0x0C + 8 * input, 4, other);
    }
    void volume(unsigned below) const {
        tell(*codec, 0x28, 0xF9 - below);
        tell(*codec, 0x29, 0x1F9 - below);
    }
    // One tag on a channel of its own.
    void transfer(unsigned channel, std::uint32_t from, std::uint32_t to, std::uint32_t length) {
        const std::uint32_t words[8] = {from, to, length, kAsks, 0, 0, 0, kEnd};
        for (unsigned n = 0; n < 8; n++)
            CHECK(bus.write(0x1001'0000 + 0x20 * channel + 4 * n, 4, words[n]));
        dmac.write(channel * 0x80 + 0x20, 4, 0x1001'0000 + 0x20 * channel);
    }
    void fill(Addr at, std::size_t frames, std::uint32_t both) {
        for (std::size_t n = 0; n < frames; n++)
            CHECK(bus.write(at + static_cast<Addr>(4 * n), 4, both));
    }
    // From the first mixer over the second one to the codec, for so many frames.
    void rest(std::uint32_t frames) {
        transfer(5, 0xE04B'0200, 0xE049'0100, kThrough | 4 * frames);
        transfer(2, 0xE04A'0200, 0xE04B'0140, kThrough | 4 * frames);
    }
};

void goes_its_way(bool programs) {
    Way w(programs);
    w.fill(0x1000'0000, 96, 0xFF00'1000);  // 4096 and -256
    w.scheduler.advance(10 * kMillisecond);
    w.rest(144);  // whoever takes may begin first
    w.transfer(0, 0x1000'0000, 0xE04A'0100, Way::kIn | 384);
    w.scheduler.advance(kMillisecond);
    w.volume(20);  // in the middle of all the transfers: heard from this frame on
    w.scheduler.advance(5 * kMillisecond);
    w.path->finish();
    CHECK(!w.diag.stopped() && w.heard.size() == 96);
    for (std::size_t n = 0; n < w.heard.size(); n++) {
        CHECK(w.heard[n].first == 480 + n);
        CHECK((w.heard[n].second == (n < 48 ? SoundFrame{4096, -256} : SoundFrame{410, -26})));
    }
    // Both ways into both mixers, each one a sound of its own.
    w.heard.clear();
    w.volume(0);
    w.fill(0x1000'1000, 48, 0x0001'0001);
    w.fill(0x1000'2000, 48, 0x0010'0010);
    w.transfer(0, 0x1000'0000, 0xE04A'0100, Way::kIn | 192);
    w.transfer(1, 0x1000'1000, 0xE04A'0140, Way::kIn | 192);
    w.transfer(3, 0x1000'2000, 0xE04B'0100, Way::kIn | 192);
    w.rest(48);
    w.scheduler.advance(2 * kMillisecond);
    w.path->finish();
    CHECK(w.heard.size() == 48 && (w.heard[0].second == SoundFrame{4096 + 17, -256 + 17}));
    // What has been played when a channel is stopped, or given another chain, is heard.
    w.heard.clear();
    w.transfer(5, 0x1000'0000, 0xE049'0100, Way::kIn | 192);
    w.scheduler.advance(kMillisecond / 2);
    w.dmac.write(5 * 0x80 + 0x1C, 4, 0);
    w.path->finish();
    CHECK(w.heard.size() == 24);
    w.transfer(5, 0x1000'0000, 0xE049'0100, Way::kIn | 192);
    w.scheduler.advance(kMillisecond / 4);
    w.transfer(5, 0x1000'0000, 0xE049'0100, Way::kIn | 192);
    w.path->finish();
    CHECK(w.heard.size() == 24 + 12);
    w.scheduler.advance(2 * kMillisecond);
    w.path->finish();
    CHECK(w.heard.size() == 24 + 12 + 48);
    // The port is off: nothing comes to the codec.
    w.heard.clear();
    w.port->write(0x24, 4, 0);
    w.transfer(0, 0x1000'0000, 0xE04A'0100, Way::kIn | 192);
    w.rest(48);
    w.scheduler.advance(2 * kMillisecond);
    w.path->finish();
    CHECK(w.heard.empty() && !w.diag.stopped());
    // Nothing on its way to the port is silence, and what a mixer gives can go to memory too.
    w.transfer(5, 0x1D00'0000, 0xE049'0100, Way::kThrough | 64);
    w.transfer(3, 0x1000'2000, 0xE04B'0100, Way::kIn | 192);
    w.transfer(4, 0xE04B'0200, 0x1000'3000, Way::kOut | 192);
    w.scheduler.advance(2 * kMillisecond);
    std::uint32_t first = 0;
    CHECK(w.bus.read(0x1000'3000, 4, first) && first == 0x0010'0010 && !w.diag.stopped());
}

TEST(sound_goes_its_way) { goes_its_way(false); }
TEST(sound_goes_through_programs) { goes_its_way(true); }

// What a register changes counts from the frame on in which it is written, and what was mixed on another
// thread is told of on this one, a little later but always at the same time.
TEST(sound_changes_in_time) {
    Way w(true);
    w.fill(0x1000'0000, 960, 0x0010'0010);
    w.transfer(0, 0x1000'0000, 0xE04A'0100, Way::kIn | 4 * 960);
    w.rest(960);
    w.scheduler.advance(5 * kMillisecond);
    CHECK(w.heard.empty());
    w.port->write(0x24, 4, 0);  // the codec's port is off for a while
    CHECK(w.heard.size() == 240);
    w.scheduler.advance(5 * kMillisecond);
    w.port->write(0x24, 4, 1);
    w.scheduler.advance(5 * kMillisecond);
    w.clocks->write(0, 4, 0x1FF & ~1);  // no clock for the first input: its program goes on with the last frame it had
    w.scheduler.advance(10 * kMillisecond);
    w.path->finish();
    CHECK(w.heard.size() == 720 && w.heard[239].first == 239 && w.heard[240].first == 480 &&
          w.heard.back().first == 959);
    // While it plays on and on, what is a tenth of a second old is told of.
    std::vector<std::uint64_t> told;
    w.path->on_digital_sound = [&](Picoseconds from, ByteSpan) { told.push_back(sound_frame(from)); };
    w.clocks->write(0, 4, 0x1FF);
    for (unsigned n = 0; n < 24; n++) {
        w.transfer(3, 0x1000'0000, 0xE04B'0100, Way::kIn | 4 * 240);
        w.transfer(2, 0xE04B'0200, 0xE04D'8000, Way::kThrough | 4 * 240);
        w.scheduler.advance(5 * kMillisecond);
    }
    CHECK((told == std::vector<std::uint64_t>{1200, 1440, 1680, 1920}));
    w.path->hand_out(1200 + 25 * 240 - 1);
    CHECK(told.size() == 4);
    w.path->hand_out(1200 + 25 * 240);
    CHECK(told.size() == 5);
    w.path->finish();
    CHECK(told.size() == 24 && told.back() == 1200 + 23 * 240 && !w.diag.stopped());
    // A program in trouble stops the run.
    using namespace mixer_code;
    start_program(*w.path->mixers[1], words(branch(kAlways, kBegin) + Code{0xe500, 0, 0xe500, 0, 0xe500, 0} +
                                            set(enables, 0x77) + branch(kNoCommand, kBegin + 2)));
    w.transfer(5, 0xE04B'0200, 0xE049'0100, Way::kThrough | 4 * 240);
    w.scheduler.advance(6 * kMillisecond);
    w.path->finish();
    CHECK(w.diag.stopped() && w.diag.report().detail.find("audio mixer 1") != std::string::npos);
}

void records(bool programs) {
    Way w(programs);
    std::uint64_t from = 0;
    w.path->on_record = [&](Addr port, std::uint64_t at, std::size_t count) {
        if (!from)
            from = at;
        CHECK(port == 0xE043'0100);
        return Frames(count, SoundFrame{7, 8});
    };
    w.scheduler.advance(kMillisecond);
    w.transfer(6, 0xE043'0100, 0xE04C'0100, Way::kThrough | 192);
    w.transfer(8, 0xE04C'0200, 0x1000'0000, Way::kOut | 192);
    w.scheduler.advance(kMillisecond * 2);
    std::uint32_t first = 0;
    std::uint32_t last = 0;
    CHECK(w.bus.read(0x1000'0000, 4, first) && w.bus.read(0x1000'00BC, 4, last) && first == 0x0008'0007 &&
          last == first);
    CHECK(from == 48 && !w.diag.stopped());
}
TEST(sound_records) {
    records(false);
    records(true);
}

TEST(sound_rates) {
    const auto rate = [](Way& w, Addr to) { return w.path->rate(std::nullopt, to); };
    Way w;
    CHECK((rate(w, 0xE04A'0100) == SoundRate{}) && (rate(w, 0xE049'0100) == SoundRate{}));
    w.clock(3, 41 << 16 | 558, 106 << 16 | 557);  // of mixer 1 its first input: 44,100
    CHECK((rate(w, 0xE04B'0100) == SoundRate{147, 160}) && (rate(w, 0xE04B'0140) == SoundRate{}));
    w.clock(3, 1 << 16 | 768, 1 << 16 | 768);
    CHECK((rate(w, 0xE04B'0100) == SoundRate{2, 3}));
    w.clock(3, 70 << 16 | 557, 249 << 16 | 556);  // PlayStation games: 44,184
    CHECK((rate(w, 0xE04B'0100) == SoundRate{81'664, 88'717}));
    w.clock(3, 511 << 16 | 600, 2 << 16 | 601);  // a fraction finer than any that is used
    CHECK(!rate(w, 0xE04B'0100));
    w.clock(3, 1 << 16 | 511, 1 << 16 | 511);  // faster than the output
    CHECK(!rate(w, 0xE04B'0100));
    w.path->run_programs(true);  // the driver's program can bring that down
    CHECK((rate(w, 0xE04B'0100) == SoundRate{512, 511}));
    w.clock(3, 1 << 16 | 127, 1 << 16 | 127);
    CHECK(!rate(w, 0xE04B'0100));  // but no rate above four times the output's
    w.path->run_programs(false);
    w.clock(3, 0, 0);
    CHECK(!rate(w, 0xE04B'0100));
    w.clock(3, 1 << 16 | 768, 1 << 16 | 768);
    w.clocks->write(0, 4, 0x1FF & ~8);
    CHECK(!rate(w, 0xE04B'0100) && rate(w, 0xE04B'0140));
    for (const Addr nowhere : {0xE04B'0200, 0xE04A'0240, 0xE047'0100, 0xE04D'8004, 0xE050'0000, 0xE049'0104})
        CHECK(!rate(w, nowhere));
    for (const Addr nowhere : {0xE04B'0100, 0xE04A'0240, 0xE048'0100, 0xE050'0000})
        CHECK(!w.path->rate(nowhere, std::nullopt));
    CHECK(w.path->rate(0xE04C'0200, std::nullopt) && w.path->rate(0xE042'0100, std::nullopt) &&
          w.path->rate(0x1D00'0000, 0xE04A'0100));
    // At 32,000 a second 64 frames take two milliseconds, and are 96 when they come out.
    w.clocks->write(0, 4, 0x1FF);
    w.fill(0x1000'0000, 64, 0x03E8'03E8);
    w.transfer(3, 0x1000'0000, 0xE04B'0100, Way::kIn | 256);
    w.transfer(5, 0xE04B'0200, 0xE049'0100, Way::kThrough | 4 * 192);
    w.scheduler.advance(kMillisecond * 199 / 100);
    CHECK(w.dmac.read(3 * 0x80 + 0x24, 4) == 1);
    w.scheduler.advance(kMillisecond / 50);
    CHECK(w.dmac.read(3 * 0x80 + 0x24, 4) == 0);
    w.scheduler.advance(3 * kMillisecond);
    unsigned loud = 0;
    for (const auto& [at, frame] : w.heard)
        loud += frame[0] >= 500;
    CHECK(loud == 96 && !w.diag.stopped());
    // A port that no sound device has stops the run.
    w.transfer(3, 0x1000'0000, 0xE04D'8004, Way::kIn | 256);
    CHECK(w.diag.stopped());
}

// HDMI's sound does not go by the codec, nor by its volumes.
TEST(sound_over_hdmi) {
    Way w;
    CHECK(w.path->rate(std::nullopt, 0xE04D'8000) == SoundRate{});
    w.volume(20);
    w.fill(0x1000'0000, 64, 0xFC18'03E8);
    w.transfer(3, 0x1000'0000, 0xE04D'8000, Way::kIn | 256);  // nobody is there to hear it
    w.scheduler.advance(2 * kMillisecond);
    CHECK(!w.diag.stopped() && w.dmac.read(3 * 0x80 + 0x24, 4) == 0);
    std::vector<std::pair<Picoseconds, Bytes>> sent;
    w.path->on_digital_sound = [&](Picoseconds from, ByteSpan samples) {
        sent.emplace_back(from, Bytes(samples.begin(), samples.end()));
    };
    w.transfer(3, 0x1000'0000, 0xE04D'8000, Way::kIn | 256);
    w.scheduler.advance(2 * kMillisecond);
    CHECK(sent.size() == 1 && sent[0].first == 2 * kMillisecond && sent[0].second.size() == 256 &&
          rd32(sent[0].second, 252) == 0xFC18'03E8);
    CHECK(w.heard.empty() && !w.diag.stopped());
}

// All of it at its place in the machine. No mixer gives anything here: that needs the driver's program.
TEST(vita_machine_sound) {
    MachineOptions options;
    options.dram_bytes = 0x100000;
    VitaMachine m(options);
    const auto write = [&](Addr at, std::uint32_t v) { CHECK(m.arm_bus.write(at, 4, v)); };
    const auto codec = [&](unsigned at, unsigned value) {
        i2c_write(m, 0, AudioCodec::kAddress, {at >> 8, at & 0xFF, value >> 8, value & 0xFF});
    };
    std::vector<std::pair<std::uint64_t, SoundFrame>> pieces;  // how long each is, and its first frame
    m.on_sound = [&](Picoseconds, ByteSpan samples) {
        const std::uint32_t both = rd32(samples, 0);
        pieces.emplace_back(samples.size() / 4,
                            SoundFrame{static_cast<std::int16_t>(both), static_cast<std::int16_t>(both >> 16)});
    };
    codec(0x1A, 0x19B);
    codec(0x31, 0xC0);
    codec(0x28, 0xF9);
    codec(0x29, 0x1F9);
    write(0xE0490004, 1);
    write(0xE0490024, 1);
    const Addr samples = 0x40002000;
    const Addr tags = 0x40004000;
    const Addr dmac = 0xE0400000;
    for (Addr n = 0; n < 192; n++)
        write(samples + 4 * n, 0x01000100);
    const auto play = [&](unsigned channel, Addr to, std::uint32_t frames) {
        const std::uint32_t words[8] = {samples, to, 0x50000000 | 4 * frames, 1u << 19, 0, 0, 0, 0xFFFFFFFF};
        for (Addr n = 0; n < 8; n++)
            write(tags + 0x20 * channel + 4 * n, words[n]);
        write(dmac + 0x80 * channel + 0x20, tags + 0x20 * channel);
    };
    play(5, 0xE0490100, 192);
    const Picoseconds begun = m.scheduler.now();
    m.scheduler.advance(kMillisecond);
    codec(0x29, 0x1F9 - 6);  // is there after five bytes on the bus, 430 us
    m.scheduler.advance(begun + 2 * kMillisecond - m.scheduler.now());
    for (const Addr mixer : {0xE04A0000, 0xE04B0000, 0xE04C0000}) {
        write(mixer + 0x90, 0);  // whatever changes a mixer comes after what has been played
        m.scheduler.advance(kMillisecond / 2);
    }
    m.scheduler.advance(kMillisecond);
    codec(0x29, 0x1F9 - 6);  // the last of it is told of with the next change, or a little later
    const SoundFrame loud{256, 256};
    const SoundFrame low{256, 128};
    CHECK((pieces ==
           std::vector<std::pair<std::uint64_t, SoundFrame>>{{68, loud}, {28, low}, {24, low}, {24, low}, {48, low}}));
    // The clock of an input of mixer 1, at 24,000: 48 frames take two milliseconds.
    write(0xE04DC020, 1 << 16 | 1024);
    write(0xE04DC024, 1 << 16 | 1024);
    write(0xE04DC000, 8);
    play(0, 0xE04B0100, 48);
    std::uint32_t busy = 0;
    m.scheduler.advance(kMillisecond * 3 / 2);
    CHECK(m.arm_bus.read(dmac + 0x24, 4, busy) && busy == 1);
    m.scheduler.advance(kMillisecond);
    CHECK(m.arm_bus.read(dmac + 0x24, 4, busy) && busy == 0 && !m.cmep.diag.stopped());
    // Its other one has no clock.
    play(0, 0xE04B0140, 48);
    CHECK(m.cmep.diag.stopped());
}

}  // namespace

}  // namespace vitaemu
