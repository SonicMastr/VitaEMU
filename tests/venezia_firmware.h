// Venezia with its real firmware, from the user's own files, and without the rest of a console: a test calls the
// functions that the firmware has for the ARM, as the ARM's driver does (docs/hardware/venezia.md).
#pragma once

#include <cstring>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "hw/venezia/venezia.h"
#include "test_util.h"

namespace testvnz {

using namespace vitaemu;

class Console {
public:
    static constexpr Addr kImage = 0x4080'0000, kShared = 0x1F84'0000, kVideo = 0x2000'0000, kMemory = 0x4100'0000;
    static constexpr std::size_t kMemorySize = 0x400'0000;

    Diagnostics diag;

    // Skips without the firmware. Returns when all cores wait for work.
    Console() {
        const auto file = std::filesystem::path(env_or_skip("VITAEMU_FW_365")) / "fs_dec" / "os0" / "kd" / "vnzimg.elf";
        std::ifstream in(file, std::ios::binary);
        if (!in)
            throw TestSkip("no fs_dec/os0/kd/vnzimg.elf");
        const std::vector<char> elf{std::istreambuf_iterator<char>(in), {}};
        // The second segment is the image.
        std::uint32_t offset = 0, size = 0;
        std::memcpy(&offset, elf.data() + 52 + 32 + 4, 4);
        std::memcpy(&size, elf.data() + 52 + 32 + 16, 4);
        CHECK(std::size_t{offset} + size <= elf.size() && size <= image_->bytes().size());
        std::memcpy(image_->bytes().data(), elf.data() + offset, size);
        venezia.windows = [] { return VeneziaWindows{kImage, {0x1800'0000, 0x2000'0000, 0x4000'0000, 0x4800'0000}, {0x1E00'0000, 0x2000'0000, 0x2200'0000, 0x4000'0000}}; };
        for (unsigned n = 0; n < Venezia::kCores; n++)
            diag.name_processor(6 + n, "venezia " + std::to_string(n));
        put(kShared, 1);
        venezia.hold(false);
        until([this] { return get(kShared) == 8 && venezia.stays_asleep(); });
        ask(505, {7});  // seven cores for its threads
        resource = allocate(4);
        ask(503, {resource});
        resource = get(resource);
    }

    // `bytes` of cleared memory, from its own line on.
    Addr allocate(std::size_t bytes) {
        const Addr at = next_;
        next_ += static_cast<Addr>((bytes + 0xFFF) & ~std::size_t{0xFFF});
        CHECK(next_ <= kMemory + kMemorySize);
        return at;
    }
    Addr allocate(std::span<const std::uint8_t> data) {
        const Addr at = allocate(data.size());
        std::memcpy(bytes(at, data.size()), data.data(), data.size());
        return at;
    }
    std::uint8_t* bytes(Addr at, std::size_t size) {
        for (const Venezia::Memory& m : memory_)
            if (at >= m.base && at - m.base + size <= m.ram->bytes().size())
                return m.ram->bytes().data() + (at - m.base);
        throw TestFailure("no memory at " + std::to_string(at));
    }
    std::uint32_t get(Addr at) {
        std::uint32_t v;
        std::memcpy(&v, bytes(at, 4), 4);
        return v;
    }
    void put(Addr at, std::uint32_t v) { std::memcpy(bytes(at, 4), &v, 4); }
    void put(Addr at, std::initializer_list<std::uint32_t> words) {
        for (std::uint32_t v : words) {
            put(at, v);
            at += 4;
        }
    }

    // Rings slot `slot` for function `number`; done() says when it has answered.
    void begin(unsigned slot, unsigned number, std::initializer_list<std::uint32_t> arguments) {
        const Addr at = kShared + 0x400 + 0x100 * slot;
        put(at, {number | 0x1'0000, calls_++, 0, 0, 0, 0, 0, 0});
        put(at + 8, arguments);
        venezia.write(0x110 + 4 * slot, 4, 1);
    }
    bool done(unsigned slot) { return venezia.read(0x10 + 4 * slot, 4) != 0; }
    std::int32_t result(unsigned slot) {
        venezia.write(0x10 + 4 * slot, 4, 0xFFFF'FFFF);
        CHECK(get(kShared + 0x41C + 0x100 * slot) == 3);
        return static_cast<std::int32_t>(get(kShared + 0x418 + 0x100 * slot));
    }
    std::int32_t call(unsigned number, std::initializer_list<std::uint32_t> arguments, unsigned slot = 0) {
        rest();
        begin(slot, number, arguments);
        until([&] { return done(slot); });
        return result(slot);
    }
    // Between two calls the cores go on until all of them sleep. It shows: the encoder answers when a picture is ready, and
    // what it does after that decides how the next one is searched. The decoder of H.264 may put its next picture where the
    // one lies that it has just handed out, so that has to be read at the answer.
    void rest() {
        const std::uint64_t since = venezia.instructions();
        while (!diag.stopped() && venezia.instructions() - since < 100'000'000 && venezia.run(4096).reason != StopReason::Sleep) {}
    }

    // Memory for a decoder's state, by the cores' own address for it.
    std::uint32_t decoder_memory(std::uint32_t size) {
        const auto at = static_cast<std::uint32_t>(call(501, {allocate(size), size}));
        CHECK(at != 0);
        return at;
    }
    // A call that must work.
    void ask(unsigned number, std::initializer_list<std::uint32_t> arguments) {
        const std::int32_t got = call(number, arguments);
        if (got != 0)
            throw TestFailure("function " + std::to_string(number) + " answers " + std::to_string(got));
    }

    template <typename F>
    void until(F&& finished) {
        const std::uint64_t since = venezia.instructions();
        while (!finished()) {
            const RunResult r = venezia.run(4096);
            if (diag.stopped())
                {
                char pc[16];
                std::snprintf(pc, sizeof pc, "%x", diag.report().pc);
                throw TestFailure("stopped at " + std::string(pc) + ": " + diag.report().kind + ": " + diag.report().detail);
            }
            if (r.reason == StopReason::Sleep && !finished())
                throw TestFailure("the firmware sleeps, and has not answered");
            if (venezia.instructions() - since > 1'000'000'000)
                throw TestFailure("no answer to function " + std::to_string(get(kShared + 0x400) & 0xFFFF));
        }
    }

private:
    std::shared_ptr<Ram> image_ = std::make_shared<Ram>(0x80'0000);
    std::vector<Venezia::Memory> memory_ = {{kShared, std::make_shared<Ram>(0x2'0000)},
                                            {kVideo, std::make_shared<Ram>(0x800'0000)},
                                            {kImage, image_},
                                            {kMemory, std::make_shared<Ram>(kMemorySize)}};
    Addr next_ = kMemory;
    std::uint32_t calls_ = 0;

public:
    Venezia venezia{memory_, diag, 6};
    std::uint32_t resource = 0;  // for the threads of a codec
};

}  // namespace testvnz
