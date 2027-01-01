// The eMMC card and the SD host controller in front of it.
#include <algorithm>
#include <array>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <string>
#include <vector>

#include "core/bus.h"
#include "core/diagnostics.h"
#include "hw/emmc/card.h"
#include "hw/soc/sdif.h"
#include "storage/block_device.h"
#include "test_util.h"

namespace vitaemu {

namespace {

constexpr std::uint64_t kSectors = 0x4000;  // 8 MiB
constexpr Addr kRam = 0x40000000, kHost = 0xE0B00000;

Bytes sector_pattern(std::uint64_t lba) {
    Bytes b(512);
    for (std::size_t i = 0; i < 512; i++)
        b[i] = static_cast<std::uint8_t>(lba * 7 + i * 3 + (i >> 8));
    return b;
}

struct CardRig {
    MemoryBlockDevice dev{kSectors};
    Diagnostics diag;
    EmmcCard card{dev, diag};
    CardRig() {
        for (const std::uint64_t lba : std::initializer_list<std::uint64_t>{0, 1, 5, 6, 7, kSectors - 1})
            dev.write(lba, 1, sector_pattern(lba));
    }
    EmmcCard::Reply ok(unsigned index, std::uint32_t arg) {
        EmmcCard::Reply r;
        CHECK(card.command(index, arg, r));
        CHECK(!diag.stopped());
        return r;
    }
    void identify() {
        ok(0, 0);
        ok(1, 0x40000080);
        ok(2, 0);
        ok(3, 0x10000);
    }
    void select() {
        identify();
        ok(9, 0x10000);
        ok(7, 0x10000);
    }
};

// Bits [offset, offset + count) of a 128-bit register kept as byte k = bits 8k+7..8k.
std::uint32_t bits(const std::array<std::uint8_t, 16>& reg, unsigned offset, unsigned count) {
    std::uint32_t v = 0;
    for (unsigned i = 0; i < count; i++)
        v |= static_cast<std::uint32_t>((reg[(offset + i) / 8] >> ((offset + i) % 8)) & 1) << i;
    return v;
}

constexpr std::uint32_t kStatusErrors = 0xFDFFE008;  // what second_loader treats as an error

TEST(emmc_card_identification) {
    CardRig rig;
    EmmcCard::Reply r = rig.ok(0, 0);
    CHECK(r.kind == EmmcCard::Kind::None && rig.card.state() == EmmcCard::State::Idle);
    r = rig.ok(1, 0x40000080);
    CHECK(r.kind == EmmcCard::Kind::R3 && r.word == EmmcCard::kOcr && (r.word & 0x80000000));
    CHECK(rig.card.state() == EmmcCard::State::Ready);
    r = rig.ok(2, 0);
    CHECK(r.kind == EmmcCard::Kind::R2 && rig.card.state() == EmmcCard::State::Identification);
    CHECK(r.wide[0] == 0);  // the checksum byte is not sent on
    r = rig.ok(3, 0x10000);
    CHECK(r.kind == EmmcCard::Kind::R1 && (r.word & kStatusErrors) == 0);
    CHECK(((r.word >> 9) & 0xF) == 2);  // the state the command found the card in
    CHECK(rig.card.state() == EmmcCard::State::Standby);
    r = rig.ok(9, 0x10000);
    CHECK(r.kind == EmmcCard::Kind::R2);
    CHECK(bits(r.wide, 126, 2) == 3 && bits(r.wide, 122, 4) == 4);  // CSD structure in EXT_CSD; version 4
    CHECK(bits(r.wide, 80, 4) == 9);                                // 512-byte read blocks
    CHECK(bits(r.wide, 62, 12) == 0xFFF);                           // capacity is in EXT_CSD
    CHECK(bits(r.wide, 96, 3) <= 3 && bits(r.wide, 99, 4) != 0);    // a transfer speed the tables hold
    r = rig.ok(7, 0x10000);
    CHECK(r.kind == EmmcCard::Kind::R1 && ((r.word >> 9) & 0xF) == 3 && rig.card.state() == EmmcCard::State::Transfer);
    // Another card's address deselects it.
    r = rig.ok(7, 0);
    CHECK(rig.card.state() == EmmcCard::State::Standby);
    // CMD0 at any time goes back to the start.
    rig.ok(0, 0);
    CHECK(rig.card.state() == EmmcCard::State::Idle);
}

TEST(emmc_card_ext_csd) {
    CardRig rig;
    rig.select();
    const EmmcCard::Reply r = rig.ok(8, 0);
    CHECK(r.kind == EmmcCard::Kind::R1 && r.data.size() == 512);
    const std::uint32_t sectors =
        r.data[212] | r.data[213] << 8 | r.data[214] << 16 | static_cast<std::uint32_t>(r.data[215]) << 24;
    CHECK(sectors == kSectors);
    CHECK((r.data[196] & 3) == 3);  // 26 and 52 MHz
    CHECK(r.data[192] >= 5);        // EXT_CSD revision: a 4.41 or later card
    CHECK(r.data[185] == 0 && r.data[183] == 0);
}

// The kernel boot loader first asks whether it has an SD or SDIO card. A card that is
// neither says nothing, and is none the worse for it.
TEST(emmc_card_not_an_sd_card) {
    CardRig rig;
    const auto silent = [&](unsigned index, std::uint32_t arg) {
        EmmcCard::Reply r;
        CHECK(!rig.card.command(index, arg, r) && !rig.diag.stopped());
        CHECK(r.kind == EmmcCard::Kind::None && r.data.empty());
    };
    rig.ok(0, 0);
    silent(8, 0xAA);
    silent(5, 0);
    silent(55, 0);
    CHECK(rig.card.state() == EmmcCard::State::Idle);
    rig.select();
    CHECK(rig.card.state() == EmmcCard::State::Transfer);
    CHECK(rig.ok(8, 0).data.size() == 512);  // the same number, now an MMC card's EXT_CSD
}

TEST(emmc_card_switch_and_status) {
    CardRig rig;
    rig.select();
    EmmcCard::Reply r = rig.ok(16, 0x200);
    CHECK(r.kind == EmmcCard::Kind::R1 && (r.word & kStatusErrors) == 0);
    r = rig.ok(6, 0x03B90100);
    CHECK(r.kind == EmmcCard::Kind::R1b && rig.card.ext_csd(185) == 1);
    r = rig.ok(6, 0x03B70200);
    CHECK(rig.card.ext_csd(183) == 2);
    r = rig.ok(13, 0x10000);
    CHECK(r.kind == EmmcCard::Kind::R1 && (r.word & kStatusErrors) == 0);
    CHECK((r.word & 0x100) && ((r.word >> 9) & 0xF) == 4);  // ready for data, transfer state
    CHECK(rig.ok(8, 0).data[185] == 1);
    r = rig.ok(6, 0x03AF0100);  // large erase groups
    CHECK(r.kind == EmmcCard::Kind::R1b && rig.card.ext_csd(175) == 1 && rig.ok(8, 0).data[175] == 1);
    rig.card.power_on();
    CHECK(rig.card.ext_csd(175) == 0 && rig.card.ext_csd(183) == 0 && rig.card.ext_csd(185) == 0);
}

TEST(emmc_card_reads) {
    CardRig rig;
    rig.select();
    EmmcCard::Reply r = rig.ok(17, 5);
    CHECK(r.kind == EmmcCard::Kind::R1 && r.data == sector_pattern(5));
    rig.ok(23, 3);
    r = rig.ok(18, 5);
    Bytes three = sector_pattern(5);
    for (std::uint64_t lba : {6ull, 7ull}) {
        const Bytes s = sector_pattern(lba);
        three.insert(three.end(), s.begin(), s.end());
    }
    CHECK(r.data == three);
    r = rig.ok(17, static_cast<std::uint32_t>(kSectors - 1));
    CHECK(r.data == sector_pattern(kSectors - 1));
    CHECK(rig.ok(17, 2).data == Bytes(512, 0));  // never written
    r = rig.ok(12, 0);
    CHECK(r.kind == EmmcCard::Kind::R1b && rig.card.state() == EmmcCard::State::Transfer);
    CHECK((rig.ok(13, 0x10000).word & kStatusErrors) == 0);
}

TEST(emmc_card_unknown_stops) {
    const auto stops = [](unsigned index, std::uint32_t arg, bool selected, const char* text) {
        CardRig rig;
        if (selected)
            rig.select();
        EmmcCard::Reply r;
        CHECK(!rig.card.command(index, arg, r));
        CHECK(rig.diag.stopped() && rig.diag.report().kind == "emmc card");
        CHECK(rig.diag.report().detail.find(text) != std::string::npos);
        CHECK(r.data.empty());
    };
    stops(24, static_cast<std::uint32_t>(kSectors), true, "past the end");
    stops(25, 0, true, "CMD25");  // an open-ended write
    stops(5, 0, true, "CMD5");    // sleep
    stops(55, 0, true, "CMD55");
    stops(17, static_cast<std::uint32_t>(kSectors), true, "past the end");
    stops(18, 0, true, "CMD18");         // an open-ended read
    stops(16, 0x400, true, "CMD16");     // a block length other than 512
    stops(6, 0x03A20100, true, "CMD6");  // a field the loaders never switch
    stops(17, 0, false, "CMD17");        // before the card is selected
    stops(55, 0, true, "CMD55");
    {
        // A multi-block read past the end.
        CardRig rig;
        rig.select();
        rig.ok(23, 2);
        EmmcCard::Reply r;
        CHECK(!rig.card.command(18, static_cast<std::uint32_t>(kSectors - 1), r));
        CHECK(rig.diag.stopped() && rig.diag.report().detail.find("past the end") != std::string::npos);
    }
}

// The host controller, with RAM for DMA behind it.
struct HostRig {
    Bus bus;
    Diagnostics diag;
    std::shared_ptr<Ram> ram = std::make_shared<Ram>(0x20000);
    MemoryBlockDevice dev{kSectors};
    EmmcCard card{dev, diag};
    std::shared_ptr<Sdif> host = std::make_shared<Sdif>(bus, diag);

    std::vector<bool> line;

    explicit HostRig(bool with_card = true) {
        host->on_interrupt = [this](bool level) { line.push_back(level); };
        bus.map_ram(kRam, ram, 0, 0x20000, "ram");
        bus.map_device(kHost, 0x100, host);
        bus.set_observer(&diag);
        if (with_card)
            host->attach(&card);
        for (std::uint64_t lba = 0; lba < 16; lba++)
            dev.write(lba, 1, sector_pattern(lba));
        w(0x34, 2, 0xFFFF);  // every status shows
        w(0x36, 2, 0xFFFF);
    }
    std::uint32_t r(Addr o, unsigned size) {
        std::uint32_t v = 0;
        CHECK(bus.read(kHost + o, size, v));
        return v;
    }
    void w(Addr o, unsigned size, std::uint32_t v) { CHECK(bus.write(kHost + o, size, v)); }
    // A command with no data, as the loader issues one. Returns the normal status seen.
    std::uint32_t cmd(unsigned index, std::uint32_t arg, unsigned flags) {
        w(0x08, 4, arg);
        w(0x0C, 2, 0);
        w(0x0E, 2, index << 8 | flags);
        return r(0x30, 2);
    }
    void ack() {
        w(0x30, 2, r(0x30, 2));
        w(0x32, 2, r(0x32, 2));
    }
    void select() {
        cmd(0, 0, 0x00);
        ack();
        cmd(1, 0x40000080, 0x02);
        ack();
        cmd(2, 0, 0x09);
        ack();
        cmd(3, 0x10000, 0x1A);
        ack();
        cmd(9, 0x10000, 0x09);
        ack();
        cmd(7, 0x10000, 0x1A);
        ack();
    }
    Bytes mem(Addr addr, std::size_t n) const {
        Bytes b(n);
        CHECK(bus.read_block(addr, b));
        return b;
    }
    void descriptor(Addr table, unsigned i, Addr target, std::uint32_t length, std::uint8_t attr) {
        Bytes d(8, 0);
        d[0] = attr;
        d[2] = static_cast<std::uint8_t>(length);
        d[3] = static_cast<std::uint8_t>(length >> 8);
        for (int k = 0; k < 4; k++)
            d[4 + k] = static_cast<std::uint8_t>(target >> (8 * k));
        CHECK(bus.write_block(table + 8 * i, d));
    }
    // CMD17 or CMD18 through ADMA2, as the loader sets one up.
    void adma_read(Addr table, std::uint32_t lba, std::uint32_t count) {
        if (count > 1) {
            cmd(23, count, 0x1A);
            ack();
        }
        w(0x2E, 1, 0x0E);
        w(0x28, 1, (r(0x28, 1) & ~0x18u) | 0x10);
        w(0x04, 2, 0x200);
        w(0x06, 2, count);
        w(0x58, 4, table);
        w(0x08, 4, lba);
        w(0x0C, 2, count == 1 ? 0x13 : 0x33);
        w(0x0E, 2, (count == 1 ? 17u : 18u) << 8 | 0x3A);
    }
};

TEST(sdif_reset_and_clock) {
    HostRig rig;
    // sdifSoftResetAndWaitCardDetect, as written.
    rig.w(0x2F, 1, 1);
    CHECK((rig.r(0x2F, 1) & 1) == 0);
    rig.w(0x34, 2, 0x01FB);
    rig.w(0x36, 2, 0x037F);
    rig.w(0x38, 2, 0x01FB);
    rig.w(0x3A, 2, 0x037F);
    CHECK(rig.r(0x36, 2) == 0x037F && rig.r(0x34, 2) == 0x01FB);
    rig.w(0x2E, 1, 0x0E);
    CHECK((rig.r(0x24, 4) & 0x20000) && (rig.r(0x24, 4) & 0x10000));  // stable, and a card is there
    CHECK((rig.r(0x24, 4) & 3) == 0);
    rig.ack();
    CHECK(rig.r(0x30, 2) == 0 && rig.r(0x32, 2) == 0);
    // sdifSupplyClock.
    rig.w(0x29, 1, rig.r(0x29, 1) | 0x0B);
    rig.w(0x2C, 2, 0);
    CHECK(rig.r(0x2C, 2) == 0);
    rig.w(0x2C, 2, 0x8001);
    CHECK((rig.r(0x2C, 2) & 2) == 2);  // stable as soon as it is enabled
    rig.w(0x2C, 2, rig.r(0x2C, 2) | 4);
    CHECK(rig.r(0x2C, 2) == 0x8007 && rig.r(0x29, 1) == 0x0B);
    rig.w(0x28, 1, 0x24);
    CHECK(rig.r(0x28, 1) == 0x24);
    // The line resets end at once too, and a full reset clears the registers.
    rig.w(0x2F, 1, 2);
    rig.w(0x2F, 1, 4);
    CHECK(rig.r(0x2F, 1) == 0 && rig.r(0x2C, 2) == 0x8007);
    rig.w(0x2F, 1, 1);
    CHECK(rig.r(0x2C, 2) == 0 && rig.r(0x28, 1) == 0 && rig.r(0x36, 2) == 0);
    CHECK(!rig.diag.stopped());
    // Without a card the state is stable and empty.
    HostRig empty(false);
    CHECK((empty.r(0x24, 4) & 0x30000) == 0x20000);
}

TEST(sdif_command_status_bits) {
    HostRig rig;
    // CMD0: no response; command complete only.
    CHECK(rig.cmd(0, 0, 0x00) == 0x0001);
    rig.w(0x30, 2, 1);
    CHECK(rig.r(0x30, 2) == 0);
    CHECK(rig.cmd(1, 0x40000080, 0x02) == 0x0001 && rig.r(0x10, 4) == EmmcCard::kOcr);
    rig.ack();
    // CMD2: the long response sits eight bits down, as the loader shifts it back up.
    CHECK(rig.cmd(2, 0, 0x09) == 0x0001);
    EmmcCard::Reply cid;
    {
        CardRig other;
        other.ok(0, 0);
        other.ok(1, 0x40000080);
        cid = other.ok(2, 0);
    }
    std::array<std::uint32_t, 4> rebuilt{};
    const std::uint32_t r0 = rig.r(0x10, 4);
    const std::uint32_t r1 = rig.r(0x14, 4);
    const std::uint32_t r2 = rig.r(0x18, 4);
    const std::uint32_t r3 = rig.r(0x1C, 4);
    rebuilt = {r0 << 8, (r0 >> 24) | (r1 << 8), (r1 >> 24) | (r2 << 8), (r2 >> 24) | (r3 << 8)};
    for (unsigned i = 0; i < 4; i++) {
        CHECK(rebuilt[i] == (cid.wide[4 * i] | cid.wide[4 * i + 1] << 8 | cid.wide[4 * i + 2] << 16 |
                             static_cast<std::uint32_t>(cid.wide[4 * i + 3]) << 24));
    }
    rig.ack();
    CHECK(rig.cmd(3, 0x10000, 0x1A) == 0x0001 && (rig.r(0x10, 4) & kStatusErrors) == 0);
    rig.ack();
    rig.cmd(9, 0x10000, 0x09);
    rig.ack();
    rig.cmd(7, 0x10000, 0x1A);
    rig.ack();
    // A response with busy (CMD6) also reports the transfer complete.
    CHECK(rig.cmd(6, 0x03B90100, 0x1B) == 0x0003);
    // Status bits clear only where a one is written.
    rig.w(0x30, 2, 0x0001);
    CHECK(rig.r(0x30, 2) == 0x0002);
    rig.w(0x30, 2, 0x0032);
    CHECK(rig.r(0x30, 2) == 0);
    CHECK(rig.host->commands_run() == 7 && !rig.diag.stopped());
    // No card: the command times out, with the error summary bit.
    HostRig empty(false);
    CHECK(empty.cmd(0, 0, 0x00) == 0x8000 && empty.r(0x32, 2) == 0x0001);
    empty.w(0x32, 2, 0x000F);
    CHECK(empty.r(0x32, 2) == 0 && empty.r(0x30, 2) == 0);
    CHECK(empty.r(0x24, 4) == 0x00020000);  // stable, and nothing in the socket
    // A command the card does not answer looks the same.
    HostRig mmc;
    CHECK(mmc.cmd(8, 0xAA, 0x1A) == 0x8000 && mmc.r(0x32, 2) == 0x0001 && !mmc.diag.stopped());
    // There are three of these controllers.
    CHECK(std::string(mmc.host->name()) == "sdif0" && std::string(Sdif(mmc.bus, mmc.diag, "sdif1").name()) == "sdif1");
}

TEST(sdif_pio_read) {
    HostRig rig;
    rig.select();
    // CMD8 as the loader sends it: block size with the boundary bits, count 0, read.
    rig.w(0x2E, 1, 0x0E);
    rig.w(0x28, 1, rig.r(0x28, 1) & ~0x18u);
    rig.w(0x04, 2, 0x7200);
    rig.w(0x06, 2, 0);
    rig.w(0x08, 4, 0);
    rig.w(0x0C, 2, 0x10);
    rig.w(0x0E, 2, 8 << 8 | 0x3A);
    CHECK(rig.r(0x30, 2) == 0x0021);  // command complete, a block to read
    CHECK(rig.r(0x24, 4) & 0x800);
    rig.w(0x30, 2, 0x0001);
    rig.w(0x30, 2, 0x0032);
    Bytes got;
    for (int i = 0; i < 127; i++) {
        const std::uint32_t v = rig.r(0x20, 4);
        for (int k = 0; k < 4; k++)
            got.push_back(static_cast<std::uint8_t>(v >> (8 * k)));
    }
    CHECK(rig.r(0x30, 2) == 0);  // not done until the last byte is taken
    std::uint32_t v = rig.r(0x20, 2);
    got.push_back(static_cast<std::uint8_t>(v));
    got.push_back(static_cast<std::uint8_t>(v >> 8));
    got.push_back(static_cast<std::uint8_t>(rig.r(0x20, 1)));
    got.push_back(static_cast<std::uint8_t>(rig.r(0x20, 1)));
    CHECK(rig.r(0x30, 2) == 0x0002 && (rig.r(0x24, 4) & 0x800) == 0);
    EmmcCard::Reply expect;
    {
        CardRig other;
        other.select();
        expect = other.ok(8, 0);
    }
    CHECK(got == expect.data && !rig.diag.stopped());
    // Reading the data register with nothing in it is a fault.
    std::uint32_t none = 0;
    CHECK(!rig.bus.read(kHost + 0x20, 4, none));
}

TEST(sdif_adma_read) {
    HostRig rig;
    rig.select();
    const Addr table = kRam + 0x400;
    // One sector to one place.
    rig.descriptor(table, 0, kRam + 0x1000, 0x200, 0x23);
    rig.adma_read(table, 5, 1);
    CHECK(rig.r(0x30, 2) == 0x0003 && rig.r(0x32, 2) == 0);
    CHECK(rig.mem(kRam + 0x1000, 0x200) == sector_pattern(5) && rig.mem(kRam + 0x1200, 16) == Bytes(16, 0));
    rig.ack();
    // Three sectors split over two places, the second descriptor ending the table.
    rig.descriptor(table, 0, kRam + 0x2000, 0x400, 0x21);
    rig.descriptor(table, 1, kRam + 0x8000, 0x200, 0x23);
    rig.adma_read(table, 5, 3);
    CHECK(rig.r(0x30, 2) == 0x0003);
    Bytes two = sector_pattern(5);
    const Bytes six = sector_pattern(6);
    two.insert(two.end(), six.begin(), six.end());
    CHECK(rig.mem(kRam + 0x2000, 0x400) == two && rig.mem(kRam + 0x8000, 0x200) == sector_pattern(7));
    rig.ack();
    // A length field of 0 means 0x10000 bytes.
    rig.descriptor(table, 0, kRam + 0x10000, 0, 0x23);
    rig.adma_read(table, 0, 0x80);
    CHECK(rig.r(0x30, 2) == 0x0003 && rig.mem(kRam + 0x10000 + 15 * 512, 512) == sector_pattern(15));
    CHECK(!rig.diag.stopped());
}

// Data for the card, both ways it can go, and the interrupt that says so.
TEST(sdif_writes) {
    HostRig rig;
    rig.select();
    rig.w(0x38, 2, 0x0013);
    CHECK(rig.line.empty());
    // By ADMA2: two sectors, after their count
    CHECK(rig.bus.write_block(kRam + 0x1000, sector_pattern(100)) &&
          rig.bus.write_block(kRam + 0x1200, sector_pattern(101)));
    rig.cmd(23, 2, 0x1A);
    CHECK(rig.line == std::vector<bool>{true});
    rig.ack();
    CHECK(rig.line.size() == 2 && !rig.line[1]);
    rig.descriptor(kRam + 0x400, 0, kRam + 0x1000, 0x400, 0x23);
    rig.w(0x28, 1, 0x10);
    rig.w(0x04, 2, 0x200);
    rig.w(0x06, 2, 2);
    rig.w(0x58, 4, kRam + 0x400);
    rig.w(0x08, 4, 9);
    rig.w(0x0C, 2, 0x23);
    rig.w(0x0E, 2, 25 << 8 | 0x3A);
    CHECK(rig.r(0x30, 2) == 0x0003);
    Bytes seen(1024);
    Bytes both = sector_pattern(100);
    const Bytes second = sector_pattern(101);
    both.insert(both.end(), second.begin(), second.end());
    rig.dev.read(9, 2, seen);
    CHECK(seen == both);
    rig.ack();
    // By the data register: one sector
    rig.w(0x28, 1, 0);
    rig.w(0x06, 2, 1);
    rig.w(0x08, 4, 3);
    rig.w(0x0C, 2, 0);
    rig.w(0x0E, 2, 24 << 8 | 0x3A);
    CHECK(rig.r(0x30, 2) == 0x0011 && (rig.r(0x24, 4) & 0x400));
    rig.ack();
    const Bytes data = sector_pattern(77);
    for (std::size_t n = 0; n < 512; n += 4) {
        CHECK(rig.r(0x30, 2) == 0);
        rig.w(0x20, 4, data[n] | data[n + 1] << 8 | data[n + 2] << 16 | static_cast<std::uint32_t>(data[n + 3]) << 24);
    }
    CHECK(rig.r(0x30, 2) == 0x0002 && !(rig.r(0x24, 4) & 0x400));
    seen.resize(512);
    rig.dev.read(3, 1, seen);
    CHECK(seen == data && !rig.bus.write(kHost + 0x20, 4, 0) && !rig.diag.stopped());
    // A status that is not enabled does not show.
    rig.ack();
    rig.w(0x34, 2, 0);
    CHECK(rig.cmd(13, 0x10000, 0x1A) == 0);
    // Which groups are protected: none
    CardRig card;
    card.select();
    CHECK(card.ok(30, 0).data == Bytes(4, 0));
}

// With a clock, data take the time that the bus needs, and a read that does not go on where
// the last one ended waits for the card first.
TEST(sdif_takes_time) {
    HostRig rig;
    Scheduler scheduler;
    unsigned alarms = 0;
    rig.host->take_time(scheduler, [&] { return scheduler.now(); }, [&] { alarms++; });
    // Without a clock on its pin no card answers: nobody does that.
    {
        HostRig still;
        still.host->take_time(scheduler, [&] { return scheduler.now(); }, [] {});
        still.cmd(0, 0, 0);
        CHECK(still.diag.stopped() && still.diag.report().detail.find("clock") != std::string::npos);
    }
    rig.w(0x2C, 2, 0x0007);  // 48 MHz
    rig.select();
    rig.w(0x28, 1, 0x34);  // 8 bits
    rig.w(0x38, 2, 0x0003);
    const auto interrupt = [&] { return !rig.line.empty() && rig.line.back(); };
    const Addr table = kRam + 0x400;
    // How long the data of a command are on their way, in ns; the status says so meanwhile.
    const auto takes = [&](std::uint32_t busy) {
        CHECK(rig.r(0x30, 2) == 0x0001 && interrupt());
        rig.ack();
        CHECK(!interrupt() && (rig.r(0x24, 4) & 0x307) == busy);
        const Picoseconds from = scheduler.now();
        const Picoseconds left = scheduler.until_next_event();
        CHECK(left != UINT64_MAX);
        scheduler.advance(left - 1);
        CHECK(rig.r(0x30, 2) == 0 && !interrupt());
        scheduler.advance(1);
        CHECK(rig.r(0x30, 2) != 0 && !(rig.r(0x24, 4) & 0x307) && scheduler.until_next_event() == UINT64_MAX);
        return (scheduler.now() - from) / 1000;
    };
    const auto near = [](std::uint64_t ns, std::uint64_t wanted) { return ns >= wanted - 1 && ns <= wanted + 1; };
    // A sector is 512 clocks and 18 for its ends and its checksum
    constexpr std::uint64_t kSector = 11042;
    constexpr std::uint64_t kAccess = 230'000;
    constexpr std::uint64_t kRead = 25'600;  // of the card: 20 MB/s
    rig.descriptor(table, 0, kRam + 0x1000, 0x800, 0x23);
    rig.adma_read(table, 5, 1);
    CHECK(near(takes(0x206), kAccess + kRead) && rig.r(0x30, 2) == 0x0002 && interrupt() && alarms == 1);
    rig.ack();
    rig.adma_read(table, 6, 3);                      // where the last one ended
    CHECK(near(takes(0x206), kAccess + 3 * kRead));  // no sooner for that
    CHECK(rig.mem(kRam + 0x1000, 512) == sector_pattern(6));
    rig.ack();
    rig.adma_read(table, 6, 1);  // and back
    CHECK(near(takes(0x206), kAccess + kRead));
    rig.ack();
    // 4 bits, and 1, at a quarter of the clock
    rig.w(0x2C, 2, 0x0207);
    rig.w(0x28, 1, 0x12);
    rig.adma_read(table, 7, 1);
    CHECK(near(takes(0x206), kAccess + (1024 + 18) * 1000 / 12));
    rig.ack();
    rig.w(0x28, 1, 0x10);
    rig.adma_read(table, 8, 1);
    CHECK(near(takes(0x206), kAccess + (4096 + 18) * 1000 / 12));
    rig.ack();
    rig.w(0x2C, 2, 0x0007);
    rig.w(0x28, 1, 0x30);
    // To the card: only the bus. The data register is free again at once after the last byte.
    rig.w(0x08, 4, 9);
    rig.w(0x0C, 2, 0x03);
    rig.w(0x0E, 2, 24 << 8 | 0x3A);
    CHECK(near(takes(0x106), kSector) && rig.r(0x30, 2) == 0x0002);
    rig.ack();
    rig.w(0x28, 1, 0x20);
    rig.w(0x0C, 2, 0);
    rig.w(0x0E, 2, 24 << 8 | 0x3A);
    CHECK(rig.r(0x30, 2) == 0x0011);
    rig.ack();
    for (unsigned n = 0; n < 128; n++)
        rig.w(0x20, 4, n);
    CHECK(rig.r(0x30, 2) == 0 && (rig.r(0x24, 4) & 0x506) == 0x106);
    CHECK(near(scheduler.until_next_event() / 1000, kSector));
    scheduler.advance(scheduler.until_next_event());
    CHECK(rig.r(0x30, 2) == 0x0002);
    rig.ack();
    // A card that takes time to write, in both ways: 12 MB/s are slower than the bus.
    rig.card.take_time();
    constexpr std::uint64_t kWritten = 42'667;
    rig.w(0x28, 1, 0x30);
    rig.adma_read(table, 9, 1);
    CHECK(near(takes(0x206), kAccess + kRead));
    rig.ack();
    rig.w(0x08, 4, 9);
    rig.w(0x0C, 2, 0x03);
    rig.w(0x0E, 2, 24 << 8 | 0x3A);
    CHECK(near(takes(0x106), kWritten));
    rig.ack();
    rig.w(0x28, 1, 0x20);
    rig.w(0x0C, 2, 0);
    rig.w(0x0E, 2, 24 << 8 | 0x3A);
    rig.ack();
    for (unsigned n = 0; n < 128; n++)
        rig.w(0x20, 4, n);
    CHECK(near(scheduler.until_next_event() / 1000, kWritten));
    scheduler.advance(scheduler.until_next_event());
    rig.ack();
    // By the data register from the card: nothing is there before its time.
    rig.w(0x08, 4, 10);
    rig.w(0x0C, 2, 0x10);
    rig.w(0x0E, 2, 17 << 8 | 0x3A);
    CHECK(!(rig.r(0x24, 4) & 0x800));
    std::uint32_t early = 0;
    CHECK(!rig.bus.read(kHost + 0x20, 4, early));
    takes(0x206);
    CHECK(rig.r(0x30, 2) == 0x0020 && (rig.r(0x24, 4) & 0x800) && rig.r(0x20, 1) == sector_pattern(10)[0]);
    rig.w(0x2F, 1, 4);
    rig.ack();
    // The card can be asked how it is meanwhile, and a reset of the data line gives them up.
    rig.w(0x28, 1, 0x30);
    rig.adma_read(table, 1, 1);
    rig.ack();
    rig.w(0x0C, 2, 0);
    CHECK(rig.cmd(13, 0x10000, 0x1A) == 0x0001 && (rig.r(0x24, 4) & 2));
    rig.ack();
    rig.w(0x2F, 1, 4);
    CHECK(!(rig.r(0x24, 4) & 0x307) && scheduler.until_next_event() == UINT64_MAX && rig.r(0x30, 2) == 0);
    rig.adma_read(table, 1, 1);
    rig.w(0x2F, 1, 1);
    CHECK(!(rig.r(0x24, 4) & 0x307) && scheduler.until_next_event() == UINT64_MAX && !rig.diag.stopped());
    // The same after the card has started again.
    rig.w(0x2C, 2, 0x0007);
    rig.w(0x34, 2, 0xFFFF);
    rig.w(0x36, 2, 0xFFFF);
    rig.select();
    rig.w(0x28, 1, 0x34);
    rig.w(0x38, 2, 0x0003);
    rig.adma_read(table, 2, 1);
    CHECK(near(takes(0x206), kAccess + kRead));
    // A processor that is behind the machine's clock: what is over already comes at once.
    HostRig late;
    late.host->take_time(scheduler, [&] { return scheduler.now() - 900'000'000; }, [] {});
    late.w(0x2C, 2, 0x0007);
    late.select();
    late.w(0x28, 1, 0x34);
    late.descriptor(table, 0, kRam + 0x1000, 0x800, 0x23);
    late.adma_read(table, 5, 1);
    CHECK(scheduler.until_next_event() == 0);
    late.w(0x2F, 1, 1);
    // Any other command while the data lines are taken stops the run.
    HostRig other;
    other.host->take_time(scheduler, [&] { return scheduler.now(); }, [] {});
    other.w(0x2C, 2, 0x0007);
    other.select();
    other.descriptor(table, 0, kRam + 0x1000, 0x800, 0x23);
    other.adma_read(table, 5, 1);
    CHECK(!other.diag.stopped());
    other.cmd(17, 5, 0x3A);
    CHECK(other.diag.stopped() && other.diag.report().detail.find("CMD17: sent while") == 0);
}

TEST(scratch_block_device) {
    const auto base = std::make_shared<MemoryBlockDevice>(8);
    base->write(2, 1, sector_pattern(2));
    ScratchBlockDevice scratch(base);
    scratch.write(3, 1, sector_pattern(30));
    Bytes seen(1024);
    Bytes kept(512);
    scratch.read(2, 2, seen);
    CHECK(Bytes(seen.begin(), seen.begin() + 512) == sector_pattern(2) &&
          Bytes(seen.begin() + 512, seen.end()) == sector_pattern(30));
    base->read(3, 1, kept);
    CHECK(kept == Bytes(512, 0) && scratch.changed_sectors() == 1 && scratch.sector_count() == 8);
}

// With time_commands a command and its answer take their bits: nothing is there before.
TEST(sdif_commands_take_time) {
    HostRig rig;
    Scheduler scheduler;
    unsigned alarms = 0;
    rig.host->take_time(scheduler, [&] { return scheduler.now(); }, [&] { alarms++; });
    rig.host->time_commands();
    rig.w(0x2C, 2, 0x3C07);  // 48 MHz over 120: the 400 kHz at which cards start
    rig.w(0x38, 2, 0xFFFF);
    rig.w(0x3A, 2, 0xFFFF);
    const auto takes = [&](std::uint32_t status) {
        CHECK(rig.r(0x30, 2) == 0 && (rig.r(0x24, 4) & 1) == 1);
        const Picoseconds from = scheduler.now();
        const Picoseconds left = scheduler.until_next_event();
        CHECK(left != UINT64_MAX);
        scheduler.advance(left - 1);
        CHECK(rig.r(0x30, 2) == 0);
        scheduler.advance(1);
        CHECK(rig.r(0x30, 2) == status && !(rig.r(0x24, 4) & 1));
        rig.ack();
        return (scheduler.now() - from) * 2 / 5'000'000;  // clocks
    };
    rig.cmd(0, 0, 0);
    CHECK(takes(1) == 48);  // nobody answers
    rig.cmd(1, 0x40FF8080, 2);
    CHECK(rig.r(0x10, 4) == 0);
    CHECK(takes(1) == 48 + 8 + 48 && rig.r(0x10, 4) == 0xC0FF8080);
    rig.cmd(2, 0, 1);
    CHECK(takes(1) == 48 + 8 + 136);
    rig.cmd(3, 0x10000, 2);
    CHECK(takes(1) == 48 + 8 + 48);
    rig.cmd(7, 0x10000, 2);
    CHECK(takes(1) == 48 + 8 + 48 && alarms == 5);
    // Data begin behind the answer.
    rig.w(0x2C, 2, 0x0007);
    rig.w(0x28, 1, 0x34);
    const Addr table = kRam + 0x400;
    rig.descriptor(table, 0, kRam + 0x1000, 0x200, 0x23);
    const Picoseconds from = scheduler.now();
    rig.adma_read(table, 5, 1);
    CHECK((rig.r(0x24, 4) & 0x307) == 0x207);
    scheduler.advance(scheduler.until_next_event());
    CHECK(rig.r(0x30, 2) == 1 && (rig.r(0x24, 4) & 0x307) == 0x206);
    CHECK((scheduler.now() - from) / 1000 == 104 * 1000 / 48);
    scheduler.advance(scheduler.until_next_event());
    CHECK(rig.r(0x30, 2) == 3 && (scheduler.now() - from) / 1000 == 104 * 1000 / 48 + 230'000 + 25'600);
    rig.ack();
    // By hand to the card: it is asked for with the answer.
    rig.w(0x08, 4, 9);
    rig.w(0x0C, 2, 0);
    rig.w(0x0E, 2, 24 << 8 | 0x3A);
    CHECK(!(rig.r(0x24, 4) & 0x400));
    scheduler.advance(scheduler.until_next_event());
    CHECK(rig.r(0x30, 2) == 0x11 && (rig.r(0x24, 4) & 0x400));
    // Given up, nothing comes any more. Nobody there: 64 clocks later. Two at once: nobody does that.
    rig.w(0x2F, 1, 6);
    rig.ack();
    rig.cmd(13, 0x10000, 2);
    rig.w(0x2F, 1, 2);
    CHECK(scheduler.until_next_event() == UINT64_MAX && !(rig.r(0x24, 4) & 1));
    CHECK(!rig.diag.stopped());
    rig.cmd(13, 0x10000, 2);
    rig.cmd(13, 0x10000, 2);
    CHECK(rig.diag.stopped());
    HostRig empty(false);
    Scheduler alone;
    empty.host->take_time(alone, [&] { return alone.now(); }, [] {});
    empty.host->time_commands();
    empty.w(0x2C, 2, 0x0007);
    empty.cmd(1, 0, 2);
    CHECK(empty.r(0x32, 2) == 0);
    alone.advance(alone.until_next_event());
    CHECK(empty.r(0x32, 2) == 1 && alone.now() / 1000 == 112 * 1000 / 48);
}

TEST(sdif_adma_bad_table) {
    const auto stops = [](const char* text, auto&& prepare, std::uint32_t count) {
        HostRig rig;
        rig.select();
        const Addr table = kRam + 0x400;
        prepare(rig, table);
        rig.adma_read(table, 5, count);
        CHECK(rig.diag.stopped() && rig.diag.report().kind == "sdif");
        CHECK(rig.diag.report().detail.find(text) != std::string::npos);
        // Nothing was delivered anywhere.
        CHECK(rig.mem(kRam + 0x1000, 0x1000) == Bytes(0x1000, 0));
    };
    stops("not memory", [](HostRig& rig, Addr table) { rig.descriptor(table, 0, 0x50000000, 0x200, 0x23); }, 1);
    stops("not memory", [](HostRig& rig, Addr table) { rig.descriptor(table, 0, kRam + 0x1FF00, 0x200, 0x23); }, 1);
    stops(
        "not memory",
        [](HostRig& rig, Addr table) {
            rig.descriptor(table, 0, kRam + 0x1000, 0x200, 0x21);
            rig.descriptor(table, 1, 0xE0000000, 0x200, 0x23);
        },
        2);
    // No valid bit: the table ends before the data does.
    stops("descriptor", [](HostRig& rig, Addr table) { rig.descriptor(table, 0, kRam + 0x1000, 0x200, 0x21); }, 2);
    // The table ends with its "end" bit before the data does.
    stops("shorter", [](HostRig& rig, Addr table) { rig.descriptor(table, 0, kRam + 0x1000, 0x200, 0x23); }, 2);
    // A descriptor kind other than a transfer.
    stops("descriptor", [](HostRig& rig, Addr table) { rig.descriptor(table, 0, kRam + 0x1000, 0x200, 0x33); }, 1);
    // The table itself is not memory.
    {
        HostRig rig;
        rig.select();
        rig.adma_read(0x60000000, 5, 1);
        CHECK(rig.diag.stopped() && rig.diag.report().detail.find("table") != std::string::npos);
    }
    // The host's block count differs from what the card was told.
    {
        HostRig rig;
        rig.select();
        rig.descriptor(kRam + 0x400, 0, kRam + 0x1000, 0x400, 0x23);
        rig.cmd(23, 3, 0x1A);
        rig.ack();
        rig.w(0x28, 1, 0x10);
        rig.w(0x04, 2, 0x200);
        rig.w(0x06, 2, 2);
        rig.w(0x58, 4, kRam + 0x400);
        rig.w(0x08, 4, 5);
        rig.w(0x0C, 2, 0x33);
        rig.w(0x0E, 2, 18 << 8 | 0x3A);
        CHECK(rig.diag.stopped() && rig.diag.report().detail.find("size") != std::string::npos);
    }
}

// A development kit's driver prints all it can read when nobody answers a command.
TEST(sdif_registers_a_driver_prints) {
    HostRig rig;
    rig.w(0x34, 2, 0xFFFF);
    rig.w(0x36, 2, 0xFFFF);
    rig.w(0x3A, 2, 0xFFFF);
    rig.w(0x0C, 2, 0x10);
    CHECK(rig.r(0x0E, 2) == 0 && rig.r(0xFC, 2) == 0);
    rig.w(0x0E, 2, 8 << 8 | 0x1A);  // CMD8 with these checks is nothing this card answers
    CHECK(rig.r(0x0C, 2) == 0x10 && rig.r(0x0E, 2) == (8 << 8 | 0x1A));
    CHECK(rig.r(0x32, 2) == 1 && rig.r(0xFC, 2) == 1);  // the time is over, and it interrupts
    for (const Addr at : {0x2A, 0x2B, 0x54})
        CHECK(rig.r(at, 1) == 0);
    for (const Addr at : {0x3C, 0x50, 0x52, 0x80})
        CHECK(rig.r(at, 2) == 0);
    for (const Addr at : {0x00, 0x40, 0x48})
        CHECK(rig.r(at, 4) == 0);
    rig.w(0x2F, 1, 1);
    CHECK(rig.r(0x0E, 2) == 0 && rig.r(0xFC, 2) == 0);
}

TEST(sdif_unknown_register_stops) {
    const auto faults = [](Addr offset, unsigned size, bool write) {
        HostRig rig;
        std::uint32_t v = 0;
        const bool ok = write ? rig.bus.write(kHost + offset, size, 0) : rig.bus.read(kHost + offset, size, v);
        CHECK(!ok);
    };
    faults(0x00, 4, true);   // the SDMA address
    faults(0x3C, 2, true);   // auto command error status
    faults(0x40, 2, false);  // capabilities in halves
    faults(0xFE, 2, false);  // version
    faults(0x24, 2, false);  // present state in halves
    faults(0x30, 4, false);  // both status words at once
    faults(0x0E, 1, true);
    faults(0x2C, 1, true);
    {
        // What is not modelled stops, naming it: a write that the host takes for a read, SDMA.
        HostRig rig;
        rig.select();
        rig.w(0x04, 2, 0x200);
        rig.w(0x06, 2, 1);
        rig.w(0x08, 4, 5);
        rig.w(0x0C, 2, 0x12);  // direction: from the card
        rig.w(0x0E, 2, 24 << 8 | 0x3A);
        CHECK(rig.diag.stopped() && rig.diag.report().detail.find("the way the data goes") != std::string::npos);
    }
    {
        HostRig rig;
        rig.select();
        rig.w(0x28, 1, 0x00);  // DMA select: SDMA
        rig.w(0x04, 2, 0x200);
        rig.w(0x06, 2, 1);
        rig.w(0x08, 4, 5);
        rig.w(0x0C, 2, 0x13);
        rig.w(0x0E, 2, 17 << 8 | 0x3A);
        CHECK(rig.diag.stopped() && rig.diag.report().kind == "sdif");
    }
}

}  // namespace

}  // namespace vitaemu
