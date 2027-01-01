// The buses of the board and what is on them, and the DMA controllers.
// docs/hardware/lowio-blocks.md, display.md, touch.md, audio.md, dmac.md.
#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <memory>
#include <optional>
#include <source_location>
#include <string>
#include <tuple>
#include <vector>

#include "common/io.h"
#include "crypto/crypto.h"
#include "hw/board/audio_codec.h"
#include "hw/board/camera_sensor.h"
#include "hw/board/clock_generator.h"
#include "hw/board/microphone.h"
#include "hw/board/oled_panel.h"
#include "hw/board/scene.h"
#include "hw/board/sound_track.h"
#include "hw/board/touch_panel.h"
#include "hw/register_list.h"
#include "hw/soc/bus_errors.h"
#include "hw/soc/camera_port.h"
#include "hw/soc/dma_keyring.h"
#include "hw/soc/dmac.h"
#include "hw/soc/i2c.h"
#include "hw/soc/spi_master.h"
#include "test_util.h"

namespace vitaemu {

namespace {

// Remembers what is said to it, and answers with a count.
struct Talker : I2cDevice {
    std::string said;
    std::uint8_t next = 0x40;
    void start(bool read) override { said += read ? "R" : "W"; }
    void write(std::uint8_t byte) override { said += "." + std::to_string(byte); }
    std::uint8_t read() override { return next++; }
    void stop() override { said += "|"; }
};

TEST(i2c_talks) {
    Diagnostics diag;
    I2c bus(0, diag);
    const auto device = std::make_shared<Talker>();
    bus.attach(0x1A, device);
    CHECK(throws<std::logic_error>([&] { bus.attach(0x1A, device); }) &&
          throws<std::logic_error>([&] { bus.attach(0x80, device); }));
    std::vector<bool> line;
    bus.on_interrupt = [&](bool level) { line.push_back(level); };
    bus.write(0x10, 4, 0x1A);
    bus.write(0x2C, 4, 0);  // no interrupt is masked
    bus.write(0x00, 4, 7);
    bus.write(0x00, 4, 8);
    CHECK(bus.read(0x20, 4) == 2);
    bus.write(0x14, 4, 0x202);
    CHECK(device->said == "W.7.8" && bus.read(0x28, 4) == 1 && bus.read(0x24, 4) == 2 &&
          line == std::vector<bool>{true});
    bus.write(0x28, 4, 1);
    CHECK((line == std::vector<bool>{true, false}));
    bus.write(0x14, 4, 0x213);  // after a start that is repeated
    CHECK(device->said == "W.7.8R" && bus.read(0x20, 4) == 0x200 && bus.read(0x24, 4) == 0x200);
    CHECK(bus.read(0x04, 4) == 0x40 && bus.read(0x04, 4) == 0x41 && throws<UnmappedOffset>([&] { bus.read(0x04, 4); }));
    bus.write(0x14, 4, 0x04);
    CHECK(device->said == "W.7.8R|" && bus.read(0x28, 4) == 5);
    // Nobody at that address
    bus.write(0x28, 4, 0xF);
    bus.write(0x10, 4, 0x33);
    bus.write(0x00, 4, 1);
    bus.write(0x14, 4, 0x102);
    CHECK(bus.read(0x28, 4) == 2 && bus.read(0x24, 4) == 0 && !diag.stopped());
    bus.write(0x14, 4, 0x06);
    CHECK(diag.stopped());
}

// Where there is a clock, each byte takes its time, and so do a start, a start again and a stop.
TEST(i2c_takes_time) {
    Diagnostics diag;
    Scheduler scheduler;
    I2c bus(1, diag);
    unsigned alarms = 0;
    bus.take_time(scheduler, [&] { return scheduler.now(); }, [&] { alarms++; });
    const auto device = std::make_shared<Talker>();
    bus.attach(0x1A, device);
    std::vector<bool> line;
    bus.on_interrupt = [&](bool level) { line.push_back(level); };
    bus.write(0x10, 4, 0x1A);
    bus.write(0x2C, 4, 0);
    // Not a moment sooner than after `time`, and then with this status
    const auto takes = [&](std::uint32_t command, Picoseconds time, std::uint32_t status) {
        bus.write(0x28, 4, 0xF);
        const std::string before = device->said;
        bus.write(0x14, 4, command);
        const bool busy = bus.read(0x1C, 4) == 1 && bus.read(0x28, 4) == 0;
        scheduler.advance(time - 1);
        const bool still = bus.read(0x1C, 4) == 1 && bus.read(0x28, 4) == 0 && device->said == before && !line.back();
        scheduler.advance(1);
        return busy && still && bus.read(0x1C, 4) == 0 && bus.read(0x28, 4) == status && line.back();
    };
    line.push_back(false);
    for (const unsigned byte : {7u, 8u, 9u})
        bus.write(0x00, 4, byte);
    CHECK(takes(0x202, I2c::kEdge + 3 * I2c::kByte, 1) && device->said == "W.7.8" &&
          alarms == 1);  // the address is a byte too
    CHECK(takes(0x10A, I2c::kByte, 1) && device->said == "W.7.8.9");
    CHECK(takes(0x05, I2c::kEdge, 8));
    CHECK(takes(0x213, 3 * I2c::kByte, 1) && device->said == "W.7.8.9R" &&
          bus.read(0x20, 4) == 0x200);  // the start was the one before
    CHECK(takes(0x04, I2c::kEdge, 4) && device->said == "W.7.8.9R|");
    CHECK(takes(0x113, I2c::kEdge + 2 * I2c::kByte, 1) && takes(0x04, I2c::kEdge, 4));
    // Nobody: known after the address
    bus.write(0x10, 4, 0x33);
    bus.write(0x00, 4, 1);
    bus.write(0x00, 4, 2);
    CHECK(takes(0x202, I2c::kEdge + I2c::kByte, 2));
    // Let go in the middle, or reset: nothing comes of it
    bus.write(0x28, 4, 0xF);
    bus.write(0x10, 4, 0x1A);
    const std::string before = device->said;
    bus.write(0x14, 4, 0x202);
    bus.write(0x14, 4, 0x07);
    CHECK(bus.read(0x1C, 4) == 0);
    bus.write(0x14, 4, 0x113);
    bus.reset();
    scheduler.advance(100 * I2c::kByte);
    CHECK(device->said == before && bus.read(0x28, 4) == 0 && bus.read(0x1C, 4) == 0 && !scheduler.events() &&
          !diag.stopped());
    // One at a time
    bus.write(0x10, 4, 0x1A);
    bus.write(0x14, 4, 0x113);
    bus.write(0x14, 4, 0x04);
    CHECK(diag.stopped());
}

struct Echo : SpiDevice {
    std::string said;
    void begin() override { said += "<"; }
    std::uint32_t exchange(std::uint32_t word) override { return word + 1; }
    void end() override { said += ">"; }
};

TEST(spi_master_transfers) {
    Diagnostics diag;
    SpiMaster spi(1, 8, diag);
    const auto device = std::make_shared<Echo>();
    spi.attach(device);
    std::vector<bool> line;
    spi.on_interrupt = [&](bool level) { line.push_back(level); };
    spi.write(0x04, 4, 0x10);
    spi.write(0x04, 4, 0xFF);
    CHECK(spi.read(0x2C, 4) == 2 && spi.read(0x28, 4) == 0);  // nothing goes before it is started
    spi.write(0x1C, 4, 2);
    spi.write(0x20, 4, 1);
    spi.write(0x08, 4, 1);
    spi.write(0x10, 4, 1);
    CHECK(device->said == "<" && spi.read(0x2C, 4) == 0 && spi.read(0x28, 4) == 2 && line == std::vector<bool>{true});
    CHECK(spi.read(0x00, 4) == 0x11 && spi.read(0x00, 4) == 0x00);
    CHECK((line == std::vector<bool>{true, false}) && spi.read(0x24, 4) == 0);
    CHECK(spi.read(0x00, 4) == 0 && spi.read(0x24, 4) == 0x100);  // read with nothing there
    spi.write(0x24, 4, 0x100);
    spi.write(0x10, 4, 0);
    CHECK(device->said == "<>" && spi.read(0x24, 4) == 0);
    SpiMaster alone(1, 8, diag);
    alone.write(0x08, 4, 1);
    alone.write(0x10, 4, 1);
    alone.write(0x04, 4, 0);
    CHECK(alone.read(0x00, 4) == 0xFF && !diag.stopped());
}

// 48 MHz, halved as often as the divider says: at 6 a byte takes 10.667 us.
TEST(spi_takes_time) {
    Diagnostics diag;
    Scheduler scheduler;
    Picoseconds ahead = 0;  // where the processor is in its slice
    unsigned alarms = 0;
    SpiMaster spi(1, 8, diag);
    const auto device = std::make_shared<Echo>();
    spi.attach(device);
    spi.take_time(scheduler, [&] { return scheduler.now() + ahead; }, [&] { alarms++; });
    constexpr Picoseconds kByte = 10'666'666;
    spi.write(0x0C, 4, 6);
    spi.write(0x14, 4, 0x20007);
    spi.write(0x08, 4, 0x30001);
    spi.write(0x04, 4, 0x10);
    spi.write(0x04, 4, 0x20);
    spi.write(0x04, 4, 0x30);
    CHECK(spi.read(0x2C, 4) == 3 && !alarms);
    ahead = 500;
    spi.write(0x10, 4, 1);
    // The first one is on its way, two wait
    CHECK(alarms == 1 && device->said == "<" && spi.read(0x2C, 4) == 2 && spi.read(0x28, 4) == 0);
    ahead = 0;
    scheduler.advance(500 + kByte - 1);
    CHECK(spi.read(0x28, 4) == 0);
    scheduler.advance(1);
    CHECK(spi.read(0x28, 4) == 1 && spi.read(0x2C, 4) == 1 && spi.read(0x00, 4) == 0x11);
    scheduler.advance(kByte);
    CHECK(spi.read(0x2C, 4) == 0 && spi.read(0x28, 4) == 1);
    // Stopped, it lets the last one out first.
    spi.write(0x10, 4, 0);
    CHECK(spi.read(0x10, 4) == 1 && device->said == "<");
    scheduler.advance(kByte);
    CHECK(spi.read(0x10, 4) == 0 && device->said == "<>" && spi.read(0x28, 4) == 2 && !scheduler.events());
    // What is written then waits for the next start, and a reset forgets what is under way.
    spi.write(0x04, 4, 0x40);
    scheduler.advance(10 * kByte);
    CHECK(spi.read(0x2C, 4) == 1);
    spi.write(0x0C, 4, 3);
    spi.write(0x10, 4, 1);
    scheduler.advance(kByte / 8 + 1);
    CHECK(spi.read(0x28, 4) == 3);
    spi.write(0x04, 4, 0x50);  // while it runs, at once
    CHECK(spi.read(0x2C, 4) == 0);
    spi.reset();
    scheduler.advance(kByte);
    CHECK(device->said == "<><>" && !scheduler.events() && spi.read(0x28, 4) == 0 && spi.read(0x10, 4) == 0 &&
          !diag.stopped());
    // Words of 16 bits take twice as long.
    SpiMaster wide(2, 16, diag);
    wide.take_time(scheduler, [&] { return scheduler.now(); }, [] {});
    wide.write(0x0C, 4, 3);
    wide.write(0x08, 4, 1);
    wide.write(0x10, 4, 1);
    wide.write(0x04, 4, 0);
    scheduler.advance(2'666'665);
    CHECK(wide.read(0x28, 4) == 0);
    scheduler.advance(1);
    CHECK(wide.read(0x28, 4) == 1);
}

// Units of nine bits, each with its bits the other way round, packed into words of 16.
std::vector<std::uint8_t> say(OledPanel& panel, const std::vector<std::uint32_t>& units) {
    std::vector<bool> out;
    std::vector<bool> in;
    for (const std::uint32_t u : units) {
        for (int bit = 8; bit >= 0; bit--)
            out.push_back(u >> bit & 1);
    }
    while (out.size() % 16)
        out.push_back(false);
    panel.begin();
    for (std::size_t w = 0; w < out.size() / 16; w++) {
        std::uint32_t word = 0;
        for (unsigned i = 0; i < 16; i++)
            word |= std::uint32_t{out[16 * w + i]} << i;
        const std::uint32_t back = panel.exchange(word);
        for (unsigned i = 0; i < 16; i++)
            in.push_back(back >> i & 1);
    }
    panel.end();
    std::vector<std::uint8_t> bytes;
    for (std::size_t u = 0; u < units.size(); u++) {
        unsigned v = 0;
        for (unsigned i = 1; i < 9; i++)
            v = v << 1 | in[9 * u + i];
        bytes.push_back(static_cast<std::uint8_t>(v));
    }
    return bytes;
}

TEST(oled_panel_commands) {
    Diagnostics diag;
    OledPanel panel(diag);
    say(panel, {0x011});
    CHECK(!panel.awake());  // without power it hears nothing
    panel.power(true);
    say(panel, {0x011});
    say(panel, {0x029});
    CHECK(panel.awake() && panel.shown());
    say(panel, {0x0B1, 0x101, 0x129});  // parameters are not commands
    say(panel, {0x028});
    CHECK(panel.awake() && !panel.shown());
    say(panel, {0x029});
    panel.power(false);
    CHECK(!panel.awake() && !panel.shown() && !diag.stopped());
    panel.power(true);
    say(panel, {0x099});
    CHECK(diag.stopped());
}

struct Finger {
    Diagnostics diag;
    TouchPanel panel{0, diag};
    Bytes read(std::uint32_t at, std::size_t count) {
        panel.select(true);
        panel.exchange(static_cast<std::uint8_t>(at << 1 | 1));
        panel.exchange(static_cast<std::uint8_t>(at >> 7));
        Bytes out;
        for (std::size_t n = 0; n < count; n++)
            out.push_back(panel.exchange(0));
        panel.select(false);
        return out;
    }
    void write(std::uint32_t at, std::uint8_t value) {
        panel.select(true);
        panel.exchange(static_cast<std::uint8_t>(at << 1));
        panel.exchange(static_cast<std::uint8_t>(at >> 7));
        panel.exchange(value);
        panel.select(false);
    }
    std::uint32_t object(std::uint8_t type) {
        const std::size_t count = read(6, 1)[0];
        const Bytes table = read(7, 6 * count);
        for (std::size_t n = 0; n < count; n++) {
            if (table[6 * n] == type)
                return table[6 * n + 1] | table[6 * n + 2] << 8;
        }
        throw TestFailure("no such object");
    }
};

TEST(touch_panel_registers) {
    Finger f;
    CHECK(f.panel.exchange(1) == 0xFF);  // not selected
    CHECK(f.read(0, 1)[0] == 0x80);
    const std::uint32_t report = f.object(34) + 0x0E;
    CHECK(f.read(report, 1)[0] == 0x80 && f.read(report + 6, 1)[0] == 0x80);
    f.panel.down(1, {1919, 5, 77});
    CHECK((f.read(report + 6, 6) == Bytes{1, 0x7F, 7, 5, 0, 77}));
    f.panel.up(1);
    CHECK(f.read(report + 6, 1)[0] == 0x80);
    // Settings stay until it is told to start again.
    const std::uint32_t power = f.object(7);
    f.write(power, 0x32);
    CHECK(f.read(power, 1)[0] == 0x32);
    f.write(f.object(6), 1);
    CHECK(f.read(power, 1)[0] == 0 && f.read(f.object(6), 1)[0] == 0 && !f.diag.stopped());
    f.write(0, 1);
    CHECK(f.diag.stopped());
    Finger beyond;
    beyond.read(0x3000, 1);
    CHECK(beyond.diag.stopped());
}

TEST(audio_codec_registers) {
    AudioCodec codec;
    codec.start(false);
    for (const int b : {0x01, 0x02, 0xAB, 0xCD, 0x12, 0x34})  // two registers in a row
        codec.write(static_cast<std::uint8_t>(b));
    codec.start(false);
    codec.write(0x01);
    codec.write(0x02);
    codec.start(true);
    CHECK(codec.read() == 0xAB && codec.read() == 0xCD && codec.read() == 0x12 && codec.read() == 0x34);
}

// A WAV file: its format from the kind to the bits, and its samples.
Bytes wav(unsigned kind, unsigned channels, std::uint32_t rate, unsigned bits, const std::vector<std::int16_t>& samples,
          std::uint32_t says = 0) {
    Bytes b =
        hex("524946460000000057415645"
            "4c49535403000000414243ff"
            "666d742010000000");  // with a list of 3 bytes in front
    const auto put = [&b](std::uint32_t v, int bytes) {
        for (int n = 0; n < bytes; n++)
            b.push_back(static_cast<std::uint8_t>(v >> 8 * n));
    };
    put(kind, 2);
    put(channels, 2);
    put(rate, 4);
    put(rate * channels * bits / 8, 4);
    put(channels * bits / 8, 2);
    put(bits, 2);
    put(0x61746164, 4);
    put(says ? says : static_cast<std::uint32_t>(2 * samples.size()), 4);
    for (const std::int16_t s : samples)
        put(static_cast<std::uint16_t>(s), 2);
    return b;
}

TEST(microphone_plays_file) {
    constexpr Picoseconds kSecond = 1'000'000'000'000;
    const Microphone one(wav(1, 1, 8000, 16, {1000, -1000, 3000}));
    CHECK(one.at(0) == 1000 && one.at(kSecond / 16000) == 0 && one.at(kSecond / 8000) == -1000 &&
          one.at(kSecond / 32000) == 500);
    CHECK(one.at(2 * kSecond / 8000) == 3000 && one.at(5 * kSecond / 16000) == 1500 && one.at(3 * kSecond / 8000) == 0);
    CHECK(one.at(1000 * kSecond) == 0 && one.at(1'000'000 * kSecond) == 0);
    // Two channels are heard as one; a file that says it is longer than it is
    const Microphone two(wav(1, 2, 48000, 16, {100, 300, -32768, -32768, 7}, 0xFFFF'FFFF));
    CHECK(two.at(0) == 200 && two.at(kSecond / 48000 + 1) == -32768 && two.at(2 * kSecond / 48000 + 1) == 0);
    // What comes behind the sound is not heard.
    Bytes behind = wav(1, 1, 8000, 16, {9});
    behind.insert(behind.end(), 12, 0x40);
    CHECK(Microphone(behind).at(0) == 9 && Microphone(behind).at(kSecond / 8000) == 0);
    const std::vector<std::int16_t> late(8001, 5);
    CHECK(Microphone(wav(1, 1, 8000, 16, late)).at(kSecond) == 5);
    const Bytes good = wav(1, 1, 8000, 16, {1});
    for (const Bytes& bad :
         {wav(1, 1, 8000, 8, {1}), wav(3, 1, 8000, 16, {1}), wav(1, 0, 8000, 16, {1}), wav(1, 1, 7999, 16, {1}),
          wav(1, 1, 192001, 16, {1}), wav(1, 9, 8000, 16, {1}), Bytes(good.begin(), good.end() - 10),
          Bytes(good.begin(), good.begin() + 40), Bytes(), Bytes(64)})
        CHECK(throws<std::runtime_error>([&] { Microphone{bad}; }));
}

TEST(audio_codec_records) {
    AudioCodec codec;
    const auto set = [&](unsigned at, unsigned value) {
        codec.start(false);
        for (const unsigned b : {at >> 8, at, value >> 8, value})
            codec.write(static_cast<std::uint8_t>(b));
    };
    const std::vector<std::int16_t> heard{1000, -1000, 32767};
    using Pair = std::pair<int, int>;
    const auto get = [&](std::size_t frame = 0) {
        const std::vector<SoundFrame> sent = codec.record(heard);
        CHECK(sent.size() == 3);
        return Pair(sent[frame][0], sent[frame][1]);
    };
    // As the driver sets it up for the console's own microphone: as loud as it was.
    const auto own = [&] {
        for (const auto& [at, value] : {std::pair{0x5Au, 0x92u},
                                        {0x19u, 0xE8u},
                                        {0x00u, 0x127u},
                                        {0x20u, 0x20u},
                                        {0x25u, 0x18u},
                                        {0x26u, 0u},
                                        {0x22u, 8u}})
            set(at, value);
    };
    CHECK(get() == Pair(0, 0));
    own();
    CHECK(get() == Pair(1000, 0) && get(1) == Pair(-1000, 0) && get(2) == Pair(32767, 0));
    // Each switch on the way, open and closed again
    for (const auto& [at, value] : {std::pair{0x19u, 0xC8u},
                                    {0x19u, 0xE0u},
                                    {0x25u, 0x08u},
                                    {0x25u, 0x11u},
                                    {0x22u, 0x01u},
                                    {0x1Fu, 0x01u},
                                    {0x1Fu, 0x0Au},
                                    {0x00u, 0x1A7u},
                                    {0x15u, 0x100u}}) {
        set(at, value);
        CHECK(get() == Pair(0, 0) && get(2) == Pair(0, 0));
        set(0x15, 0x1C0);
        own();
        CHECK(get() == Pair(1000, 0));
    }
    // Volumes: 6 dB less, first of the amplifier, then of the mixer; then 6 more in the converter.
    set(0x00, 0x11F);
    CHECK(get() == Pair(501, 0));
    set(0x20, 0x10);
    CHECK(get() == Pair(224, 0));
    set(0x15, 0x1D0);
    CHECK(get() == Pair(447, 0));
    // One without bit 8 waits for the next with it, of either side.
    set(0x00, 0x027);
    CHECK(get() == Pair(447, 0));
    set(0x01, 0x100);
    CHECK(get() == Pair(891, 0));
    set(0x15, 0x0C0);
    CHECK(get() == Pair(891, 0));
    set(0x16, 0x1C0);
    CHECK(get() == Pair(447, 0));
    // No louder than can be; turned over; on the other side
    set(0x00, 0x13F);
    set(0x20, 0x38);
    CHECK(get(1) == Pair(-25119, 0) && get(2) == Pair(32767, 0));
    own();
    set(0x05, 0x20);
    CHECK(get() == Pair(-1000, 0));
    set(0x07, 0x100);
    CHECK(get() == Pair(0, -1000));
    // Down with the whole chip, and back to its beginnings
    set(0x5A, 0x9B);
    CHECK(get() == Pair(0, 0));
    own();
    CHECK(get() == Pair(0, -1000));
    set(0x0F, 0);
    CHECK(get() == Pair(0, 0));
    own();
    CHECK(get() == Pair(1000, 0));
    set(0x01, 0x127);  // a volume when written, the revision when read
    codec.start(false);
    codec.write(0);
    codec.write(1);
    codec.start(true);
    CHECK(codec.read() == 0x10 && codec.read() == 0x00);
}

// What the driver asks of the socket: does a microphone take its supply, or is its contact tied to ground, as a
// plug with three contacts ties it? And the headset's microphone, which has the right half.
TEST(audio_codec_hears_headset) {
    AudioCodec codec;
    const auto set = [&](unsigned at, unsigned value) {
        codec.start(false);
        for (const unsigned b : {at >> 8, at, value >> 8, value})
            codec.write(static_cast<std::uint8_t>(b));
    };
    const auto get = [&](unsigned at) {
        codec.start(false);
        codec.write(static_cast<std::uint8_t>(at >> 8));
        codec.write(static_cast<std::uint8_t>(at));
        codec.start(true);
        const unsigned high = codec.read();
        return high << 8 | codec.read();
    };
    const unsigned watch = 0xD227;  // as the driver leaves it
    set(0x30, watch);
    const auto grounded = [&](Jack jack) {
        codec.plug(jack);
        CHECK((get(0x30) & ~0x80u) == watch);
        return (get(0x30) & 0x80) != 0;
    };
    CHECK(!grounded(Jack::headphones));  // no supply, no current
    set(0x19, 0xC2);
    CHECK(grounded(Jack::headphones) && !grounded(Jack::headset) && !grounded(Jack::empty) &&
          grounded(Jack::headphones));
    set(0x30, watch & ~0x200u);  // it does not look
    CHECK((get(0x30) & 0x80) == 0);
    set(0x30, watch | 0x80);  // and that bit is not for writing
    codec.plug(Jack::headset);
    CHECK(get(0x30) == watch);

    const std::vector<std::int16_t> heard{1000, -1000, 32767};
    using Pair = std::pair<int, int>;
    const auto sent = [&](std::size_t frame = 0) {
        const std::vector<SoundFrame> out = codec.record(heard);
        return Pair(out.at(frame)[0], out.at(frame)[1]);
    };
    const auto headset = [&] {
        for (const auto& [at, value] : {std::pair{0x5Au, 0x92u},
                                        {0x19u, 0xD6u},
                                        {0x01u, 0x127u},
                                        {0x21u, 0x20u},
                                        {0x26u, 0x18u},
                                        {0x25u, 0u},
                                        {0x22u, 1u}})
            set(at, value);
    };
    headset();
    CHECK(sent() == Pair(0, 1000) && sent(1) == Pair(0, -1000) && sent(2) == Pair(0, 32767));
    for (const Jack jack : {Jack::empty, Jack::headphones}) {
        codec.plug(jack);
        CHECK(sent() == Pair(0, 0));
    }
    codec.plug(Jack::headset);
    CHECK(sent() == Pair(0, 1000));
    // Each switch on the way, open and closed again; the first is the microphone's supply
    for (const auto& [at, value] : {std::pair{0x19u, 0xD4u},
                                    {0x19u, 0xC6u},
                                    {0x19u, 0xD2u},
                                    {0x26u, 0x08u},
                                    {0x26u, 0x11u},
                                    {0x22u, 0x08u},
                                    {0x1Fu, 0x02u},
                                    {0x1Fu, 0x05u},
                                    {0x01u, 0x1A7u},
                                    {0x16u, 0x100u}}) {
        set(at, value);
        CHECK(sent() == Pair(0, 0));
        set(0x16, 0x1C0);
        headset();
        CHECK(sent() == Pair(0, 1000));
    }
    set(0x01, 0x11F);
    CHECK(sent() == Pair(0, 501));
    set(0x21, 0x10);
    CHECK(sent() == Pair(0, 224));
    set(0x16, 0x1D0);
    CHECK(sent() == Pair(0, 447));
    headset();
    set(0x16, 0x1C0);
    set(0x05, 0x40);
    CHECK(sent() == Pair(0, -1000));
    set(0x07, 0x100);
    CHECK(sent() == Pair(-1000, 0));
    CHECK(get(0x01) == 0x1000);  // still the revision
    // The console's own beside it, if it is let in too
    set(0x07, 0);
    set(0x05, 0);
    for (const auto& [at, value] :
         {std::pair{0x19u, 0xFEu}, {0x00u, 0x127u}, {0x20u, 0x20u}, {0x25u, 0x18u}, {0x22u, 9u}})
        set(at, value);
    CHECK(sent() == Pair(1000, 1000));
}

struct Dma {
    Diagnostics diag;
    Bus bus;
    Scheduler scheduler;
    std::shared_ptr<Ram> ram = std::make_shared<Ram>(0x10000);
    std::vector<std::pair<unsigned, bool>> line;
    Random random = Random::from_seed(hex("01"));
    Dmac dmac;
    explicit Dma(unsigned number)
        : dmac(number, bus, diag, scheduler, [this] { return scheduler.now(); }, number == 5 ? &random : nullptr) {
        bus.map_ram(0x1000'0000, ram, 0, 0x10000, "ram");
        dmac.on_interrupt = [this](unsigned l, bool level) { line.emplace_back(l, level); };
    }
    void tag(Addr at, std::uint32_t src, std::uint32_t dst, std::uint32_t length, std::uint32_t command,
             std::uint32_t next) {
        const std::uint32_t words[8] = {src, dst, length, command, 0, 0, 0, next};
        for (unsigned n = 0; n < 8; n++)
            CHECK(bus.write(at + 4 * n, 4, words[n]));
    }
    std::uint32_t word(Addr at) {
        std::uint32_t v = 0;
        CHECK(bus.read(at, 4, v));
        return v;
    }
};

TEST(dmac_copies_and_fills) {
    Dma d(2);
    d.bus.write(0x1000'0100, 4, 0x1234'5678);
    d.dmac.write(0x00, 4, 0x1000'0100);
    d.dmac.write(0x04, 4, 0x1000'0201);
    d.dmac.write(0x08, 4, 4);
    d.dmac.write(0x0C, 4, 0x1000);
    d.dmac.write(0x1C, 4, 1);
    CHECK(d.word(0x1000'0200) == 0x3456'7800 && d.dmac.read(0x24, 4) == 0 &&
          d.line == (std::vector<std::pair<unsigned, bool>>{{0, true}}));
    d.dmac.write(0x28, 4, 1);
    CHECK(d.line.size() == 2 && !d.line[1].second);
    // No chain: the crash dump writes 0 there before it starts the channel by itself.
    d.dmac.write(0x20, 4, 0);
    CHECK(!d.diag.stopped() && d.dmac.read(0x24, 4) == 0 && d.line.size() == 2 && d.dmac.read(0x0C, 4) == 0x1000);
    // The second channel: a chain of a fill and a copy of it
    d.dmac.write(0x80 + 0x34, 4, 0xAABB'CCDD);
    d.tag(0x1000'1000, 0, 0x1000'0300, 8, 0x0C, 0x1000'1021);
    d.tag(0x1000'1020, 0x1000'0304, 0x1000'0400, 4, 0x1000, 0xFFFF'FFFF);
    d.dmac.write(0x80 + 0x20, 4, 0x1000'1001);
    CHECK(d.word(0x1000'0400) == 0xAABB'CCDD && d.dmac.read(0x80 + 0x4C, 4) == 0x1000'1021 &&
          d.line.back() == std::make_pair(1u, true));
    CHECK(!d.diag.stopped());
    // What is not modelled, or not memory
    d.dmac.write(0x0C, 4, 0x04);  // random numbers, which only controller 5 has
    d.dmac.write(0x1C, 4, 1);
    CHECK(d.diag.stopped());
    Dma lost(2);
    lost.dmac.write(0x08, 4, 4);
    lost.dmac.write(0x1C, 4, 1);
    CHECK(lost.diag.stopped());
    Dma circle(2);
    circle.tag(0x1000'1000, 0x1000'0000, 0x1000'0000, 0, 0, 0x1000'1000);
    circle.dmac.write(0x20, 4, 0x1000'1000);
    CHECK(circle.diag.stopped());
    Dma other(5);
    other.dmac.write(0x04, 4, 0x1000'0000);
    other.dmac.write(0x08, 4, 16);
    other.dmac.write(0x0C, 4, 0x04);
    other.dmac.write(0x1C, 4, 1);
    CHECK((other.word(0x1000'0000) | other.word(0x1000'0004)) != 0 && !other.diag.stopped());
}

// A command says for each of its four places whether it goes through the caches, and the channel for its tags.
TEST(dmac_through_the_caches) {
    struct Seen final : BlockObserver {
        std::string told;
        void on_block(Addr addr, std::size_t size, bool write, Via via, const std::source_location& /*who*/) override {
            told +=
                std::format("{}{:x}+{:x}{} ", write ? "w" : "r", addr & 0xFFFF, size, via == Via::Caches ? "c" : "");
        }
    };
    const auto told = [](std::uint32_t command, std::uint32_t mask) {
        Dma d(5);
        d.dmac.keys = std::make_shared<DmaKeyring>();
        d.tag(0x1000'1000, 0x1000'0100, 0x1000'0200, 16, command, 0xFFFF'FFFF);
        CHECK(d.bus.write(0x1000'1014, 4, 0x1000'0300));
        d.dmac.write(0x2C, 4, mask);
        Seen seen;
        d.bus.set_block_observer(&seen);
        d.dmac.takes_time = true;  // it looks for what comes behind the tag when it is done with it
        d.dmac.write(0x20, 4, 0x1000'1001);
        while (d.scheduler.events())
            d.scheduler.advance(d.scheduler.until_next_event());
        CHECK(!d.diag.stopped());
        return seen.told;
    };
    constexpr std::uint32_t kChainedAes = 0x1089 | 0x100;  // with the key from outside
    CHECK(told(0, 0) == "r1000+20 r100+10 w200+10 r101c+4 ");
    CHECK(told(0x0100'0000, 0x07FC'0000) == "r1000+20c r100+10c w200+10 r101c+4c ");
    CHECK(told(0x0200'0000, 0x0003'FFFF) == "r1000+20 r100+10 w200+10c r101c+4 ");
    CHECK(told(kChainedAes, 0) == "r1000+20 r100+10 r300+10 w200+10 w300+10 r101c+4 ");
    CHECK(told(kChainedAes | 0x0400'0000, 0) == "r1000+20 r100+10 r300+10c w200+10 w300+10 r101c+4 ");
    CHECK(told(kChainedAes | 0x0800'0000, 0) == "r1000+20 r100+10 r300+10 w200+10 w300+10c r101c+4 ");
}

// With somebody to tell, a transfer from or to where there is no memory ends with an error, and the chain with it.
TEST(dmac_unanswered) {
    Dma d(2);
    std::vector<std::pair<Addr, bool>> asked;
    d.dmac.on_unanswered = [&](Addr at, bool write) { asked.emplace_back(at, write); };
    Addr end = 0x1000'0000;  // of the memory
    while (d.bus.maps(end, 0x1000))
        end += 0x1000;
    d.tag(0x1000'1000, end - 8, 0x1000'0300, 16, 0x1000, 0x1000'1020);
    d.tag(0x1000'1020, 0, 0x1000'0400, 4, 0x100C, 0xFFFF'FFFF);
    d.dmac.write(0x34, 4, 0xAABB'CCDD);
    d.dmac.write(0x20, 4, 0x1000'1000);
    CHECK(!d.diag.stopped() && asked == (std::vector<std::pair<Addr, bool>>{{end, false}}));
    CHECK(d.dmac.read(0x24, 4) == 0x0001'0002 && d.dmac.read(0x28, 4) == 2 &&
          d.line == (std::vector<std::pair<unsigned, bool>>{{0, true}}));
    CHECK(d.dmac.read(0x40, 4) == end - 8 && d.dmac.read(0x44, 4) == 0x1000'0300 && d.dmac.read(0x48, 4) == 16);
    CHECK(d.dmac.read(0x4C, 4) == 0x1000'1000 && d.word(0x1000'0400) == 0);
    d.dmac.write(0x28, 4, 2);
    CHECK(d.line.size() == 2 && !d.line.back().second);
    // A target, by itself and after its time
    d.dmac.takes_time = true;
    d.dmac.write(0x04, 4, end);
    d.dmac.write(0x08, 4, 4);
    d.dmac.write(0x0C, 4, 0x0C);
    d.dmac.write(0x1C, 4, 1);
    CHECK(d.dmac.read(0x24, 4) == 1 && asked.size() == 1);
    d.scheduler.advance(Dmac::time_of(0x0C, 0, end, 4));
    CHECK(d.dmac.read(0x24, 4) == 0x0002'0002 && asked.back() == std::make_pair(end, true) &&
          d.dmac.read(0x28, 4) == 2 && d.line.back() == std::make_pair(0u, true));
    // A tag that is not there; and a start clears what was
    d.dmac.takes_time = false;
    d.dmac.write(0x20, 4, end + 0x20);
    CHECK(d.dmac.read(0x24, 4) == 0x0008'0002 && asked.back() == std::make_pair(end + 0x20, false) &&
          d.dmac.read(0x4C, 4) == end + 0x20);
    d.dmac.write(0x04, 4, 0x1000'0500);
    d.dmac.write(0x1C, 4, 1);
    CHECK(d.dmac.read(0x24, 4) == 0 && d.word(0x1000'0500) == 0xAABB'CCDD && asked.size() == 3 && !d.diag.stopped());
    // A device's registers do answer: what is missing is in this controller.
    d.bus.map_device(0x3000'0000, 0x1000,
                     std::make_shared<RegisterList>(
                         "registers", std::map<Addr, RegisterList::Kind>{{0, RegisterList::Kind::ReadWrite}}));
    d.dmac.write(0x04, 4, 0x3000'0000);
    d.dmac.write(0x1C, 4, 1);
    CHECK(d.diag.stopped() && asked.size() == 3);
}

// Who asked, for what, and on which bus it was lost: where the firmware looks for it.
TEST(bus_error_registers) {
    BusErrors errors;
    std::vector<std::pair<bool, bool>> lines;
    errors.on_interrupt = [&](bool secure, bool level) { lines.emplace_back(secure, level); };
    const auto word = [&](Addr at) {
        std::uint32_t value = 0xEEEE'EEEE;
        CHECK((errors.read(at, 4, value)));
        return value;
    };
    std::uint32_t value = 0;
    // All that the firmware reads is there, and says nothing yet. What lies beside it is not here.
    for (const Addr at :
         {0xE311'0D80u, 0xE311'0D90u, 0xE311'0D94u, 0xE311'0DC0u, 0xE311'0DD0u, 0xE311'0DD4u, 0xE311'0348u,
          0xE311'0350u, 0xE311'0D04u, 0xE311'0D78u, 0xE310'0130u, 0xE310'013Cu, 0xE300'0110u, 0xE040'081Cu,
          0xE50C'0118u, 0xE600'C000u, 0xE588'83A8u, 0xE50D'10FCu, 0xE580'FFE8u, 0xE581'FFF4u, 0xE20B'F00Cu,
          0xE800'1108u, 0xE800'111Cu, 0xEC00'0110u, 0xEE60'0194u, 0xED55'1C28u, 0xEE34'3C64u, 0xED84'8058u})
        CHECK(word(at) == 0);
    for (const Addr at :
         {0xE311'0D84u, 0xE310'0140u, 0xE300'010Cu, 0xEC00'0118u, 0xEC04'0030u, 0xEC70'0110u, 0xE900'0000u})
        CHECK((!errors.read(at, 4, value) && !errors.write(at, 4, 1)));
    CHECK((!errors.read(0xE311'0D80, 1, value) && !errors.write(0xE311'0D80, 4, 1) && lines.empty() &&
           errors.noted() == 0));

    // An address nobody has: at the core's agent on the main crossbar
    errors.note(BusErrors::arm(0), 0xE900'0004, false, false);
    CHECK(word(0xE311'0D94) == 1 && word(0xE311'0D80) == 0 && word(0xE311'0DD4) == 0 && word(0xEC00'0110) == 4);
    CHECK(word(0xEC04'0028) == 0x1000'0000 && word(0xEC04'0058) == 0x0200'0002 && word(0xEC04'005C) == 1 &&
          word(0xEC04'0060) == 0xE900'0004 && word(0xEC04'0064) == 0);
    CHECK(lines == (std::vector<std::pair<bool, bool>>{{false, true}}));
    errors.note(BusErrors::arm(3), 0xE900'0008, true, false);  // one more: the first stays
    CHECK(word(0xEC04'0058) == 0x8200'0002 && word(0xEC04'0060) == 0xE900'0004 && lines.size() == 1 &&
          errors.noted() == 2);
    CHECK((errors.write(0xEC04'0028, 4, 0x1000'0000)));
    CHECK(word(0xEC04'0028) == 0 && word(0xEC04'0058) == 0x8200'0002 && word(0xEC00'0110) == 0 &&
          word(0xE311'0D94) == 0);
    CHECK((errors.write(0xEC04'0058, 4, 0x8200'0002) && word(0xEC04'0058) == 0));
    CHECK((lines.size() == 2 && lines.back() == std::make_pair(false, false)));

    // A device that keeps such errors itself, from each side
    errors.note(BusErrors::arm(2), 0xE310'0FF0, true, false);
    CHECK(word(0xE311'0D80) == 0x0010'0000 && word(0xE310'013C) == 0xE310'0FF0 && word(0xE310'0138) == 0x0003'0101 &&
          word(0xE311'0D94) == 0);
    errors.note(BusErrors::arm(1), 0xE580'0F00, false, true);
    CHECK(word(0xE311'0DD0) == 0x8000 && word(0xE580'FFE8) == 0xE580'0F00 && word(0xE580'FFEC) == 0x0002'0201 &&
          word(0xE311'0D90) == 0);
    CHECK((lines.size() == 4 && lines[2] == std::make_pair(false, true) && lines[3] == std::make_pair(true, true)));

    // The DMA controllers are on other buses.
    static constexpr struct {
        unsigned bus;
        Addr agent;
        std::uint8_t id;
    } kDma[] = {{6, 0xEC64'0000, 16},  {6, 0xEC64'0400, 17},  {2, 0xEC24'0000, 18}, {2, 0xEC24'0400, 19},
                {12, 0xED44'0000, 20}, {12, 0xED44'0400, 21}, {5, 0xEC54'0000, 46}};
    for (unsigned n = 0; n < 7; n++) {
        errors = BusErrors();
        errors.note(BusErrors::dmac(n), 0x10, true, false);
        CHECK(word(0xE311'0D94) == 1u << kDma[n].bus && word(kDma[n].agent + 0x58) == 0x0200'0001 &&
              word(kDma[n].agent + 0x5C) == kDma[n].id && word(kDma[n].agent + 0x60) == 0x10);
        CHECK(word((kDma[n].agent & 0xFFF0'0000) + 0x110) == (kDma[n].agent & 0x400 ? 0x20u : 4u));
    }
}

// Controller 4 has four gates, one to an interrupt, and each lets through whichever of the sixteen channels its mask
// names. The kernel opens the first for all of them and none of the others.
TEST(dmac_interrupt_gates) {
    Dma d(4);
    using Lines = std::vector<std::pair<unsigned, bool>>;
    const auto copy = [&](unsigned channel) {
        const Addr at = 0x80 * channel;
        d.dmac.write(at, 4, 0x1000'0100);
        d.dmac.write(at + 0x04, 4, 0x1000'0200);
        d.dmac.write(at + 0x08, 4, 4);
        d.dmac.write(at + 0x0C, 4, 0x1000);
        d.dmac.write(at + 0x1C, 4, 1);
    };
    copy(8);
    CHECK(d.line.empty() && d.dmac.read(0x428, 4) == 1 && d.dmac.read(0x900, 4) == 0);  // shut
    d.dmac.write(0x904, 4, 0xFFFF);
    CHECK((d.line == Lines{{0, true}} && d.dmac.read(0x900, 4) == 0x100 && d.dmac.read(0x910, 4) == 0));
    copy(1);
    CHECK(d.line.size() == 1 && d.dmac.read(0x900, 4) == 0x102);
    d.dmac.write(0x914, 4, 0x100);
    CHECK((d.line == Lines{{0, true}, {2, true}} && d.dmac.read(0x910, 4) == 0x100));
    d.dmac.write(0x904, 4, 0xFEFD);
    CHECK((d.line == Lines{{0, true}, {2, true}, {0, false}}));
    d.dmac.write(0x428, 4, 1);
    CHECK((d.line == Lines{{0, true}, {2, true}, {0, false}, {2, false}} && d.dmac.read(0x910, 4) == 0));
    d.dmac.write(0x924, 4, 0xFFFF);  // TrustZone's: kept, and nothing comes of them
    CHECK(d.line.size() == 4 && d.dmac.read(0x924, 4) == 0xFFFF && d.dmac.read(0x920, 4) == 0);
    d.dmac.reset();
    CHECK(d.dmac.read(0x904, 4) == 0 && !d.diag.stopped());
}

// Where it takes its time, a piece of a chain is there and told of as its time is over, and the next one begins.
TEST(dmac_takes_time) {
    Dma d(2);
    unsigned alarms = 0;
    d.dmac.on_alarm_set = [&] { alarms++; };
    d.dmac.takes_time = true;
    const auto passes = [&](Picoseconds time) { d.scheduler.advance(time); };
    for (Addr n = 0; n < 0x400; n += 4)
        d.bus.write(0x1000'0000 + n, 4, 0x0101'0101 * (n / 4 % 251));
    const auto time = [&](std::uint32_t command, std::uint32_t length) {
        return Dmac::time_of(command, 0x1000'0000, 0x1000'4000, length);
    };
    CHECK(time(0x1000, 0x400) > time(0x1000, 0x200) && time(0x1000, 0x200) > 0 && time(0x0C, 0x400) > 0);
    // 4 MiB as a dev kit had them, in microseconds with the driver's own 57 (52 for a fill): main memory through the
    // caches, main memory, video memory
    static constexpr struct {
        std::uint32_t command;
        Addr from, to;
        unsigned kit;
    } kKit[] = {{0x0200'100C, 0, 0x4000'0000, 4350},
                {0x100C, 0, 0x4000'0000, 1724},
                {0x100C, 0, 0x2000'0000, 1748},
                {0x0300'1000, 0x4000'0000, 0x5000'0000, 23843},
                {0x0100'1000, 0x4000'0000, 0x5000'0000, 22294},
                {0x0100'1000, 0x4000'0000, 0x2000'0000, 16097},
                {0x0200'1000, 0x4000'0000, 0x5000'0000, 10927},
                {0x1000, 0x4000'0000, 0x5000'0000, 4242},
                {0x1000, 0x4000'0000, 0x2000'0000, 5978},
                {0x0200'1000, 0x2000'0000, 0x5000'0000, 4372},
                {0x1000, 0x2000'0000, 0x5000'0000, 6936},
                {0x1000, 0x2000'0000, 0x2400'0000, 3929}};
    for (const auto& k : kKit) {
        const double here =
            static_cast<double>(Dmac::time_of(k.command, k.from, k.to, 4 << 20)) / 1e6 + (k.command & 0x0C ? 52 : 57);
        CHECK((here > k.kit * 0.98 && here < k.kit * 1.02));
    }
    // By itself
    d.dmac.write(0x00, 4, 0x1000'0000);
    d.dmac.write(0x04, 4, 0x1000'4000);
    d.dmac.write(0x08, 4, 0x400);
    d.dmac.write(0x0C, 4, 0x1000);
    d.dmac.write(0x1C, 4, 1);
    passes(time(0x1000, 0x400) - 1);
    CHECK(d.dmac.read(0x24, 4) == 1 && d.line.empty() && d.word(0x1000'43FC) == 0 && alarms == 1);
    passes(1);
    CHECK(d.dmac.read(0x24, 4) == 0 && d.line.size() == 1 && d.word(0x1000'43FC) == d.word(0x1000'03FC) &&
          d.word(0x1000'43FC) != 0);
    d.dmac.write(0x28, 4, 1);
    // A chain, with a piece put behind it while it runs
    d.dmac.write(0x34, 4, 0xAABB'CCDD);
    d.tag(0x1000'1000, 0, 0x1000'5000, 0x100, 0x0C, 0x1000'1020);
    d.tag(0x1000'1020, 0x1000'5000, 0x1000'6000, 0x100, 0x1000, 0xFFFF'FFFF);
    d.dmac.write(0x20, 4, 0x1000'1000);
    passes(time(0x0C, 0x100));
    CHECK(d.word(0x1000'50FC) == 0xAABB'CCDD && d.word(0x1000'6000) == 0 && d.dmac.read(0x24, 4) == 1 &&
          d.dmac.read(0x4C, 4) == 0x1000'1020 && d.line.size() == 2);
    d.tag(0x1000'1040, 0x1000'0004, 0x1000'7000, 4, 0x1000, 0xFFFF'FFFF);
    d.bus.write(0x1000'103C, 4, 0x1000'1040);
    passes(time(0x1000, 0x100));
    CHECK(d.word(0x1000'60FC) == 0xAABB'CCDD && d.line.size() == 3 && d.dmac.read(0x24, 4) == 1);
    passes(time(0x1000, 4));
    CHECK(d.word(0x1000'7000) == 0x0101'0101 && d.dmac.read(0x24, 4) == 0 && !d.scheduler.events());
    // Given up on the way
    d.dmac.write(0x04, 4, 0x1000'8000);
    d.dmac.write(0x1C, 4, 1);
    d.dmac.write(0x1C, 4, 0);
    passes(time(0x1000, 0x400));
    CHECK(d.word(0x1000'8000) == 0 && d.dmac.read(0x24, 4) == 0 && !d.scheduler.events() && !d.diag.stopped());
    // The other channel does not wait for it
    d.dmac.write(0x1C, 4, 1);
    d.tag(0x1000'1000, 0, 0x1000'9000, 4, 0x0C, 0xFFFF'FFFF);
    d.dmac.write(0x80 + 0x20, 4, 0x1000'1000);
    passes(time(0x0C, 4));
    CHECK(d.dmac.read(0x80 + 0x24, 4) == 0 && d.dmac.read(0x24, 4) == 1 && d.dmac.read(0x80 + 0x4C, 4) == 0x1000'1000);
}

// Published examples: FIPS 197, SP 800-38A's counter form of it, FIPS 180, RFC 2202 and RFC 4231.
TEST(dmac_ciphers_and_hashes) {
    constexpr Addr kIn = 0x1000'0000;
    constexpr Addr kOut = 0x1000'0400;
    constexpr Addr kState = 0x1000'0800;
    const auto put = [](Dma& d, Addr at, const Bytes& bytes) { CHECK(d.bus.write_block(at, bytes)); };
    const auto get = [](Dma& d, Addr at, std::size_t size) {
        Bytes out(size);
        CHECK(d.bus.read_block(at, out));
        return out;
    };
    const auto text = [](std::string_view t) { return Bytes(t.begin(), t.end()); };
    const auto run = [&](Dma& d, std::uint32_t command, std::uint32_t length, std::uint32_t slot = 0) {
        for (const auto& [at, value] : {std::pair{0x00u, kIn},
                                        {0x04u, kOut},
                                        {0x08u, length},
                                        {0x0Cu, command | 0x0F00'3000},
                                        {0x10u, slot},
                                        {0x14u, kState},
                                        {0x1Cu, 1u}})
            d.dmac.write(at, 4, value);
        const bool said = !d.line.empty() && d.line.back().second;
        d.dmac.write(0x28, 4, 1);
        return said && !d.diag.stopped();
    };
    const auto external = [](Dma& d, const Bytes& key) {
        for (std::uint32_t at = 0; at < 0x40; at += 4)
            d.dmac.write(0x200 + at, 4, at < key.size() ? rd32(key, at) : 0);
    };
    const Bytes key = hex("000102030405060708090a0b0c0d0e0f");
    const Bytes plain = hex("00112233445566778899aabbccddeeff");
    const Bytes cipher = hex("69c4e0d86a7b0430d8cdb78070b4c55a");
    Dma d(5);
    const auto keys = std::make_shared<DmaKeyring>();
    d.dmac.keys = keys;
    external(d, key);
    put(d, kIn, plain);
    CHECK(run(d, 0x181, 16) && get(d, kOut, 16) == cipher);  // the controller's own key
    for (unsigned n = 0; n < 4; n++)
        keys->write(0x1D * 0x20 + 4 * n, 4, rd32(key, 4 * n));
    put(d, kIn, cipher);
    CHECK(run(d, 0x102, 16, 0x1D) && get(d, kOut, 16) == plain);  // a slot's
    // Chained blocks leave the last block of cipher text behind, so that the next piece goes on.
    Bytes two(plain);
    two.insert(two.end(), key.begin(), key.end());
    put(d, kIn, two);
    put(d, kState, Bytes(16, 0));
    CHECK(run(d, 0x189, 32));
    const Bytes both = get(d, kOut, 32);
    CHECK(both == aes_cbc_encrypt(key, Bytes(16, 0), two) &&
          get(d, kState, 16) == Bytes(both.begin() + 16, both.end()));
    put(d, kIn, both);
    put(d, kState, Bytes(16, 0));
    CHECK(run(d, 0x18A, 16) && get(d, kOut, 16) == plain &&
          get(d, kState, 16) == Bytes(both.begin(), both.begin() + 16));
    // Hashes; the length has a bit that says that they all go to one place.
    constexpr std::uint32_t kOnePlace = 0x1000'0000;
    put(d, kIn, text("abc"));
    CHECK(run(d, 0x03, 3 | kOnePlace) && get(d, kOut, 20) == hex("a9993e364706816aba3e25717850c26c9cd0d89d"));
    CHECK(run(d, 0x13, 3 | kOnePlace) &&
          get(d, kOut, 32) == hex("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
    CHECK(run(d, 0x0B, 3 | kOnePlace) &&
          get(d, kOut, 28) == hex("23097d223405d8228642a477bda255b32aadbce4bda0b3f7e36c9da7"));
    external(d, Bytes(20, 0x0B));
    put(d, kIn, text("Hi There"));
    CHECK(run(d, 0x3AB, 8 | kOnePlace) &&
          get(d, kOut, 28) == hex("896fb1128abbdf196832107cd49df33f47b4b1169912ba4f53684b22"));
    CHECK(run(d, 0x3A3, 8 | kOnePlace) && get(d, kOut, 20) == hex("b617318655057264e28bc0b6fb378c8ef146be00"));
    CHECK(run(d, 0x3B3, 8 | kOnePlace) &&
          get(d, kOut, 32) == hex("b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7"));
    // In pieces, with what is between them in memory: the same as in one
    Bytes longer(300);
    for (std::size_t n = 0; n < longer.size(); n++)
        longer[n] = static_cast<std::uint8_t>(n * 7);
    for (const std::uint32_t what : {0x03u, 0x0Bu, 0x13u, 0x3A3u, 0x3ABu, 0x3B3u}) {
        put(d, kIn, longer);
        CHECK(run(d, what, 300 | kOnePlace));
        const Bytes whole = get(d, kOut, 32);
        put(d, kOut, Bytes(32, 0));
        put(d, kState, Bytes(40, 0xEE));
        CHECK(run(d, what | 0x400, 64 | kOnePlace) && get(d, kOut, 32) == Bytes(32, 0));
        put(d, kIn, Bytes(longer.begin() + 64, longer.begin() + 192));
        CHECK(run(d, what | 0xC00, 128 | kOnePlace));
        put(d, kIn, Bytes(longer.begin() + 192, longer.end()));
        CHECK(run(d, what | 0x800, 108 | kOnePlace));
        const std::size_t of_a_short_one = what & 0x08 ? 28 : 20;  // SHA-224 or SHA-1
        const std::size_t size = what & 0x10 ? 32 : of_a_short_one;
        CHECK(get(d, kOut, size) == Bytes(whole.begin(), whole.begin() + size));
    }
    // What is not modelled, or makes no sense: DES with 256 bits, a hash without a name, half a block, part of a block
    // with more to come, a slot with nothing in it, a result that goes into a slot
    for (const auto& [command, length, slot] : {std::tuple{0x3C1u, 16u, 0u},
                                                {0x1Bu, 16u, 0u},
                                                {0x181u, 8u, 0u},
                                                {0x403u, 32u, 0u},
                                                {0x101u, 16u, 3u},
                                                {0x101u, 16u, 40u},
                                                {0x1000'0181u, 16u, 0u},
                                                {0x03u, 0u, 0u}}) {
        Dma bad(5);
        bad.dmac.keys = keys;
        CHECK(!run(bad, command, length, slot) && bad.diag.stopped());
    }
    Dma plain_one(2);
    CHECK(!run(plain_one, 0x181, 16));  // a controller without ciphers
}

// Controller 5 with keys, and memory for one operation after the other.
struct Crypto : Dma {
    static constexpr Addr kIn = 0x1000'0000, kOut = 0x1000'0400, kState = 0x1000'0800, kTags = 0x1000'1000;
    std::shared_ptr<DmaKeyring> keys = std::make_shared<DmaKeyring>();
    Crypto() : Dma(5) { dmac.keys = keys; }
    void put(Addr at, ByteSpan bytes) { CHECK(bus.write_block(at, bytes)); }
    Bytes get(Addr at, std::size_t size) {
        Bytes out(size);
        CHECK(bus.read_block(at, out));
        return out;
    }
    void external(ByteSpan key) {
        for (std::uint32_t at = 0; at < 0x40; at += 4)
            dmac.write(0x200 + at, 4, at < key.size() ? rd32(key, at) : 0);
    }
    void slot(unsigned number, ByteSpan key) const {
        for (std::uint32_t at = 0; at < key.size(); at += 4)
            keys->write(number * 0x20 + at, 4, rd32(key, at));
    }
    bool done() {
        const bool said = !line.empty() && line.back().second;
        dmac.write(0x28, 4, 1);
        return said && !diag.stopped();
    }
    bool run(std::uint32_t command, std::uint32_t length, std::uint32_t slot = 0) {
        for (const auto& [at, value] : {std::pair{0x00u, kIn},
                                        {0x04u, kOut},
                                        {0x08u, length},
                                        {0x0Cu, command | 0x0F00'3000},
                                        {0x10u, slot},
                                        {0x14u, kState},
                                        {0x1Cu, 1u}})
            dmac.write(at, 4, value);
        return done();
    }
    // As the driver does it for a buffer that is not in one piece: one tag for each piece, all
    // with the same IV; only the last says that it is done.
    bool chain(const std::vector<std::pair<std::uint32_t, std::uint32_t>>& pieces, bool one_target) {
        std::uint32_t at = 0;
        for (std::size_t n = 0; n < pieces.size(); n++) {
            const auto [command, length] = pieces[n];
            const bool last = n + 1 == pieces.size();
            const Addr tag = kTags + 0x20 * static_cast<Addr>(n);
            const std::uint32_t words[8] = {kIn + at, one_target ? kOut : kOut + at,
                                            length,   command | 0x0F00'0000 | (last ? 0x3000 : 0),
                                            0,        kState,
                                            0,        last ? 0xFFFF'FFFF : tag + 0x20};
            for (unsigned w = 0; w < 8; w++)
                CHECK(bus.write(tag + 4 * w, 4, words[w]));
            at += length;
        }
        dmac.write(0x20, 4, kTags);
        return done();
    }
};

const Bytes kNistPlain =
    hex("6bc1bee22e409f96e93d7e117393172aae2d8a571e03ac9c9eb76fac45af8e51"
        "30c81c46a35ce411e5fbc1191a0a52eff69f2445df4f9b17ad2b417be66c3710");
const Bytes kNist128 = hex("2b7e151628aed2a6abf7158809cf4f3c"),
            kNist192 = hex("8e73b0f7da0e6452c810f32b809079e562f8ead2522c6b7b");
const Bytes kNist256 = hex("603deb1015ca71be2b73aef0857d77811f352c073b6108d72d9810a30914dff4");

Bytes reversed(Bytes bytes) {
    std::ranges::reverse(bytes);
    return bytes;
}

// NIST SP 800-38A, F.5: the counter is in memory with its lowest byte first, and is left
// where the next piece goes on.
TEST(dmac_counter_mode) {
    const Bytes counter = hex("f0f1f2f3f4f5f6f7f8f9fafbfcfdfeff");
    for (const auto& [size, key, cipher] :
         {std::tuple{0x100u, kNist128,
                     hex("874d6191b620e3261bef6864990db6ce9806f66b7970fdff8617187bb9fffdff5ae4df3edbd5d35e5b4f09020db03"
                         "eab1e031dda2fbe03d1792170a0f3009cee")},
          {0x200u, kNist192,
           hex("1abc932417521ca24f2b0459fe7e6e0b090339ec0aa6faefd5ccc2c6f4ce8e941e36b26bd1ebc670d1bd1d665620abf74f78a7f"
               "6d29809585a97daec58c6b050")},
          {0x300u, kNist256,
           hex("601ec313775789a5b7a7f504bbf3d228f443e3ca4d62b59aca84e990cacaf5c52b0930daa23de94ce87017ba2d84988ddfc9c58"
               "db67aada613c2dd08457941a6")}}) {
        Crypto d;
        d.external(key);
        d.put(Crypto::kIn, kNistPlain);
        d.put(Crypto::kState, reversed(counter));
        CHECK(d.run(0xA1 | size, 64) && d.get(d.kOut, 64) == cipher);
        CHECK(d.get(d.kState, 16) == reversed(hex("f0f1f2f3f4f5f6f7f8f9fafbfcfdff03")));
        // The other way, in two pieces, each its own operation
        for (const auto& [from, length] : {std::pair{0u, 16u}, {16u, 48u}}) {
            if (!from)
                d.put(Crypto::kState, reversed(counter));
            d.put(Crypto::kIn, ByteSpan(cipher).subspan(from, length));
            CHECK(d.run(0xA2 | size, length) &&
                  d.get(d.kOut, length) == Bytes(kNistPlain.begin() + from, kNistPlain.begin() + from + length));
        }
    }
    // From one half of the counter into the other, and round
    for (const auto& [from, to] : {std::pair{"0000000000000001ffffffffffffffff", "00000000000000020000000000000001"},
                                   {"ffffffffffffffffffffffffffffffff", "00000000000000000000000000000001"}}) {
        Crypto d;
        d.external(kNist128);
        d.put(Crypto::kIn, Bytes(32));
        d.put(Crypto::kState, reversed(hex(from)));
        Bytes blocks = hex(from);
        const Bytes next = [&] {
            Bytes b = hex(to);
            b.back() = 0;
            return b;
        }();
        blocks.insert(blocks.end(), next.begin(), next.end());
        CHECK(d.run(0x1A1, 32) && d.get(d.kOut, 32) == aes_ecb_encrypt(kNist128, blocks) &&
              d.get(d.kState, 16) == reversed(hex(to)));
    }
    // The value that is told of outside the firmware, no key size, part of a block
    for (const auto& [command, length] : {std::pair{0x191u, 16u},
                                          {0x192u, 16u},
                                          {0x0A1u, 16u},
                                          {0x1A1u, 20u},
                                          {0x1B1u, 16u},
                                          {0x1A9u, 16u},
                                          {0x5A1u, 16u}}) {
        Crypto bad;
        CHECK(!bad.run(command, length) && bad.diag.stopped());
    }
}

// FIPS 81 for one key; SP 800-67, appendix B, for three; SP 800-38B, D.5, for two.
TEST(dmac_des) {
    const Bytes text = hex("4e6f77206973207468652074696d6520666f7220616c6c20");
    const Bytes iv = hex("1234567890abcdef");
    const Bytes ecb = hex("3fa40e8a984d48156a271787ab8883f9893d51ec4b563b53");
    const Bytes cbc = hex("e5c7cdde872bf27c43e934008c389c0f683788499a7c05f6");
    const Bytes after = hex("aaaaaaaaaaaaaaaa");  // behind the IV, of which only 8 bytes are used
    Crypto d;
    d.external(hex("0123456789abcdef"));
    d.put(Crypto::kIn, text);
    CHECK(d.run(0xC1, 24) && d.get(d.kOut, 24) == ecb);
    d.put(Crypto::kState, iv);
    d.put(Crypto::kState + 8, after);
    CHECK(d.run(0xC9, 24) && d.get(d.kOut, 24) == cbc && d.get(d.kState, 8) == Bytes(cbc.begin() + 16, cbc.end()) &&
          d.get(d.kState + 8, 8) == after);
    d.put(Crypto::kIn, ecb);
    CHECK(d.run(0xC2, 24) && d.get(d.kOut, 24) == text);
    d.put(Crypto::kIn, cbc);
    d.put(Crypto::kState, iv);
    CHECK(d.run(0xCA, 16) && d.get(d.kOut, 16) == Bytes(text.begin(), text.begin() + 16) &&
          d.get(d.kState, 8) == Bytes(cbc.begin() + 8, cbc.begin() + 16));
    d.put(Crypto::kIn, ByteSpan(cbc).subspan(16));
    CHECK(d.run(0xCA, 8) && d.get(d.kOut, 8) == Bytes(text.begin() + 16, text.end()) &&
          d.get(d.kState + 8, 8) == after);

    // Out of a slot, as the kernel's users of it do
    const Bytes three = hex("0123456789abcdef23456789abcdef01456789abcdef0123");
    const Bytes fox = hex("54686520717566636b2062726f776e20666f78206a756d70");
    const Bytes hidden = hex("a826fd8ce53b855fcce21c8112256fe668d5c05dd9b6b900");
    d.slot(0x1D, three);
    d.put(Crypto::kIn, fox);
    CHECK(d.run(0x241, 24, 0x1D) && d.get(d.kOut, 24) == hidden);
    d.put(Crypto::kIn, hidden);
    CHECK(d.run(0x242, 24, 0x1D) && d.get(d.kOut, 24) == fox);
    // Two keys: the first once more as the third. The key manager writes it out like that.
    const Bytes two = hex("4cf15134a2850dd58a3d10ba80570d38");
    d.slot(0x1C, two);
    d.put(Crypto::kIn, Bytes(8));
    CHECK(d.run(0x141, 8, 0x1C) && d.get(d.kOut, 8) == hex("c7679b9f6b8d7d7a"));
    CHECK(d.run(0x142, 8, 0x1C));
    const Bytes back = d.get(Crypto::kOut, 8);
    Bytes both(two);
    both.insert(both.end(), two.begin(), two.end());
    d.slot(0x1C, both);
    CHECK(d.run(0x242, 8, 0x1C) && d.get(d.kOut, 8) == back && back != Bytes(8));
    // A key of 256 bits, a counter, part of a block, a hash
    for (const auto& [command, length] :
         {std::pair{0x3C1u, 8u}, {0xE1u, 8u}, {0xC1u, 12u}, {0xC1u, 0u}, {0x43u, 64u}, {0x4C1u, 8u}, {0xD1u, 8u}}) {
        Crypto bad;
        CHECK(!bad.run(command, length) && bad.diag.stopped());
    }
}

// RFC 4493 and SP 800-38B; 16 bytes come out, whatever the key.
TEST(dmac_cmac) {
    constexpr std::uint32_t kOnePlace = 0x1000'0000;
    const Bytes beyond(16, 0xEE);
    for (const auto& [size, key, one, some, all] :
         {std::tuple{0x100u, kNist128, hex("070a16b46b4d4144f79bdd9dd04a287c"), hex("dfa66747de9ae63030ca32611497c827"),
                     hex("51f0bebf7e3b9d92fc49741779363cfe")},
          {0x200u, kNist192, hex("9e99a7bf31e710900662f65e617c5184"), hex("8a1de5be2eb31aad089a82e6ee908b0e"),
           hex("a1d5df0eed790f794d77589659f39a11")},
          {0x300u, kNist256, hex("28a7023f452e8f82bd4bf28d8c37c35c"), hex("aaf3d8f1de5640c232f5b169b9c911e6"),
           hex("e1992190549f6ed5696a2c056c315410")}}) {
        Crypto d;
        d.external(key);
        d.slot(0x1C, key);
        d.put(Crypto::kIn, kNistPlain);
        d.put(Crypto::kState, beyond);
        d.put(Crypto::kOut + 16, beyond);
        for (const auto& [length, mac] : {std::pair{16u, one}, {40u, some}, {64u, all}}) {
            CHECK(d.run(0xBB | size, length | kOnePlace) && d.get(d.kOut, 16) == mac &&
                  d.run(0x3B | size, length, 0x1C) && d.get(d.kOut, 16) == mac);
        }
        CHECK(d.get(d.kState, 16) == beyond && d.get(d.kOut + 16, 16) == beyond);
        // In pieces: only the last gives a result, and 16 bytes are kept between them.
        for (const std::uint32_t length : {40u, 64u}) {
            d.put(Crypto::kOut, beyond);
            d.put(Crypto::kState, beyond);
            d.put(Crypto::kState + 16, beyond);
            d.put(Crypto::kIn, kNistPlain);
            CHECK(d.run(0x4BB | size, 16) &&
                  d.get(d.kState, 16) == aes_ecb_encrypt(key, ByteSpan(kNistPlain).first(16)));
            d.put(Crypto::kIn, ByteSpan(kNistPlain).subspan(16));
            CHECK(d.run(0xCBB | size, 16) && d.get(d.kOut, 16) == beyond);
            d.put(Crypto::kIn, ByteSpan(kNistPlain).subspan(32));
            CHECK(d.run(0x8BB | size, length - 32) && d.get(d.kOut, 16) == (length == 40 ? some : all) &&
                  d.get(d.kState + 16, 16) == beyond);
        }
    }
    for (const auto& [command, length] :
         {std::pair{0xBBu, 16u}, {0x1BBu, 0u}, {0x5BBu, 24u}, {0xDBBu, 8u}, {0x19Bu, 16u}}) {
        Crypto bad;
        CHECK(!bad.run(command, length) && bad.diag.stopped());
    }
}

// The driver makes one tag for each piece of a buffer: the result has to be that of one piece.
TEST(dmac_chains_ciphers) {
    for (const auto& [command, block] : {std::pair{0x1A1u, 16u},
                                         {0x1A2u, 16u},
                                         {0x189u, 16u},
                                         {0x18Au, 16u},
                                         {0x181u, 16u},
                                         {0xC9u, 8u},
                                         {0xCAu, 8u},
                                         {0x2C9u, 8u}}) {
        Crypto d;
        d.external(kNist192);
        d.put(Crypto::kIn, kNistPlain);
        const Bytes iv(kNist256.begin(), kNist256.begin() + 16);
        d.put(Crypto::kState, iv);
        CHECK(d.run(command, 64));
        const Bytes whole = d.get(Crypto::kOut, 64);
        const Bytes left = d.get(Crypto::kState, 16);
        d.put(Crypto::kOut, Bytes(64));
        d.put(Crypto::kState, iv);
        CHECK(d.chain({{command, block}, {command, 64 - 2 * block}, {command, block}}, false));
        CHECK(d.get(Crypto::kOut, 64) == whole && d.get(Crypto::kState, 16) == left);
    }
    for (const auto& [command, size] :
         {std::pair{0x1BBu, 16u}, {0x3A3u, 20u}, {0x3B3u, 32u}, {0x03u, 20u}, {0x13u, 32u}}) {
        Crypto d;
        d.external(kNist256);
        Bytes text(200);
        for (std::size_t n = 0; n < text.size(); n++)
            text[n] = static_cast<std::uint8_t>(n * 5);
        d.put(Crypto::kIn, text);
        CHECK(d.run(command, 200));
        const Bytes whole = d.get(Crypto::kOut, size);
        d.put(Crypto::kOut, Bytes(32));
        CHECK(d.chain({{command | 0x400, 64}, {command | 0xC00, 64}, {command | 0x800, 72}}, true));
        CHECK(d.get(d.kOut, size) == whole);
    }
}

// A key of 128 bits fills half a slot; what is behind it was never written.
TEST(dma_keyring_words) {
    Crypto d;
    d.put(Crypto::kIn, kNistPlain);
    d.slot(4, kNist128);
    CHECK(d.keys->key(4).size() == 16 && d.keys->key(5).empty() && d.run(0x101, 16, 4) &&
          d.get(d.kOut, 16) == hex("3ad77bb40d7a3660a89ecaf32466ef97"));
    d.keys->write(4 * 0x20 + 0x14, 4, 1);  // not the word that is next
    CHECK(d.keys->key(4).size() == 16);
    d.keys->write(4 * 0x20 + 0x10, 4, 1);
    CHECK(d.keys->key(4).size() == 24);
    for (const std::uint32_t command : {0x301u, 0x333u, 0x33Bu}) {
        Crypto bad;
        bad.slot(4, kNist192);
        CHECK(!bad.run(command, 16, 4) && bad.diag.stopped());
    }
    d.keys->reset();
    CHECK(d.keys->key(4).empty());
    // What the second setting does is known only for the value that the firmware gives it.
    const auto arm = d.keys->arm_side();
    arm->write(0x404, 4, 0xFFFF'FFFF);
    CHECK(throws<UnmappedOffset>([&] { arm->write(0x404, 4, 0xFFFF'FFFE); }));
}

Bytes frames(const std::vector<std::int16_t>& samples) {
    Bytes bytes;
    for (const std::int16_t s : samples) {
        bytes.push_back(static_cast<std::uint8_t>(s));
        bytes.push_back(static_cast<std::uint8_t>(s >> 8));
    }
    return bytes;
}

TEST(sound_track_places_and_mixes) {
    using Samples = std::vector<std::int16_t>;
    constexpr Picoseconds kSecond = 1'000'000'000'000;
    const auto at = [](std::uint64_t frame) { return frame * kSecond / 48000; };
    SoundTrack track;
    CHECK(track.take(at(2)) == Samples(4, 0));  // nothing played: silence, as long as it lasted
    track.add(at(3), frames({100, -100, 200, -200}));
    track.add(at(4), frames({30000, -30000, 5, 6}));
    track.add(at(4), frames({30000, -30000}));
    CHECK(track.take(at(4)) == (Samples{0, 0, 100, -100}));
    CHECK(track.take(at(7)) == (Samples{32767, -32768, 5, 6, 0, 0}));  // as loud as can be, and no louder
    // What comes too late for its place is heard from where the track has got to.
    track.add(at(1), frames({7, 8}));
    CHECK(track.take(at(8)) == (Samples{7, 8}) && track.take(at(8)).empty() && track.take(at(3)).empty());
}

TEST(sound_file_is_wav) {
    const std::filesystem::path path = scratch_dir("sound_file_is_wav") / "a.wav";
    {
        SoundFile file(path);
        file.add({1, -1});
        file.add({2, -2});
    }
    CHECK(read_file(path.string()) == hex("524946462c00000057415645666d7420100000000100020080bb000000ee0200040010006461"
                                          "7461080000000100ffff0200feff"));
    CHECK(throws<std::runtime_error>([&] { SoundFile(path / "no" / "such.wav"); }));
}

TEST(clock_generator_registers) {
    ClockGenerator clock;
    const auto read = [&](std::uint8_t at) {
        clock.start(false);
        clock.write(at);
        clock.start(true);
        return clock.read();
    };
    CHECK(read(0x80) == 0x1C);
    clock.start(false);
    clock.write(0x81);
    clock.write(0x1B);
    clock.write(5);
    CHECK(read(0x81) == 0x1B && read(0x82) == 5);
    clock.start(false);
    clock.write(0x80);
    clock.write(0);
    CHECK(read(0x80) == 0x1C);
}

TEST(camera_sensor_registers) {
    CameraSensor camera(true);
    const auto set = [&](std::uint16_t at, std::initializer_list<int> values) {
        camera.start(false);
        camera.write(static_cast<std::uint8_t>(at >> 8));
        camera.write(static_cast<std::uint8_t>(at));
        for (const int v : values)
            camera.write(static_cast<std::uint8_t>(v));
    };
    set(0x300A, {});
    camera.start(true);
    CHECK(camera.read() == 0x77 && camera.read() == 0x35);
    set(0x3500, {1, 2, 3});
    set(0x3501, {});
    camera.start(true);
    CHECK(camera.read() == 2 && camera.read() == 3 && camera.read() == 0);
    set(0x300A, {1});
    set(0x300A, {});
    camera.start(true);
    CHECK(camera.read() == 0x77);
    // On, at 788 clocks a line and 508 lines: 30 pictures a second. A reset ends it.
    set(0x0100, {1});
    CHECK(!camera.sends());
    set(0x3035, {0x21, 0x44, 0x12});
    set(0x380C, {0x03, 0x14, 0x01, 0xFC});
    CHECK(camera.sends() && camera.period() / 1'000'000 == 33358);
    set(0x3035, {0x41});
    CHECK(camera.period() / 1'000'000 == 66717);
    set(0x0103, {1});
    CHECK(!camera.sends());
    // It sees something that moves, and not what the other one does.
    CameraSensor other(false);
    CHECK(camera.see(0, 64, 48)->planes[0] != camera.see(30, 64, 48)->planes[0] &&
          camera.see(0, 64, 48)->planes[0] != other.see(0, 64, 48)->planes[0]);
    // White, red and black; the narrow range when Y is held to 235.
    const auto at = [&](unsigned bar) {
        const CameraPicture p = *camera.see(0, 64, 48);
        return std::array<int, 3>{p.planes[0][bar * 8], p.planes[1][bar * 4], p.planes[2][bar * 4]};
    };
    CHECK((at(7) == std::array<int, 3>{255, 128, 128}) && (at(2) == std::array<int, 3>{76, 85, 255}) &&
          (at(0) == std::array<int, 3>{0, 128, 128}));
    set(0x4302, {3, 0xAC});
    CHECK((at(7) == std::array<int, 3>{235, 128, 128}) && (at(2) == std::array<int, 3>{81, 91, 240}) &&
          (at(0) == std::array<int, 3>{16, 128, 128}));
}

TEST(scene_directions) {
    // Red to the east, green to the north, blue up: what is painted is what is seen.
    const Scene room(64, [](const Vec3& d) {
        const double most = std::max({std::abs(d.x), std::abs(d.y), std::abs(d.z)});
        return Scene::Colour{128 + 100 * d.x / most, 128 + 100 * d.y / most, 128 + 100 * d.z / most};
    });
    for (const Vec3& d : {Vec3{1, 0, 0},
                          {-3, 0.5, 1},
                          {0.2, 0.7, -0.1},
                          {0.1, -5, 2},
                          {0.25, 0.5, 1},
                          {1, 1, -1.0001},
                          {-1, 0.9999, 0.3},
                          {1, -1, 1}}) {
        const double most = std::max({std::abs(d.x), std::abs(d.y), std::abs(d.z)});
        const auto seen = room.at(d);
        // Half a point of 64 where two sides meet
        CHECK(std::abs(seen[0] / 256.0 - 128 - 100 * d.x / most) < 1.6 &&
              std::abs(seen[1] / 256.0 - 128 - 100 * d.y / most) < 1.6 &&
              std::abs(seen[2] / 256.0 - 128 - 100 * d.z / most) < 1.6);
    }
    // Every part of the made-up room has something to know it by: in each 15 degrees there are
    // light and dark, and no two parts are alike.
    std::vector<std::vector<int>> parts;
    for (int turn = 0; turn < 24; turn++) {
        const double a = turn * 0.2617993877991494;
        const double x = std::sin(a);
        const double y = std::cos(a);
        std::vector<int> part;
        int low = 255;
        int high = 0;
        for (int i = -8; i < 8; i++) {
            for (int j = -8; j < 8; j++) {
                const Scene::Colour c = room_colour({x + y * i / 60, y - x * i / 60, j / 60.0});
                part.push_back(static_cast<int>(c[1]));
                low = std::min(low, part.back());
                high = std::max(high, part.back());
            }
        }
        CHECK(high - low > 60);
        for (const auto& other : parts) {
            int apart = 0;
            for (std::size_t i = 0; i < part.size(); i++)
                apart += std::abs(part[i] - other[i]);
            CHECK(apart > 10 * static_cast<int>(part.size()));
        }
        parts.push_back(std::move(part));
    }
}

// A camera as the driver sets it up for 640 by 480, and 32 by 24 out of the same part.
struct Looking {
    CameraSensor camera;
    ConsoleAxes held;
    explicit Looking(bool front, const Scene::Paint& paint) : camera(front) {
        camera.look_at(std::make_shared<Scene>(256, paint), [this] { return held; });
        MotionPose pose;
        pose.set({900, 0, 0, false});  // upright: the camera behind looks to the north
        pose.advance(2'000'000'000'000);
        held = pose.axes();
        set(0x380E, {0x01, 0xFC});
        set(0x3800, {0, 4, 0, 0, 0x02, 0x8B, 0x01, 0xE7, 0, 32, 0, 24});
        set(0x3810, {0, 4, 0, 4, 0x11, 0x11});
        set(0x3503, {7});
        light(150, 16);  // by hand: as it is drawn
        set(0x3820, {6});
        set(0x3821, {static_cast<std::uint8_t>(front ? 0 : 6)});
    }
    void set(std::uint16_t at, std::initializer_list<std::uint8_t> values) {
        camera.start(false);
        camera.write(static_cast<std::uint8_t>(at >> 8));
        camera.write(static_cast<std::uint8_t>(at));
        for (const std::uint8_t v : values)
            camera.write(v);
    }
    unsigned word(std::uint16_t at) {
        set(at, {});
        camera.start(true);
        const unsigned high = camera.read();
        return high << 8 | camera.read();
    }
    void light(unsigned lines, unsigned gain) {
        set(0x3500, {static_cast<std::uint8_t>(lines >> 12), static_cast<std::uint8_t>(lines >> 4),
                     static_cast<std::uint8_t>(lines << 4)});
        set(0x350A, {static_cast<std::uint8_t>(gain >> 8), static_cast<std::uint8_t>(gain)});
    }
    // How far to the right and up in the picture the bright spot of `spot` is, from its middle.
    std::array<double, 2> spot(unsigned width = 32, unsigned height = 24) {
        const CameraPicture p = *camera.see(0, width, height);
        double sum = 0;
        double x = 0;
        double y = 0;
        for (unsigned j = 0; j < height; j++) {
            for (unsigned i = 0; i < width; i++) {
                const double v = p.planes[0][j * width + i];
                sum += v;
                x += v * (i + 0.5);
                y += v * (j + 0.5);
            }
        }
        CHECK(sum > 0);
        return {x / sum - width / 2.0, height / 2.0 - y / sum};
    }
};

// White round `to`, black everywhere else.
Scene::Paint spot(Vec3 to) {
    return [to](const Vec3& d) {
        const double dot = d.x * to.x + d.y * to.y + d.z * to.z;
        const double all = (d.x * d.x + d.y * d.y + d.z * d.z) * (to.x * to.x + to.y * to.y + to.z * to.z);
        const double v = dot > 0 && dot * dot > 0.995 * all ? 255 : 0;
        return Scene::Colour{v, v, v};
    };
}

TEST(camera_sees_the_scene) {
    const auto about = [](const std::array<double, 2>& at, double x, double y) {
        return std::abs(at[0] - x) < 0.6 && std::abs(at[1] - y) < 0.6;
    };
    // A fifth to the east of north and a tenth up: 112 and 56 of the sensor's pixels, 20 to one here.
    Looking behind(false, spot({0.2, 1, 0.1}));
    CHECK(about(behind.spot(), 5.6, 2.8));
    // The mirror and the flip turn it round, and together they show it upside down.
    behind.set(0x3821, {0});
    CHECK(about(behind.spot(), -5.6, 2.8));
    behind.set(0x3820, {0});
    CHECK(about(behind.spot(), -5.6, -2.8));
    behind.set(0x3820, {6});
    behind.set(0x3821, {6});
    // Turned to the right it goes to the left. The room does not move with the console.
    MotionPose pose;
    pose.set({900, 0, -113, false});  // 11.3 degrees: a fifth
    pose.advance(2'000'000'000'000);
    behind.held = pose.axes();
    CHECK(about(behind.spot(), 0, 2.7));
    // Zoomed to twice its size; and with every second pixel.
    Looking twice(false, spot({0.1, 1, 0.05}));
    twice.set(0x3810, {0, 164, 0, 124});
    CHECK(about(twice.spot(), 5.6, 2.8));
    Looking coarse(false, spot({0.2, 1, 0.1}));
    coarse.set(0x3800, {0, 4, 0, 0, 0x02, 0x93, 0x01, 0xEF});
    coarse.set(0x3814, {0x31, 0x31});
    CHECK(about(coarse.spot(), 5.7, 2.6));
    // Its edges count what is left: here 320 by 240 of the sensor's pixels are.
    Looking coarser(false, spot({0.1, 1, 0.05}));
    coarser.set(0x3800, {0, 4, 0, 0, 0x02, 0x93, 0x01, 0xEF});
    coarser.set(0x3810, {0, 84, 0, 64, 0x31, 0x31});
    CHECK(about(coarser.spot(), 5.9, 2.2));
    // The one in front looks to the south, and as the driver sets it, is a mirror: what is to the
    // user's right, in the east, is on the right.
    Looking front(true, spot({0.2, -1, 0.1}));
    CHECK(about(front.spot(), 5.6, 2.8));
    front.set(0x3821, {6});
    CHECK(about(front.spot(), -5.6, 2.8));
    CHECK(front.camera.see(0, 32, 24)->planes[1] == Bytes(16 * 24, 128));
    // What is not modelled is not shown: another size, half a mirror, half a flip, other increments, no window.
    CHECK(!front.camera.see(0, 64, 48) && !front.camera.see(0, 32, 48));
    for (const auto& [at, wrong, right] : {std::tuple{0x3821, 2, 6},
                                           {0x3820, 4, 6},
                                           {0x3814, 0x33, 0x11},
                                           {0x3815, 0x31, 0x11},
                                           {0x3811, 0xFF, 4},
                                           {0x3812, 1, 0}}) {
        front.set(static_cast<std::uint16_t>(at), {static_cast<std::uint8_t>(wrong)});
        if (at == 0x3811)
            front.set(0x3810, {1});
        CHECK(!front.camera.see(0, 32, 24));
        front.set(static_cast<std::uint16_t>(at), {static_cast<std::uint8_t>(right)});
        front.set(0x3810, {0});
        CHECK(front.camera.see(0, 32, 24));
    }
}

TEST(camera_exposes) {
    const auto grey = [](double v) { return [v](const Vec3&) { return Scene::Colour{v, v, v}; }; };
    Looking by_hand(false, grey(60));
    const auto shown = [](Looking& l) { return static_cast<int>(l.camera.see(0, 32, 24)->planes[0][100]); };
    CHECK(shown(by_hand) == 60);
    by_hand.light(600, 16);  // four times the light
    CHECK(shown(by_hand) == 120);
    by_hand.light(150, 64);
    CHECK(shown(by_hand) == 120);
    by_hand.light(450, 48);
    CHECK(shown(by_hand) == 180);
    by_hand.light(1200, 64);
    CHECK(shown(by_hand) == 255);
    // By itself: to the middle of what it is content with, and it says how.
    by_hand.set(0x3A0F, {0x56, 0x4E});
    by_hand.set(0x3A18, {1, 0});
    by_hand.set(0x3503, {0});
    CHECK(shown(by_hand) == 81 && by_hand.word(0x3501) == 4482 && by_hand.word(0x350A) == 16);
    by_hand.set(0x3A0F, {0xA4, 0x9C});
    CHECK(shown(by_hand) == 158 && by_hand.word(0x3501) == 508 * 16 && by_hand.word(0x350A) == 33);
    // Held there it stays, whatever it is told to aim at.
    by_hand.set(0x3503, {3});
    by_hand.set(0x3A0F, {0x56, 0x4E});
    CHECK(shown(by_hand) == 158);
    // The gain by hand, and then the exposure
    by_hand.set(0x3503, {2});
    by_hand.light(1, 64);
    CHECK(shown(by_hand) == 81 && by_hand.word(0x3501) == 1120 && by_hand.word(0x350A) == 64);
    by_hand.set(0x3503, {1});
    by_hand.light(75, 1);
    CHECK(shown(by_hand) == 81 && by_hand.word(0x3501) == 1200 && by_hand.word(0x350A) == 59);
    // In the dark a picture's time is not enough, and the gain goes up to its limit.
    Looking dark(false, grey(12));
    dark.set(0x3A0F, {0x56, 0x4E});
    dark.set(0x3A18, {1, 0});
    dark.set(0x3503, {0});
    CHECK(shown(dark) == 81 && dark.word(0x3501) == 508 * 16 && dark.word(0x350A) == 220);
    dark.set(0x3A18, {0, 0x14});
    CHECK(shown(dark) == 24 && dark.word(0x350A) == 0x14);
    dark.set(0x3503, {7});
    dark.light(4096 + 704, 16);  // 32 times the light
    CHECK(shown(dark) == 67);
    // The narrow range
    dark.set(0x3503, {7});
    dark.light(150, 16);
    dark.set(0x4302, {3, 0xAC});
    CHECK(shown(dark) == 26);
}

TEST(camera_port_fills_buffers) {
    constexpr Picoseconds kFrame = 1'000'000'000;
    Diagnostics diag;
    Scheduler scheduler;
    Bus bus;
    bus.map_ram(0x1000'0000, std::make_shared<Ram>(0x1'0000), 0, 0x1'0000, "ram");
    const auto receiver = make_csi_receiver();
    CameraPort port(0, receiver, bus, diag, scheduler);
    bool on = false;
    bool level = false;
    port.period = [&]() -> std::optional<Picoseconds> { return on ? std::optional(kFrame) : std::nullopt; };
    port.see = [](std::uint64_t number, unsigned width, unsigned height) {
        const auto plane = [&](unsigned part, std::uint8_t value) {
            return Bytes(std::size_t{width} * height / part, static_cast<std::uint8_t>(value + (number ? 1 : 0)));
        };
        return CameraPicture{width, height, {plane(1, 10), plane(2, 20), plane(2, 30)}};
    };
    port.on_interrupt = [&](bool l) { level = l; };
    for (const auto& [at, value] : {std::pair{0x0Cu, 0x301101u},
                                    {0x24u, 0xFF0000u},
                                    {0x14u, 0u},
                                    {0x28u, 2u},
                                    {0x30u, 0u},
                                    {0x34u, 4u},
                                    {0x38u, 0u},
                                    {0x3Cu, 2u},
                                    {0x40u, 0u},
                                    {0x50u, 16u},
                                    {0x5Cu, 8u},
                                    {0x90u, 0u},
                                    {0xC0u, 0x100000u},
                                    {0x18u, 1u}})
        port.write(at, 4, value);
    constexpr Addr kPlanes[3][3] = {{0x4C, 0x54, 0x58}, {0x78, 0x7C, 0x80}, {0x84, 0x88, 0x8C}};
    for (unsigned b = 0; b < 3; b++) {
        for (unsigned p = 0; p < 3; p++)
            port.write(kPlanes[b][p], 4, 0x1000'0000 + 0x1000 * b + 0x100 * p);
    }
    CHECK(port.read(0x08, 4) == 0);
    port.write(0x04, 4, 1);
    receiver->write(0x000, 4, 1);
    receiver->write(0x008, 4, 1);
    scheduler.advance(100 * kFrame);  // the camera is not on yet
    CHECK(port.read(0x08, 4) == 1 && port.read(0xBC, 4) == 0 && !level);
    on = true;
    scheduler.advance(100 * kFrame - scheduler.now() % kFrame);
    CHECK(level && port.read(0xBC, 4) == 0x100'0000);
    port.write(0x00, 4, 1);
    port.write(0xBC, 4, 0x100'0000);
    CHECK(!level && port.read(0x08, 4) == 0);
    // Started again it begins with the first buffer.
    port.write(0x04, 4, 1);
    scheduler.advance(kFrame);
    CHECK(port.read(0xB4, 4) == 1 && level);
    const auto byte = [&](Addr at) {
        std::uint32_t v = 0;
        CHECK(bus.read(at, 1, v));
        return v;
    };
    CHECK(byte(0x1000'0000) == 11 && byte(0x1000'0013) == 11 && byte(0x1000'0004) == 0);  // Y, on both lines
    CHECK(byte(0x1000'0100) == 21 && byte(0x1000'0109) == 21 && byte(0x1000'0102) == 0 && byte(0x1000'0200) == 31);
    scheduler.advance(3 * kFrame);
    CHECK(port.read(0xB4, 4) == 1 && !diag.stopped());
    port.write(0x24, 4, 0xFF0001);
    scheduler.advance(kFrame);
    CHECK(diag.stopped());
    // A camera that cannot send what is asked for
    Diagnostics other;
    CameraPort blind(0, receiver, bus, other, scheduler);
    blind.period = port.period;
    blind.see = [](std::uint64_t, unsigned, unsigned) { return std::nullopt; };
    for (const auto& [at, value] :
         {std::pair{0x0Cu, 0x301101u}, {0x24u, 0xFF0000u}, {0x28u, 2u}, {0x34u, 4u}, {0x3Cu, 2u}, {0x04u, 1u}})
        blind.write(at, 4, value);
    scheduler.advance(kFrame);
    CHECK(other.stopped() && other.report().detail.find("another size") != std::string::npos &&
          blind.read(0xBC, 4) == 0);
}

// The ends of a transfer of sound: they note what goes over.
struct Ports : SoundPorts {
    SoundRate at_rate;
    bool there = true;
    std::vector<std::pair<std::uint64_t, std::size_t>> given, taken;  // from which frame on, how many
    SoundFrame first{};
    std::optional<SoundRate> rate(std::optional<Addr> /*from*/, std::optional<Addr> /*to*/) override {
        return there ? std::optional(at_rate) : std::nullopt;
    }
    unsigned order(std::optional<Addr> from) const override { return from ? 1 : 0; }
    std::vector<SoundFrame> take(Addr /*from*/, std::uint64_t at, std::size_t count) override {
        taken.emplace_back(at, count);
        return std::vector<SoundFrame>(count, SoundFrame{0x0102, -2});
    }
    void give(Addr /*to*/, std::uint64_t at, SoundRate /*rate*/, bool /*goes_on*/,
              std::vector<SoundFrame> frames) override {
        given.emplace_back(at, frames.size());
        first = frames[0];
    }
};

TEST(dmac_paces_sound) {
    constexpr Picoseconds kMillisecond = 1'000'000'000;
    constexpr std::uint32_t kAsks = 1u << 19;
    constexpr std::uint32_t kPort = 0x5000'0000 | 192;  // a millisecond of sound, to a device
    Dma d(4);
    const auto ports = std::make_shared<Ports>();
    d.dmac.sound = ports;
    d.dmac.write(0x90C, 4, 1u << 5);
    d.tag(0x1000'1000, 0x1000'0000, 0xE04A'0000, kPort, kAsks, 0x1000'1020);
    d.tag(0x1000'1020, 0x1000'0000, 0xE04A'0000, kPort, kAsks | 0x1000, 0xFFFF'FFFF);
    d.dmac.write(5 * 0x80 + 0x20, 4, 0x1000'1000);
    CHECK(d.dmac.read(5 * 0x80 + 0x24, 4) == 1 && d.line.empty());
    d.scheduler.advance(kMillisecond);
    CHECK(d.dmac.read(5 * 0x80 + 0x4C, 4) == 0x1000'1020 && d.line.empty());
    // One more is put behind it while it plays.
    d.tag(0x1000'1040, 0x1000'0000, 0xE04A'0000, kPort, kAsks | 0x1000, 0xFFFF'FFFF);
    d.bus.write(0x1000'103C, 4, 0x1000'1040);
    d.scheduler.advance(kMillisecond);
    CHECK((d.line == std::vector<std::pair<unsigned, bool>>{{1, true}}) && d.dmac.read(0x908, 4) == 1u << 5 &&
          d.dmac.read(5 * 0x80 + 0x24, 4) == 1);
    d.dmac.write(5 * 0x80 + 0x28, 4, 1);
    d.scheduler.advance(kMillisecond);
    CHECK(d.line.size() == 3 && d.dmac.read(5 * 0x80 + 0x24, 4) == 0 && !d.diag.stopped());
    CHECK((ports->given == std::vector<std::pair<std::uint64_t, std::size_t>>{{0, 48}, {48, 48}, {96, 48}}));
    // In the middle of it, what has gone by then can be seen; the rest follows.
    ports->given.clear();
    d.bus.write(0x1000'0000, 4, 0x1234'5678);
    d.tag(0x1000'1000, 0x1000'0000, 0xE04A'0100, kPort, kAsks, 0xFFFF'FFFF);
    d.dmac.write(5 * 0x80 + 0x20, 4, 0x1000'1000);
    d.scheduler.advance(kMillisecond / 4);
    d.dmac.catch_up_sound();
    CHECK(ports->given.size() == 1 && ports->given[0].second == 12 && (ports->first == SoundFrame{0x5678, 0x1234}));
    d.dmac.catch_up_sound();
    CHECK(ports->given.size() == 1);
    d.scheduler.advance(kMillisecond);
    CHECK((ports->given == std::vector<std::pair<std::uint64_t, std::size_t>>{{144, 12}, {156, 36}}));
    // What is recorded goes to memory.
    d.bus.write(0x1000'20C0, 4, 7);
    d.tag(0x1000'1000, 0xE042'0000, 0x1000'2000, 0x0500'0000 | 192, 1u << 14, 0xFFFF'FFFF);
    d.dmac.write(0x20, 4, 0x1000'1000);
    d.scheduler.advance(kMillisecond);
    CHECK(d.word(0x1000'2000) == 0xFFFE'0102 && d.word(0x1000'20BC) == 0xFFFE'0102 && d.word(0x1000'20C0) == 7 &&
          !d.diag.stopped());
    // At another rate it takes another time: three quarters of the frames in each millisecond.
    ports->at_rate = {3, 4};
    d.tag(0x1000'1000, 0x1000'0000, 0xE04A'0000, kPort, kAsks | 0x1000, 0x1000'1020);
    d.tag(0x1000'1020, 0x1000'0000, 0xE04A'0000, kPort, kAsks, 0xFFFF'FFFF);
    d.dmac.write(0x20, 4, 0x1000'1000);
    ports->given.clear();
    d.scheduler.advance(kMillisecond * 133 / 100);
    CHECK(d.dmac.read(0x4C, 4) == 0x1000'1000);
    d.scheduler.advance(kMillisecond / 100);
    CHECK(d.dmac.read(0x4C, 4) == 0x1000'1020 && ports->given.size() == 1 && ports->given[0].second == 48);
    d.scheduler.advance(kMillisecond * 133 / 100);
    CHECK(d.dmac.read(0x24, 4) == 0 && ports->given.size() == 2 && ports->given[1].second == 48);
    ports->at_rate = {};
    // Stopped in the middle, it says nothing more.
    d.tag(0x1000'1000, 0x1000'0000, 0xE04A'0000, kPort, kAsks | 0x1000, 0xFFFF'FFFF);
    d.dmac.write(0x20, 4, 0x1000'1000);
    d.dmac.write(0x1C, 4, 0);
    const std::size_t before = d.line.size();
    d.scheduler.advance(10 * kMillisecond);
    CHECK(d.line.size() == before && d.dmac.read(0x24, 4) == 0);
    // A device that is not one of sound
    ports->there = false;
    d.tag(0x1000'1000, 0x1000'0000, 0xE050'0000, kPort, kAsks, 0xFFFF'FFFF);
    d.dmac.write(0x20, 4, 0x1000'1000);
    d.scheduler.advance(kMillisecond);
    CHECK(d.diag.stopped());
}

TEST(register_list_refreshes) {
    RegisterList list("list", {{0x24, RegisterList::Kind::Refresh}});
    list.write(0x24, 4, 1);
    CHECK(list.read(0x24, 4) == 0);  // a command, over at once
    list.write(0x24, 4, 0x10);
    CHECK(list.read(0x24, 4) == 0x30);  // asked to refresh itself, and it does
    list.write(0x24, 4, 0x31);
    CHECK(list.read(0x24, 4) == 0x30);
    list.write(0x24, 4, 0);
    CHECK(list.read(0x24, 4) == 0);
}

TEST(register_list_starts) {
    RegisterList list("list", {{0x00, RegisterList::Kind::Starts}});
    list.write(0x00, 4, 5);
    CHECK(list.read(0x00, 4) == 0 && list.peek(0x00) == 5);
}
}  // namespace

}  // namespace vitaemu
