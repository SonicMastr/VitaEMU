// The compressed formats of the textures: blocks of pixels, each taken apart from its bytes,
// with the channels in the order in which the block holds them. docs/hardware/gpu.md.
#include <algorithm>

#include "hw/gpu/texture.h"

namespace vitaemu::texture_blocks {

namespace {
std::uint32_t little(const std::uint8_t* b, unsigned bytes) {
    std::uint32_t v = 0;
    for (unsigned n = 0; n < bytes; n++)
        v |= static_cast<std::uint32_t>(b[n]) << (8 * n);
    return v;
}

unsigned wider(unsigned value, unsigned bits) { return value << (8 - bits) | value >> (2 * bits - 8); }  // 4 to 7 bits to 8
}  // namespace

namespace {
int rounded(int v, int by) { return (2 * v + (v < 0 ? -by : by)) / (2 * by); }
}  // namespace

// Two values, what lies between them (or four such, then the least and the most), and a pick of
// three bits for every pixel.
void ramp(const std::uint8_t* from, bool is_signed, int (&out)[16]) {
    const auto end = [&](unsigned n) {
        return is_signed ? std::max(static_cast<int>(static_cast<std::int8_t>(from[n])), -127) : static_cast<int>(from[n]);
    };
    const int a = end(0), b = end(1);
    int steps[8] = {a, b};
    for (int n = 1; n < 7; n++)
        steps[n + 1] = a > b ? rounded((7 - n) * a + n * b, 7)
                       : n < 5 ? rounded((5 - n) * a + n * b, 5)
                       : n == 5 ? (is_signed ? -127 : 0)
                                : (is_signed ? 127 : 255);
    const std::uint64_t picks = little(from + 2, 4) | static_cast<std::uint64_t>(little(from + 6, 2)) << 32;
    for (unsigned n = 0; n < 16; n++)
        out[n] = steps[picks >> (3 * n) & 7];
}

// UBC1 to UBC3: two colours and what lies between them, a pick for every pixel, and for the last
// two eight bytes of alpha before that. All three can have blocks of three colours and black.
void colours(unsigned kind, const std::uint8_t* from, std::uint32_t (&out)[16]) {
    const std::uint8_t* ends = kind == 1 ? from : from + 8;
    const std::uint32_t c0 = little(ends, 2), c1 = little(ends + 2, 2), picks = little(ends + 4, 4);
    int c[4][3] = {{static_cast<int>(wider(c0 >> 11, 5)), static_cast<int>(wider(c0 >> 5 & 63, 6)), static_cast<int>(wider(c0 & 31, 5))},
                   {static_cast<int>(wider(c1 >> 11, 5)), static_cast<int>(wider(c1 >> 5 & 63, 6)), static_cast<int>(wider(c1 & 31, 5))}, {}, {}};
    const bool three = c0 <= c1;
    for (unsigned n = 0; n < 3; n++) {
        c[2][n] = three ? rounded(c[0][n] + c[1][n], 2) : rounded(2 * c[0][n] + c[1][n], 3);
        c[3][n] = three ? 0 : rounded(c[0][n] + 2 * c[1][n], 3);
    }
    int alphas[16];
    if (kind == 3)
        ramp(from, false, alphas);
    for (unsigned n = 0; n < 16; n++) {
        const unsigned pick = picks >> (2 * n) & 3;
        unsigned alpha = three && pick == 3 ? 0 : 255;
        if (kind == 2)
            alpha = (from[n / 2] >> (n % 2 * 4) & 15) * 17;
        else if (kind == 3)
            alpha = static_cast<unsigned>(alphas[n]);
        out[n] = static_cast<std::uint32_t>(c[pick][0]) | static_cast<std::uint32_t>(c[pick][1]) << 8 | static_cast<std::uint32_t>(c[pick][2]) << 16 |
                 alpha << 24;
    }
}

namespace {
// One of the two colours of a PVRT block: red, green and blue of 5 bits and an alpha of 4, each
// widened from the bits it has. half: its 16 bits; the first colour gives up its lowest one to
// the block.
std::array<int, 4> bound(std::uint32_t half, bool first, bool opaque, bool second_kind) {
    const auto field = [&](unsigned at, unsigned mask) { return static_cast<int>(half >> at & mask); };
    const auto four = [](int v) { return v << 1 | v >> 3; };
    const int b3 = field(1, 7);  // of a first colour with alpha
    if (opaque)
        return {field(10, 31), field(5, 31), first ? four(field(1, 15)) : field(0, 31), 15};
    // The second kind's second colour has a 1 below its alpha, so that it reaches all the way.
    return {four(field(8, 15)), four(field(4, 15)), first ? b3 << 2 | b3 >> 1 : four(field(0, 15)), field(12, 7) << 1 | (second_kind && !first ? 1 : 0)};
}

struct Block {
    std::uint32_t picks;
    std::array<int, 4> c0, c1;
    bool m, h;
};
}  // namespace

void pvrt(bool second_kind, bool two_bits, const std::vector<std::array<std::uint32_t, 2>>& stored, unsigned across, unsigned down,
          std::vector<std::uint32_t>& out) {
    const int bw = two_bits ? 8 : 4, bh = 4, width = static_cast<int>(across) * bw, height = static_cast<int>(down) * bh;
    const int less = two_bits ? 1 : 0;
    std::vector<Block> blocks(stored.size());
    for (std::size_t n = 0; n < stored.size(); n++) {
        const std::uint32_t high = stored[n][1];
        const bool opaque1 = high >> 31, opaque0 = second_kind ? opaque1 : (high >> 15 & 1) != 0;
        blocks[n] = {stored[n][0], bound(high & 0xFFFF, true, opaque0, second_kind), bound(high >> 16, false, opaque1, second_kind), (high & 1) != 0,
                     second_kind && (high >> 15 & 1)};
    }
    const auto block_at = [&](int bx, int by) -> const Block& {  // the edges wrap around
        return blocks[static_cast<std::size_t>((by + static_cast<int>(down)) % static_cast<int>(down)) * across +
                      static_cast<std::size_t>((bx + static_cast<int>(across)) % static_cast<int>(across))];
    };
    // A pick says how far from the first colour to the second, in eighths. For 2 bits a pixel
    // these are first what the block stores: every pixel of a one-bit block, every other one of a
    // two-bit block; those between are the rounded mean of their neighbours.
    static constexpr int kEighths[4] = {0, 3, 5, 8};
    std::vector<std::int8_t> k(static_cast<std::size_t>(width) * static_cast<std::size_t>(height), 0);
    std::vector<std::uint8_t> pattern(blocks.size(), 0);  // how the pixels between come about
    if (two_bits)
        for (std::size_t n = 0; n < blocks.size(); n++) {
            const Block& b = blocks[n];
            const int left = static_cast<int>(n % across) * bw, top = static_cast<int>(n / across) * bh;
            std::uint32_t picks = b.picks;
            if (!b.m) {
                for (int y = 0; y < bh; y++)
                    for (int x = 0; x < bw; x++)
                        k[static_cast<std::size_t>(top + y) * width + left + x] = picks >> (y * bw + x) & 1 ? 8 : 0;
                continue;
            }
            // The low bit of the first pick, and then that of the eleventh, say which neighbours
            // the pixels between are made of; those two picks have one bit left.
            if (picks & 1) {
                pattern[n] = picks & 1u << 20 ? 2 : 1;
                picks = (picks & ~(1u << 20)) | (picks >> 1 & 1u << 20);
            }
            picks = (picks & ~1u) | (picks >> 1 & 1u);
            for (int y = 0, at = 0; y < bh; y++)
                for (int x = y & 1; x < bw; x += 2, at += 2)
                    k[static_cast<std::size_t>(top + y) * width + left + x] = static_cast<std::int8_t>(kEighths[picks >> at & 3]);
        }
    const auto stored_at = [&](int x, int y) {
        return static_cast<int>(k[static_cast<std::size_t>((y + height) % height) * width + static_cast<std::size_t>((x + width) % width)]);
    };
    out.resize(static_cast<std::size_t>(width) * static_cast<std::size_t>(height));
    for (int y = 0; y < height; y++)
        for (int x = 0; x < width; x++) {
            const Block& own = block_at(x / bw, y / bh);
            // The four blocks whose middles lie around the pixel
            const int from_x = x + width - bw / 2, from_y = y + height - bh / 2, px = from_x / bw - static_cast<int>(across),
                      py = from_y / bh - static_cast<int>(down), s = from_x % bw, t = from_y % bh;
            const Block& p = block_at(px, py);
            const bool constant = p.h;  // the second kind: the colours of the pixel's own block, not mixed
            const unsigned mode = (constant ? 2 : 0) + (own.m ? 1 : 0);
            int weight = 0;  // of the second colour
            bool clear_alpha = false, clear_all = false;
            const Block *palette0 = nullptr, *palette1 = nullptr;
            if (two_bits) {
                int between = stored_at(x, y);
                if (own.m && ((x ^ y) & 1)) {
                    const unsigned how = pattern[static_cast<std::size_t>(y / bh) * across + static_cast<std::size_t>(x / bw)];
                    between = how == 0   ? (stored_at(x - 1, y) + stored_at(x + 1, y) + stored_at(x, y - 1) + stored_at(x, y + 1) + 2) / 4
                             : how == 1 ? (stored_at(x - 1, y) + stored_at(x + 1, y) + 1) / 2
                                        : (stored_at(x, y - 1) + stored_at(x, y + 1) + 1) / 2;
                }
                weight = between;
            } else {
                const unsigned pick = own.picks >> (2 * ((y % bh) * bw + x % bw)) & 3;
                if (mode == 3) {
                    // A palette of 16 places, one table of which block each place takes for each pick
                    static constexpr char kWho[4][17] = {"PPPPPPPSPPPSPPSS", "PPPPPPPPPPSSPSSS", "PQQQRQQQRRRQRRRR", "PQQQRRQQRRQQRRRQ"};
                    const char who = kWho[pick][t * 4 + s];
                    palette0 = palette1 = who == 'P' ? &p : who == 'Q' ? &block_at(px + 1, py) : who == 'R' ? &block_at(px, py + 1) : &block_at(px + 1, py + 1);
                    weight = pick & 1 ? 8 : 0;
                    if (s == 0 && t == 0 && (pick == 1 || pick == 2))
                        weight = pick == 1 ? 3 : 5;
                } else if (own.m) {
                    static constexpr int kPunched[4] = {0, 4, 4, 8};
                    weight = kPunched[pick];
                    clear_alpha = pick == 2;
                    clear_all = second_kind && pick == 2;
                } else {
                    weight = kEighths[pick];
                }
            }
            std::array<int, 4> sum0, sum1;  // of as many shares as a block has pixels
            for (unsigned c = 0; c < 4; c++) {
                if (palette0) {
                    sum0[c] = palette0->c0[c] * bw * bh;
                    sum1[c] = palette1->c1[c] * bw * bh;
                } else if (constant) {
                    sum0[c] = own.c0[c] * bw * bh;
                    sum1[c] = own.c1[c] * bw * bh;
                } else {
                    const Block &q = block_at(px + 1, py), &l = block_at(px, py + 1), &r = block_at(px + 1, py + 1);
                    sum0[c] = (bh - t) * ((bw - s) * p.c0[c] + s * q.c0[c]) + t * ((bw - s) * l.c0[c] + s * r.c0[c]);
                    sum1[c] = (bh - t) * ((bw - s) * p.c1[c] + s * q.c1[c]) + t * ((bw - s) * l.c1[c] + s * r.c1[c]);
                }
            }
            std::uint32_t value = 0;
            for (unsigned c = 0; c < 4; c++) {
                // Both are made 8 bits first: 5 of colour or 4 of alpha, and 4 or 5 of shares
                const auto eight = [&](int sum) { return c == 3 ? (sum >> less) + (sum >> (4 + less)) : (sum >> (1 + less)) + (sum >> (6 + less)); };
                int v = (eight(sum0[c]) * (8 - weight) + eight(sum1[c]) * weight) / 8;
                if (clear_all || (clear_alpha && c == 3))
                    v = 0;
                value |= static_cast<std::uint32_t>(v) << (8 * c);
            }
            out[static_cast<std::size_t>(y) * width + x] = value;
        }
}

}  // namespace vitaemu::texture_blocks
