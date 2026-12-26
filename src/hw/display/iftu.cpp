#include "hw/display/iftu.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <utility>

#include "hw/gpu/lanes.h"

namespace vitaemu {

namespace {

constexpr Addr kStart = 0x000, kState = 0x004, kStatus = 0x040, kEnable = 0x050, kPath = 0x058, kBackground = 0x080,
               kAlpha = 0x08C, kField = 0x090, kOwnAlpha = 0x0A0, kColours = 0x100, kFilter = 0x180;
// The two matrices, each two words of offsets and then its coefficients: for a source of Y, Cb
// and Cr, and for one of red, green and blue. Only the second has limits.
constexpr Addr kToRgb = 0x104, kFromRgb = 0x130;
constexpr std::uint32_t kFrame = 1;  // of the status: which bit it is is not known (docs/STANDINS.md, 99)
constexpr std::uint32_t kUpperField = 5, kLowerField = 13;  // what starts the converter for one field; 1 for all
constexpr Addr kSelect[2] = {0x10, 0x18};
constexpr Addr kBlend = 0x20;
// The lower two bits are the way, to the display driver too (docs/STANDINS.md, 343): 0 mixes by the
// alpha, 2 adds what is multiplied already. Bit 2 only comes with the boot logo and changes nothing.
constexpr std::uint32_t kMixed = 0, kMixedToo = 4, kAdded = 2;
// The steps between pixels, 16.16: the driver of the codecs refuses more than four times either way.
constexpr std::uint32_t kLargestStep = 0x40000, kSmallestStep = 0x4000;

Addr bank_at(unsigned bank) { return 0x200 + 0x100 * bank; }

// For each sample of a row or a column that comes out: the two it is made of, and how much of the second.
struct Places {
    std::vector<std::uint32_t> first, second;
    std::vector<std::int32_t> share;  // in 256ths

    // From `start` on in steps, both 16.16 of the source's pixels, of which `low` to `high` are there. Of a plane
    // with one sample for two pixels it lies on the first of them, or between both. All of it as measured on a
    // dev kit (docs/hardware/display.md): the first pixel on the first, and the place rounded to 256ths.
    Places(std::size_t count, std::int64_t start, std::int64_t step, unsigned low, unsigned high, unsigned pixels, bool between, bool smooth) {
        const unsigned halves = pixels == 2 ? 1 : 0;
        const std::int64_t least = low >> halves, most = std::max<std::int64_t>(least, ((std::int64_t{high} + 1) >> halves) - 1);
        for (std::size_t n = 0; n < count; n++) {
            const std::int64_t at = start + static_cast<std::int64_t>(n) * step;
            const std::int64_t place = smooth ? (at - (between ? 0x8000 : 0) + (std::int64_t{128} << halves)) >> (8 + halves) : (at >> (16 + halves)) * 256;
            first.push_back(static_cast<std::uint32_t>(std::clamp(place >> 8, least, most)));
            second.push_back(static_cast<std::uint32_t>(std::clamp((place >> 8) + 1, least, most)));
            share.push_back(static_cast<std::int32_t>(place & 0xFF));
        }
    }
};

// Rows of one plane, mixed across. An even and an odd one are kept: two that follow each other are
// needed at a time, and as a rule the next row needs them again.
class MixedRows {
public:
    MixedRows(const std::vector<std::uint16_t>& plane, std::size_t width, const Places& across) : plane_(plane), width_(width), across_(across) {}
    const std::int32_t* at(std::uint32_t row) {
        Row& r = rows_[row & 1];
        if (r.mixed.empty() || r.number != row) {
            r.number = row;
            r.mixed.resize(across_.share.size());
            const std::uint16_t* const from = plane_.data() + row * width_;
            for (std::size_t x = 0; x < r.mixed.size(); x++)
                r.mixed[x] = from[across_.first[x]] * (256 - across_.share[x]) + from[across_.second[x]] * across_.share[x];
        }
        return r.mixed.data();
    }

private:
    struct Row {
        std::uint32_t number = 0;
        std::vector<std::int32_t> mixed;
    };
    const std::vector<std::uint16_t>& plane_;
    const std::size_t width_;
    const Places& across_;
    Row rows_[2];
};

std::int32_t coefficient(std::uint32_t v) { return static_cast<std::int32_t>(v << 20) >> 20; }  // 12 bits, 512 is 1

void unknown_value(Diagnostics& diag, const char* name, Addr offset, std::uint32_t value) {
    char text[80];
    std::snprintf(text, sizeof text, "%s: 0x%x written to +0x%x", name, value, static_cast<unsigned>(offset));
    diag.stop("unknown command", text);
}

}  // namespace

bool IftuEngine::has(Addr o) {
    if (o >= 0x400 || (o & 3))
        return false;
    if (o >= 0x200) {
        o &= 0xFF;
        return o <= 0x08 || (o >= 0x20 && o <= 0x28) || (o >= 0x40 && o <= 0x4C) || o == 0x54 || o == 0x58 ||
               (o >= 0x60 && o <= 0x6C) || (o >= 0x80 && o <= 0x88) || (o >= 0xA0 && o <= 0xA8) || o == 0xB4 || o == 0xB8 ||
               (o >= 0xC0 && o <= 0xD4);
    }
    return o == kEnable || o == kPath || (o >= kBackground && o <= kField) || o == kOwnAlpha || (o >= kColours && o <= 0x168) ||
           o == kFilter;
}

bool IftuEngine::knows(Addr o, std::uint32_t value) {
    switch (o >= 0x200 ? 0x200 | (o & 0xFF) : o) {
    case kPath: return value == 0x108 || value == 0;  // no driver has another
    case kEnable: return value <= 3;
    case kAlpha: return value <= 0xFF;
    case kBackground: case kBackground + 4: case kBackground + 8: return value <= 0x3FF;
    case kField: case kOwnAlpha: case kColours: case kFilter: case 0x24C: return value <= 1;
    default: return true;
    }
}

bool IftuEngine::shows(unsigned bank) const {
    return !(at(bank_at(bank) + 0x4C) & 1) && at(bank_at(bank) + 0x44) && at(bank_at(bank) + 0x48);
}

Surface IftuEngine::source(unsigned bank) const {
    const Addr b = bank_at(bank);
    return {at(b + 0x40), at(b + 0x44), at(b + 0x48), {at(b), at(b + 4), at(b + 8)}, at(b + 0x54), at(b + 0x58)};
}

Surface IftuEngine::target(unsigned bank) const {
    const Addr b = bank_at(bank) + 0x80;
    return {at(b + 0x20), at(b + 0x24), at(b + 0x28), {at(b), at(b + 4), at(b + 8)}, at(b + 0x34), at(b + 0x38)};
}

const char* IftuEngine::matrix(bool to_rgb, Matrix& k) const {
    const Addr block = to_rgb ? kToRgb : kFromRgb;
    k.nothing = true;
    for (unsigned i = 0; i < 9; i++) {
        k.m[i] = coefficient(at(block + 8 + 4 * i));
        k.nothing = k.nothing && k.m[i] == (i % 4 == 0 ? 0x200 : 0);
    }
    for (unsigned i = 0; i < 3; i++) {
        const Addr clamp = 0x15C + (i ? 8 : 0);
        const std::int32_t offset = static_cast<std::int32_t>(at(block + (i ? 4 : 0)) & 0x3FF);
        k.less[i] = to_rgb ? offset : 0;
        k.add[i] = to_rgb ? 0 : offset;
        k.high[i] = to_rgb ? 0x3FF : static_cast<std::int32_t>(at(clamp) & 0x3FF);
        k.low[i] = to_rgb ? 0 : static_cast<std::int32_t>(at(clamp + 4) & 0x3FF);
        k.nothing = k.nothing && k.less[i] == 0 && k.add[i] == 0 && k.high[i] == 0x3FF && k.low[i] == 0;
        if (k.low[i] > k.high[i])
            return "limits the wrong way round";
    }
    return nullptr;
}

// The brightness is not less than nothing once its offset is off, and the sum is rounded.
void IftuEngine::Matrix::apply(std::int32_t* const (&c)[3], std::size_t count) const {
    for (std::size_t x = 0; x < count; x++) {
        const std::int32_t v[3] = {std::max(c[0][x] - less[0], 0), c[1][x] - less[1], c[2][x] - less[2]};
        for (unsigned i = 0; i < 3; i++) {
            const std::int32_t sum = ((m[3 * i] * v[0] + m[3 * i + 1] * v[1] + m[3 * i + 2] * v[2] + 256) >> 9) + add[i];
            c[i][x] = std::min(std::max(sum, low[i]), high[i]);
        }
    }
}

Colours IftuEngine::colours() const { return at(kColours) & 1 ? Colours::OnFirst : Colours::Between; }

bool IftuEngine::matrix_in_doubt(unsigned bank) const {
    const PixelKind kind = kind_of(source(bank).format);
    Matrix k;
    return kind != PixelKind::Unknown && kind == kind_of(target(bank).format) && (matrix(kind == PixelKind::Converted, k) || !k.nothing);
}

const char* IftuEngine::convert(Bus& bus, unsigned bank, Planes& out, const VipMemory& vip_memory) const {
    const Addr b = bank_at(bank);
    Surface from = source(bank);
    const Surface to = target(bank);
    if (kind_of(from.format) == PixelKind::Unknown || kind_of(to.format) == PixelKind::Unknown)
        return "a pixel format that is not modelled";
    if (!to.width || !to.height || to.width > 4096 || to.height > 4096)
        return "a target without a size";
    if (from.format == kVipPicture) {
        const unsigned space = static_cast<unsigned>(from.at[0] >> 29);
        if (space > 1 || !vip_memory)
            return "a picture of the VIP in a memory that is not known";
        from.at[1] = vip_memory(space);
    }
    Planes in;
    if (!load_surface(bus, from, in))
        return "a source that is not all memory";

    // The background is a colour of the source's kind: the driver of JPEG has black of Y, Cb and Cr.
    std::int32_t background[3];
    for (unsigned i = 0; i < 3; i++)
        background[i] = static_cast<std::int32_t>(at(kBackground + 4 * i) & 0x3FF);
    const bool two_kinds = kind_of(from.format) != kind_of(to.format);
    Matrix k;
    k.nothing = true;
    if (two_kinds)
        if (const char* why = matrix(kind_of(from.format) == PixelKind::Converted, k))
            return why;
    if (!k.nothing)
        k.apply({&background[0], &background[1], &background[2]}, 1);

    const std::uint32_t top = at(b + 0x60), bottom = at(b + 0x64), left = at(b + 0x68), right = at(b + 0x6C);
    if (top + bottom >= from.height || left + right >= from.width)
        return "a source with nothing left of it";
    const std::int64_t across = from.width - left - right, down = from.height - top - bottom;
    const std::int64_t step_x = at(b + 0xC0), step_y = at(b + 0xC4), to_x = at(b + 0xC8), to_y = at(b + 0xCC);
    if (step_x < kSmallestStep || step_y < kSmallestStep || step_x > kLargestStep || step_y > kLargestStep)
        return "a scale of more than four times";
    if (to_x >= to.width || to_y >= to.height)
        return "a place outside the target";
    // Where in the source the first pixel is, in 256ths of a pixel (docs/STANDINS.md, 252).
    if (at(b + 0xD0) > 0xFFFF || at(b + 0xD4) > 0xFFFF)
        return "an offset of the samples of 256 pixels or more";
    const std::int64_t first_x = std::int64_t{at(b + 0xD0)} << 8, first_y = std::int64_t{at(b + 0xD4)} << 8;

    // As many as there is a source for.
    const auto count = [](std::int64_t room, std::int64_t first, std::int64_t step, std::int64_t there) {
        const std::int64_t end = (there << 16) - first;
        return static_cast<std::size_t>(end <= 0 ? 0 : std::min(room, (end + step - 1) / step));
    };
    const std::size_t wide = count(to.width - to_x, first_x, step_x, across), high = count(to.height - to_y, first_y, step_y, down);
    // From YCbCr to YCbCr without a scale the colours stay as they are: measured from 4:2:0 to 4:2:0.
    const bool smooth = at(kFilter) & 1;
    const bool as_it_is = step_x == 0x10000 && step_y == 0x10000 && !first_x && !first_y && !two_kinds;
    const std::int64_t start_x = (std::int64_t{left} << 16) + first_x, start_y = (std::int64_t{top} << 16) + first_y;
    const auto columns = [&](unsigned pixels) {
        return Places(wide, start_x, step_x, left, from.width - right - 1, pixels, pixels == 2 && colours() == Colours::Between, smooth && !(pixels == 2 && as_it_is));
    };
    const auto rows = [&](unsigned pixels) {
        return Places(high, start_y, step_y, top, from.height - bottom - 1, pixels, pixels == 2, smooth && !(pixels == 2 && as_it_is));
    };
    const Places bright_x = columns(1), bright_y = rows(1), colour_x = columns(in.across), colour_y = rows(in.down);

    out.width = to.width, out.height = to.height, out.across = out.down = 1;
    const std::size_t all = std::size_t{to.width} * to.height;
    for (unsigned i = 0; i < 3; i++)
        out.c[i].assign(all, static_cast<std::uint16_t>(background[i]));
    out.alpha.clear();
    if (!in.alpha.empty())
        out.alpha.assign(all, 255);
    MixedRows planes[4] = {{in.c[0], in.width, bright_x}, {in.c[1], in.wide(1), colour_x}, {in.c[2], in.wide(2), colour_x}, {in.alpha, in.width, bright_x}};
    std::vector<std::int32_t> line[4];
    for (std::vector<std::int32_t>& one : line)
        one.resize(wide);
    for (std::size_t y = 0; y < high; y++) {
        const std::size_t start = (y + static_cast<std::size_t>(to_y)) * to.width + static_cast<std::size_t>(to_x);
        const unsigned used = in.alpha.empty() ? 3 : 4;
        for (unsigned i = 0; i < used; i++) {
            const Places& places = i == 1 || i == 2 ? colour_y : bright_y;
            const std::int32_t *const upper = planes[i].at(places.first[y]), *const lower = planes[i].at(places.second[y]);
            const std::int32_t share = places.share[y];
            for (std::size_t x = 0; x < wide; x++)
                line[i][x] = (upper[x] * (256 - share) + lower[x] * share) >> 16;
        }
        if (!k.nothing)
            k.apply({line[0].data(), line[1].data(), line[2].data()}, wide);
        for (unsigned i = 0; i < used; i++) {
            std::uint16_t* const pixels = (i == 3 ? out.alpha : out.c[i]).data() + start;
            for (std::size_t x = 0; x < wide; x++)
                pixels[x] = static_cast<std::uint16_t>(line[i][x]);
        }
    }
    return nullptr;
}

bool IftuEngine::as_it_is(unsigned bank) const {
    const Addr b = bank_at(bank);
    const Surface from = source(bank), to = target(bank);
    if (from.width != to.width || from.height != to.height || at(b + 0xC0) != 0x10000 || at(b + 0xC4) != 0x10000)
        return false;
    for (const Addr other : {0x60, 0x64, 0x68, 0x6C, 0xC8, 0xCC, 0xD0, 0xD4})
        if (at(b + other))
            return false;
    Matrix k;
    return kind_of(from.format) == kind_of(to.format) || (!matrix(kind_of(from.format) == PixelKind::Converted, k) && k.nothing);
}

bool IftuEngine::plain(const Bus& bus, unsigned bank, Glance::Layer& out) const {
    const Surface from = source(bank);
    out.red_low = from.format == 0x10 || from.format == 0x2000;
    if ((!out.red_low && from.format != 0x20 && from.format != 0x1000) || kind_of(target(bank).format) == PixelKind::Unknown || !as_it_is(bank) ||
        !from.width || !from.height || from.width > 4096 || from.height > 4096)
        return false;
    out.step = std::size_t{from.width} * 4 + from.padding;
    out.pixels = bus.kept_ram(from.at[0], out.step * (from.height - 1) + std::size_t{from.width} * 4);
    return out.pixels != nullptr;
}

void Glance::draw(Picture& out) const {
    out.width = width;
    out.height = height;
    out.pixels.resize(std::size_t{width} * height);
    std::vector<std::uint32_t> above(width);
    for (unsigned y = 0; y < height; y++) {
        const auto load = [&](const Layer& from, std::uint32_t* to) {
            std::memcpy(to, from.pixels.get() + y * from.step, std::size_t{width} * 4);
            if (!from.red_low)
                for (unsigned x = 0; x < width; x++)
                    to[x] = (to[x] & 0xFF00FF00) | (to[x] & 0xFF) << 16 | (to[x] >> 16 & 0xFF);
        };
        std::uint32_t* const line = out.pixels.data() + std::size_t{y} * width;
        if (lower.pixels)
            load(lower, line);
        else
            std::fill_n(line, width, 0);
        if (upper.pixels) {
            load(upper, above.data());
            mix_over(above.data(), line, width, alpha, added);
        } else {
            for (unsigned x = 0; x < width; x++)
                line[x] |= 0xFF000000;
        }
    }
}

IftuHead::IftuHead(unsigned head, Bus& bus, Diagnostics& diag) : name_("iftu " + std::to_string(head)), bus_(bus), diag_(diag) {}

void IftuHead::reset() {
    for (unsigned p = 0; p < 2; p++) {
        planes_[p].engine.clear();
        planes_[p].bank = 0;
        planes_[p].status = 0;
        line(p);
    }
    control_.fill(0);
}

void IftuHead::line(unsigned plane) {
    Plane& p = planes_[plane];
    const bool level = (p.status & p.engine.at(kEnable)) != 0;
    if (level != std::exchange(p.level, level) && on_interrupt)
        on_interrupt(plane, level);
}

void IftuHead::stop(unsigned plane, const char* why) {
    const Surface s = planes_[plane].engine.source(planes_[plane].bank);
    char text[160];
    std::snprintf(text, sizeof text, "%s: plane %c, format 0x%x, %u by %u at 0x%08x: %s", name(), "AB"[plane],
                  static_cast<unsigned>(s.format), s.width, s.height, static_cast<unsigned>(s.at[0]), why);
    diag_.stop("unknown picture", text);
}

void IftuHead::fetch() {
    if (!(control_[0] & 1))
        return;
    for (unsigned p = 0; p < 2; p++) {
        planes_[p].bank = control_[kSelect[p] / 4] & 1;
        planes_[p].status |= kFrame;
        line(p);
    }
}

const char* IftuHead::refused(unsigned plane) const {
    const Plane& p = planes_[plane];
    // The driver can also have red and blue change places on the way out. No panel here asks for it.
    const std::uint32_t to = p.engine.target(p.bank).format;
    if (to != 0x10 && to != 0x40 && to != 0x2000 && to != 0x8000)
        return "a target that no panel here is given";
    return p.engine.matrix_in_doubt(p.bank) ? "two formats of one kind, with a matrix that may or may not be for them" : nullptr;
}

bool IftuHead::glance(Glance& out) const {
    const Plane &a = planes_[0], &b = planes_[1];
    const bool a_shows = a.engine.shows(a.bank), b_shows = b.engine.shows(b.bank), blend = control_[1] & 1;
    const std::uint32_t way = control_[kBlend / 4];
    if (!(control_[0] & 1) || (a_shows && refused(0)) || (b_shows && refused(1)) || (b_shows && blend && way != kMixed && way != kMixedToo && way != kAdded))
        return false;
    const Surface screen = a.engine.target(a.bank);
    out = {};
    out.width = screen.width;
    out.height = screen.height;
    if (!out.width || !out.height || (a_shows && !a.engine.plain(bus_, a.bank, out.lower)))
        return false;
    if (b_shows) {
        const Surface over = b.engine.target(b.bank);
        if (over.width != out.width || over.height != out.height || !b.engine.plain(bus_, b.bank, out.upper))
            return false;
        out.alpha = !blend ? 255 : b.engine.at(kOwnAlpha) & 1 ? -1 : static_cast<int>(b.engine.at(kAlpha) & 0xFF);
        out.added = way == kAdded;
    }
    return true;
}

bool IftuHead::picture(Picture& out) {
    if (!(control_[0] & 1))
        return false;
    for (unsigned p = 0; p < 2; p++)
        if (const char* why = planes_[p].engine.shows(planes_[p].bank) ? refused(p) : nullptr)
            return stop(p, why), false;
    if (Glance it; glance(it))
        return it.draw(out), true;
    Planes shown, above;
    const auto plane = [&](unsigned p, Planes& pixels) {
        const char* why = planes_[p].engine.convert(bus_, planes_[p].bank, pixels, vip_memory);
        if (why)
            stop(p, why);
        return !why;
    };
    const IftuEngine &a = planes_[0].engine, &b = planes_[1].engine;
    const bool b_shows = b.shows(planes_[1].bank);
    const Surface screen = a.target(planes_[0].bank);
    // Plane B over A (docs/STANDINS.md, 99). Its alpha is each pixel's own, or the
    // register's; it has yet to multiply B's colours, or has already.
    const bool blend = control_[1] & 1;
    const std::uint32_t way = control_[kBlend / 4], own = b.at(kOwnAlpha) & 1, all = b.at(kAlpha) & 0xFF;
    const bool known = way == kMixed || way == kMixedToo || way == kAdded;
    const auto over = [&](std::uint32_t above, std::uint32_t under, std::uint32_t alpha) {
        const std::uint32_t share = way == kAdded ? 255 : alpha;
        return std::min(1023u, (above * share + under * (255 - alpha) + 127) / 255);
    };

    const bool a_shows = a.shows(planes_[0].bank);
    if (a_shows) {
        if (!plane(0, shown))
            return false;
    } else {
        shown.width = screen.width, shown.height = screen.height;
        for (std::vector<std::uint16_t>& c : shown.c)
            c.assign(std::size_t{screen.width} * screen.height, 0);
    }
    if (b_shows) {
        if (!plane(1, above))
            return false;
        if (above.width != shown.width || above.height != shown.height)
            return stop(1, "planes of two sizes"), false;
        if (blend && !known)
            return stop(1, ("a way of blending that is not modelled: way " + std::to_string(way)).c_str()), false;
        for (std::size_t i = 0; i < shown.c[0].size(); i++) {
            const unsigned alpha = !blend ? 255 : !own ? all : above.alpha.empty() ? 255 : above.alpha[i];
            for (unsigned k = 0; k < 3; k++)
                shown.c[k][i] = static_cast<std::uint16_t>(over(above.c[k][i], shown.c[k][i], alpha));
        }
    }
    out.width = screen.width;
    out.height = screen.height;
    out.pixels.resize(shown.c[0].size());
    for (std::size_t i = 0; i < out.pixels.size(); i++)
        out.pixels[i] = shown.c[0][i] >> 2 | std::uint32_t{shown.c[1][i]} >> 2 << 8 | std::uint32_t{shown.c[2][i]} >> 2 << 16 | 0xFF000000;
    return !out.pixels.empty();
}

std::uint32_t IftuHead::read(Addr offset, unsigned size) {
    if (size == 4 && offset < 0x2000) {
        const Plane& p = planes_[offset >> 12];
        const Addr o = offset & 0xFFF;
        if (o == kState)
            return p.bank << 1 | (scanning && scanning() ? 0x101 : 0);
        if (o == kStatus)
            return p.status;
        if (IftuEngine::has(o))
            return p.engine.at(o);
    } else if (size == 4 && offset < 0x2024 && !(offset & 3) && (offset & 0xFF) != 0x08 && (offset & 0xFF) != 0x0C) {
        return control_[(offset & 0xFF) / 4];
    }
    throw UnmappedOffset(name(), offset);
}

void IftuHead::write(Addr offset, unsigned size, std::uint32_t value) {
    if (size == 4 && offset < 0x2000) {
        Plane& p = planes_[offset >> 12];
        const Addr o = offset & 0xFFF;
        if (o == kStatus)
            p.status = 0;  // whatever is written: the driver writes 0
        else if (!IftuEngine::has(o))
            throw UnmappedOffset(name(), offset);
        // Only plane B is ever made transparent: the driver refuses to for the other.
        else if (IftuEngine::knows(o, value) && !(o == kField && value) && !(offset == kOwnAlpha && value) && !(offset == kAlpha && value && value != 0xFF))
            p.engine.at(o) = value;
        else
            return unknown_value(diag_, name(), offset, value);
        return line(offset >> 12);
    }
    if (size != 4 || offset >= 0x2024 || (offset & 3) || (offset & 0xFF) == 0x08 || (offset & 0xFF) == 0x0C)
        throw UnmappedOffset(name(), offset);
    // The first word starts it. Of the second, bit 0 blends; bits 2 and 4 have a plane fetched
    // field by field, for a head with fields: both together are the whole picture again.
    // The words beside the choice of a bank are 0. Of how to blend, picture() knows more.
    constexpr std::uint32_t kMeant[9] = {1, 0x15, 0, 0, 1, 0, 1, 0, 0xFFFF'FFFF};
    if (value & ~kMeant[(offset & 0xFF) / 4])
        return unknown_value(diag_, name(), offset, value);
    control_[(offset & 0xFF) / 4] = value;
}

void IftuConverter::reset() {
    engine_.clear();
    status_ = 0;
    line();
}

void IftuConverter::line() {
    const bool level = (status_ & engine_.at(kEnable)) != 0;
    if (level != std::exchange(level_, level) && on_interrupt)
        on_interrupt(level);
}

std::uint32_t IftuConverter::read(Addr offset, unsigned size) {
    if (size == 4 && offset == kStart)
        return 0;  // done as it is started
    if (size == 4 && offset == kStatus)
        return status_;
    if (size != 4 || !IftuEngine::has(offset) || offset >= 0x300)
        throw UnmappedOffset(name(), offset);
    return engine_.at(offset);
}

// A picture of a film, as it mostly is: nothing about it changes but the order of its bytes.
bool IftuConverter::rearranged(Lines lines) {
    Surface from = engine_.source(0);
    if (lines != Lines::All || from.format != kVipPicture || from.at[0] >> 30 || !vip_memory || !engine_.as_it_is(0))
        return false;
    from.at[1] = vip_memory(static_cast<unsigned>(from.at[0] >> 29));
    return rearrange(bus_, from, engine_.target(0));
}

void IftuConverter::write(Addr offset, unsigned size, std::uint32_t value) {
    if (size == 4 && offset == kStart) {
        if (value == 0)
            return;
        Planes pixels;
        // One field is every other line of the whole picture's: measured on a dev kit (docs/hardware/display.md).
        const Lines lines = value == kUpperField ? Lines::Upper : value == kLowerField ? Lines::Lower : Lines::All;
        // Without a scale nothing is written, and that is all: measured on a console.
        const bool nothing = !engine_.at(bank_at(0) + 0xC0) && !engine_.at(bank_at(0) + 0xC4);
        const char* why = engine_.at(kField) || (lines == Lines::All && value != 1) ? "a mode for fields that is not known"
                          : nothing || rearranged(lines) ? nullptr : engine_.convert(bus_, 0, pixels, vip_memory);
        if (!why && !pixels.c[0].empty()) {
            pixels.alpha.assign(pixels.c[0].size(), static_cast<std::uint16_t>(engine_.at(kAlpha) & 0xFF));
            if (!store_surface(bus_, engine_.target(0), pixels, engine_.colours(), lines))
                why = "a target that is not all memory, or one field by macroblocks";
        }
        if (why) {
            const Surface s = engine_.source(0), t = engine_.target(0);
            char text[200];
            std::snprintf(text, sizeof text, "iftu 2: format 0x%x, %u by %u at 0x%08x to format 0x%x, %u by %u at 0x%08x: %s",
                          static_cast<unsigned>(s.format), s.width, s.height, static_cast<unsigned>(s.at[0]),
                          static_cast<unsigned>(t.format), t.width, t.height, static_cast<unsigned>(t.at[0]), why);
            return diag_.stop("unknown picture", text);
        }
        status_ |= kFrame;
        return line();
    }
    if (size == 4 && offset == kStatus)
        status_ = 0;
    else if (size == 4 && IftuEngine::has(offset) && offset < 0x300) {
        if (!IftuEngine::knows(offset, value) || (offset == kOwnAlpha && value))  // it writes one alpha for all
            return unknown_value(diag_, name(), offset, value);
        engine_.at(offset) = value;
    } else
        throw UnmappedOffset(name(), offset);
    line();
}

}  // namespace vitaemu
