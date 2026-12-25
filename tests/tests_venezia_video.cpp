// Venezia's own firmware with films of ours: H.264 and MPEG-4 streams written here, which it must decode to the sample, and
// its encoder, whose streams its decoder reads back.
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

using Bytes = std::vector<std::uint8_t>;

struct Bits {
    Bytes bytes;
    unsigned used = 0;  // bits
    void u(unsigned n, std::uint32_t v) {
        while (n--) {
            if (used % 8 == 0)
                bytes.push_back(0);
            bytes.back() |= (v >> n & 1) << (7 - used++ % 8);
        }
    }
    void ue(std::uint32_t v) {
        unsigned n = 0;
        while ((v + 1) >> (n + 1))
            n++;
        u(2 * n + 1, v + 1);
    }
    void se(int v) { ue(v > 0 ? 2 * v - 1 : -2 * v); }
    void code(const char* s) {
        for (; *s; s++)
            u(1, *s == '1');
    }
};

// A picture with planes of its own for the colours.
struct Picture {
    unsigned width, height;
    std::array<Bytes, 3> planes;
    Picture(unsigned w, unsigned h) : width(w), height(h) {
        planes[0].resize(w * h);
        planes[1].resize(w * h / 4);
        planes[2].resize(w * h / 4);
    }
    unsigned side(unsigned n) const { return n ? width / 2 : width; }
    int at(unsigned n, int x, int y) const {
        const int w = static_cast<int>(side(n)), h = static_cast<int>(n ? height / 2 : height);
        return planes[n][static_cast<std::size_t>(std::clamp(y, 0, h - 1) * w + std::clamp(x, 0, w - 1))];
    }
    std::uint8_t& set(unsigned n, unsigned x, unsigned y) { return planes[n][y * side(n) + x]; }

    // Where each sample lies in the firmware's pictures, macroblock by macroblock: 16 x 16 of luma, and apart from them
    // 8 x 8 of the one colour before those of the other.
    template <typename F>
    void each(F&& f, unsigned pitch) {
        for (unsigned n = 0; n < 3; n++)
            for (unsigned y = 0; y < (n ? height / 2 : height); y++)
                for (unsigned x = 0; x < side(n); x++)
                    f(set(n, x, y), n != 0, n ? y / 8 * 8 * pitch + x / 8 * 128 + (n - 1) * 64 + y % 8 * 8 + x % 8 : y / 16 * 16 * pitch + x / 16 * 256 + y % 16 * 16 + x % 16);
    }
};

using Vector = std::array<int, 2>;

// ---- the firmware's library of video codecs

struct Library {
    Console& c;
    Addr command, context;
    Library(Console& c, unsigned width, unsigned decoders, unsigned encoders) : c(c), command(c.allocate(256)), context(c.allocate(256)) {
        c.put(command, {context, 0, 0, 0, 0, 0, 0, 0, decoders, encoders, 128, width});
        c.ask(96, {command});
        const std::uint32_t size = c.get(command + 60);
        CHECK(size > 64 && size < 0x20'0000);
        c.put(command + 56, c.allocate(size));
        c.ask(97, {command, c.resource});
    }
    void close() { c.ask(98, {command}); }
};

// A decoder of H.264 (RPCs 0 to 7) or of MPEG-4 (32 to 39), whose command has two words less of parameters.
struct Decoder {
    Library& library;
    Console& c;
    bool mpeg4;
    unsigned first, shift, record;
    Addr command, streams, records;
    static constexpr std::uint32_t kStream = 0x4'0000, kRecords = 4;
    static constexpr std::int32_t kArithmetic = 0x2015;  // the firmware's remark on a film with CABAC, not an error
    std::vector<Picture> pictures;
    unsigned width, height;

    // Made for the film that begins with `stream`.
    Decoder(Library& l, unsigned width, unsigned height, bool mpeg4, const Bytes& stream)
        : library(l), c(l.c), mpeg4(mpeg4), first(mpeg4 ? 32 : 0), shift(mpeg4 ? 8 : 0), record(mpeg4 ? 64 : 128), command(c.allocate(256)),
          streams(c.allocate(2 * kStream)), records(c.allocate(kRecords * record)), width(width), height(height) {
        const std::uint32_t size = height << 16 | width, handle = c.get(library.command + 4);
        c.put(command, {c.allocate(256), 0, handle});
        if (mpeg4)
            c.put(command + 12, {size, 0, 0});
        else
            c.put(command + 12, {2, 4, size, 1, 0x0101'0100});  // what the console's driver has there
        for (unsigned i = 0; i < 2; i++)
            c.put(command + 56 - shift + 48 * i, {streams + i * kStream, kStream, streams + i * kStream, 0});
        c.put(at(152), {records, kRecords});
        c.ask(first, {command});
        const std::uint32_t work = c.get(at(164));
        CHECK(work > 256 && work < 0x100'0000);
        c.put(at(160), c.allocate(work));
        c.ask(first + 1, {command, library.command});
        give(stream, 7);
        c.ask(first + 2, {command});  // reads the film's size and what it needs
        CHECK(c.get(command + (mpeg4 ? 12 : 20)) == size);
        if (!mpeg4)
            c.put(command + 28, 0x0101'0100 | (c.get(command + 28) & 0xFF));
        c.ask(first + 3, {command});
        const std::uint32_t memory = c.get(at(172));
        CHECK(memory > width * height && memory < 0x100'0000);
        c.put(at(168), c.allocate(memory));
        c.ask(first + 4, {command});
    }
    Addr at(unsigned offset) const { return command + offset - shift; }

    void take(Addr unit) {
        const unsigned count = c.get(unit + 40);
        CHECK(count <= kRecords);
        for (unsigned i = 0; i < count; i++) {
            const Addr r = records + i * record;
            const unsigned pitch = c.get(r + 20) & 0xFFFF;
            CHECK(c.get(r + 16) == (height << 16 | width) && pitch >= width && c.get(r + 20) >> 16 == pitch);
            Picture p(width, height);
            const std::uint8_t *luma = c.bytes(c.get(r), pitch * height), *chroma = c.bytes(c.get(r + 8), pitch * height / 2);
            p.each([&](std::uint8_t& v, bool colour, std::size_t at) { v = (colour ? chroma : luma)[at]; }, pitch);
            pictures.push_back(std::move(p));
        }
    }
    Addr give(const Bytes& stream, std::uint32_t kinds) {
        const Addr unit = at(56) + 48 * c.get(at(48));
        CHECK(stream.size() <= kStream);
        std::memcpy(c.bytes(c.get(unit), stream.size()), stream.data(), stream.size());
        c.put(unit + 12, {static_cast<std::uint32_t>(stream.size()), kinds, 0, 0, 0, 0, 0, 0, 0});
        return unit;
    }
    // `kinds` are those it does not leave out: 1 those of their own, 2 predicted ones, 4 those between.
    void decode(const Bytes& stream, std::uint32_t kinds = 7) {
        const Addr unit = give(stream, kinds);
        if (const std::int32_t r = c.call(first + 5, {command}); r != 0 && r != kArithmetic)
            throw TestFailure("a picture gives " + std::to_string(r));
        take(unit);
    }
    // What it still holds.
    void drain() {
        for (;;) {
            const Addr unit = at(56) + 48 * c.get(at(48));
            c.put(unit + 12, {0, 0, 0, 0, 0, 0, 0, 0, 0});
            c.ask(first + 6, {command});
            if (!c.get(unit + 40))
                break;
            take(unit);
        }
    }
    void close() { c.ask(first + 7, {command, library.command}); }
};

void same(const Picture& got, const Picture& wanted, unsigned number, int most = 0) {
    for (unsigned n = 0; n < 3; n++)
        for (std::size_t i = 0; i < wanted.planes[n].size(); i++)
            if (std::abs(got.planes[n][i] - wanted.planes[n][i]) > most)
                throw TestFailure("picture " + std::to_string(number) + ", plane " + std::to_string(n) + ", sample " + std::to_string(i % wanted.side(n)) + "," +
                                  std::to_string(i / wanted.side(n)) + ": " + std::to_string(got.planes[n][i]) + ", not " + std::to_string(wanted.planes[n][i]));
}

// ---- H.264: samples as they are, then pictures moved by quarters of a sample

void unit(Bytes& out, unsigned header, Bits b) {
    b.u(1, 1);
    out.insert(out.end(), {0, 0, 0, 1, static_cast<std::uint8_t>(header)});
    unsigned zeros = 0;
    for (auto v : b.bytes) {
        if (zeros >= 2 && v <= 3) {
            out.push_back(3);
            zeros = 0;
        }
        out.push_back(v);
        zeros = v ? 0 : zeros + 1;
    }
}

int tap(const std::array<int, 6>& v) { return v[0] - 5 * v[1] + 20 * v[2] + 20 * v[3] - 5 * v[4] + v[5]; }
int clip(int v) { return std::clamp(v, 0, 255); }

// Clause 8.4.2.2.1: the sample at quarters.
int luma_at(const Picture& p, int x, int y, int fx, int fy) {
    const auto g = [&](int dx, int dy) { return p.at(0, x + dx, y + dy); };
    const auto across = [&](int dy) { return tap({g(-2, dy), g(-1, dy), g(0, dy), g(1, dy), g(2, dy), g(3, dy)}); };
    const auto down = [&](int dx) { return tap({g(dx, -2), g(dx, -1), g(dx, 0), g(dx, 1), g(dx, 2), g(dx, 3)}); };
    const auto b = [&](int dy) { return clip((across(dy) + 16) >> 5); };
    const auto h = [&](int dx) { return clip((down(dx) + 16) >> 5); };
    const auto j = [&] { return clip((tap({across(-2), across(-1), across(0), across(1), across(2), across(3)}) + 512) >> 10); };
    const auto mean = [](int a, int c) { return (a + c + 1) >> 1; };
    if (fy == 0)
        return fx == 0 ? g(0, 0) : fx == 2 ? b(0) : mean(b(0), g(fx == 3, 0));
    if (fx == 0)
        return fy == 2 ? h(0) : mean(h(0), g(0, fy == 3));
    if (fx == 2)
        return fy == 2 ? j() : mean(j(), b(fy == 3));
    if (fy == 2)
        return mean(j(), h(fx == 3));
    return mean(b(fy == 3), h(fx == 3));
}

int median(int a, int b, int c) { return std::max(std::min(a, b), std::min(std::max(a, b), c)); }

constexpr unsigned kColumns = 6, kRows = 5;

void h264() {
    std::mt19937 random(31);
    const auto header = [](unsigned type, unsigned number) {
        Bits b;
        b.ue(0);
        b.ue(type);
        b.ue(0);
        b.u(4, number);
        return b;
    };
    std::vector<Bytes> units;
    std::vector<Picture> wanted;
    Bytes stream;
    Bits sps, pps;
    sps.u(24, 77 << 16 | 30);  // Main, level 3
    for (unsigned v : {0, 0, 2, 1})  // the order of output is that of decoding; one reference
        sps.ue(v);
    sps.u(1, 0);
    sps.ue(kColumns - 1);
    sps.ue(kRows - 1);
    sps.u(4, 0b1100);          // frames only, no cropping, no VUI
    unit(stream, 0x67, sps);
    pps.u(4, 0b1100);          // variable length codes
    for (unsigned v : {0, 0, 0})
        pps.ue(v);
    pps.u(3, 0);
    for (unsigned v : {0, 0, 0})
        pps.ue(v);
    pps.u(3, 0b100);           // slices say how they are smoothed
    unit(stream, 0x68, pps);
    Picture picture(kColumns * 16, kRows * 16);
    Bits key = header(7, 0);
    key.ue(0);
    key.u(2, 0);
    key.se(0);
    key.ue(1);                 // not at all
    for (unsigned mb = 0; mb < kColumns * kRows; mb++) {
        key.ue(25);
        while (key.used % 8)
            key.u(1, 0);
        for (unsigned n = 0; n < 3; n++)
            for (unsigned side = n ? 8 : 16, i = 0; i < side * side; i++) {
                const auto v = static_cast<std::uint8_t>(random() % 254 + 1);
                picture.set(n, mb % kColumns * side + i % side, mb / kColumns * side + i / side) = v;
                key.u(8, v);
            }
    }
    unit(stream, 0x65, key);
    units.push_back(stream);
    wanted.push_back(picture);
    for (unsigned number = 1; number < 9; number++) {
        Bits slice = header(5, number);
        slice.u(3, 0);
        slice.se(0);
        slice.ue(1);
        Picture next = picture;
        std::array<Vector, kColumns * kRows> vectors{};
        for (int mb = 0; mb < static_cast<int>(kColumns * kRows); mb++) {
            constexpr int w = kColumns;
            const int column = mb % w;
            const bool a = column, b = mb >= w, corner = b && (column != w - 1 || column);
            Vector predicted{}, &v = vectors[mb];
            const Vector left = a ? vectors[mb - 1] : Vector{}, above = b ? vectors[mb - w] : Vector{};
            const Vector third = !corner ? Vector{} : column != w - 1 ? vectors[mb - w + 1] : vectors[mb - w - 1];
            for (unsigned i = 0; i < 2; i++) {
                predicted[i] = b ? median(left[i], above[i], third[i]) : left[i];
                v[i] = static_cast<int>(random() % 97) - 48;
            }
            slice.ue(0);  // none skipped
            slice.ue(0);  // moved as a whole
            slice.se(v[0] - predicted[0]);
            slice.se(v[1] - predicted[1]);
            slice.ue(0);  // no differences
            for (int y = 0; y < 16; y++)
                for (int x = 0; x < 16; x++) {
                    const int px = column * 16 + x, py = mb / w * 16 + y;
                    next.set(0, px, py) = static_cast<std::uint8_t>(luma_at(picture, px + (v[0] >> 2), py + (v[1] >> 2), v[0] & 3, v[1] & 3));
                }
            for (unsigned n = 1; n < 3; n++)
                for (int y = 0; y < 8; y++)
                    for (int x = 0; x < 8; x++) {
                        const int px = column * 8 + x, py = mb / w * 8 + y, qx = px + (v[0] >> 3), qy = py + (v[1] >> 3), fx = v[0] & 7, fy = v[1] & 7;
                        next.set(n, px, py) = static_cast<std::uint8_t>(
                            ((8 - fx) * (8 - fy) * picture.at(n, qx, qy) + fx * (8 - fy) * picture.at(n, qx + 1, qy) + (8 - fx) * fy * picture.at(n, qx, qy + 1) +
                             fx * fy * picture.at(n, qx + 1, qy + 1) + 32) >> 6);
                    }
        }
        Bytes out;
        unit(out, 0x61, slice);
        units.push_back(out);
        picture = next;
        wanted.push_back(picture);
    }
    Console c;
    Library library(c, kColumns * 16, 1, 0);
    Decoder decoder(library, kColumns * 16, kRows * 16, false, units[0]);
    for (const auto& u : units)
        decoder.decode(u);
    decoder.drain();
    CHECK(decoder.pictures.size() == wanted.size());
    for (unsigned i = 0; i < wanted.size(); i++)
        same(decoder.pictures[i], wanted[i], i);
    decoder.close();
    library.close();
}

// ---- MPEG-4: flat blocks, moved by halves of a sample, and blocks with coefficients

struct Mpeg4 {
    static constexpr unsigned w = kColumns, h = kRows, kStep = 6;
    std::mt19937 random{32};
    Picture picture{w * 16, h * 16};
    unsigned time = 0;

    static void start(Bits& b, unsigned code) {
        if (b.used) {  // filled up with a zero and ones
            b.u(1, 0);
            while (b.used % 8)
                b.u(1, 1);
        }
        b.u(24, 1);
        b.u(8, code);
    }
    static void close(Bits& b) {
        b.u(1, 0);
        while (b.used % 8)
            b.u(1, 1);
    }
    static Bits headers() {
        Bits b;
        b.u(24, 1);
        b.u(8, 0xB0);
        b.u(8, 3);       // Simple, level 3
        b.u(24, 1);
        b.u(8, 0xB5);
        b.u(1, 0);
        b.u(4, 1);       // video
        b.u(1, 0);
        start(b, 0x00);
        b.u(24, 1);
        b.u(8, 0x20);
        b.u(1, 0);
        b.u(8, 1);       // Simple
        b.u(1, 0);
        b.u(4, 1);       // square samples
        b.u(1, 0);
        b.u(2, 0);       // a rectangle
        b.u(1, 1);
        b.u(16, 30);     // times of a second
        b.u(1, 1);
        b.u(1, 0);
        b.u(1, 1);
        b.u(13, w * 16);
        b.u(1, 1);
        b.u(13, h * 16);
        b.u(1, 1);
        b.u(1, 0);       // not interlaced
        b.u(1, 1);       // no overlapped motion
        b.u(1, 0);       // no sprites
        b.u(1, 0);       // samples of eight bits
        b.u(1, 0);       // H.263's way of quantising
        b.u(1, 1);       // no estimation
        b.u(1, 1);       // no resynchronisation markers
        b.u(1, 0);       // not partitioned
        b.u(1, 0);       // not scalable
        return b;
    }
    void vop(Bits& b, bool inter, unsigned rounding) {
        start(b, 0xB6);
        b.u(2, inter);
        for (unsigned i = 0; i < time / 30 - (time ? (time - 1) / 30 : 0); i++)
            b.u(1, 1);
        b.u(1, 0);
        b.u(1, 1);
        b.u(5, time++ % 30);
        b.u(1, 1);
        b.u(1, 1);       // coded
        if (inter)
            b.u(1, rounding);
        b.u(3, 0);       // the thresholds of the other codes for DC
        b.u(5, kStep);
        if (inter)
            b.u(3, 1);
    }
    static int scale(unsigned n) { return n ? (kStep + 13) / 2 : 2 * kStep; }  // of DC, for steps of 5 to 8

    // Pictures of their own; with `lines`, some coefficients besides the mean.
    void intra(Bits& b, bool lines) {
        vop(b, false, 0);
        std::array<std::vector<int>, 3> means;
        for (unsigned n = 0; n < 3; n++)
            means[n].assign((n ? w : 2 * w) * (n ? h : 2 * h), 0);
        for (unsigned mb = 0; mb < w * h; mb++) {
            b.code(lines ? "011" : "1");   // with coefficients of both colours
            b.u(1, 0);                     // not predicted
            b.code(lines ? "11" : "0011");
            for (unsigned block = 0; block < 6; block++) {
                const unsigned n = block < 4 ? 0 : block - 3, across = n ? w : 2 * w;
                const unsigned x = n ? mb % w : mb % w * 2 + block % 2, y = n ? mb / w : mb / w * 2 + block / 2;
                const auto mean = [&](bool there, unsigned bx, unsigned by) { return there ? means[n][by * across + bx] : 1024; };
                const int a = mean(x, x - 1, y), corner = mean(x && y, x - 1, y - 1), above = mean(y, x, y - 1);
                const int from = std::abs(a - corner) < std::abs(corner - above) ? above : a;
                const int level = static_cast<int>((random() % 160 + 48) * 8) / scale(n);
                const int difference = level - (from + scale(n) / 2) / scale(n);
                means[n][y * across + x] = level * scale(n);
                unsigned size = 0;
                while (std::abs(difference) >> size)
                    size++;
                static constexpr const char* kLuma[] = {"011", "11", "10", "010", "001", "0001", "00001", "000001", "0000001"};
                static constexpr const char* kChroma[] = {"11", "10", "01", "001", "0001", "00001", "000001", "0000001", "00000001"};
                CHECK(size <= 8);
                b.code(n ? kChroma[size] : kLuma[size]);
                b.u(size, static_cast<std::uint32_t>(difference > 0 ? difference : difference + (1 << size) - 1));
                std::array<double, 64> f{};
                f[0] = level * scale(n);
                if (lines) {
                    static constexpr unsigned kScan[] = {0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5, 12, 19, 26, 33, 40, 48, 41, 34, 27, 20};
                    for (unsigned i = 0, place = 1; i < 3; i++) {
                        const unsigned run = random() % 7;
                        const int amount = static_cast<int>(random() % 12) + 1, value = random() % 2 ? amount : -amount;
                        place += run;
                        b.code("000001111");  // written out
                        b.u(1, i == 2);
                        b.u(6, run);
                        b.u(1, 1);
                        b.u(12, static_cast<std::uint32_t>(value) & 0xFFF);
                        b.u(1, 1);
                        const int size2 = static_cast<int>(kStep) * (2 * std::abs(value) + 1) - 1;  // for an even step
                        f[kScan[place++]] = value > 0 ? size2 : -size2;
                    }
                }
                for (unsigned i = 0; i < 64; i++) {
                    double sum = 0;
                    for (unsigned k = 0; k < 64; k++)
                        if (f[k] != 0)
                            sum += f[k] * (k % 8 ? 1 : std::sqrt(0.5)) * (k / 8 ? 1 : std::sqrt(0.5)) * std::cos((2 * (i % 8) + 1) * (k % 8) * 3.14159265358979 / 16) *
                                   std::cos((2 * (i / 8) + 1) * (k / 8) * 3.14159265358979 / 16);
                    picture.set(n, x * 8 + i % 8, y * 8 + i / 8) = static_cast<std::uint8_t>(clip(static_cast<int>(std::floor(sum / 4 + 0.5))));
                }
            }
        }
        close(b);
    }
    void moved(Bits& b, int rounding) {
        vop(b, true, static_cast<unsigned>(rounding));
        const Picture before = picture;
        std::array<Vector, w * h> vectors{};
        for (int mb = 0; mb < static_cast<int>(w * h); mb++) {
            const int column = mb % static_cast<int>(w), across = static_cast<int>(w);
            const bool above = mb >= across;
            Vector& v = vectors[mb];
            b.u(1, 0);
            b.code("1");   // moved as a whole, no colour differences
            b.code("11");  // no other differences
            for (unsigned i = 0; i < 2; i++) {
                const int l = column ? vectors[mb - 1][i] : 0;
                const int predicted = above ? median(l, vectors[mb - across][i], column + 1 < across ? vectors[mb - across + 1][i] : 0) : l;
                const int step = static_cast<int>(random() % 15) - 7;
                static constexpr const char* kSteps[] = {"1", "01", "001", "0001", "000011", "0000101", "0000100", "0000011"};
                b.code(kSteps[std::abs(step)]);
                if (step)
                    b.u(1, step < 0);
                v[i] = predicted + step;
                CHECK(std::abs(v[i]) < 32);
            }
            const auto move = [&](unsigned n, int side, Vector m) {
                for (int y = 0; y < side; y++)
                    for (int x = 0; x < side; x++) {
                        const int px = column * side + x, py = mb / across * side + y, qx = px + (m[0] >> 1), qy = py + (m[1] >> 1), fx = m[0] & 1, fy = m[1] & 1;
                        const int sum = before.at(n, qx, qy) + before.at(n, qx + fx, qy) + before.at(n, qx, qy + fy) + before.at(n, qx + fx, qy + fy);
                        picture.set(n, px, py) = static_cast<std::uint8_t>(fx && fy ? (sum + 2 - rounding) >> 2 : fx || fy ? (sum / 2 + 1 - rounding) >> 1 : sum / 4);
                    }
            };
            move(0, 16, v);
            Vector half;
            for (unsigned i = 0; i < 2; i++)
                half[i] = (v[i] >> 1) | (v[i] & 1);  // quarters become halves
            move(1, 8, half);
            move(2, 8, half);
        }
        close(b);
    }
};

void mpeg4() {
    Mpeg4 film;
    std::vector<Picture> wanted;
    std::vector<Bytes> units;
    for (unsigned i = 0; i < 8; i++) {
        Bits b = i ? Bits{} : Mpeg4::headers();
        if (i % 7 == 0)
            film.intra(b, i == 7);
        else
            film.moved(b, i % 2);
        units.push_back(b.bytes);
        wanted.push_back(film.picture);
    }
    Console c;
    Library library(c, kColumns * 16, 1, 0);
    Decoder decoder(library, kColumns * 16, kRows * 16, true, units[0]);
    for (const auto& u : units)
        decoder.decode(u);
    decoder.drain();
    CHECK(decoder.pictures.size() == wanted.size());
    for (unsigned i = 0; i < wanted.size(); i++)
        same(decoder.pictures[i], wanted[i], i, i == 7);  // coefficients may come out one apart
    decoder.close();
    library.close();
}

// ---- the encoder (RPCs 16 to 20)

struct Encoder {
    static constexpr std::uint32_t kConstant = 0;
    Library& library;
    Console& c;
    unsigned width, height;
    Addr command, output;
    Bytes headers;  // the sequence's and the picture's, as the firmware makes them
    std::vector<Bytes> units;
    std::vector<unsigned> types;

    // As the ARM's driver fills in the call: first the codes, the time scale, most bits a second and in the buffer and the
    // coding's own settings, then the bits a second, the buffer, how many pictures from one on its own to the next, and time.
    struct Settings {
        std::uint32_t codes, units, scale, most, most_buffer, coding, slices;
        std::array<std::uint32_t, 6> rates;
    };
    // A rate in bits a second, or kConstant and the quantiser.
    static Settings settings(bool cabac, std::uint32_t rate, std::uint32_t quantiser) {
        return {1u << 8 | (cabac ? 1u : 0u) << 16, 1, 60, 0, 0, 0, 0,
                rate == kConstant ? std::array<std::uint32_t, 6>{0, quantiser, quantiser, 30, 1, 60} : std::array<std::uint32_t, 6>{rate, rate, 0, 30, 1, 60}};
    }
    Encoder(Library& l, unsigned width, unsigned height, bool cabac, unsigned level, const Settings& s)
        : library(l), c(l.c), width(width), height(height), command(c.allocate(512)), output(c.allocate(256)) {
        c.put(command, {c.allocate(512), 0, c.get(library.command + 4), (cabac ? 77u : 66u) | level << 8 | width << 16, height | 1 << 24, s.codes, s.units, s.scale, s.most,
                        s.most_buffer, s.coding, 0, 0, 0, s.slices});
        c.ask(16, {command});
        for (const unsigned at : {76u, 84u}) {
            const std::uint32_t size = c.get(command + at + 4);
            CHECK(size > 64 && size < 0x100'0000);
            c.put(command + at, c.allocate(size));
        }
        for (unsigned i = 0; i < s.rates.size(); i++)
            c.put(command + 120 + 4 * i, s.rates[i]);
        c.put(command + 144, {output, 1});
        c.put(command + 296, {c.allocate(256), c.allocate(256)});
        for (unsigned i = 0; i < 2; i++) {
            const Addr samples = c.allocate(width * height * 3 / 2);
            c.put(command + 308 + 32 * i, {samples, 0, samples + width * height, 0, height << 16 | width, width << 16 | width, 1, 0});
        }
        c.ask(17, {command, library.command});
        for (const unsigned at : {96u, 108u}) {
            headers.insert(headers.end(), {0, 0, 0, 1});
            const std::uint32_t size = c.get(command + at + 4);
            CHECK(size > 2 && size < 64);
            const std::uint8_t* data = c.bytes(c.get(command + at), size);
            headers.insert(headers.end(), data, data + size);
        }
    }
    void encode(Picture p) {
        const Addr frame = command + 308 + 32 * c.get(command + 304);
        std::uint8_t* to = c.bytes(c.get(frame), width * height * 3 / 2);
        p.each([&](std::uint8_t& v, bool colour, std::size_t at) { to[(colour ? width * height : 0) + at] = v; }, width);
        ask(18);
    }
    bool drain() { return ask(19); }
    void close() { c.ask(20, {command, library.command}); }

private:
    bool ask(unsigned number) {
        const Addr frame = command + 308 + 32 * c.get(command + 304);
        c.ask(number, {command});
        if (!c.get(frame + 28))
            return false;
        const std::uint32_t size = c.get(output + 4);
        Bytes unit = units.empty() ? headers : Bytes{};
        const std::uint8_t* data = c.bytes(c.get(output), size);
        unit.insert(unit.end(), data, data + size);
        units.push_back(unit);
        types.push_back(c.get(output + 12) >> 16 & 0xFF);
        return true;
    }
};

// Something that moves, with edges and slopes.
Picture scene(unsigned width, unsigned height, double time) {
    Picture p(width, height);
    for (unsigned n = 0; n < 3; n++)
        for (unsigned y = 0; y < (n ? height / 2 : height); y++)
            for (unsigned x = 0; x < p.side(n); x++) {
                const double px = (n ? 2 * x : x) + 1.75 * time, py = (n ? 2 * y : y) - 0.5 * time;
                const double v = 125 + (n ? 40 : 55) * std::sin(px * 0.11 + n) * std::cos(py * 0.08) + (n ? 0 : 25 * std::sin(0.45 * px + 0.3 * py)) +
                                 (static_cast<int>(px + 400) / 24 % 2 ? 20 : -20);
                p.set(n, x, y) = static_cast<std::uint8_t>(clip(static_cast<int>(v)));
            }
    return p;
}

double decibels(const Picture& a, const Picture& b) {
    double squares = 0, count = 0;
    for (unsigned n = 0; n < 3; n++)
        for (std::size_t i = 0; i < a.planes[n].size(); i++, count++)
            squares += (a.planes[n][i] - b.planes[n][i]) * (a.planes[n][i] - b.planes[n][i]);
    return 10 * std::log10(255.0 * 255.0 * count / std::max(squares, 1.0));
}

// What the firmware encodes it also decodes, and it is the film that was given: both kinds of codes, a fixed quantiser and a rate.
void encoder() {
    constexpr unsigned kWidth = 128, kHeight = 96, kPictures = 8;
    for (const bool cabac : {false, true})
        for (const std::uint32_t rate : {Encoder::kConstant, 600'000u}) {
            Console c;
            Library library(c, kWidth, 1, 1);
            Encoder encoder(library, kWidth, kHeight, cabac, 30, Encoder::settings(cabac, rate, 20));
            for (unsigned i = 0; i < kPictures; i++)
                encoder.encode(scene(kWidth, kHeight, i));
            while (encoder.drain()) {}
            encoder.close();
            CHECK(encoder.units.size() == kPictures);
            Decoder decoder(library, kWidth, kHeight, false, encoder.units[0]);
            std::size_t size = 0;
            for (const auto& u : encoder.units) {
                decoder.decode(u);
                size += u.size();
            }
            decoder.drain();
            CHECK(decoder.pictures.size() == kPictures);
            double worst = 1000;
            for (unsigned i = 0; i < kPictures; i++)
                worst = std::min(worst, decibels(decoder.pictures[i], scene(kWidth, kHeight, i)));
            if (std::getenv("VITAEMU_TEST_PRINT"))
                std::printf("%s, rate %u: %zu bytes, the first %zu, worst picture %.1f dB\n", cabac ? "CABAC" : "CAVLC", rate, size, encoder.units[0].size(), worst);
            CHECK(encoder.units[1].size() < encoder.units[0].size() / 2 && encoder.units[1].size() > 200);
            CHECK(worst > (rate ? 30 : 40));
            decoder.close();
            library.close();
        }
}

// Films in whole numbers only, which a program of ours gave the encoder of a dev kit too: things that move over a slope, and a
// still picture with a cut after the fifth.
int wave(int v, int period) {
    v %= 2 * period;
    if (v < 0)
        v += 2 * period;
    return v < period ? v : 2 * period - v;
}
Picture measured_scene(unsigned width, unsigned height, bool cut, int time) {
    if (cut)
        time = time < 5 ? 0 : 40;
    Picture p(width, height);
    for (unsigned n = 0; n < 3; n++)
        for (unsigned j = 0; j < (n ? height / 2 : height); j++)
            for (unsigned i = 0; i < p.side(n); i++) {
                const int c = static_cast<int>(n), x = static_cast<int>(i), y = static_cast<int>(j);
                const int across = (n ? 2 * x : x) * 4 + 7 * time, down = (n ? 2 * y : y) * 4 - 5 * time;  // quarters of a sample
                int v = n ? 100 + wave(across, 130 + 40 * c) * 40 / 130 + wave(down, 90) / 9
                          : 60 + wave(across, 110) * 60 / 110 + wave(across + 2 * down, 64) * 50 / 64 + wave(down, 210) * 40 / 210;
                if (((across + 4000) / 96 + (down + 4000) / 80) % 5 == 0)
                    v += n ? 12 : 30;
                if (!n && x / 16 % 5 == 2 && y / 16 % 3 == 1)
                    v += (x * 7 + y * 13 + time * 5) % 23;
                p.set(n, i, j) = static_cast<std::uint8_t>(std::clamp(v, 16, 235));
            }
    return p;
}

// The streams that the kit's encoder made of these films, byte for byte (docs/hardware/venezia-video.md).
void encoder_as_measured() {
    struct Film {
        const char* name;
        bool cut;
        unsigned width, height, pictures, level;
        bool cabac;
        Encoder::Settings settings;
        std::size_t size;
        std::uint64_t hash;
    };
    const auto codes = [](unsigned cabac, unsigned direct) { return 1u << 8 | cabac << 16 | direct << 24; };
    const Film films[] = {
        {"moving, CAVLC", false, 128, 96, 12, 30, false, {codes(0, 2), 8008, 240'000, 10'000'000, 12'000'000, 0, 1, {600'000, 720'000, 921'600, 30, 8008, 240'000}}, 23528, 0x606631FF72307338},
        {"moving, CABAC", false, 128, 96, 16, 30, true, {codes(1, 2), 4004, 240'000, 10'000'000, 12'000'000, 0x10, 1, {600'000, 720'000, 921'600, 5, 4004, 240'000}}, 33160, 0x195D7A4385F7F885},
        {"still, CAVLC", true, 160, 112, 10, 20, false, {codes(0, 2), 8008, 240'000, 2'000'000, 2'000'000, 0x10, 1, {300'000, 300'000, 320'000, 30, 8008, 240'000}}, 10782, 0xF423621E059541CD},
        {"still, CABAC", true, 160, 112, 10, 20, true, {codes(1, 2), 8008, 240'000, 2'000'000, 2'000'000, 0x10, 1, {300'000, 300'000, 320'000, 30, 8008, 240'000}}, 9462, 0x5220273DA4E7BB07},
        {"few bits, CABAC", false, 176, 144, 12, 20, true, {codes(1, 2), 8008, 240'000, 2'000'000, 2'000'000, 0x10, 1, {64'000, 64'000, 320'000, 30, 8008, 240'000}}, 7411, 0xD3040775A3EEB5BC},
    };
    Console c;
    Library library(c, 640, 0, 1);
    for (const Film& f : films) {
        Encoder encoder(library, f.width, f.height, f.cabac, f.level, f.settings);
        for (unsigned i = 0; i < f.pictures; i++)
            encoder.encode(measured_scene(f.width, f.height, f.cut, static_cast<int>(i)));
        while (encoder.drain()) {}
        encoder.close();
        CHECK(encoder.units.size() == f.pictures);
        std::uint64_t hash = 0xCBF2'9CE4'8422'2325;
        std::size_t size = 0;
        encoder.units[0].erase(encoder.units[0].begin(), encoder.units[0].begin() + static_cast<std::ptrdiff_t>(encoder.headers.size()));
        for (const Bytes& u : encoder.units) {
            size += u.size();
            for (const std::uint8_t b : u)
                hash = (hash ^ b) * 0x100'0000'01B3;
        }
        if (size != f.size || hash != f.hash)
            throw TestFailure(std::string(f.name) + ": " + std::to_string(size) + " bytes, on the kit " + std::to_string(f.size) + (size == f.size ? ", others" : ""));
    }
    library.close();
}

// A picture of noise that no level has room for. With variable length codes the macroblock unit says that its buffer is
// full, the firmware makes a picture without differences of it and takes a coarser quantiser for the next ones. With CABAC the firmware's own coder goes on writing past
// the engine's buffers, where nothing is known to be: that has to stop, by name.
void encoder_overflows() {
    constexpr unsigned kWidth = 320, kHeight = 240;
    std::mt19937 random(33);
    Picture noise(kWidth, kHeight);
    for (auto& plane : noise.planes)
        for (auto& v : plane)
            v = static_cast<std::uint8_t>(random());
    for (const bool cabac : {false, true}) {
        Console c;
        Library library(c, kWidth, 1, 1);
        Encoder encoder(library, kWidth, kHeight, cabac, 13, Encoder::settings(cabac, Encoder::kConstant, 1));
        try {
            for (unsigned i = 0; i < 3; i++)
                encoder.encode(noise);
            while (encoder.drain()) {}
        } catch (const TestFailure&) {
            if (!cabac)
                throw;
        }
        CHECK(c.diag.stopped() == cabac);
        if (cabac) {
            CHECK(encoder.units.empty() && c.diag.report().detail.find("behind venezia's CABAC buffers") != std::string::npos);
            continue;
        }
        encoder.close();
        CHECK(encoder.units.size() == 3);
        // The last unit is a predicted slice: picture 1, and 300 macroblocks skipped.
        Bits slice;
        for (unsigned field = 0; field < 3; field++)
            slice.ue(0);
        slice.u(8, 1);
        const Bytes& u = encoder.units[0];
        const std::size_t at = u.size() - 6;
        CHECK(u.size() < 200 && u[at - 1] == 1 && u[at] == 0x41 && u[at + 1] == slice.bytes[0] && (u[at + 2] ^ slice.bytes[1]) < 0x20);
        CHECK((u[at + 4] << 8 | u[at + 5]) == 0x25B0);
        CHECK(encoder.units[1].size() > 200 && encoder.units[2].size() > 200);
        library.close();
    }
}

}  // namespace

void register_venezia_video_tests(std::map<std::string, std::function<void()>>& tests) {
    tests["venezia_h264"] = h264;
    tests["venezia_mpeg4"] = mpeg4;
    tests["venezia_encoder"] = encoder;
    tests["venezia_encoder_as_measured"] = encoder_as_measured;
    tests["venezia_encoder_overflows"] = encoder_overflows;
}
