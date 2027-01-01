// The ARM's DMA controllers: copy, fill, and for controller 5 random numbers. An operation
// is one set of registers, or a chain of tags in memory; controller 5 also has ciphers and
// hashes. An operation is done as it is started, unless `takes_time` is set or
// a sound device asks for each piece: that one takes the time the sound takes.
// docs/hardware/dmac.md.
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "core/bus.h"
#include "core/device.h"
#include "core/diagnostics.h"
#include "core/scheduler.h"
#include "crypto/crypto.h"
#include "hw/soc/dma_keyring.h"
#include "hw/soc/sound_line.h"

namespace vitaemu {

// The sound devices at the ends of controller 4's transfers. An address that is not there is
// memory, which the controller sees to itself.
class SoundPorts {
public:
    virtual ~SoundPorts() = default;
    // How fast a transfer goes; none: there are no such ports, or they do not run.
    virtual std::optional<SoundRate> rate(std::optional<Addr> from, std::optional<Addr> to) = 0;
    // Transfers of one moment are done by this number, smallest first.
    virtual unsigned order(std::optional<Addr> from) const = 0;
    // Frames that go over from this one on (sound_frame).
    virtual std::vector<SoundFrame> take(Addr from, std::uint64_t at, std::size_t count) = 0;
    virtual void give(Addr to, std::uint64_t at, SoundRate rate, bool goes_on, std::vector<SoundFrame> frames) = 0;
    // From one device to another: nobody else sees these.
    virtual void pass(Addr from, Addr to, std::uint64_t at, SoundRate rate, bool goes_on, std::size_t count) {
        give(to, at, rate, goes_on, take(from, at, count));
    }
};

class Dmac : public Device {
public:
    // Two channels, or sixteen: controller 4, whose interrupts are one for each four.
    // `random`: the generator of the controller that has one.
    // `now` is where the machine is inside its slice, which `scheduler` learns at the end.
    Dmac(unsigned number, Bus& bus, Diagnostics& diag, Scheduler& scheduler, std::function<Picoseconds()> now,
         Random* random = nullptr);
    ~Dmac() override;
    Dmac(const Dmac&) = delete;
    Dmac& operator=(const Dmac&) = delete;
    Dmac(Dmac&&) = delete;
    Dmac& operator=(Dmac&&) = delete;

    // Copies and fills take the time that a dev kit's did, by the kinds of memory, and are done as it ends.
    bool takes_time = false;
    static Picoseconds time_of(std::uint32_t command, Addr from, Addr to, std::uint32_t length);

    std::shared_ptr<const DmaKeyring> keys;  // of the controller with ciphers: number 5

    std::function<void(unsigned line, bool level)> on_interrupt;  // 0 is the controller's first
    std::function<void()> on_alarm_set;                           // an event was scheduled
    // A device's FIFO at one address, fed by a tag whose target stays there; false: there
    // is none at this address.
    std::function<bool(Addr at, ByteSpan data)> on_fifo_write;
    // And one that a tag empties, whose source stays there; none: as above.
    std::function<std::optional<Bytes>(Addr at, std::size_t size)> on_fifo_read;
    // What it wants to read or write is not memory, first of all here: the transfer ends with an error. Without
    // it the run stops there.
    std::function<void(Addr at, bool write)> on_unanswered;
    std::shared_ptr<SoundPorts> sound;  // of the controller that has them: number 4
    // The sound transfers as far as they are by now. For whoever is about to change what a
    // sound device does; they are caught up by themselves as each tag ends.
    void catch_up_sound() { catch_up(now_(), nullptr); }

    const char* name() const override { return name_.c_str(); }
    std::uint32_t read(Addr offset, unsigned size) override;
    void write(Addr offset, unsigned size, std::uint32_t value) override;
    void reset() override;

private:
    // The first 0x20 bytes of a channel are laid out as a tag in memory is.
    struct Tag {
        std::uint32_t src = 0, dst = 0, length = 0, command = 0, key = 0, iv = 0, block = 0, next = 0;
    };
    struct Channel {
        Tag tag;
        std::uint32_t coherency = 0, iv_coherency = 0, fill = 0, current = 0, interrupt = 0;
        std::uint64_t event = 0;  // not 0: busy, with a tag that takes its time
        Picoseconds ends = 0;     // when that one is done
        Tag playing;              // that one
        Picoseconds began = 0;    // when the first one of its row did, each going on where another ended
        SoundRate rate;
        std::uint64_t before = 0;  // frames of the row in front of this tag
        std::uint32_t moved = 0;   // frames of this tag
        std::uint32_t error = 0;   // how the last transfer failed, as the status register has it
        Tag failed;                // that one
        std::array<std::uint8_t, 0x40> external_key{};
    };
    bool run(Channel& channel, const Tag& tag);
    bool carry_out(Channel& channel, const Tag& tag);
    static void fail(Channel& channel, const Tag& tag, std::uint32_t how);
    bool fifo(const Tag& tag);
    bool from_fifo(const Tag& tag);
    bool cipher(const Channel& channel, const Tag& tag);
    bool hash(const Channel& channel, const Tag& tag);
    bool cmac(const Channel& channel, const Tag& tag);
    ByteSpan key(const Channel& channel, const Tag& tag) const;
    static Via via(std::uint32_t set);
    bool source(const Tag& tag, std::span<std::uint8_t> data);
    bool kept(const Tag& tag, std::span<std::uint8_t> data);
    bool target(const Tag& tag, ByteSpan data);
    bool keep(const Tag& tag, ByteSpan data);
    bool put(const Tag& tag, Addr at, ByteSpan data, Via via);
    bool get(const Tag& tag, Addr at, std::span<std::uint8_t> data, Via via);
    bool nobody(Addr at, std::size_t size, bool write);
    static bool done(Channel& channel, const Tag& tag);
    bool paced(const Tag& tag);
    static std::optional<Addr> source_port(const Tag& tag);
    static std::optional<Addr> target_port(const Tag& tag);
    void catch_up(Picoseconds until, const Channel* over);
    bool move(Channel& channel, std::uint32_t until);
    void start(Channel& channel, const Tag& tag);
    void begin(Channel& channel, const Tag& tag, Picoseconds at, bool chained);
    void chain(Channel& channel, std::uint32_t first, std::optional<Picoseconds> goes_on = {});
    std::uint32_t next(const Channel& channel) const;
    void cancel(Channel& channel);
    void stop(const Tag& tag, const char* why);
    std::uint32_t asking() const;  // a bit for each channel with an interrupt that was not taken back
    void lines();

    const std::string name_;
    Bus& bus_;
    Diagnostics& diag_;
    Scheduler& scheduler_;
    const std::function<Picoseconds()> now_;
    Random* random_;
    std::vector<Channel> channels_;
    const Addr common_;  // where the registers behind the channels begin
    std::uint32_t settings_[2] = {};
    std::uint32_t gates_[8] = {};  // the last four are TrustZone's
    std::uint32_t levels_ = 0;
    std::uint32_t lost_ = 0;  // the transfer being carried out was told to on_unanswered
};

}  // namespace vitaemu
