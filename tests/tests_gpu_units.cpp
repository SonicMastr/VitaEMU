// The GPU with a microkernel of our own, which does what a list in memory says each time that
// something happens. docs/hardware/gpu.md (The microkernel).
#include <vector>

#include "core/diagnostics.h"
#include "core/scheduler.h"
#include "event_code.h"
#include "gpu_world.h"
#include "hw/gpu/sgx.h"
#include "hw/gpu/transfer.h"
#include "test_util.h"

using namespace vitaemu;
using namespace gpu_test;
using namespace event_code;

namespace {
constexpr Picoseconds kMillisecond = 1'000'000'000;
// A register that the task writes, or one that it reads and where to
struct Do {
    std::uint32_t what, offset, with;
};
Do put_in(Addr offset, std::uint32_t value) { return {1, static_cast<std::uint32_t>(offset), value}; }
Do read_to(Addr offset, std::uint32_t at) { return {2, static_cast<std::uint32_t>(offset), at}; }

Code get_by(Arg to, Arg place) { return join({{0xFE20'0000, to.n << 21}, third(place)}); }

struct Units : Scene {
    Diagnostics diag;
    Scheduler scheduler;
    Sgx gpu{bus, diag, scheduler, [this] { return scheduler.now(); }};
    bool line = false;
    std::uint32_t list = put(Words(1024)), log = put(Words(1024)), state = put({list, log}), found = put(Words(16));

    Units() {
        gpu.on_interrupt = [this](bool level) { line = level; };
        gpu.run_microkernel();
        const std::uint32_t name = shader({
            kSteps, number(r(10), state), load(r(0), r(10), 0, 1, kOne), load(r(1), r(10), 1, 1, kOne),
            store(r(1), 1, pa(0), 1, kOne | kNext), store(r(1), 1, pa(1), 1, kOne | kNext),
            load(r(2), r(0), 1, 1, kOne | kNext),  // 6: what to do next
            test(0, kTestAnd, r(2), num(3), kIsZero), jump(18, 1),
            load(r(3), r(0), 1, 1, kOne | kNext), load(r(4), r(0), 1, 1, kOne | kNext),
            test(1, kTestAnd, r(2), num(1), kIsNot), jump(16, 2),
            get_by(r(5), r(3)), store(r(4), 0, r(5), 1, kOne), jump(6),
            set_by(r(3), r(4)), jump(6),                                          // 16
            store(r(10), 0, r(0), 1, kOne), store(r(10), 1, r(1), 1, kOne), kDone});  // 18
        const Small program = small({0, 0x100, name, 1}, {0x0702'0806, 0x0702'1906, 0x0700'0B85});
        gpu.write(0xC84, 4, kDirectory);
        for (Addr n = 0; n < 16; n++)
            gpu.write(0xA0C + 4 * n, 4, kCode >> 6);
        gpu.write(0x8A68, 4, program.at);
        gpu.write(0x8A6C, 4, program.size);
    }
    // What the next events set off, one list for each
    void next(const std::vector<std::vector<Do>>& lists) {
        Words words;
        for (const auto& each : lists) {
            for (const Do& d : each)
                words.insert(words.end(), {d.what, d.offset / 4, d.with});
            words.push_back(0);
        }
        words.push_back(0);
        memory().write(memory().word(state), words.data(), words.size() * 4);
    }
    void start() { gpu.write(0x8AC0, 4, 1); }
    void kick(const std::vector<Do>& what = {}) {
        next({what});
        gpu.write(0x8AC8, 4, 1);
    }
    std::uint32_t read(Addr offset) {  // as the microkernel sees it
        kick({read_to(offset, found)});
        return memory().word(found);
    }
    // The events so far, each as its two words
    Words seen() {
        Words out((memory().word(state + 4) - log) / 4);
        memory().read(log, out.data(), out.size() * 4);
        return out;
    }
};
bool stops(const Do& what) {
    Units w;
    w.start();
    w.kick({what});
    return w.diag.stopped();
}

void gpu_units_start() {
    Units w;
    CHECK(w.gpu.read(0xB10, 4) == 0x1'0000 && w.gpu.read(0x024, 4) == 0x20106);
    for (Addr core = 1; core < 6; core++)
        CHECK(w.gpu.read(core * 0x4000 + 8, 4) == 0);
    w.start();
    w.kick();
    CHECK((w.seen() == Words{0, 0, 0, 0x40}) && w.gpu.read(0xB10, 4) == 0x1'0002 && !w.diag.stopped() && !w.line);
    // What it tells the driver: only what is in the mask is an interrupt, and the driver takes it back
    w.kick({put_in(0x12C, 0x4000), put_in(0x118, 2)});
    CHECK(w.gpu.read(0x12C, 4) == 0x4000 && w.gpu.read(0x118, 4) == 2 && !w.line);
    w.gpu.write(0x130, 4, 0x4000);
    CHECK(w.line);
    w.kick({put_in(0x12C, 0x8000)});  // more, and the first stays
    CHECK(w.gpu.read(0x12C, 4) == 0xC000);
    w.gpu.write(0x134, 4, 0x4000);
    CHECK(!w.line && w.gpu.read(0x12C, 4) == 0x8000);
    w.gpu.write(0x110, 4, 2);
    CHECK(w.line);
    w.kick({put_in(0x114, 2), put_in(0x134, 0x8000)});  // or it does so itself
    CHECK(!w.line && w.gpu.read(0x118, 4) == 0 && w.gpu.read(0x12C, 4) == 0);
    CHECK(throws<UnmappedOffset>([&] { (void)w.gpu.read(0x018, 4); }) && throws<UnmappedOffset>([&] { w.gpu.write(0xC84, 2, 0); }));
    // Nothing is left of it after a reset
    w.gpu.reset();
    CHECK(w.gpu.read(0xB10, 4) == 0x1'0000 && w.gpu.read(0xC84, 4) == 0 && w.gpu.read(0x024, 4) == 0x20106);
    w.gpu.write(0x8AC8, 4, 1);  // told something before its start
    CHECK(w.diag.stopped() && w.diag.report().kind == "gpu");
}

// What it asks for is answered at once, each with its bit
void gpu_units_answers() {
    Units w;
    w.start();
    constexpr struct {
        Addr asked;
        std::uint32_t with;
        Addr status;
        std::uint32_t bit;
        Addr clear;
    } kAsked[] = {{0x380, 1, 0x118, 0x20, 0x114}, {0x694, 1, 0x12C, 0x10, 0x134}, {0x694, 4, 0x12C, 0x20, 0x134}, {0x698, 2, 0x12C, 0x200, 0x134},
                  {0x24C, 1, 0x12C, 0x10'0000, 0x134}, {0x224, 0x4000'0000, 0x12C, 0x400, 0x134}, {0x810, 1, 0x118, 0x80, 0x114},
                  {0xAD0, 1, 0x138, 2, 0x140}, {0x4D2C, 0x40, 0x4D10, 2, 0x4D14}, {0x4D28, 0x44, 0x4D10, 1, 0x4D14}, {0x4368, 1, 0x436C, 1, 0x4370}};
    for (const auto& a : kAsked) {
        w.kick({read_to(a.status, w.found), put_in(a.asked, a.with), read_to(a.status, w.found + 4), put_in(a.clear, a.bit), read_to(a.status, w.found + 8)});
        CHECK(!w.diag.stopped() && w.memory().word(w.found) == 0 && w.memory().word(w.found + 4) == a.bit && w.memory().word(w.found + 8) == 0);
    }
    // One that keeps what it is given, for each core too
    w.kick({put_in(0x410, 0x1234), put_in(0x844C0, 0)});
    CHECK(w.diag.stopped());
}

void gpu_units_unknown() {
    Units w;
    w.start();
    w.kick({put_in(0x410, 0x1234), put_in(0x84C0, 1), put_in(0x144C0, 4)});
    CHECK(w.read(0x410) == 0x1234 && w.read(0x84C0) == 1 && w.read(0xC4C0) == 0 && w.read(0x144C0) == 4 && !w.diag.stopped());
    CHECK(stops(put_in(0x018, 1)) && stops(read_to(0x018, w.found)) && stops(put_in(0x694, 8)) && stops(put_in(0x1'FFFC, 1)) && !stops(put_in(0x410, 1)));
}

void gpu_units_timer() {
    Units w;
    w.start();
    w.kick({put_in(0x8ACC, 1u << 24 | 111'000)});  // clocks of 111 MHz: a millisecond
    w.scheduler.advance(kMillisecond / 2);
    CHECK(w.seen().size() == 4);
    w.scheduler.advance(3 * kMillisecond);
    CHECK((w.seen() == Words{0, 0, 0, 0x40, 2, 0, 2, 0, 2, 0}));
    w.gpu.set_clock(222'000'000);
    w.kick({put_in(0x8ACC, 1u << 24 | 111'000)});  // from now on
    w.scheduler.advance(kMillisecond + kMillisecond / 4);
    CHECK(w.seen().size() == 12 + 2 * 2);
    w.kick({put_in(0x8ACC, 111'000)});  // it does not count
    const std::size_t so_far = w.seen().size();
    w.scheduler.advance(5 * kMillisecond);
    CHECK(w.seen().size() == so_far && !w.diag.stopped());
}

// The lists of geometry memory come back as they were given: no page is ever taken
void gpu_units_page_lists() {
    Units w;
    w.start();
    w.kick({put_in(0x61C, 0x0012'0034), put_in(0x648, 0x0056'0000), put_in(0x638, 0x0007'0009), put_in(0x684, 1),
            put_in(0x604, 0x0078'009A), put_in(0x64C, 0x00BC'0000), put_in(0x660, 0x0003'0005), put_in(0x680, 1), read_to(0x118, w.found)});
    CHECK(w.memory().word(w.found) == 3);
    CHECK(w.read(0x700) == 0x0012'0034 && w.read(0x710) == 0x56 && w.read(0x724) == 0x0009'0000 && w.read(0x72C) == 0x0007'0000);
    CHECK(w.read(0x70C) == 0x0078'009A && w.read(0x71C) == 0xBC && w.read(0x728) == 5 && w.read(0x730) == 3 && w.read(0x4754) == 7);
}

// The unit that copies begins once the task has ended, with the memory of the directory that is chosen
void gpu_units_copy() {
    Units w;
    w.start();
    const std::uint32_t to = w.put(Words(16));
    const Words fill{0x4000'0000 | 6 << 16 | 16, to, 0x5000'0000 | 6 << 16 | 16, to, 0x6000'0010, 0x8765'4321, 0, 4u << 13 | 4, 0x8000'0000};
    std::vector<Do> what{put_in(0xC38 + 4 * 2, kDirectory), put_in(0xC78, 3u << 16)};
    for (const std::uint32_t word : fill)
        what.push_back(put_in(0x4180, word));
    w.kick(what);
    CHECK(w.seen().size() == 4 && w.read(0x412C) == 0);
    w.next({{read_to(0x412C, w.found), put_in(0x4134, 0x800'0000), read_to(0x412C, w.found + 4)}});
    w.scheduler.advance(kMillisecond);
    const Words seen = w.seen();
    CHECK(seen.size() == 8 && seen[6] == 0x1000 && seen[7] == 0 && !w.diag.stopped());
    CHECK(w.memory().word(w.found) == 0x800'0000 && w.memory().word(w.found + 4) == 0);
    for (unsigned n = 0; n < 16; n++)
        CHECK(w.memory().word(to + 4 * n) == 0x8765'4321);
}

// Pages are remembered until it is said that the tables have changed
void gpu_units_pages() {
    Units w;
    w.start();
    const std::uint32_t at = w.put(Words(1024), 4096), page = (at - kGpu) / 0x1000;
    w.memory().set_word(at, 5);
    const std::uint32_t name = w.shader({number(r(1), at), load(r(1), r(1), 0, 1, kOne), number(r(2), w.found), store(r(2), 0, r(1), 1, kOne), kDone});
    const auto program = w.small({0, 0x100, name, 1}, {0x0702'0806, 0x0702'1906, 0x0700'0B85});
    const auto look = [&] {
        w.gpu.write(0x8A68, 4, program.at);
        w.gpu.write(0x8AC8, 4, 1);
        return w.memory().word(w.found);
    };
    const Addr entry = kTable + 4 * page, other = kDram + 0x4F'F000;
    w.bus.write(other, 4, 6);
    const std::uint32_t old = w.gpu.read(0x8A68, 4);
    CHECK(look() == 5);
    w.bus.write(entry, 4, static_cast<std::uint32_t>(other) | 1);
    CHECK(look() == 5);
    w.gpu.write(0x8A68, 4, old);
    w.kick({put_in(0xC34, 4)});
    CHECK(look() == 6 && !w.diag.stopped());
}

// A page may be a device's: the driver of a kit in development mode maps the performance monitor
void gpu_units_device_pages() {
    struct Marks : Device {
        std::vector<std::array<std::uint32_t, 2>> written;
        const char* name() const override { return "marks"; }
        std::uint32_t read(Addr offset, unsigned) override { throw UnmappedOffset(name(), offset); }
        void write(Addr offset, unsigned size, std::uint32_t value) override {
            if (size != 4 || offset != 8)
                throw UnmappedOffset(name(), offset);
            written.push_back({static_cast<std::uint32_t>(offset), value});
        }
    };
    for (const std::uint32_t inside : {8u, 12u}) {
        Units w;
        const auto marks = std::make_shared<Marks>();
        w.bus.map_device(0xE50D'0000, 0x1000, marks);
        const std::uint32_t at = w.put(Words(1024), 4096);
        w.bus.write(kTable + 4 * ((at - kGpu) / 0x1000), 4, 0xE50D'0001);
        const std::uint32_t name = w.shader({number(r(1), at + inside), number(r(2), 0x3400'1234), store(r(1), 0, r(2), 1, kOne), kDone});
        w.gpu.write(0x8A68, 4, w.small({0, 0x100, name, 1}, {0x0702'0806, 0x0702'1906, 0x0700'0B85}).at);
        w.start();
        if (inside == 8)
            CHECK(!w.diag.stopped() && marks->written.size() == 1 && marks->written[0][1] == 0x3400'1234);
        else  // a register that the device does not know
            CHECK(w.diag.stopped() && marks->written.empty());
    }
}

// The registers for a scene from the words of a command and of its details, as the microkernel moves them
struct Drawing {
    std::vector<Do> geometry, picture;
};
Drawing drawing(Units& w) {
    const Renderer::Command c = w.command();
    constexpr struct {
        unsigned word;
        Addr offset;
    } kCommand[] = {{19, 0x821C}, {142, 0x204}, {148, 0x238}, {149, 0x23C}, {158, 0x240}, {159, 0x244}, {160, 0x248}, {161, 0xA04}, {165, 0x250}};
    Drawing d;
    d.geometry = {put_in(0x24C, 1), put_in(0xA74, c[7] | 0x800'0000), put_in(0x218, c[147] | 0x0130'0000)};
    for (const auto& [word, offset] : kCommand)
        d.geometry.push_back(put_in(offset, c[word]));
    d.geometry.push_back(put_in(0x200, 1));
    constexpr Addr kDetails[] = {0x084C0, 0x0C4C0, 0x104C0, 0x144C0, 0x0CAC, 0x0CB0, 0x0400, 0x0414, 0x042C, 0x0424, 0x044C, 0x0408, 0x4510, 0x4514, 0x4518, 0x451C,
                                 0x00528, 0x00520, 0x00524, 0x00148, 0x0418, 0x041C, 0x0420, 0x850C, 0xC50C, 0x1050C, 0x1450C, 0x0480, 0x0484, 0x0488, 0x048C, 0x0490,
                                 0x004B8, 0x004BC, 0x004C4, 0x004CC, 0x04C8, 0x04DC, 0x0800, 0x0A5C, 0x0A60};
    for (unsigned n = 0; n < std::size(kDetails); n++)
        d.picture.push_back(put_in(kDetails[n], w.memory().word(c[16] + 4 * n)));
    const std::uint32_t background = w.put({c[2], c[3], c[4]});
    d.picture.push_back(put_in(0x4C4, background >> 4));
    d.picture.push_back(put_in(0x408, c[19]));
    d.picture.push_back(put_in(0x428, 1));
    return d;
}

void gpu_units_scene() {
    Scene plain;
    const Words sheets = sheet(-0.5f, -0.5f, 0.5f, 0.75f, 0.25f, 1, 0.5f, 0.25f, 1);
    plain.draw(sheets, {0, 1, 2, 2, 1, 3});
    plain.render();

    Units w;
    w.start();
    w.draw(sheets, {0, 1, 2, 2, 1, 3});
    const Drawing d = drawing(w);
    w.kick(d.geometry);
    if (w.diag.stopped())
        throw std::runtime_error(w.diag.report().detail);
    // While it is made something goes on in it
    w.scheduler.advance(2'000'000);
    const std::uint32_t before = w.read(0x904);
    w.scheduler.advance(2'000'000);
    CHECK(w.read(0x904) != before && w.read(0x910) == 0 && (w.read(0x8B18) & 0xFFFF) != 0 && (w.read(0x8B14) & 0x1'FFFF) == 0x1'0000);
    const std::size_t so_far = w.seen().size();
    w.next({{read_to(0x12C, w.found), put_in(0x134, 0x2000)}});
    w.scheduler.advance(100 * kMillisecond);
    CHECK(w.seen().size() == so_far + 2 && w.seen()[so_far] == 0x10 && w.memory().word(w.found) == 0x2000 + 0x10'0000);
    CHECK(w.read(0x904) == 0);

    CHECK(w.at(40, 24) == 0x1234'5678);
    w.kick(d.picture);
    if (w.diag.stopped())
        throw std::runtime_error(w.diag.report().detail);
    const std::size_t then = w.seen().size();
    w.next({{read_to(0x12C, w.found)}});
    w.scheduler.advance(100 * kMillisecond);
    CHECK(w.seen().size() == then + 2 && w.seen()[then] == 0xC && (w.memory().word(w.found) & 0x4'0001) == 0x4'0001 && !w.diag.stopped());
    for (unsigned y = 0; y < Scene::kHeight; y++)
        for (unsigned x = 0; x < Scene::kWidth; x++)
            CHECK(w.at(x, y) == plain.at(x, y));
    CHECK(plain.at(40, 24) != plain.at(0, 0));
    // Nobody is at work
    CHECK(w.read(0x8AA4) == 0xAAAA'AAAB && w.read(0xCAA4) == 0xAAAA'AAAA && w.read(0x8AA8) == 0xAAAA'AAAA);
}
}  // namespace

void register_gpu_unit_tests(std::map<std::string, std::function<void()>>& tests) {
    tests["gpu_units_start"] = gpu_units_start;
    tests["gpu_units_answers"] = gpu_units_answers;
    tests["gpu_units_unknown"] = gpu_units_unknown;
    tests["gpu_units_timer"] = gpu_units_timer;
    tests["gpu_units_page_lists"] = gpu_units_page_lists;
    tests["gpu_units_copy"] = gpu_units_copy;
    tests["gpu_units_pages"] = gpu_units_pages;
    tests["gpu_units_device_pages"] = gpu_units_device_pages;
    tests["gpu_units_scene"] = gpu_units_scene;
}
