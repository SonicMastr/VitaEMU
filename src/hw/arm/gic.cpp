#include "hw/arm/gic.h"

#include <algorithm>
#include <array>
#include <stdexcept>
#include <utility>

namespace vitaemu {

namespace {
constexpr Addr ICCICR = 0x00, ICCPMR = 0x04, ICCBPR = 0x08, ICCIAR = 0x0C, ICCEOIR = 0x10, ICCRPR = 0x14,
               ICCHPIR = 0x18, ICCABPR = 0x1C, ICCIIDR = 0xFC;
constexpr Addr ICDDCR = 0x000, ICDICTR = 0x004, ICDIIDR = 0x008, ICDISR = 0x080, ICDISER = 0x100, ICDICER = 0x180,
               ICDISPR = 0x200, ICDICPR = 0x280, ICDABR = 0x300, ICDIPR = 0x400, ICDIPTR = 0x800, ICDICFR = 0xC00,
               ICSPISR = 0xD04, ICDSGIR = 0xF00, ICPIDR = 0xFD0;
// The registers that clear active interrupts in the architecture's second version. This one has none there: it reads 0
// and takes no notice of a write. Linux, which does not ask, writes there.
constexpr Addr kClearActive = 0x380;

// ICCICR in the secure view.
constexpr std::uint32_t kEnableSecure = 1, kEnableNonsecure = 2, kAckControl = 4, kFiqEnable = 8, kOnePoint = 0x10;

// 256 interrupts, four cores, the security extensions, 31 interrupts that can be locked.
constexpr std::uint32_t kType = 0xFC67;
constexpr std::uint32_t kInterfaceId = 0x3901243B, kDistributorId = 0x0102043B;
constexpr std::array<std::uint8_t, 12> kPeripheralId = {0x04, 0, 0, 0, 0x90, 0xB3, 0x1B, 0, 0x0D, 0xF0, 0x05, 0xB1};
constexpr std::uint32_t kPrivate = 0xF800FFFF;  // which of interrupts 0 to 31 exist
constexpr std::uint32_t kAlwaysEnabled = 0x0000FFFF;
constexpr std::uint32_t kPriorityBits = 0xF8;  // five bits
constexpr std::uint32_t kLeastPoint = 2, kLeastPointNonsecure = 3;
constexpr std::uint32_t kIdle = 0xFF;  // the running priority with nothing running

// A priority as the non-secure world has it: its range is the lower half of the real
// one, and it does not see anything in the upper.
std::uint32_t to_nonsecure(std::uint32_t priority) { return (priority << 1) & 0xFF; }
std::uint32_t from_nonsecure(std::uint32_t value) { return (0x80 | (value >> 1)) & kPriorityBits; }

std::string name_of(unsigned id, unsigned source) {
    return "interrupt " + std::to_string(id) + (id < 16 ? " from core " + std::to_string(source) : "");
}
}  // namespace

class Gic::Port : public Device {
public:
    Port(Gic& gic, bool cpu) : gic_(gic), cpu_(cpu) {}
    const char* name() const override { return cpu_ ? "interrupt interface" : "interrupt distributor"; }
    std::uint32_t read(Addr offset, unsigned size) override {
        return cpu_ ? gic_.cpu_read(offset, size) : gic_.dist_read(offset, size);
    }
    void write(Addr offset, unsigned size, std::uint32_t value) override {
        cpu_ ? gic_.cpu_write(offset, size, value) : gic_.dist_write(offset, size, value);
    }

private:
    Gic& gic_;
    bool cpu_;
};

Gic::Gic(Diagnostics& diag) : diag_(diag) { reset(); }

std::shared_ptr<Device> Gic::cpu_interface() { return std::make_shared<Port>(*this, true); }
std::shared_ptr<Device> Gic::distributor() { return std::make_shared<Port>(*this, false); }

// The inputs are the devices': they stay as they are.
void Gic::reset() {
    control_ = 0;
    enabled_.fill(0);
    group_.fill(0);
    active_.fill(0);
    priority_.fill(0);
    target_.fill(0);
    edge_.fill(0);
    latched_.fill(0);
    for (Core& c : cores_) {
        const bool irq = c.line[0];
        const bool fiq = c.line[1];
        c = Core{};
        c.enabled = kAlwaysEnabled;
        c.point = kLeastPoint;
        c.point_ns = kLeastPointNonsecure;
        c.line[0] = irq;
        c.line[1] = fiq;
    }
    update();
}

void Gic::set_line(unsigned id, bool level) {
    if (id < kFirstShared || id >= kInterrupts)
        throw std::logic_error("Gic::set_line: " + std::to_string(id) + " is not a shared interrupt");
    const std::uint32_t bit = 1u << (id % 32);
    if (((level_[id / 32] & bit) != 0) == level)
        return;
    level_[id / 32] ^= bit;
    if (level && (edge_[id / 32] & bit))
        latched_[id / 32] |= bit;
    update();
}

void Gic::raise_private(unsigned core, unsigned id) {
    if (core >= kCores || (id != 27 && id != 29 && id != 30))
        throw std::logic_error("Gic::raise_private: " + std::to_string(id) + " is not an edge of a core's own");
    cores_[core].latched |= 1u << id;
    update();
}

std::uint32_t Gic::waiting(unsigned core, unsigned word) {
    std::uint32_t out = (level_[word] & ~edge_[word]) | latched(core, word);
    for (unsigned id = 0; word == 0 && id < 16; id++)
        out |= cores_[core].sent[id] ? 1u << id : 0;
    return out;
}

// As a program asks for it. What a core sends is not made that way, and an interrupt without a target cannot be.
void Gic::make_wait(unsigned core, unsigned word, std::uint32_t which) {
    for (unsigned n = 0; n < 32; n++) {
        const unsigned id = 32 * word + n;
        if (id < 16 || (id >= kFirstShared && !target_[id]))
            which &= ~(1u << n);
    }
    latched(core, word) |= which;
}

// The most urgent interrupt that is pending for a core: enabled, not already running
// anywhere it could, and its world's forwarding on. Whether the core's own interface
// lets it through is not asked here.
Gic::Best Gic::best(unsigned core) {
    Best best;
    for (unsigned w = 0; w < kWords; w++) {
        std::uint32_t pending = waiting(core, w);
        const std::uint32_t ns = group(core, w);
        pending &= enabled(core, w) & ~active(core, w);
        pending &= ((control_ & 1) ? ~ns : 0) | ((control_ & 2) ? ns : 0);
        for (unsigned bit = 0; pending != 0; bit++, pending >>= 1) {
            const unsigned id = 32 * w + bit;
            if (!(pending & 1) || (id >= kFirstShared && !((target_[id] >> core) & 1)))
                continue;
            if (priority(core, id) < best.priority)
                best = Best{id, 0, priority(core, id), nonsecure(core, id)};
        }
    }
    if (best.id < 16) {
        while (!((cores_[core].sent[best.id] >> best.source) & 1))
            best.source++;
    }
    return best;
}

unsigned Gic::visible(const Best& b, unsigned core, bool secure) const {
    if (b.id == kNone || !(cores_[core].control & (b.nonsecure ? kEnableNonsecure : kEnableSecure)))
        return kNone;
    if (!secure && !b.nonsecure)
        return kNone;
    if (secure && b.nonsecure && !(cores_[core].control & kAckControl))
        return kOtherWorld;
    return b.id | b.source << 10;
}

// More urgent than the mask, and than what is running as far as the binary point lets
// priorities differ.
bool Gic::preempts(const Core& c, const Best& b) {
    if (b.id == kNone || b.priority >= c.mask)
        return false;
    if (c.running.empty())
        return true;
    const std::uint32_t group = b.nonsecure && !(c.control & kOnePoint) ? 0xFFu << c.point_ns : 0xFFu << (c.point + 1);
    return (b.priority & group & 0xFF) < (c.running.back().priority & group & 0xFF);
}

void Gic::update() {
    for (unsigned core = 0; core < kCores; core++) {
        Core& c = cores_[core];
        const Best b = best(core);
        const bool asks = (c.control & (b.nonsecure ? kEnableNonsecure : kEnableSecure)) && preempts(c, b);
        const bool fiq = asks && !b.nonsecure && (c.control & kFiqEnable);
        const bool level[2] = {asks && !fiq, fiq};
        for (unsigned n = 0; n < 2; n++) {
            if (c.line[n] != level[n]) {
                c.line[n] = level[n];
                say([&] {
                    return "core " + std::to_string(core) + (n ? ": FIQ" : ": IRQ") +
                           (level[n] ? " line high" : " line low");
                });
                if (on_line)
                    on_line(core, n ? ArmLine::Fiq : ArmLine::Irq, level[n]);
            }
        }
    }
}

std::uint32_t Gic::acknowledge(unsigned core, bool secure) {
    Core& c = cores_[core];
    const Best b = best(core);
    if (!preempts(c, b))
        return kNone;
    const unsigned answer = visible(b, core, secure);
    if (answer == kNone || answer == kOtherWorld)
        return answer;
    if (b.id < 16)
        c.sent[b.id] = static_cast<std::uint8_t>(c.sent[b.id] & ~(1u << b.source));
    latched(core, b.id / 32) &= ~(1u << (b.id % 32));
    active(core, b.id / 32) |= 1u << (b.id % 32);
    c.running.push_back(Active{b.id, b.source, b.priority});
    say([&] { return "core " + std::to_string(core) + ": takes " + name_of(b.id, b.source); });
    update();
    return answer;
}

void Gic::end(unsigned core, bool secure, std::uint32_t value) {
    Core& c = cores_[core];
    const unsigned id = value & 0x3FF;
    const unsigned source = id < 16 ? (value >> 10) & 7 : 0;
    if (id >= 1020)
        return;  // a special number: nothing was taken
    if (!secure && id < kInterrupts && !nonsecure(core, id))
        return;  // the architecture has the write ignored
    if (c.running.empty()) {
        // A core that slept in a handler does this when it wakes: the controller was reset.
        say([&] {
            return "core " + std::to_string(core) + ": ends " + name_of(id, source) +
                   ", which is not running: nothing happens";
        });
        return;
    }
    // Out of order the architecture does not say what happens.
    if (c.running.back().id != id || c.running.back().source != source) {
        diag_.stop("bad end of interrupt", "core " + std::to_string(core) + " ends " + name_of(id, source) +
                                               ", but the last one it took is " +
                                               name_of(c.running.back().id, c.running.back().source));
        return;
    }
    c.running.pop_back();
    active(core, id / 32) &= ~(1u << (id % 32));
    say([&] { return "core " + std::to_string(core) + ": ends " + name_of(id, source); });
    update();
}

void Gic::send(unsigned core, bool secure, std::uint32_t value) {
    const unsigned id = value & 0xF;
    const unsigned filter = (value >> 24) & 3;
    if (filter == 3) {
        diag_.stop("unknown interrupt request", "core " + std::to_string(core) + " sends interrupt " +
                                                    std::to_string(id) + " with target filter 3, which is reserved");
        return;
    }
    const std::uint32_t self = 1u << core;
    const std::uint32_t to = [&]() -> std::uint32_t {
        switch (filter) {
        case 0: return (value >> 16) & 0xF;  // the cores it names
        case 1: return 0xF & ~self;          // all but itself
        default: return self;
        }
    }();
    // The secure world says which kind it means; the other can only send its own.
    const bool ns = !secure || (value & 0x8000);
    std::string reached;
    for (unsigned other = 0; other < kCores; other++) {
        if (((to >> other) & 1) && nonsecure(other, id) == ns) {
            cores_[other].sent[id] = static_cast<std::uint8_t>(cores_[other].sent[id] | self);
            reached += " " + std::to_string(other);
        }
    }
    say([&] {
        return "core " + std::to_string(core) + ": sends interrupt " + std::to_string(id) +
               (reached.empty() ? " to no core" : " to cores" + reached);
    });
    update();
}

std::uint32_t Gic::cpu_read(Addr offset, unsigned size) {
    const auto [core, secure] = asker();
    Core& c = cores_[core];
    if (size != 4)
        throw UnmappedOffset("interrupt interface", offset);
    switch (offset) {
    case ICCICR: return secure ? c.control : (c.control & kEnableNonsecure) >> 1;
    case ICCPMR:
        if (secure)
            return c.mask;
        return (c.mask & 0x80) ? to_nonsecure(c.mask) : 0;
    case ICCBPR:
        if (secure)
            return c.point;
        return (c.control & kOnePoint) ? std::min(c.point + 1, 7u) : c.point_ns;
    case ICCIAR: return acknowledge(core, secure);
    case ICCRPR: {
        const std::uint32_t running = c.running.empty() ? kIdle : c.running.back().priority;
        if (secure || running == kIdle)
            return running;
        return (running & 0x80) ? to_nonsecure(running) : 0;
    }
    case ICCHPIR: return visible(best(core), core, secure);
    case ICCABPR: return secure ? c.point_ns : 0;
    case ICCIIDR: return kInterfaceId;
    default: throw UnmappedOffset("interrupt interface", offset);
    }
}

void Gic::cpu_write(Addr offset, unsigned size, std::uint32_t value) {
    const auto [core, secure] = asker();
    Core& c = cores_[core];
    if (size != 4)
        throw UnmappedOffset("interrupt interface", offset);
    switch (offset) {
    case ICCICR: c.control = secure ? value & 0x1F : (c.control & ~kEnableNonsecure) | (value & 1) << 1; break;
    case ICCPMR:
        if (secure) {
            c.mask = value & kPriorityBits;
        } else if (c.mask & 0x80) {
            c.mask = from_nonsecure(value & 0xFF);
        }
        break;
    case ICCBPR:
        if (secure) {
            c.point = std::max(value & 7, kLeastPoint);
        } else if (!(c.control & kOnePoint)) {
            c.point_ns = std::max(value & 7, kLeastPointNonsecure);
        }
        break;
    case ICCEOIR: end(core, secure, value); return;
    case ICCABPR:
        if (secure)
            c.point_ns = std::max(value & 7, kLeastPointNonsecure);
        break;
    default: throw UnmappedOffset("interrupt interface", offset);
    }
    update();
}

std::uint32_t Gic::dist_read(Addr offset, unsigned size) {
    const auto [core, secure] = asker();
    const auto within = [&](Addr base, Addr length) { return offset >= base && offset < base + length; };
    if (offset % size != 0)
        throw UnmappedOffset("interrupt distributor", offset);
    // A byte or a word of the registers that have a byte for each interrupt; those the
    // asker has no business with read 0.
    if ((size == 1 || size == 4) && (within(ICDIPR, kInterrupts) || within(ICDIPTR, kInterrupts))) {
        std::uint32_t out = 0;
        for (unsigned n = 0; n < size; n++) {
            const unsigned id = (offset & 0xFF) + n;
            if ((id < 32 && !((kPrivate >> id) & 1)) || (!secure && !nonsecure(core, id)))
                continue;
            const std::uint32_t p = priority(core, id);
            const std::uint32_t value = [&]() -> std::uint32_t {
                if (!within(ICDIPR, kInterrupts))  // ICDIPTR: the targets
                    return id < 32 ? 1u << core : target_[id];
                return secure ? p : to_nonsecure(p);
            }();
            out |= value << (8 * n);
        }
        return out;
    }
    if (size != 4)
        throw UnmappedOffset("interrupt distributor", offset);
    if (offset == ICDDCR)
        return secure ? control_ : control_ >> 1;
    if (offset == ICDICTR)
        return kType;
    if (offset == ICDIIDR)
        return kDistributorId;
    if (within(ICPIDR, static_cast<Addr>(4 * kPeripheralId.size())))
        return kPeripheralId[(offset - ICPIDR) / 4];
    if (within(ICDICFR, 8 * kWords)) {
        // Two bits for each: the upper, that it is an edge that counts, and the lower, that
        // one core takes it. Those below 32 are as they are.
        const unsigned first = (offset - ICDICFR) * 4;
        if (first < 32)
            return first ? 0x7DC00000 : 0xAAAAAAAA;
        std::uint32_t out = 0;
        for (unsigned n = 0; n < 16; n++) {
            if (secure || nonsecure(core, first + n))
                out |= (edge_[first / 32] >> (first % 32 + n) & 1 ? 3u : 1u) << (2 * n);
        }
        return out;
    }
    if (within(ICSPISR, 4 * (kWords - 1))) {  // the inputs, from interrupt 32 on
        const unsigned word = (offset - ICSPISR) / 4 + 1;
        return level_[word] & (secure ? 0xFFFFFFFF : group(core, word));
    }
    const unsigned word = (offset & 0x7F) / 4;
    if (within(ICDISR, 4 * kWords))
        return secure ? group(core, word) : 0;
    // The rest has a bit for each interrupt, and the non-secure world sees those of its own.
    const std::uint32_t seen = secure ? 0xFFFFFFFF : group(core, word % kWords);
    if (within(ICDISER, 4 * kWords) || within(ICDICER, 4 * kWords))
        return enabled(core, word) & seen;
    if (within(ICDISPR, 4 * kWords) || within(ICDICPR, 4 * kWords))  // SceSDfMgr looks here
        return waiting(core, word) & seen;
    if (within(ICDABR, 4 * kWords))
        return active(core, word) & seen;
    if (within(kClearActive, 4 * kWords))
        return 0;
    throw UnmappedOffset("interrupt distributor", offset);
}

void Gic::dist_write(Addr offset, unsigned size, std::uint32_t value) {
    const auto [core, secure] = asker();
    const auto within = [&](Addr base, Addr length) { return offset >= base && offset < base + length; };
    if (offset % size != 0)
        throw UnmappedOffset("interrupt distributor", offset);
    if ((size == 1 || size == 4) && (within(ICDIPR, kInterrupts) || within(ICDIPTR, kInterrupts))) {
        for (unsigned n = 0; n < size; n++) {
            const unsigned id = (offset & 0xFF) + n;
            const std::uint32_t v = (value >> (8 * n)) & 0xFF;
            if ((id < 32 && !((kPrivate >> id) & 1)) || (!secure && !nonsecure(core, id)))
                continue;
            if (within(ICDIPR, kInterrupts)) {
                priority(core, id) = static_cast<std::uint8_t>(secure ? v & kPriorityBits : from_nonsecure(v));
            } else if (id >= kFirstShared) {
                target_[id] = static_cast<std::uint8_t>(v & 0xF);
            }
        }
        update();
        return;
    }
    if (size != 4)
        throw UnmappedOffset("interrupt distributor", offset);
    if (offset == ICDSGIR) {
        send(core, secure, value);
        return;
    }
    if (within(ICDICFR + 8, 8 * kWords - 8)) {
        const unsigned first = (offset - ICDICFR) * 4;
        for (unsigned n = 0; n < 16; n++) {
            if (secure || nonsecure(core, first + n)) {
                const std::uint32_t bit = 1u << (first % 32 + n);
                edge_[first / 32] = value >> (2 * n + 1) & 1 ? edge_[first / 32] | bit : edge_[first / 32] & ~bit;
                latched_[first / 32] &= ~bit | edge_[first / 32];
            }
        }
        update();
        return;
    }
    const unsigned word = (offset & 0x7F) / 4;
    const std::uint32_t exist = word ? 0xFFFFFFFF : kPrivate;
    const std::uint32_t reach = exist & (secure ? 0xFFFFFFFF : group(core, word % kWords));
    if (offset == ICDDCR) {
        control_ = secure ? value & 3 : (control_ & 1) | (value & 1) << 1;
    } else if (within(ICDISR, 4 * kWords)) {
        group(core, word) = secure ? value & exist : group(core, word);
    } else if (within(ICDISER, 4 * kWords)) {
        enabled(core, word) |= value & reach;
    } else if (within(ICDICER, 4 * kWords)) {
        enabled(core, word) &= ~(value & reach & (word ? 0xFFFFFFFF : ~kAlwaysEnabled));
    } else if (within(ICDISPR, 4 * kWords)) {
        make_wait(core, word, value & reach);
    } else if (within(ICDICPR, 4 * kWords)) {
        latched(core, word) &= ~(value & reach);  // a line that is high still is, and what a core sent stays
    } else if (!within(kClearActive, 4 * kWords)) {
        throw UnmappedOffset("interrupt distributor", offset);
    }
    update();
}

}  // namespace vitaemu
