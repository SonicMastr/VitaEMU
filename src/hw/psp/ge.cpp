// The GE's registers, its lists and its time.
#include "hw/psp/ge.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <format>
#include <thread>

#include "hw/gpu/workers.h"
#include "hw/register_list.h"

namespace vitaemu {

namespace cmd = ge::cmd;
using ge::kVideoRam;
using ge::kVideoRamSize;

namespace {

// Time of the work, in clocks of the engine. Too fast is mostly harmless (design, section 6).
constexpr std::uint64_t kPerCommand = 1, kPerVertex = 10, kPixelsPerClock = 2;
// A list that never ends is stopped here: nothing can patch it while it runs.
constexpr std::uint64_t kMostCommands = 1 << 22;

constexpr std::uint32_t kSignal = 1, kEnd = 2, kFinish = 4;

// How deep in CALLs the run register says the list is.
constexpr unsigned call_depth(std::uint32_t run) {
    if (run & 0x200)
        return 2;
    return run & 0x100 ? 1 : 0;
}

std::string hex(std::uint32_t value) { return std::format("0x{:02X}", value); }

// Numbers that no command has.
bool assigned(unsigned c) {
    switch (c) {
    case 0x03:
    case 0x0D:
    case 0x11:
    case 0x29:
    case 0x34:
    case 0x35:
    case 0x39:
    case 0x4E:
    case 0x4F:
    case 0x52:
    case 0x59:
    case 0x5A:
    case 0xB6:
    case 0xB7:
    case 0xD1:
    case 0xED:
    case 0xEF: return false;
    case 0xFF: return true;  // does nothing: paf.prx puts one between the numbers of its matrices
    default: return c <= 0xF9;
    }
}

}  // namespace

Ge::Ge(Bus& bus, Scheduler& scheduler, std::function<Picoseconds()> now, unsigned workers)
    : bus_(bus), scheduler_(scheduler), now_(std::move(now)) {
    // The threads are made when something is first drawn: a machine whose PSP is off has none.
    constexpr unsigned kMost = 8;
    worker_count_ = workers ? workers : std::clamp(std::thread::hardware_concurrency() / 2, 1u, kMost);
    // Refresh, power and the order of the video RAM's mirrors: kept, without effect here.
    using Kind = RegisterList::Kind;
    std::map<Addr, Kind> registers;
    for (Addr at : {0x00, 0x20, 0x30, 0x40, 0x50, 0x60, 0x70, 0x80, 0x90, 0xA0})
        registers.emplace(at, Kind::ReadWrite);
    registers.emplace(0x10, Kind::Starts);  // the driver waits for bit 0 to fall
    edram_ = std::make_shared<RegisterList>("the GE's video RAM control", std::move(registers));
    reset();
}

Ge::~Ge() { scheduler_.cancel(event_); }

std::shared_ptr<Device> Ge::edram_control() const { return edram_; }

unsigned Ge::workers() const { return worker_count_; }

void Ge::reset() {
    scheduler_.cancel(event_);
    event_ = 0;
    for (unsigned c = 0; c < 256; c++)
        regs_[c] = c << 24;
    bone_ = {};
    world_ = view_ = tgen_ = {};
    proj_ = {};
    list_ = stall_ = vadr_ = iadr_ = oadr_ = oadr1_ = oadr2_ = radr1_ = radr2_ = 0;
    running_ = visible_ = ended_ = false;
    depth_ = 0;
    pending_ = enabled_ = raised_ = 0;
    geometry_clock_ = 0;
    edram_size_ = 4;
    states_.clear();
    batch_.clear();
    state_fresh_ = false;
    dirty_right_ = dirty_bottom_ = 0;
    clut_ = {};
    textures_.clear();
    carried_uv_ = {};
    carried_normal_ = {};
    zero_normal_ = 1;
    edram_->reset();
    update_line();
}

float Ge::value(unsigned command) const { return std::bit_cast<float>(regs_[command] << 8); }

std::uint32_t Ge::read(Addr offset, unsigned size) {
    if (size != 4 || offset % 4)
        throw UnmappedOffset("GE", offset);
    if (offset >= 0x800 && offset < 0xC00)
        return regs_[(offset - 0x800) / 4];
    // The matrices: 24-bit floats, the bones first.
    if (offset >= 0xC00 && offset < 0xE50) {
        const auto element = [&](unsigned n) {
            if (n < 96)
                return bone_[n];
            if (n < 108)
                return world_[n - 96];
            if (n < 120)
                return view_[n - 108];
            if (n < 136)
                return proj_[n - 120];
            return tgen_[n - 136];
        };
        return std::bit_cast<std::uint32_t>(element((offset - 0xC00) / 4)) >> 8;
    }
    switch (offset) {
    case 0x000:  // the reset is over at once
    case 0x004:  // the interrupt handler reads it; what it says is not known
        return 0;
    case 0x008: return kVideoRamSize >> 10;
    case 0x100: return (running_ ? 1u : 0u) | (visible_ ? 2u : 0u) | depth_ << 8;  // depth_ is 0, 1 or 2
    case 0x108: return list_;
    case 0x10C: return stall_;
    case 0x110: return radr1_;
    case 0x114: return radr2_;
    case 0x118: return vadr_;
    case 0x11C: return iadr_;
    case 0x120: return oadr_;
    case 0x124: return oadr1_;
    case 0x128: return oadr2_;
    case 0x200: return geometry_clock_;
    case 0x304: return pending_;
    case 0x308: return enabled_;
    case 0x400: return edram_size_;
    default: throw UnmappedOffset("GE", offset);
    }
}

void Ge::write(Addr offset, unsigned size, std::uint32_t value) {
    if (size != 4 || offset % 4)
        throw UnmappedOffset("GE", offset);
    // While it runs, only the run bit and the stall address may be touched.
    if (offset >= 0x108 && offset <= 0x128 && offset != 0x10C && running_)
        throw GeUnknown("a write of the register at " + hex(offset) + " while it runs");
    switch (offset) {
    case 0x000:
        if (value != 1)
            throw GeUnknown("reset with " + hex(value));
        // The driver reads the registers back after this: they stay.
        scheduler_.cancel(event_);
        event_ = 0;
        running_ = false;
        raised_ = 0;
        break;
    case 0x100:
        if (value & ~0x303u)
            throw GeUnknown("the run register set to " + hex(value));
        if (!(value & 1)) {
            scheduler_.cancel(event_);
            event_ = 0;
            running_ = false;
            raised_ = 0;
            visible_ = value & 2;
            depth_ = call_depth(value);
        } else if (!running_) {
            running_ = true;
            visible_ = value & 2;
            depth_ = call_depth(value);
            run_list();
        }
        break;
    case 0x108: list_ = value & ~3u; break;
    case 0x10C:
        stall_ = value & ~3u;
        if (running_ && !ended_)
            run_list();
        break;
    case 0x110: radr1_ = value; break;
    case 0x114: radr2_ = value; break;
    case 0x118: vadr_ = value; break;
    case 0x11C: iadr_ = value; break;
    case 0x120: oadr_ = value; break;
    case 0x124: oadr1_ = value; break;
    case 0x128: oadr2_ = value; break;
    case 0x200: geometry_clock_ = value; break;
    case 0x308:
        enabled_ |= value & 0xF;
        update_line();
        break;
    case 0x30C:
        enabled_ &= ~value;
        update_line();
        break;
    case 0x310:
        pending_ &= ~value;
        update_line();
        break;
    case 0x400: edram_size_ = value; break;
    default: throw UnmappedOffset("GE", offset);
    }
}

void Ge::update_line() {
    const bool level = (pending_ & enabled_) != 0;
    if (level == line_)
        return;
    line_ = level;
    if (on_interrupt)
        on_interrupt(level);
}

void Ge::settle() {
    event_ = 0;
    pending_ |= raised_;
    raised_ = 0;
    if (ended_) {
        running_ = false;
        ended_ = false;
    }
    update_line();
}

// The list is run at once, up to its end or the stall address; what it raises and the fall of the
// run bit come after the time the work takes.
void Ge::take_time(std::function<std::uint64_t()> clock_hz) {
    clock_hz_ = std::move(clock_hz);
    texture_clock_ = std::make_unique<GeTextureClock>();
}

void Ge::run_list() {
    const std::uint64_t commands = commands_;
    const std::uint64_t vertices = vertices_;
    const std::uint64_t pixels = pixels_;
    const std::uint64_t waited = texture_clock_ ? texture_clock_->clocks() : 0;
    textures_.clear();  // memory may have changed since the last run
    ended_ = false;
    for (;;) {
        if (stall_ && (list_ & 0x1FFFFFFF) == (stall_ & 0x1FFFFFFF))
            break;
        std::uint32_t word;
        read_memory(list_, &word, 4);
        list_ += 4;
        if (++commands_ - commands > kMostCommands)
            throw GeUnknown("a list that does not end after " + std::to_string(kMostCommands) + " commands");
        if (!command(word)) {
            ended_ = true;
            break;
        }
    }
    flush();
    const std::uint64_t clocks = (commands_ - commands) * kPerCommand + (vertices_ - vertices) * kPerVertex +
                                 (pixels_ - pixels) / kPixelsPerClock +
                                 (texture_clock_ ? texture_clock_->clocks() - waited : 0);
    const std::uint64_t khz = std::max<std::uint64_t>(clock_hz_ ? clock_hz_() / 1000 : kClockHz / 1000, 1);
    const Picoseconds now = now_();
    const Picoseconds from = std::max(event_ ? busy_until_ : 0, now);
    busy_until_ = from + clocks * 1'000'000'000 / khz;
    scheduler_.cancel(event_);
    event_ =
        scheduler_.schedule(busy_until_ > scheduler_.now() ? busy_until_ - scheduler_.now() : 0, [this] { settle(); });
    if (on_alarm_set)
        on_alarm_set();
}

Addr Ge::address(std::uint32_t argument) const { return ((regs_[cmd::base] << 8 & 0xFF000000) | argument) + oadr_; }

void Ge::matrix(unsigned number_command, float* values, unsigned count, std::uint32_t argument) {
    const unsigned n = arg(number_command);
    if (n < count) {
        values[n] = std::bit_cast<float>(argument << 8);
    } else {
        throw GeUnknown("number " + std::to_string(n) + " of a matrix of " + std::to_string(count));
    }
    regs_[number_command] = (regs_[number_command] & 0xFF000000) | (n + 1);
}

bool Ge::command(std::uint32_t word) {
    const unsigned c = word >> 24;
    const std::uint32_t a = word & 0xFFFFFF;
    if (!assigned(c))
        throw GeUnknown("command " + hex(c));
    regs_[c] = word;
    // What draws looks at the registers again.
    if (c >= cmd::vtype)
        state_fresh_ = false;
    switch (c) {
    case cmd::vadr: vadr_ = address(a); break;
    case cmd::iadr: iadr_ = address(a); break;
    case cmd::prim: primitive(a); break;
    case cmd::bezier: patch(a, false); break;
    case cmd::spline: patch(a, true); break;
    case cmd::bbox: bounding_box(a); break;
    case cmd::jump: list_ = address(a) & ~3u; break;
    case cmd::bjump:
        if (!visible_)
            list_ = address(a) & ~3u;
        visible_ = false;
        break;
    case cmd::call:
        if (depth_ == 0) {
            radr1_ = list_;
            oadr1_ = oadr_;
        } else if (depth_ == 1) {
            radr2_ = list_;
            oadr2_ = oadr_;
        } else if (exact_) {
            break;  // there is no place for it, and the list goes on
        } else {
            throw GeUnknown("a third CALL inside two");
        }
        depth_++;
        list_ = address(a) & ~3u;
        break;
    case cmd::ret:
        if (!depth_)
            throw GeUnknown("RET without a CALL");
        list_ = depth_ == 2 ? radr2_ : radr1_;
        oadr_ = depth_ == 2 ? oadr2_ : oadr1_;
        depth_--;
        break;
    case cmd::end: raised_ |= kEnd; return false;
    case cmd::signal: raised_ |= kSignal; break;
    case cmd::finish: raised_ |= kFinish; break;
    case cmd::offset: oadr_ = a << 8; break;
    case cmd::origin: oadr_ = list_ - 4; break;
    case cmd::boned: matrix(cmd::bonen, bone_.data(), 96, a); break;
    case cmd::worldd: matrix(cmd::worldn, world_.data(), 12, a); break;
    case cmd::viewd: matrix(cmd::viewn, view_.data(), 12, a); break;
    case cmd::projd: matrix(cmd::projn, proj_.data(), 16, a); break;
    case cmd::tgend: matrix(cmd::tgenn, tgen_.data(), 12, a); break;
    case cmd::cload: load_clut(a); break;
    case cmd::tflush:
        if (texture_clock_) {
            flush();  // what comes before it reads from the lines that go
            texture_clock_->flush();
        }
        textures_.clear();
        break;
    case cmd::xstart: transfer(); break;
    case cmd::ap2: throw GeUnknown("immediate drawing (the AP2 command)");
    default: break;  // the value is all there is to it
    }
    return true;
}

std::uint8_t* Ge::memory(Addr addr, std::size_t size) { return bus_.ram(addr & 0x1FFFFFFF, size); }

void Ge::read_memory(Addr addr, void* out, std::size_t size) {
    auto* to = static_cast<std::uint8_t*>(out);
    addr &= 0x1FFFFFFF;
    while (size) {
        Addr at = addr;
        std::size_t n = std::min<std::size_t>(size, 0x1000 - (addr & 0xFFF));
        if (addr >= kVideoRam && addr < kVideoRam + 4 * kVideoRamSize) {
            if (addr >= kVideoRam + kVideoRamSize && !exact_) {
                throw GeUnknown("a read through a mirror of the video RAM at " + hex(addr) +
                                ": its order is not known");
            }
            at = in_video(addr, n);
            const std::uint32_t offset = at - kVideoRam;
            if (pending_overlaps(offset, offset + static_cast<std::uint32_t>(n)))
                flush();
        }
        const std::uint8_t* from = bus_.ram(at, n);
        if (!from)
            throw GeUnknown("a read of " + hex(at) + ", where there is no memory");
        std::memcpy(to, from, n);
        to += n;
        addr += static_cast<Addr>(n);
        size -= n;
    }
}

void Ge::write_memory(Addr addr, const void* data, std::size_t size) {
    const auto* from = static_cast<const std::uint8_t*>(data);
    addr &= 0x1FFFFFFF;
    while (size) {
        std::size_t n = std::min<std::size_t>(size, 0x1000 - (addr & 0xFFF));
        Addr at = addr;
        if (addr >= kVideoRam + kVideoRamSize && addr < kVideoRam + 4 * kVideoRamSize) {
            if (!exact_) {
                throw GeUnknown("a write through a mirror of the video RAM at " + hex(addr) +
                                ": its order is not known");
            }
            at = in_video(addr, n);
        }
        std::uint8_t* to = bus_.ram(at, n);
        if (!to)
            throw GeUnknown("a write of " + hex(addr) + ", where there is no memory");
        std::memcpy(to, from, n);
        from += n;
        addr += static_cast<Addr>(n);
        size -= n;
    }
}

// Where a piece from an address of any mirror is; `size` becomes that of the piece.
Addr Ge::in_video(Addr addr, std::size_t& size) const {
    const std::uint32_t mirror = (addr - kVideoRam) / kVideoRamSize;
    const std::uint32_t offset = (addr - kVideoRam) % kVideoRamSize;
    if (!(mirror & 1))
        return kVideoRam + offset;
    size = std::min<std::size_t>(size, 32 - offset % 32);
    return kVideoRam + mirrored(offset, mirror == 3);
}

// A row on the way to a place that it is also read from. The engine reads up to four blocks of 16 bytes at a time
// and gathers them in four that it writes out when another needs the place. Reading a block that is waiting there
// gives all that the four have at that place, and that is also what was left there before: the rule that PPSSPP's
// authors found (https://www.ppsspp.org/docs/psp-hardware/gpu/block-transfers/).
void Ge::copy_within(Addr from, Addr to, std::size_t size) {
    using Block = std::array<std::uint8_t, 16>;
    struct Waiting {
        bool used = false;
        Addr number = 0;
        unsigned written = 0;  // a bit for each byte
        Block data{};
    } waiting[4];
    const auto write_out = [&](const Waiting& w) {
        for (unsigned k = 0; k < 16; k++) {
            if (w.written >> k & 1)
                write_memory(w.number * 16 + k, &w.data[k], 1);
        }
    };
    const Addr first = from / 16;
    const Addr last = static_cast<Addr>((from + size - 1) / 16);
    for (Addr four = first; four <= last; four += 4) {
        const unsigned count = std::min(4u, last - four + 1);
        Block read[4];
        for (unsigned i = 0; i < count; i++) {
            const Waiting& w = waiting[(four + i) & 3];
            if (w.used && w.number == four + i && w.written) {
                read[i] = w.data;
            } else {
                read_memory((four + i) * 16, read[i].data(), 16);
            }
        }
        for (Addr at = four * 16; at < (four + count) * 16; at++) {
            const Addr there = at + (to - from);
            Waiting& w = waiting[there / 16 & 3];
            if (!w.used || w.number != there / 16) {
                write_out(w);
                w.used = true;
                w.number = there / 16;
                w.written = 0;  // what it had stays
            }
            w.data[there % 16] = read[at / 16 - four][at % 16];
            if (at - from < size)
                w.written |= 1u << there % 16;
        }
    }
    for (const Waiting& w : waiting)
        write_out(w);
}

// Block copy: rows from one place to another, top down.
void Ge::transfer() {
    flush();
    const unsigned bytes = on(cmd::xstart) ? 4 : 2;
    const auto place = [&](unsigned pointer, unsigned width) {
        const Addr at = (arg(pointer) & ~15u) | (regs_[width] << 8 & 0xFF000000);
        return exact_ && (at & 0x04800000) == 0x04800000 ? at & ~0x00800000u : at;
    };
    const auto stride = [&](unsigned width) {
        const unsigned s = arg(width) & 0x7F8;
        return exact_ && s > 0x400 ? 0 : s;
    };
    const Addr from = place(cmd::xbp1, cmd::xbw1);
    const Addr to = place(cmd::xbp2, cmd::xbw2);
    const unsigned from_stride = stride(cmd::xbw1);
    const unsigned to_stride = stride(cmd::xbw2);
    const unsigned from_x = arg(cmd::xpos1) & 0x3FF;
    const unsigned from_y = arg(cmd::xpos1) >> 10 & 0x3FF;
    const unsigned to_x = arg(cmd::xpos2) & 0x3FF;
    const unsigned to_y = arg(cmd::xpos2) >> 10 & 0x3FF;
    const unsigned width = (arg(cmd::xsize) & 0x3FF) + 1;
    const unsigned height = (arg(cmd::xsize) >> 10 & 0x3FF) + 1;
    std::vector<std::uint8_t> row(std::size_t{width} * bytes);
    for (unsigned y = 0; y < height; y++) {
        const Addr a = from + ((from_y + y) * from_stride + from_x) * bytes;
        const Addr b = to + ((to_y + y) * to_stride + to_x) * bytes;
        const Addr source = a & 0x1FFFFFFF;
        const Addr target = b & 0x1FFFFFFF;
        if (exact_ && source < target + row.size() && target < source + row.size()) {
            copy_within(source, target, row.size());
            continue;
        }
        read_memory(a, row.data(), row.size());
        write_memory(b, row.data(), row.size());
    }
    textures_.clear();
    pixels_ += std::uint64_t{width} * height;
}

}  // namespace vitaemu
