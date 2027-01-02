// The Cortex-A9 MPCore's interrupt controller: GICv1 with the security extensions, one
// distributor and a CPU interface for each of the four cores. docs/hardware/arm-mpcore.md.
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "core/device.h"
#include "core/diagnostics.h"
#include "cpu/arm/arm_core.h"

namespace vitaemu {

class Gic {
public:
    static constexpr unsigned kCores = 4, kInterrupts = 256;
    static constexpr unsigned kFirstShared = 32;  // below: software-generated (0-15) and private to a core

    explicit Gic(Diagnostics& diag);
    ~Gic() = default;
    Gic(const Gic&) = delete;
    Gic& operator=(const Gic&) = delete;
    Gic(Gic&&) = delete;
    Gic& operator=(Gic&&) = delete;
    void reset();

    // Who is making the access: which core's registers it reaches, and whether it has
    // the secure view of them. Asked at every access; core 0, secure, if not set.
    struct Who {
        unsigned core = 0;
        bool secure = true;
    };
    std::function<Who()> who;

    // Both must not outlive the controller.
    std::shared_ptr<Device> cpu_interface();  // 0x1A000100, size 0x100
    std::shared_ptr<Device> distributor();    // 0x1A001000, size 0x1000

    // A shared interrupt's input, 32 to 255: pending while it is high (level-sensitive).
    // std::logic_error for any other number.
    void set_line(unsigned id, bool level);
    // A core's own interrupt 27, 29 or 30 is asked for: a rising edge, pending until it is taken.
    // std::logic_error for any other number.
    void raise_private(unsigned core, unsigned id);
    // A core's FIQ or IRQ input changed. Called from inside an access or set_line.
    std::function<void(unsigned core, ArmLine line, bool level)> on_line;
    // In words: an interrupt taken, ended or sent, and a line changed.
    std::function<void(const std::string& what)> on_trace;

private:
    static constexpr unsigned kWords = kInterrupts / 32;
    static constexpr unsigned kNone = 1023, kOtherWorld = 1022;

    // The settings of interrupts 0-31 exist once for each core: index() finds the copy.
    struct Active {
        unsigned id = 0, source = 0;
        std::uint32_t priority = 0;
    };
    struct Core {
        std::uint32_t enabled = 0, group = 0, active = 0, latched = 0;  // interrupts 0-31
        std::array<std::uint8_t, 32> priority{};
        std::array<std::uint8_t, 16> sent{};    // SGIs pending: a bit for each core that sent it
        std::uint32_t control = 0, mask = 0;    // ICCICR as the secure world has it, ICCPMR
        std::uint32_t point = 0, point_ns = 0;  // binary points
        std::vector<Active> running;            // acknowledged and not ended, the last one at the back
        bool line[2] = {};                      // by ArmLine
    };
    struct Best {
        unsigned id = kNone, source = 0;
        std::uint32_t priority = 0x100;
        bool nonsecure = false;
    };

    std::uint32_t cpu_read(Addr offset, unsigned size);
    void cpu_write(Addr offset, unsigned size, std::uint32_t value);
    std::uint32_t dist_read(Addr offset, unsigned size);
    void dist_write(Addr offset, unsigned size, std::uint32_t value);
    std::uint32_t acknowledge(unsigned core, bool secure);
    void end(unsigned core, bool secure, std::uint32_t value);
    void send(unsigned core, bool secure, std::uint32_t value);
    void update();

    Who asker() const { return who ? who() : Who{}; }
    std::uint32_t& enabled(unsigned core, unsigned word) { return word ? enabled_[word] : cores_[core].enabled; }
    std::uint32_t& group(unsigned core, unsigned word) { return word ? group_[word] : cores_[core].group; }
    std::uint32_t& active(unsigned core, unsigned word) { return word ? active_[word] : cores_[core].active; }
    std::uint32_t& latched(unsigned core, unsigned word) { return word ? latched_[word] : cores_[core].latched; }
    std::uint8_t& priority(unsigned core, unsigned id) { return id < 32 ? cores_[core].priority[id] : priority_[id]; }
    bool nonsecure(unsigned core, unsigned id) { return (group(core, id / 32) >> (id % 32)) & 1; }
    std::uint32_t waiting(unsigned core, unsigned word);  // whether or not it is enabled or has a target
    void make_wait(unsigned core, unsigned word, std::uint32_t which);
    Best best(unsigned core);                                           // of what is pending for it
    unsigned visible(const Best& b, unsigned core, bool secure) const;  // as ICCIAR and ICCHPIR give it
    static bool preempts(const Core& c, const Best& b);
    // `what` makes the text, which is only asked for if there is somebody to hear it.
    template <typename Text>
    void say(const Text& what) const {
        if (on_trace)
            on_trace(what());
    }

    Diagnostics& diag_;
    std::uint32_t control_ = 0;  // bit 0: secure interrupts forwarded; bit 1: non-secure ones
    std::array<std::uint32_t, kWords> enabled_{}, group_{}, active_{}, level_{}, edge_{},
        latched_{};  // word 0 not used
    std::array<std::uint8_t, kInterrupts> priority_{}, target_{};
    std::array<Core, kCores> cores_;

    class Port;
};

}  // namespace vitaemu
