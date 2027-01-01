// vitaemu-psp: runs a program of ours on the emulated PSP hardware, on a bench. No kernel and no
// Sony file has any part in it.
#ifdef _MSC_VER
#include <windows.h>

#include <crtdbg.h>
#endif
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <thread>

#include "common/io.h"
#include "common/numbers.h"
#include "common/png.h"
#include "common/processor.h"
#include "hw/psp/psp_bench.h"
#include "window.h"

namespace vitaemu {
namespace {

constexpr Picoseconds kSecond = 1'000'000'000'000;
constexpr Picoseconds kFrame = kSecond * 1001 / 60000;  // 59.94 a second
constexpr unsigned kSecondsWithoutWindow = 10;

void usage(std::FILE* to) {
    std::fprintf(to,
                 "usage: vitaemu-psp <program.elf> [--window] [--seconds <n>] [--picture <file>]\n"
                 "                   [--interpreter] [--psp-times] [--psp-exact]\n"
                 "\n"
                 "A test bench: the program, a plain MIPS executable of our own, is put into the PSP's\n"
                 "main memory and started at its entry on the emulated core, graphics engine and\n"
                 "display. There is no kernel and no Sony code, and no Vita starts a program like this.\n"
                 "--window shows the picture as the ARM receives it, at the machine's own speed or slower.\n"
                 "       Closing it ends the run.\n"
                 "--seconds ends the run after so many seconds of the machine's clock. Without it and\n"
                 "       without --window the run ends after %u.\n"
                 "--picture writes the last picture to a PNG file.\n"
                 "--interpreter has the program interpreted instead of translated into the PC's own code.\n"
                 "--psp-times has the processor, the graphics engine and copies take the time that they take\n"
                 "       on a PSP, as far as it is known. The processor has its caches then, with what is in them:\n"
                 "       what the program forgets to write back is missed. It is interpreted.\n"
                 "--psp-exact has the graphics drawn and the vector unit calculate with a PSP's own rounding and\n"
                 "       rules, to the bit where they are known. That is slower.\n",
                 kSecondsWithoutWindow);
}

int run(const std::string& program, bool with_window, unsigned seconds, const std::string& picture_file, bool times,
        bool exact) {
    const auto bench = std::make_unique<PspBench>();
    if (times)
        bench->kermit().take_time();
    if (exact)
        bench->kermit().be_exact();
    bench->load(read_file(program));
    std::printf("vitaemu-psp: a bench. Our own program on the emulated PSP hardware: no kernel, no Sony code.\n");
    std::fflush(stdout);
    std::uint32_t told = 0;
    bench->kermit().on_arm_interrupt = [&told](unsigned line) {
        if (!(told >> line & 1))
            std::printf("the program raised line %u to the ARM; nobody answers on this bench\n", line);
        told |= 1u << line;
        std::fflush(stdout);
    };
    std::unique_ptr<Window> window;
    if (with_window)
        window = std::make_unique<Window>();

    using Clock = std::chrono::steady_clock;
    const Clock::time_point began = Clock::now();
    Clock::time_point due = began;
    const Picoseconds end = seconds ? seconds * kSecond : ~Picoseconds{0};
    std::uint64_t shown = 0;
    while (bench->now() < end && !bench->diag().stopped() && !(window && window->closed())) {
        const Picoseconds step = std::min(kFrame, end - bench->now());
        bench->run(step);
        if (window) {
            if (bench->pictures() != shown) {
                shown = bench->pictures();
                window->show(bench->picture());
            }
            // Not faster than the machine; a host that is behind does not catch up later.
            due += std::chrono::nanoseconds(step / 1000);
            if (due > Clock::now()) {
                std::this_thread::sleep_until(due);
            } else {
                due = Clock::now();
            }
        }
    }
    const double host = std::chrono::duration<double>(Clock::now() - began).count();
    std::printf("%.3f s of the machine's clock, %llu pictures, in %.3f s (%.1f pictures a second)\n",
                static_cast<double>(bench->now()) / kSecond, static_cast<unsigned long long>(bench->pictures()), host,
                host > 0 ? static_cast<double>(bench->pictures()) / host : 0.0);
    if (!picture_file.empty()) {
        const Picture& p = bench->picture();
        write_file(picture_file, png_file(p.width, p.height, p.pixels));
        std::printf("picture written to %s\n", picture_file.c_str());
    }
    if (bench->diag().stopped()) {
        const StopReport& r = bench->diag().report();
        std::printf("stopped: %s: %s (pc 0x%08x)\n", r.kind.c_str(), r.detail.c_str(), r.pc);
        return 1;
    }
    return 0;
}

int program(int argc, char** argv) {
#ifdef _MSC_VER
    // A failure ends with a message and an exit status, never a dialog box.
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    _set_error_mode(_OUT_TO_STDERR);
#endif
    std::string program;
    std::string picture;
    bool window = false;
    bool times = false;
    bool exact = false;
    std::uint32_t seconds = 0;
    for (int i = 1; i < argc; i++) {
        const std::string a = argv[i];
        if (a == "--help" || a == "-h") {
            usage(stdout);
            return 0;
        }
        if (a == "--window") {
            window = true;
        } else if (a == "--interpreter") {
            Allegrex::translated_by_default = false;
        } else if (a == "--psp-times") {
            times = true;
        } else if (a == "--psp-exact") {
            exact = true;
        } else if ((a == "--seconds" || a == "--picture") && i + 1 < argc) {
            const std::string value = argv[++i];
            if (a == "--picture") {
                picture = value;
                continue;
            }
            seconds = read_number(value).value_or(0);
            if (seconds < 1 || seconds > 86400) {
                std::fprintf(stderr, "error: --seconds takes a whole number from 1 to a day\n");
                return 2;
            }
        } else if (a.starts_with("--") || !program.empty()) {
            std::fprintf(stderr, "error: unknown or incomplete option %s\n", a.c_str());
            return 2;
        } else {
            program = a;
        }
    }
    if (program.empty()) {
        usage(stderr);
        return 2;
    }
    if (!seconds && !window)
        seconds = kSecondsWithoutWindow;
    try {
        return run(program, window, seconds, picture, times, exact);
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
