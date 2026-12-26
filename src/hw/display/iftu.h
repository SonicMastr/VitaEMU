// The IFTUs: engines that fetch a picture from memory, scale and convert it. Two planes
// each feed the built-in panel and HDMI; a fifth engine writes to memory again.
// docs/hardware/display.md.
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "core/bus.h"
#include "core/device.h"
#include "core/diagnostics.h"
#include "hw/display/picture.h"

namespace vitaemu {

// Where the memory that the VIP's pictures are in begins: one of two.
using VipMemory = std::function<Addr(unsigned space)>;

// What a head shows if nothing has to be converted for it: where its planes are in memory, and how
// they are put together. It can be drawn later and on another thread, from the memory as it is then.
struct Glance {
    struct Layer {
        std::shared_ptr<const std::uint8_t> pixels;  // of 32 bits. None: this plane is not shown
        std::size_t step = 0;                        // from line to line, in bytes
        bool red_low = false;                        // or blue is
    };
    unsigned width = 0, height = 0;
    Layer lower, upper;
    int alpha = 255;     // the upper one's: see mix_over
    bool added = false;
    void draw(Picture& out) const;
};

// The registers of one engine, and what they ask for.
class IftuEngine {
public:
    static bool has(Addr offset);       // a register that keeps what is written
    static bool knows(Addr offset, std::uint32_t value);  // a value with a meaning here
    std::uint32_t& at(Addr offset) { return regs_[offset / 4]; }
    std::uint32_t at(Addr offset) const { return regs_[offset / 4]; }
    void clear() { regs_.fill(0); }

    bool shows(unsigned bank) const;    // the bank is not switched off
    Surface source(unsigned bank) const;
    Surface target(unsigned bank) const;
    // A source of 32 bits a pixel that is shown as it is. False: use convert().
    bool plain(const Bus& bus, unsigned bank, Glance::Layer& out) const;
    // The target gets what the source has, nothing scaled, cut off, moved or put through a matrix.
    bool as_it_is(unsigned bank) const;
    // The target's pixels: the source scaled, through the matrix when the formats are of two
    // kinds, and placed on the background. Null, or why it cannot be done. Of one field
    // the target is half as high as its registers say.
    const char* convert(Bus& bus, unsigned bank, Planes& out, const VipMemory& vip_memory) const;
    Colours colours() const;            // where the samples of the colours lie, in what is read and what is written
    // Two formats of one kind take no matrix, as measured on the converter. For a panel the
    // driver has one ready all the same: whether it is used there is not known (docs/STANDINS.md, 251).
    bool matrix_in_doubt(unsigned bank) const;

private:
    // What converts from one kind of format to the other. Null, or why it cannot be done.
    struct Matrix {
        std::int32_t less[3], m[9], add[3], high[3], low[3];  // less: taken off before
        bool nothing;  // it changes nothing, as most
        void apply(std::int32_t* const (&c)[3], std::size_t count) const;
    };
    const char* matrix(bool to_rgb, Matrix& k) const;  // to_rgb: from Y, Cb and Cr

    std::array<std::uint32_t, 0x100> regs_{};
};

// The planes of one output and what puts them together.
class IftuHead : public Device {  // 0xE5020000, 0xE5030000; size 0x3000
public:
    IftuHead(unsigned head, Bus& bus, Diagnostics& diag);

    std::function<void(unsigned plane, bool level)> on_interrupt;
    std::function<bool()> scanning;     // a picture is on its way out
    VipMemory vip_memory;

    void fetch();                       // a new picture begins: the chosen banks are taken
    // What is shown now, from the memory as it is. Nothing: false.
    bool picture(Picture& out);
    // The same, to be drawn later. False: nothing is shown, or it is for picture() to say.
    bool glance(Glance& out) const;

    const char* name() const override { return name_.c_str(); }
    std::uint32_t read(Addr offset, unsigned size) override;
    void write(Addr offset, unsigned size, std::uint32_t value) override;
    void reset() override;

private:
    void line(unsigned plane);
    void stop(unsigned plane, const char* why);
    const char* refused(unsigned plane) const;  // why a plane that is shown is not for a panel, or null

    const std::string name_;
    Bus& bus_;
    Diagnostics& diag_;
    struct Plane {
        IftuEngine engine;
        unsigned bank = 0;              // the one being shown
        std::uint32_t status = 0;
        bool level = false;
    };
    std::array<Plane, 2> planes_;
    std::array<std::uint32_t, 9> control_{};
};

class IftuConverter : public Device {  // 0xE5040000, size 0x1000
public:
    IftuConverter(Bus& bus, Diagnostics& diag) : bus_(bus), diag_(diag) {}

    std::function<void(bool)> on_interrupt;
    VipMemory vip_memory;

    const char* name() const override { return "iftu 2"; }
    std::uint32_t read(Addr offset, unsigned size) override;
    void write(Addr offset, unsigned size, std::uint32_t value) override;
    void reset() override;

private:
    void line();
    bool rearranged(Lines lines);

    Bus& bus_;
    Diagnostics& diag_;
    IftuEngine engine_;
    std::uint32_t status_ = 0;
    bool level_ = false;
};

}  // namespace vitaemu
