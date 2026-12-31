// The PSP bench (stage 5): our own programs from plain ELF files, run by Kermit with the core,
// the system devices and the graphics engine on one clock, and the pictures the LCD DMA brings.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <format>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "common/io.h"
#include "common/png.h"
#include "cpu/allegrex/allegrex_translator.h"
#include "hw/psp/psp_bench.h"
#include "psp_programs.h"
#include "test_util.h"

namespace vitaemu {

using namespace pspprograms;

namespace {

constexpr Picoseconds kMillisecond = 1'000'000'000;

void healthy(const PspBench& bench) {
    if (bench.diag().stopped())
        throw TestFailure("stopped: " + bench.diag().report().kind + ": " + bench.diag().report().detail);
}

std::unique_ptr<PspBench> start(const Bytes& elf) {
    auto bench = std::make_unique<PspBench>();
    bench->load(elf);
    return bench;
}

// Runs until the n-th picture is in the ARM's buffer.
void to_picture(PspBench& bench, std::uint64_t n) {
    for (unsigned i = 0; i < 100 * n && bench.pictures() < n; i++)
        bench.run(kMillisecond);
    healthy(bench);
    CHECK(bench.pictures() == n);
}

std::uint32_t at(const Picture& p, unsigned x, unsigned y) { return p.pixels[y * p.width + x]; }

std::uint64_t fnv(const Picture& p) {
    std::uint64_t h = 0xCBF29CE484222325ull;
    for (const std::uint32_t v : p.pixels) {
        for (int i = 0; i < 4; i++)
            h = (h ^ (v >> (8 * i) & 0xFF)) * 0x100000001B3ull;
    }
    return h;
}

// Writes the picture where VITAEMU_PSP_OUT says, to be looked at.
void keep(const PspBench& bench, const std::string& name) {
    const char* dir = std::getenv("VITAEMU_PSP_OUT");
    if (!dir || !*dir)
        return;
    const Picture& p = bench.picture();
    write_file(std::string(dir) + "/" + name + ".png", png_file(p.width, p.height, p.pixels));
    std::printf("%s: %016llx\n", name.c_str(), static_cast<unsigned long long>(fnv(p)));
}

TEST(psp_bench_elf) {
    const auto refused = [](const Bytes& elf) {
        PspBench bench;
        return throws<std::runtime_error>([&] { bench.load(elf); }) && !bench.kermit().running();
    };
    // A program that stops at once, with 16 bytes of its file and 16 more that are zero.
    Asm a(kLoad);
    a.halt();
    a.b("here");
    a.label("here");
    a.nop();
    a.word(0x12345678);
    const Bytes good = elf_file(a.bytes(), kLoad, kLoad, 32);
    {
        PspBench bench;
        CHECK(bench.kermit().bus().bus().write(kLoad & kPhys, 4, 0));  // memory to be cleared
        CHECK(bench.kermit().bus().bus().write((kLoad & kPhys) + 28, 4, 77));
        bench.load(good);
        CHECK(bench.kermit().running());
        std::uint32_t v = 0;
        CHECK(bench.kermit().bus().bus().read((kLoad & kPhys) + 12, 4, v) && v == 0x12345678);
        CHECK(bench.kermit().bus().bus().read((kLoad & kPhys) + 28, 4, v) && v == 0);
        CHECK(bench.kermit().cpu().pc() == kLoad && bench.kermit().cpu().gpr[29] == PspBench::kStack);
        bench.run(kMillisecond);
        healthy(bench);
        CHECK(bench.kermit().cpu().sleeping());
    }
    // A segment over the edge of two banks.
    {
        PspBench bench;
        Bytes bytes(32, 0);
        bytes[0] = 1;
        bytes[20] = 2;
        bench.load(elf_file(bytes, 0x88FFFFF0, 0x88FFFFF0));
        std::uint32_t v = 0;
        CHECK(bench.kermit().bus().bus().read(0x08FFFFF0, 4, v) && v == 1);
        CHECK(bench.kermit().bus().bus().read(0x09000004, 4, v) && v == 2);
    }
    const auto changed = [&](std::size_t offset, std::uint8_t value) {
        Bytes elf = good;
        elf.at(offset) = value;
        return elf;
    };
    CHECK(refused({}));
    CHECK(refused(changed(1, 'X')));    // not an ELF file
    CHECK(refused(changed(0, '~')));    // an encrypted module begins so
    CHECK(refused(changed(4, 2)));      // 64 bits
    CHECK(refused(changed(5, 2)));      // big-endian
    CHECK(refused(changed(16, 0xA0)));  // not an executable
    CHECK(refused(changed(18, 40)));    // for an ARM
    CHECK(refused(changed(44, 0)));     // no program headers
    CHECK(refused(changed(29, 0x40)));  // they are past the end
    CHECK(refused(Bytes(good.begin(), good.end() - 1)));
    CHECK(refused(elf_file(a.bytes(), 0x84000000, 0x84000000)));  // the video RAM
    CHECK(refused(elf_file(a.bytes(), 0x8BFFFFF8, 0x8BFFFFF8)));  // past the end of memory
    CHECK(refused(elf_file(a.bytes(), kLoad, kLoad + 0x100)));    // entry outside
    CHECK(refused(elf_file(a.bytes(), kLoad, kLoad + 2)));
}

TEST(psp_bench_bars) {
    const auto bench = start(colour_bars());
    to_picture(*bench, 3);
    keep(*bench, "bars");
    const Picture& p = bench->picture();
    CHECK(p.width == 480 && p.height == 272);
    for (unsigned n = 0; n < 8; n++) {
        for (unsigned y : {0u, 135u, 271u}) {
            for (unsigned x : {0u, 30u, 59u})
                CHECK(at(p, n * 60 + x, y) == kBars[n]);
        }
    }
    CHECK(bench->kermit().cpu().sleeping());
}

// The picture of frame 100, and what must be true of it whatever its exact bytes are.
void check_cube(const PspBench& bench) {
    const Picture& p = bench.picture();
    constexpr std::uint32_t kBack = 0xFF402010;
    CHECK(at(p, 0, 0) == kBack && at(p, 479, 0) == kBack && at(p, 0, 271) == kBack && at(p, 479, 271) == kBack);
    CHECK(at(p, 240, 136) != kBack);
    unsigned cube = 0;
    for (const std::uint32_t v : p.pixels)
        cube += v != kBack;
    CHECK(cube > 15000 && cube < 60000);
}

// The pictures as looked at (VITAEMU_PSP_OUT writes them): a cube with three faces seen, the
// checks and the F on each straight in perspective and not mirrored.
constexpr std::uint64_t kCubeHash = 0x60bc3c6234a7f8f1, kCubeVfpuHash = 0x18722a977fb9aa57;

TEST(psp_bench_cube) {
    const auto bench = start(cube(false));
    to_picture(*bench, 100);
    keep(*bench, "cube");
    check_cube(*bench);
    CHECK(fnv(bench->picture()) == kCubeHash);
    // One picture was made for each that was shown.
    CHECK(bench->kermit().cpu().gpr[allegrexasm::s4] == 100);
}

TEST(psp_bench_cube_vfpu) {
    const auto bench = start(cube(true));
    to_picture(*bench, 100);
    keep(*bench, "cube-vfpu");
    check_cube(*bench);
    CHECK(fnv(bench->picture()) == kCubeVfpuHash);
    CHECK(bench->kermit().cpu().gpr[allegrexasm::s4] == 100);
    CHECK(bench->kermit().cpu().gpr[allegrexasm::s3] == 100);  // the handler's count
    // The vector unit and the graphics engine place the vertices alike: all but a few pixels at
    // edges are the same.
    const auto other = start(cube(false));
    to_picture(*other, 100);
    unsigned differ = 0;
    for (std::size_t i = 0; i < other->picture().pixels.size(); i++)
        differ += other->picture().pixels[i] != bench->picture().pixels[i];
    CHECK(differ < 500);
}

// The program translated and interpreted: the same after every picture, to the last register.
TEST(psp_bench_cube_both_ways) {
    for (const bool vfpu : {false, true}) {
        const auto one = start(cube(vfpu));
        const auto other = start(cube(vfpu));
        Allegrex& x = one->kermit().cpu();
        Allegrex& y = other->kermit().cpu();
        x.translated(true);
        y.translated(false);
        for (unsigned n = 1; n <= 20; n++) {
            to_picture(*one, n);
            to_picture(*other, n);
            CHECK(one->picture().pixels == other->picture().pixels);
            CHECK(x.pc() == y.pc() && x.cycles() == y.cycles() && x.instructions() == y.instructions() &&
                  x.hi == y.hi && x.lo == y.lo && x.fcr31 == y.fcr31);
            CHECK(std::ranges::equal(x.gpr, y.gpr) && std::ranges::equal(x.fpr, y.fpr) &&
                  std::ranges::equal(x.cop0, y.cop0));
            CHECK(std::ranges::equal(x.vfpu.v, y.vfpu.v) && std::ranges::equal(x.vfpu.ctrl, y.vfpu.ctrl));
        }
        CHECK(!AllegrexTranslator::possible() || (x.translator() && x.translator()->ran() > x.instructions() / 2));
    }
}

// With its times and caches the core still makes the same picture: the program goes around the caches for what others
// read, or writes it back.
TEST(psp_bench_times) {
    const auto bench = start(cube(true));
    bench->kermit().take_time();
    to_picture(*bench, 100);
    CHECK(fnv(bench->picture()) == kCubeVfpuHash);
    CHECK(bench->kermit().cpu().gpr[allegrexasm::s4] == 100);
    CHECK(!bench->kermit().cpu().translator());
}

TEST(psp_bench_call_arm) {
    constexpr std::uint32_t kColour = 0xFF3070D0;
    const auto bench = start(call_arm());
    std::vector<unsigned> raised;
    bench->kermit().on_arm_interrupt = [&](unsigned line) { raised.push_back(line); };
    Device& sram = *bench->kermit().arm_sram();
    Device& lines = *bench->kermit().arm_lines();
    const auto main_word = [&](std::uint32_t phys) {
        std::uint32_t v = 0;
        CHECK(bench->kermit().bus().bus().read(phys, 4, v));
        return v;
    };
    const auto wait_for = [&](std::size_t calls) {
        for (unsigned i = 0; i < 100 && raised.size() < calls; i++)
            bench->run(kMillisecond);
        healthy(*bench);
        CHECK(raised.size() == calls && raised.back() == 4);
    };
    const auto answer = [&] {
        lines.write(0x80 + 4 * 7, 4, ~0u);
        lines.write(4 * 7, 4, 1);
    };
    wait_for(1);
    bench->run(5 * kMillisecond);
    CHECK(raised.size() == 1);  // it waits for us
    CHECK(sram.read(0x800, 4) == (kCallMode << 16 | kAskColour));
    const std::uint32_t request = sram.read(0x804, 4);
    CHECK(main_word(request) == 480 && main_word(request + 4) == 272);
    sram.write(0x840, 4, kColour);
    sram.write(0x844, 4, 41);
    answer();
    wait_for(2);
    CHECK(sram.read(0x800, 4) == (kCallMode << 16 | kTellBack));
    CHECK(main_word(request) == 42);
    answer();
    to_picture(*bench, bench->pictures() + 2);
    CHECK(at(bench->picture(), 0, 0) == kColour && at(bench->picture(), 479, 271) == kColour);
    CHECK(bench->kermit().cpu().sleeping() && raised.size() == 2);
}

// The cube as a PSP rounds it: the same picture but for the lowest bits and the rims, and the same each time.
TEST(psp_bench_exact) {
    const auto turned = [](bool exact) {
        auto bench = std::make_unique<PspBench>();
        if (exact)
            bench->kermit().be_exact();
        bench->load(cube(false));
        to_picture(*bench, 12);
        return bench;
    };
    const auto plain = turned(false);
    const auto exact = turned(true);
    keep(*plain, "exact-off");
    keep(*exact, "exact-on");
    int other = 0;
    int far = 0;
    for (std::size_t i = 0; i < plain->picture().pixels.size(); i++) {
        const std::uint32_t a = plain->picture().pixels[i];
        const std::uint32_t b = exact->picture().pixels[i];
        int most = 0;
        for (const int shift : {0, 8, 16})
            most = std::max(most, std::abs(static_cast<int>(a >> shift & 0xFF) - static_cast<int>(b >> shift & 0xFF)));
        other += most != 0;
        far += most > 12;
    }
    std::printf("%d pixels differ, %d of them by more than 12\n", other, far);
    CHECK(other > 0 && far < 1500);
    CHECK(turned(true)->picture().pixels == exact->picture().pixels);
}

// The graphics engine on Kermit's bus and clock: its end comes after its work, as its interrupt,
// and is seen by a core that has been running all the while.
TEST(psp_ge_joined) {
    Asm a(kLoad);
    a.label("list");
    for (const std::uint32_t w :
         {std::uint32_t{gc::fbp} << 24, std::uint32_t{gc::fbw} << 24 | 512, std::uint32_t{gc::fpf} << 24 | 3,
          std::uint32_t{gc::scissor2} << 24 | 479 | 271u << 10, std::uint32_t{gc::region2} << 24 | 479 | 271u << 10,
          std::uint32_t{gc::cmode} << 24 | 1 | 3u << 8,  // no depth here
          std::uint32_t{gc::vtype} << 24 | 3u << 7 | 1u << 23, std::uint32_t{gc::base} << 24 | 0x080000,
          std::uint32_t{gc::vadr} << 24 | 0x804100, std::uint32_t{gc::prim} << 24 | 6u << 16 | 2,
          std::uint32_t{gc::finish} << 24, std::uint32_t{gc::end} << 24})
        a.word(w);
    a.org(kLoad + 0x100);
    for (const float x : {0.0f, 480.0f}) {
        a.word(bits(x));
        a.word(bits(x != 0 ? 272.0f : 0.0f));
        a.word(bits(0));
    }
    a.label("start");
    set(a, pspmap::ge + 0x308, 4);  // FINISH
    set(a, pspmap::interrupts + 0x08, 1u << pspirq::ge);
    a.li(t0, 0x400);  // IP2 ends a halt
    a.mtc0(t0, 12);
    set(a, pspmap::ge + 0x108, kLoad & kPhys);
    a.mfc0(s0, 9);
    set(a, pspmap::ge + 0x100, 1);
    a.li(t2, kUncached | pspmap::ge);
    a.lw(s1, 0x100, t2);  // still busy
    a.li(t3, kUncached | pspmap::interrupts);
    a.label("wait");  // awake all the while
    a.lw(t0, 0, t3);
    a.srl(t0, t0, pspirq::ge);
    a.andi(t0, t0, 1);
    a.beq(t0, zero, "wait");
    a.nop();
    a.mfc0(s2, 9);
    a.lw(s3, 0x304, t2);
    set(a, pspmap::ge + 0x310, 4);
    a.label("done");
    a.halt();
    a.b("done");
    a.nop();
    const auto bench = start(program_of(a));
    bench->run(10 * kMillisecond);
    healthy(*bench);
    Allegrex& cpu = bench->kermit().cpu();
    CHECK(cpu.sleeping());
    CHECK(cpu.gpr[s1] & 1);
    CHECK(cpu.gpr[s3] & 4);
    // 480 x 272 pixels at two a clock of 166 MHz are 393 us: 131,000 of the core's at 333 MHz.
    const std::uint32_t taken = cpu.gpr[s2] - cpu.gpr[s0];
    CHECK(taken > 130'000 && taken < 133'000);
    std::uint32_t pending = 1;
    CHECK(bench->kermit().bus().bus().read(pspmap::interrupts, 4, pending) && pending == 0);
}

TEST(psp_ge_stops) {
    const struct {
        std::uint32_t command;
        const char* kind;
        const char* about;
    } cases[] = {
        {0x29u << 24, "graphics engine", "command 0x29"},
        {std::uint32_t{gc::ap2} << 24, "graphics engine", "AP2"},
    };
    for (const auto& c : cases) {
        Asm a(kLoad);
        a.label("list");
        a.word(c.command);
        a.label("start");
        set(a, pspmap::ge + 0x108, kLoad & kPhys);
        set(a, pspmap::ge + 0x100, 1);
        a.halt();
        const auto bench = start(program_of(a));
        bench->run(10 * kMillisecond);  // nothing is thrown out of it
        CHECK(bench->diag().stopped());
        CHECK(bench->diag().report().kind == c.kind);
        CHECK(bench->diag().report().detail.find(c.about) != std::string::npos);
        CHECK(bench->diag().report().pc > a.address_of("start"));
    }
    // A register it does not have stops like any other.
    Asm a(kLoad);
    a.label("start");
    set(a, pspmap::ge + 0x500, 1);
    a.halt();
    const auto bench = start(program_of(a));
    bench->run(kMillisecond);
    CHECK(bench->diag().stopped() && bench->diag().report().kind == "unmapped access");
}

// Not a test: the programs as ELF files, to try vitaemu-psp with. VITAEMU_PSP_OUT names where.
MANUAL_TEST(psp_write_programs) {
    const std::string dir = env_or_skip("VITAEMU_PSP_OUT");
    for (const auto& [name, elf] : all_programs())
        write_file(std::format("{}/{}.elf", dir, name), elf);
}

}  // namespace

}  // namespace vitaemu
