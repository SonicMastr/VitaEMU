#include "hw/gpu/surface.h"

#include <cstdio>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>

#include "hw/gpu/lanes.h"
#include "hw/gpu/texture.h"

namespace vitaemu {

namespace {
// The control word.
constexpr std::uint32_t kLoadForced = 0x2, kStoreForced = 0x4, kLoadTiled = 0x1000, kStoreTiled = 0x1'0000, kEnabled = 0x10'0000;
constexpr std::uint32_t kKnown = 0x07FF'F7FE;
}  // namespace

void DepthSurface::set_up(GpuView& memory, std::uint32_t control, const std::array<std::uint32_t, 4>& at, unsigned width, unsigned height) {
    load_ = {};
    store_ = {};
    if (control & ~kKnown)
        throw GpuUnknown("a depth surface with control " + std::to_string(control));
    const unsigned format = control >> 24 & 7;
    const bool loads = control & kLoadForced, stores = control & kStoreForced;
    if (!loads && !stores)
        return;
    stride_ = ((control >> 3 & 0xFF) + 1) * kTile;
    if (!(control & kEnabled) || stride_ < width)
        throw GpuUnknown("a depth surface that is kept, with control " + std::to_string(control));
    if (loads)
        side(memory, load_, control >> 13 & 7, control >> 21 & 7, control & kLoadTiled, at[0], at[2], height);
    if (stores)
        side(memory, store_, control >> 17 & 7, format, control & kStoreTiled, at[1], at[3], height);
}

void DepthSurface::side(GpuView& memory, Side& s, unsigned planes, unsigned format, bool tiled, std::uint32_t depth, std::uint32_t stencil, unsigned height) {
    if (format > 2 || (format && !(planes & kDepth)) || ((planes & kMask) && (format || !(planes & kDepth))))
        throw GpuUnknown("a depth surface of format " + std::to_string(format) + " with planes " + std::to_string(planes));
    s.planes = planes;
    s.tiled = tiled;
    s.format = static_cast<Format>(format);
    const unsigned rows = (height + kTile - 1) / kTile * kTile;
    const auto map = [&](Plane& plane, std::uint32_t at, unsigned bytes) {
        plane.at = at & ~15u;  // the low bits say something else
        plane.bytes = bytes;
        for (std::uint32_t page = plane.at / GpuView::kPage; page <= (plane.at + stride_ * rows * bytes - 1) / GpuView::kPage; page++)
            plane.pages.push_back(memory.page(page * GpuView::kPage));
    };
    if (planes & kDepth)
        map(s.depth, depth, s.format == Format::Short ? 2 : 4);
    if ((planes & kStencil) && s.format != Format::Packed)
        map(s.stencil, stencil, 1);
}

std::uint8_t* DepthSurface::sample_at(const Plane& plane, bool tiled, unsigned x, unsigned y) const {
    const std::uint32_t n = tiled ? (y / kTile * (stride_ / kTile) + x / kTile) * kTile * kTile + y % kTile * kTile + x % kTile : y * stride_ + x;
    const std::uint32_t at = plane.at % GpuView::kPage + n * plane.bytes;
    return plane.pages[at / GpuView::kPage] + at % GpuView::kPage;
}

namespace {
// A depth of 16 or 24 bits: its bits behind the point, what lies between two is the one below. The
// largest stands for 1 and all above it.
float fixed(std::uint32_t v, std::uint32_t largest) {
    return v == largest ? 1.0f : static_cast<float>(v) / static_cast<float>(largest + 1);
}
std::uint32_t to_fixed(float depth, std::uint32_t largest) {
    const float v = depth * static_cast<float>(largest + 1);  // which changes none of its bits
    return !(v > 0) ? 0 : v >= static_cast<float>(largest) ? largest : static_cast<std::uint32_t>(v);
}
}  // namespace

void DepthSurface::load(unsigned x, unsigned y, Sample& sample) const {
    if (load_.planes & kDepth) {
        std::uint32_t v = 0;
        std::memcpy(&v, sample_at(load_.depth, load_.tiled, x, y), load_.depth.bytes);
        if (load_.format == Format::Short) {
            sample.depth = fixed(v, 0xFFFF);
        } else if (load_.format == Format::Packed) {
            sample.depth = fixed(v & 0xFF'FFFF, 0xFF'FFFF);
            if (load_.planes & kStencil)
                sample.stencil = static_cast<std::uint8_t>(v >> 24);
        } else {
            // A depth is not below zero: the sign is free for the mask.
            sample.depth = std::bit_cast<float>(v & 0x7FFF'FFFF);
            if (load_.planes & kMask)
                sample.mask = static_cast<std::uint8_t>(v >> 31);
        }
    }
    if ((load_.planes & kStencil) && load_.format != Format::Packed)
        sample.stencil = *sample_at(load_.stencil, load_.tiled, x, y);
}

void DepthSurface::store(unsigned x, unsigned y, const Sample& sample) const {
    if (store_.planes & kDepth) {
        std::uint32_t v;
        if (store_.format == Format::Short) {
            v = to_fixed(sample.depth, 0xFFFF);
        } else if (store_.format == Format::Packed) {
            v = to_fixed(sample.depth, 0xFF'FFFF);
            v |= static_cast<std::uint32_t>(sample.stencil) << 24;
        } else {
            v = std::bit_cast<std::uint32_t>(sample.depth) & 0x7FFF'FFFF;
            if (store_.planes & kMask)
                v |= static_cast<std::uint32_t>(sample.mask) << 31;
        }
        std::memcpy(sample_at(store_.depth, store_.tiled, x, y), &v, store_.depth.bytes);
    }
    if ((store_.planes & kStencil) && store_.format != Format::Packed)
        *sample_at(store_.stencil, store_.tiled, x, y) = sample.stencil;
}

namespace {
// The formats whose pixel is the output register's bits.
struct ColourFormat {
    std::uint32_t code;
    Channels channels;
    unsigned count;  // of those
};
constexpr ColourFormat kColourFormats[] = {
    {0x0000'0000, Channels::Bytes, 4},        {0x1000'0000, Channels::Bytes, 3},        {0x8080'0000, Channels::Bytes, 1},       {0xB080'0000, Channels::Bytes, 2},
    {0x9080'0000, Channels::SignedBytes, 1},  {0xC080'0000, Channels::SignedBytes, 2},  {0xE080'0000, Channels::SignedBytes, 4}, {0x4080'0000, Channels::Shorts, 1},
    {0x5080'0000, Channels::Shorts, 2},       {0x2080'0000, Channels::SignedShorts, 1}, {0x3080'0000, Channels::SignedShorts, 2}, {0xF000'0000, Channels::Halves, 1},
    {0x0080'0000, Channels::Halves, 2},       {0x0100'0000, Channels::Halves, 4},       {0x1080'0000, Channels::Floats, 1},      {0x1100'0000, Channels::Floats, 2},
};
constexpr std::uint32_t kWritten = 0x1'0000, kFormat = ColourPacking::kFormat, kSwizzle = ColourPacking::kSwizzle, kType = 0x0C00'0000;
}  // namespace

void ColourSurface::set_up(GpuView& memory, const std::array<std::uint32_t, 6>& words, ColourPacking::Gamma gamma, bool dither, unsigned width, unsigned height) {
    const auto refuse = [&](const char* what) {
        char text[96];
        std::snprintf(text, sizeof text, "a picture %s: %08x %08x %08x", what, words[0], words[2], words[4]);
        throw GpuUnknown(text);
    };
    *this = {};
    if ((words[0] & ~(kWritten | kFormat | kSwizzle | kType)) || words[3])
        refuse("of a format");
    if (!(words[0] & kWritten))
        return;
    written_ = true;
    const unsigned type = (words[0] & kType) >> 26, swizzle = (words[0] & kSwizzle) >> 20;
    if (type > kSwizzled)
        refuse("of a layout");
    layout_ = static_cast<Layout>(type);
    packing_ = ColourPacking::of(words[0], gamma, dither);
    if (packing_) {
        bytes_ = packing_->bytes();
    } else {
        const ColourFormat* const format = std::ranges::find(kColourFormats, words[0] & kFormat, &ColourFormat::code);
        if (format == std::end(kColourFormats))
            refuse("of a format");
        channels_ = format->channels;
        channel_ = channels_ == Channels::Floats ? 4 : channels_ == Channels::Bytes || channels_ == Channels::SignedBytes ? 1 : 2;
        count_ = format->count;
        bytes_ = channel_ * count_;
    }
    static constexpr std::array<std::uint8_t, 4> kOfFour[4] = {{0, 1, 2, 3}, {2, 1, 0, 3}, {3, 2, 1, 0}, {3, 0, 1, 2}}, kOfTwo[4] = {{0, 1}, {1, 0}, {3, 0}, {0, 3}};
    // Of two channels of bytes one may be the fourth; one alone is the first or the last that a register has.
    if (!packing_ && swizzle >= (count_ == 4 || (count_ == 2 && channel_ == 1) ? 4u : channel_ == 4 && count_ == 1 ? 1u : 2u))
        refuse("of a swizzle");
    order_ = count_ >= 3 ? kOfFour[swizzle] : count_ == 2 ? kOfTwo[swizzle] : std::array<std::uint8_t, 4>{static_cast<std::uint8_t>(swizzle * (4 / channel_ - 1))};
    at_ = words[1];
    stride_ = (words[2] + 1) * 2;
    // The least x and y that are written and the greatest; above them, the size's logarithm in tiles of 16
    left_ = words[4] & 0xFFF;
    top_ = words[4] >> 12 & 0xFFF;
    width_ = (words[5] & 0xFFF) + 1;
    height_ = (words[5] >> 12 & 0xFFF) + 1;
    right_ = std::min(width, width_);
    bottom_ = std::min(height, height_);
    if (layout_ == kTiled && stride_ % kTile)
        refuse("that is tiled with that stride");
    const auto logarithm = [](unsigned v) { return static_cast<unsigned>(std::bit_width(((v + 15) >> 4) - 1)); };
    if (layout_ == kSwizzled && (!std::has_single_bit(width_) || !std::has_single_bit(height_) || (words[4] >> 24 & 15) != logarithm(width_) ||
                                 words[4] >> 28 != logarithm(height_)))
        refuse("that is swizzled and clipped");
    if (left_ >= right_ || top_ >= bottom_)
        return;
    const std::size_t pixels = layout_ == kLinear   ? std::size_t{stride_} * (bottom_ - 1) + right_
                               : layout_ == kTiled ? std::size_t{(bottom_ + kTile - 1) / kTile} * (stride_ / kTile) * kTile * kTile
                                                   : std::size_t{width_} * height_;
    for (std::uint32_t page = at_ / GpuView::kPage; page <= (at_ + pixels * bytes_ - 1) / GpuView::kPage; page++)
        pages_.push_back(memory.page(page * GpuView::kPage));
}

void ColourSurface::put(std::size_t at, const std::uint8_t* from, std::size_t size) const {
    at += at_ % GpuView::kPage;
    for (std::size_t done = 0; done < size;) {
        const std::size_t here = at + done, inside = here % GpuView::kPage, length = std::min(size - done, GpuView::kPage - inside);
        std::memcpy(pages_[here / GpuView::kPage] + inside, from + done, length);
        done += length;
    }
}

void ColourSurface::load_eight(unsigned x, unsigned y, std::uint32_t* to) const {
    const std::size_t line = at_ % GpuView::kPage + std::size_t{std::min(y, bottom_ - 1)} * stride_ * 4;
    const auto pixel = [&](std::size_t at) { return pages_[at / GpuView::kPage] + at % GpuView::kPage; };
    if (const std::size_t at = line + std::size_t{x} * 4; x + 8 <= right_ && at % GpuView::kPage <= GpuView::kPage - 32) {
        std::memcpy(to, pixel(at), 32);
        return;
    }
    for (unsigned n = 0; n < 8; n++)
        std::memcpy(to + n, pixel(line + std::size_t{std::min(x + n, right_ - 1)} * 4), 4);
}

void ColourSurface::fetch([[maybe_unused]] unsigned tile_x, [[maybe_unused]] unsigned tile_y) const {
#if VITAEMU_EIGHTS
    const unsigned left = tile_x * kTile, end = std::min(left + kTile, right_);
    for (unsigned y = tile_y * kTile; y < std::min((tile_y + 1) * kTile, bottom_); y++)
        for (unsigned x = left; x < end; x += 16) {  // 64 bytes
            const std::size_t at = at_ % GpuView::kPage + (std::size_t{y} * stride_ + x) * 4;
            _mm_prefetch(reinterpret_cast<const char*>(pages_[at / GpuView::kPage] + at % GpuView::kPage), _MM_HINT_T0);
        }
#endif
}

void ColourSurface::store(const std::uint32_t* pixels, unsigned tile_x, unsigned tile_y) const {
    const unsigned x0 = tile_x * kTile, y0 = tile_y * kTile;
    const unsigned first = std::max(left_, x0), end = std::min(right_, x0 + kTile);
    if (!written_ || first >= end)
        return;
    for (unsigned y = std::max(top_, y0); y < std::min(bottom_, y0 + kTile); y++) {
        const std::uint32_t* const line = pixels + (y - y0) * kTile;
        std::uint32_t turned[2 * kTile];
        const std::uint8_t* from = reinterpret_cast<const std::uint8_t*>(line);
        if (packing_) {
            std::uint8_t* to = reinterpret_cast<std::uint8_t*>(turned);
            for (unsigned x = 0; x < kTile; x++, to += bytes_) {
                const std::uint32_t pixel = packing_->pack(line[x], packing_->registers() > 1 ? line[kTile * kTile + x] : 0, x0 + x, y);
                std::memcpy(to, &pixel, bytes_);
            }
            from = reinterpret_cast<const std::uint8_t*>(turned);
        } else if (bytes_ == 4 && channel_ == 1) {
            const unsigned kind = order_[0];  // which of the four orders
            if (kind) {
                for (unsigned x = 0; x < kTile; x++) {
                    const std::uint32_t p = line[x], r = p & 255, g = p >> 8 & 255, b = p >> 16 & 255, a = p >> 24;
                    turned[x] = order_[1] == 1 ? b | g << 8 | r << 16 | a << 24 : order_[1] == 2 ? a | b << 8 | g << 16 | r << 24 : a | r << 8 | g << 16 | b << 24;
                }
                from = reinterpret_cast<const std::uint8_t*>(turned);
            }
        } else if (bytes_ != 4 || order_[0]) {
            std::uint8_t* to = reinterpret_cast<std::uint8_t*>(turned);
            for (unsigned x = 0; x < kTile; x++) {
                std::uint8_t registers[8]{};
                std::memcpy(registers, &line[x], 4);
                if (bytes_ > 4)
                    std::memcpy(registers + 4, &line[kTile * kTile + x], 4);
                for (unsigned c = 0; c < count_; c++, to += channel_)
                    std::memcpy(to, registers + order_[c] * channel_, channel_);
            }
            from = reinterpret_cast<const std::uint8_t*>(turned);
        }
        from += std::size_t{first - x0} * bytes_;
        if (layout_ == kLinear)
            put((std::size_t{y} * stride_ + first) * bytes_, from, std::size_t{end - first} * bytes_);
        else if (layout_ == kTiled)  // a line of a tile lies together
            put(((std::size_t{y / kTile} * (stride_ / kTile) + tile_x) * kTile * kTile + (y % kTile) * kTile + first % kTile) * bytes_, from,
                std::size_t{end - first} * bytes_);
        else
            for (unsigned x = first; x < end; x++, from += bytes_)
                put(swizzled(x, y, width_, height_) * bytes_, from, bytes_);
    }
}

}  // namespace vitaemu
