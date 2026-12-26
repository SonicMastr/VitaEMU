// What of Venezia's firmware no program of the console was seen to use: the coders of speech, CELP and SILK, the echo
// canceller, and the counters. What the firmware wrote it reads back, and it has to sound like what was given.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <random>
#include <string>
#include <vector>

#include "test_util.h"
#include "venezia_firmware.h"

using namespace vitaemu;
using testvnz::Console;

namespace {

using Sound = std::vector<std::int16_t>;

// Something like a voice: a hum of 110 to 150 Hz through three resonances that wander, in syllables.
Sound voice(unsigned rate, unsigned samples) {
    Sound s(samples);
    double phase = 0;
    std::array<std::array<double, 2>, 3> state{};
    for (unsigned i = 0; i < samples; i++) {
        const double t = static_cast<double>(i) / rate, loud = std::max(0.0, std::sin(2 * 3.14159265 * 3.1 * t));
        phase += (130 + 20 * std::sin(5 * t)) / rate;
        double pulse = 0;
        if (phase >= 1) {
            phase -= 1;
            pulse = 1;
        }
        double sum = 0;
        const double formants[] = {500 + 200 * std::sin(4 * t), 1400 + 300 * std::sin(3 * t + 1), 2500};
        for (unsigned n = 0; n < 3; n++) {
            const double r = std::exp(-3.14159265 * 90 / rate), c = 2 * r * std::cos(2 * 3.14159265 * formants[n] / rate);
            const double y = pulse / (n + 1) + c * state[n][0] - r * r * state[n][1];
            state[n] = {y, state[n][0]};
            sum += y;
        }
        s[i] = static_cast<std::int16_t>(std::clamp(sum * loud * 4000, -30000.0, 30000.0));
    }
    return s;
}

// How alike two sounds are, 1 for the same, at the delay that suits them best.
double likeness(const Sound& a, const Sound& b, unsigned most_delay, unsigned* delay = nullptr) {
    double best = -1;
    for (unsigned d = 0; d <= most_delay; d++) {
        double ab = 0, aa = 0, bb = 0;
        for (std::size_t i = 0; i + d < b.size() && i < a.size(); i++) {
            ab += static_cast<double>(a[i]) * b[i + d];
            aa += static_cast<double>(a[i]) * a[i];
            bb += static_cast<double>(b[i + d]) * b[i + d];
        }
        const double r = ab / std::sqrt(aa * bb + 1);
        if (r > best) {
            best = r;
            if (delay)
                *delay = d;
        }
    }
    return best;
}

double energy(const Sound& s, std::size_t from) {
    double sum = 0;
    for (std::size_t i = from; i < s.size(); i++)
        sum += static_cast<double>(s[i]) * s[i];
    return sum;
}

// Functions first to first + 3 or so for one codec, all with the same block of words: 1 to 4 what goes in and comes out,
// 8 and 9 its memory, 12 on what it is asked for.
struct Coder {
    Console& c;
    unsigned release, work;
    Addr control;
    Coder(Console& c, unsigned sizes, unsigned init, unsigned release, unsigned work, std::initializer_list<std::uint32_t> what)
        : c(c), release(release), work(work), control(c.allocate(192)) {
        c.put(control + 48, what);
        c.ask(sizes, {control});
        c.put(control + 32, c.decoder_memory(c.get(control + 36)));
        c.ask(init, {control, c.resource});
    }
    // Returns how many bytes were written.
    std::uint32_t run(Addr in, std::uint32_t size, Addr out, std::uint32_t room) {
        c.put(control + 4, {in, size, out, room});
        c.ask(work, {control});
        CHECK(c.get(control + 8) == size && c.get(control + 16) <= room);
        return c.get(control + 16);
    }
    void close() { c.ask(release, {control}); }
};

// Through a coder and its decoder, `frame` samples at a time.
void there_and_back(Console& c, const char* name, Coder& encoder, Coder& decoder, const Sound& sound, unsigned frame, double alike, std::size_t least, std::size_t most, bool late = false) {
    const Addr pcm = c.allocate(8192), stream = c.allocate(4096), out = c.allocate(16384);
    Sound got;
    std::size_t bytes = 0;
    for (std::size_t at = 0; at + frame <= sound.size(); at += frame) {
        std::memcpy(c.bytes(pcm, frame * 2), &sound[at], frame * 2);
        const std::uint32_t size = encoder.run(pcm, frame * 2, stream, 1024);
        CHECK((size == 0) == (late && at == 0));  // CELP's encoder looks a frame ahead
        if (size == 0)
            continue;
        bytes += size;
        const std::uint32_t written = decoder.run(stream, size, out, 8192);
        CHECK(written == frame * 2);
        const std::size_t end = got.size();
        got.resize(end + frame);
        std::memcpy(&got[end], c.bytes(out, written), written);
    }
    unsigned delay = 0;
    const double r = likeness(sound, got, 1000, &delay), loud = energy(got, 0) / energy(sound, 0);
    if (std::getenv("VITAEMU_TEST_PRINT"))
        std::printf("%s: %zu bytes for %zu samples, %.3f alike, %u later, energy %.2f\n", name, bytes, sound.size(), r, delay, loud);
    CHECK(r > alike && loud > 0.6 && loud < 1.4 && bytes >= least && bytes <= most);
    encoder.close();
    decoder.close();
}

void celp() {
    Console c;
    const Sound sound = voice(8000, 160 * 50);
    for (const auto& [rate, frame] : {std::pair{6600u, 160u}, {12200u, 80u}}) {
        Coder encoder(c, 264, 265, 266, 267, {16, 1, 8000, rate}), decoder(c, 256, 257, 258, 259, {20, 1, 8000, rate, 0});
        there_and_back(c, "CELP", encoder, decoder, sound, frame, 0.8, rate / 8 * 9 / 10, rate / 8 * 11 / 10, true);
    }
}

void silk() {
    Console c;
    for (const std::uint32_t rate : {8000u, 16000u}) {
        const Sound sound = voice(rate, rate);
        const std::uint32_t bits = rate == 8000 ? 12000 : 24000;
        Coder encoder(c, 280, 281, 282, 283, {28, rate, rate, bits, 0, 2, 0}), decoder(c, 272, 273, 274, 275, {8, rate});
        there_and_back(c, "SILK", encoder, decoder, sound, rate / 50, 0.9, bits / 24, bits / 8);
    }
}

// How loud each frequency from 300 to 3000 Hz is, at 16000 samples a second, over all of a sound but its start.
std::vector<double> spectrum(const Sound& s) {
    std::vector<double> all;
    for (unsigned bin = 10; bin <= 96; bin++) {
        double power = 0;
        for (std::size_t at = 4096; at + 512 <= s.size(); at += 512) {
            double re = 0, im = 0;
            for (std::size_t i = 0; i < 512; i++) {
                const double angle = 2 * 3.14159265358979 * bin * static_cast<double>(i) / 512, window = 1 - std::cos(2 * 3.14159265358979 * static_cast<double>(i) / 512);
                re += window * s[at + i] * std::cos(angle);
                im += window * s[at + i] * std::sin(angle);
            }
            power += re * re + im * im;
        }
        all.push_back(std::sqrt(power));
    }
    return all;
}

// A microphone that hears the loudspeaker: the echo has to go, and a voice without an echo has to stay. It does not come
// out as the same wave, for what is under the voice is taken away and the loudness is evened, but as the same tones.
void echo() {
    Console c;
    const Sound far = voice(16000, 512 * 60);
    Sound near(far.size());
    std::mt19937 random(5);
    for (std::size_t i = 0; i < near.size(); i++)
        near[i] = static_cast<std::int16_t>((i >= 200 ? far[i - 200] * 0.4 : 0) + static_cast<int>(random() % 7) - 3);
    const auto run = [&](const Sound& microphone, const Sound& speaker, std::uint32_t how) {
        const Addr control = c.allocate(64), in = c.allocate(1024), other = c.allocate(1024), curve = c.allocate(64);
        c.ask(416, {control});
        c.put(control + 16, c.decoder_memory(c.get(control + 20)));
        c.ask(417, {control, c.resource});
        std::memset(c.bytes(curve, 64), 255, 64);  // all frequencies alike, not the microphone's
        c.ask(421, {control, curve});
        Sound got(microphone.size());
        for (std::size_t at = 0; at < got.size(); at += 512) {
            std::memcpy(c.bytes(in, 1024), &microphone[at], 1024);
            std::memcpy(c.bytes(other, 1024), &speaker[at], 1024);
            c.put(control, {in, other});
            c.ask(420, {control, 0, how});
            CHECK(c.get(control + 8) == 1024);
            std::memcpy(&got[at], c.bytes(in, 1024), 1024);
        }
        c.ask(418, {control});
        return got;
    };
    const Sound left = run(near, far, 0), kept = run(far, Sound(far.size()), 0);
    const double gone = 10 * std::log10(energy(near, near.size() / 2) / (energy(left, left.size() / 2) + 1));
    const std::vector<double> before = spectrum(far), after = spectrum(kept);
    double both = 0, one = 0, other = 0;
    for (std::size_t i = 0; i < before.size(); i++) {
        both += before[i] * after[i];
        one += before[i] * before[i];
        other += after[i] * after[i];
    }
    const double alike = both / std::sqrt(one * other);
    if (std::getenv("VITAEMU_TEST_PRINT"))
        std::printf("an echo %.1f dB weaker; a voice's tones %.3f alike, %.2f times as loud\n", gone, alike, std::sqrt(other / one));
    CHECK(gone > 30 && alike > 0.9 && other > one / 4);

    // Without all of that, only its last part is left: louder by 12 dB, and late by the 31 samples it looks ahead to
    // find what would be too loud.
    Sound quiet(far.size());
    for (std::size_t i = 0; i < quiet.size(); i++)
        quiet[i] = static_cast<std::int16_t>(far[i] / 8);
    const Sound louder = run(quiet, Sound(far.size()), 0x10);
    std::size_t wrong = 0;
    for (std::size_t i = 31; i < louder.size(); i++)
        wrong += louder[i] != (16306 * quiet[i - 31] + 2048) >> 12;
    if (std::getenv("VITAEMU_TEST_PRINT"))
        std::printf("louder: %zu of %zu samples differ\n", wrong, louder.size());
    CHECK(wrong == 0);
}

// Slot 8 has the counters' functions: 4 chooses them all, 2 clears and starts, 3 stops them and adds them up.
void counters() {
    Console c;
    const Addr sums = c.allocate(64);
    CHECK(c.call(4, {}, 8) == 0 && c.call(2, {}, 8) == 0);
    const std::uint64_t began = c.venezia.instructions();
    const Sound sound = voice(8000, 160 * 10);
    Coder encoder(c, 280, 281, 282, 283, {28, 8000, 8000, 12000, 0, 2, 0}), decoder(c, 272, 273, 274, 275, {8, 8000});
    there_and_back(c, "SILK", encoder, decoder, sound, 160, 0.9, 100, 500);
    const std::uint64_t passed = (c.venezia.instructions() - began) * Venezia::kClocksOf16 / 16;
    CHECK(c.call(3, {sums, 41}, 8) == 0);
    std::uint64_t awake = 0;
    for (unsigned n = 0; n < 7; n++) {
        const std::uint32_t busy = c.get(sums + 8 * n), clocks = c.get(sums + 8 * n + 4);
        CHECK(clocks >= passed && clocks < passed + 20'000 && busy <= clocks && busy > 0);
        awake += busy;
    }
    // The coder is one thread, so one core is awake at a time and the others sleep.
    CHECK(awake > passed / 10 * 9 && awake < passed / 10 * 11);
}

}  // namespace

void register_venezia_voice_tests(std::map<std::string, std::function<void()>>& tests) {
    tests["venezia_celp"] = celp;
    tests["venezia_silk"] = silk;
    tests["venezia_echo"] = echo;
    tests["venezia_firmware_counters"] = counters;
}
