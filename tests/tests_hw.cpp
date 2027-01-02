// Tests of the Cmep's devices on their own, through their registers. None needs firmware.
#include <algorithm>
#include <format>
#include <memory>
#include <string>
#include <vector>

#include "core/bus.h"
#include "core/diagnostics.h"
#include "crypto/crypto.h"
#include "hw/arm/pl310.h"
#include "hw/arm/scu.h"
#include "hw/cmep/bigmac.h"
#include "hw/cmep/cmep_io.h"
#include "hw/cmep/keyring.h"
#include "hw/register_list.h"
#include "hw/soc/cmep_control.h"
#include "hw/soc/ddrc.h"
#include "hw/soc/dma_keyring.h"
#include "hw/soc/gpio.h"
#include "hw/soc/pervasive.h"
#include "hw/soc/soc_timer.h"
#include "hw/soc/uart.h"
#include "machine/cmep_machine.h"
#include "test_util.h"

namespace vitaemu {

namespace {

Bytes ramp(std::size_t n, std::uint8_t first) {
    Bytes b(n);
    for (std::size_t i = 0; i < n; i++)
        b[i] = static_cast<std::uint8_t>(first + i);
    return b;
}
Bytes span_copy(ByteSpan s) { return {s.begin(), s.end()}; }

// ---------------------------------------------------------------- keyring

void commit(Keyring& k, std::uint32_t slot, const std::uint32_t words[8]) {
    auto c = k.control();
    for (unsigned i = 0; i < 8; i++)
        c->write(4 * i, 4, words[i]);
    c->write(0x20, 4, slot);
}

TEST(keyring_initial_flags) {
    const struct {
        std::uint32_t slot, flags;
    } rows[] = {
        {0x000, 0x04420001}, {0x008, 0x049F0001}, {0x010, 0x05020001}, {0x020, 0x061F0001}, {0x030, 0x041F0001},
        {0x080, 0},          {0x100, 0x041F0001}, {0x101, 0x00000001}, {0x140, 0x041F0001}, {0x180, 0},
        {0x200, 0x00020003}, {0x204, 0x006F0003}, {0x206, 0x00AF0003}, {0x20E, 0x001F0003}, {0x212, 0x001F0003},
        {0x218, 0},          {0x300, 0x00020003}, {0x340, 0x012F0003}, {0x344, 0x022F0003}, {0x354, 0x001F0003},
        {0x400, 0x18000001}, {0x480, 0},          {0x500, 0x18000001}, {0x57F, 0x18000001}, {0x580, 0},
        {0x600, 0x10000003}, {0x605, 0x10000003}, {0x608, 0},          {0x700, 0x10000003}, {0x77F, 0x10000003},
        {0x780, 0},          {0x007, 0x04420001}, {0x00F, 0x049F0001}, {0x02F, 0x061F0001}, {0x07F, 0x041F0001},
        {0x13F, 0x00000001}, {0x17F, 0x041F0001}, {0x203, 0x00020003}, {0x20D, 0x00AF0003}, {0x217, 0x001F0003},
        {0x33F, 0x00020003}, {0x343, 0x012F0003}, {0x353, 0x022F0003}, {0x3FF, 0x001F0003}, {0x47F, 0x18000001},
        {0x607, 0x10000003},
    };
    Keyring k;
    for (const auto& r : rows) {
        CHECK(Keyring::initial_flags(r.slot) == r.flags);
        // Until the host has put a fuse or ROM value in, a slot does not claim to hold one.
        CHECK(k.flags(r.slot) == (r.flags & ~keyflag::has_value));
        if (r.flags & keyflag::has_value) {
            k.load(r.slot, Bytes(32, 1));
            CHECK(k.flags(r.slot) == r.flags);
        }
    }
    CHECK(Keyring::initial_flags(0x800) == 0 && Keyring::initial_flags(0xFFFFFFFF) == 0);
}

TEST(keyring_commit) {
    Keyring k;
    auto c = k.control();
    const std::uint32_t words[8] = {0x03020100, 0x07060504, 0x0B0A0908, 0x0F0E0D0C,
                                    0x13121110, 0x17161514, 0x1B1A1918, 0x1F1E1D1C};
    commit(k, 0x516, words);
    CHECK(span_copy(k.value(0x516)) == ramp(32, 0));  // little-endian words
    CHECK(k.flags(0x516) == 0x18000003);              // it now holds a value
    for (unsigned off = 0; off <= 0x28; off += 4)
        CHECK(c->read(off, 4) == 0);  // write-only
    // No "write by Cmep", and a slot that does not exist: nothing happens.
    const Bytes fuse = ramp(32, 0x40);
    k.load(0x204, fuse);
    commit(k, 0x204, words);
    CHECK(span_copy(k.value(0x204)) == fuse);
    commit(k, 0x80, words);
    CHECK(k.flags(0x80) == 0 && span_copy(k.value(0x80)) == Bytes(32, 0));
    // The port keeps its eight words: a commit after writing only word 0 stores the
    // other seven as they were (the loader does this for slot 0x512).
    c->write(0, 4, 0xAABBCCDD);
    c->write(0x20, 4, 0x512);
    Bytes expect = ramp(32, 0);
    expect[0] = 0xDD;
    expect[1] = 0xCC;
    expect[2] = 0xBB;
    expect[3] = 0xAA;
    CHECK(span_copy(k.value(0x512)) == expect);
    // Only the slot number's low 16 bits select.
    CHECK(throws<UnmappedOffset>([&] { c->write(0x30, 4, 0); }));
    CHECK(throws<UnmappedOffset>([&] { c->write(0, 2, 0); }));
    CHECK(throws<UnmappedOffset>([&] { (void)c->read(2, 1); }));
}

TEST(keyring_command) {
    Keyring k;
    auto c = k.control();
    c->write(0x24, 4, 0x1C1F0502);
    CHECK(k.flags(0x502) == 0x00000001);
    // Flags only ever clear.
    c->write(0x24, 4, 0x00000502);
    k.command(0x1C1F0502);
    CHECK(k.flags(0x502) == 0x00000001);
    // The group and master bits cannot be cleared.
    k.load(0x206, Bytes(32, 1));
    c->write(0x24, 4, 0x1FFF0206);
    CHECK(k.flags(0x206) == 0x00A00003);
    c->write(0x24, 4, 0x1C1E0008);
    CHECK(k.flags(0x008) == 0x00810001);
    c->write(0x24, 4, 0x08000501);
    CHECK(k.flags(0x501) == 0x10000001);
    // A command for a slot that does not exist is ignored.
    c->write(0x24, 4, 0x1C1F0080);
    CHECK(k.flags(0x80) == 0);
    // The query answers for the slot selected.
    c->write(0x28, 4, 0x206);
    c->write(0x24, 4, 0x1C1F0503);
    CHECK(c->read(0x2C, 4) == 0x00A00003);
    c->write(0x28, 4, 0x503);
    CHECK(c->read(0x2C, 4) == 0x00000001);
    c->write(0x28, 4, 0x80);
    CHECK(c->read(0x2C, 4) == 0);
}

TEST(keyring_readout) {
    Keyring k;
    auto r = k.readout();
    const std::uint32_t words[8] = {0x03020100, 0x07060504, 0x0B0A0908, 0x0F0E0D0C,
                                    0x13121110, 0x17161514, 0x1B1A1918, 0x1F1E1D1C};
    commit(k, 0x516, words);
    const Addr base = (0x516 - 0x400) * 0x20;
    CHECK(r->read(base, 4) == 0x03020100 && r->read(base + 0x1C, 4) == 0x1F1E1D1C);
    CHECK(r->read(base + 5, 1) == 0x05 && r->read(base + 6, 2) == 0x0706);
    // A read-only slot filled by the host.
    k.load(0x601, ramp(32, 0x80));
    CHECK(r->read((0x601 - 0x400) * 0x20 + 4, 4) == 0x87868584);
    // Without "read by Cmep" the window shows zeros, whatever the slot holds.
    k.command(0x10000516);
    CHECK(r->read(base, 4) == 0 && r->read(base + 5, 1) == 0);
    CHECK(span_copy(k.value(0x516)) == ramp(32, 0));
    // The window is read-only, and has nothing where no slot exists.
    CHECK(throws<UnmappedOffset>([&] { r->write(base, 4, 1); }));
    CHECK(throws<UnmappedOffset>([&] { (void)r->read((0x480 - 0x400) * 0x20, 4); }));
    CHECK(throws<UnmappedOffset>([&] { (void)r->read(base + 0x1E, 4); }));  // would run into the next slot
}

TEST(keyring_resets) {
    Keyring k;
    const std::uint32_t words[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    k.load(0x206, ramp(32, 1));
    commit(k, 0x502, words);
    CHECK(k.store(0x000, ramp(16, 9), keyflag::bigmac_write));
    CHECK(k.flags(0x000) == 0x04420003);
    Bytes padded = ramp(16, 9);
    padded.resize(32, 0);
    CHECK(span_copy(k.value(0x000)) == padded);
    CHECK(!k.store(0x502, ramp(32, 0), keyflag::bigmac_write));  // lacks that flag
    CHECK(!k.store(0x080, ramp(32, 0), keyflag::bigmac_write));
    CHECK(throws<std::invalid_argument>([&] { k.store(0x000, ramp(33, 0), keyflag::bigmac_write); }));
    k.command(0x1C1F0502);
    k.command(0x1C1F0206);
    k.command(0x08000501);
    CHECK((k.flags(0x501) & keyflag::unknown2) == 0);

    k.cmep_reset();
    for (std::uint32_t slot = 0; slot < Keyring::kSlots; slot++) {
        const bool holds = slot == 0x206 || slot == 0x502 || slot == 0x000;
        std::uint32_t expect = (Keyring::initial_flags(slot) & ~keyflag::has_value) | (holds ? keyflag::has_value : 0);
        if (slot == 0x501)
            expect |= keyflag::unknown2;
        CHECK(k.flags(slot) == expect);
    }
    CHECK(span_copy(k.value(0x206)) == ramp(32, 1) && k.value(0x502)[0] == 1 && k.value(0x000)[0] == 9);

    k.power_on();
    for (std::uint32_t slot = 0; slot < Keyring::kSlots; slot++) {
        CHECK(k.flags(slot) == (Keyring::initial_flags(slot) & ~keyflag::has_value));
        CHECK(span_copy(k.value(slot)) == Bytes(32, 0));
    }
}

// ---------------------------------------------------------------- bigmac

constexpr Addr kRam = 0x40000000, kBigmac = 0xE0050000;

struct BigmacRig {
    Bus bus;
    Diagnostics diag;
    Keyring keyring;
    Random random = Random::from_seed(hex("00112233"));
    std::shared_ptr<Ram> ram = std::make_shared<Ram>(0x10000);
    std::shared_ptr<DmaKeyring> dma_keyring = std::make_shared<DmaKeyring>();
    std::vector<std::string> refusals;
    std::shared_ptr<Bigmac> bigmac;

    explicit BigmacRig(bool with_sink = false) {
        if (with_sink) {
            bigmac = std::make_shared<Bigmac>(
                bus, keyring, diag, random,
                [this](const std::string& kind, const std::string& text) { refusals.push_back(kind + ": " + text); });
        } else {
            bigmac = std::make_shared<Bigmac>(bus, keyring, diag, random);
        }
        bus.map_ram(kRam, ram, 0, 0x10000, "ram");
        bus.map_device(kBigmac, 0x300, bigmac);
        bus.map_device(0xE04E0000, 0x1000, dma_keyring);  // DMA controller 5's key slots
        bus.set_observer(&diag);
    }
    void w(Addr offset, std::uint32_t value) { CHECK(bus.write(kBigmac + offset, 4, value)); }
    std::uint32_t r(Addr offset) {
        std::uint32_t value = 0;
        CHECK(bus.read(kBigmac + offset, 4, value));
        return value;
    }
    void put(Addr addr, ByteSpan data) { CHECK(bus.write_block(addr, data)); }
    Bytes get(Addr addr, std::size_t n) const {
        Bytes out(n);
        CHECK(bus.read_block(addr, out));
        return out;
    }
    void external_key(ByteSpan key, unsigned ch = 0) {
        Bytes padded(key.begin(), key.end());
        padded.resize((padded.size() + 3) & ~std::size_t{3}, 0);
        for (std::size_t i = 0; i < padded.size(); i += 4)
            w(0x200 + 0x80 * ch + static_cast<Addr>(i), rd32(padded, i));
    }
    void tag(Addr at, Addr src, Addr dst, std::uint32_t length, std::uint32_t func, Addr next,
             std::uint32_t keyslot = 0, Addr iv = 0) {
        const std::uint32_t words[8] = {src, dst, length, func, keyslot, iv, 0, next};
        for (unsigned n = 0; n < 8; n++)
            CHECK(bus.write(at + 4 * n, 4, words[n]));
    }
    // Sets up a channel as the loaders do, triggers, and returns the status.
    std::uint32_t op(std::uint32_t func, Addr src, Addr dst, std::uint32_t len, std::uint32_t keyslot = 0, Addr iv = 0,
                     unsigned ch = 0) {
        const Addr c = 0x80 * ch;
        w(c + 0x00, src);
        w(c + 0x04, dst);
        w(c + 0x08, len);
        w(c + 0x0C, func);
        w(c + 0x10, keyslot);
        w(c + 0x14, iv);
        w(c + 0x1C, 1);
        return r(c + 0x24);
    }
};

TEST(bigmac_memset_copy) {
    BigmacRig rig;
    rig.put(kRam, ramp(0x100, 1));
    rig.w(0x34, 0x12345678);  // only the low byte fills
    CHECK(rig.op(0x0C, 0, kRam + 0x10, 0x20) == 0);
    Bytes expect = ramp(0x100, 1);
    std::fill(expect.begin() + 0x10, expect.begin() + 0x30, std::uint8_t{0x78});
    CHECK(rig.get(kRam, 0x100) == expect);
    rig.w(0x34, 0);
    CHECK(rig.op(0x208C, 0, kRam + 0x11, 3) == 0);  // unaligned, short
    CHECK(rig.get(kRam + 0x10, 5) == hex("7800000078"));
    CHECK(rig.op(0x2080, kRam + 0x80, kRam + 0x1000, 0x40) == 0);
    CHECK(rig.get(kRam + 0x1000, 0x40) == ramp(0x40, 0x81));
    // The second channel has its own registers.
    rig.w(0x80 + 0x34, 0xAA);
    CHECK(rig.op(0x208C, 0, kRam + 0x2000, 8, 0, 0, 1) == 0);
    CHECK(rig.get(kRam + 0x2000, 8) == Bytes(8, 0xAA));
    CHECK(rig.r(0x04) == kRam + 0x1000 && rig.r(0x84) == kRam + 0x2000 && rig.r(0x08) == 0x40);
    CHECK(rig.r(0x104) == 0);  // nothing is ever seen busy
    CHECK(!rig.diag.stopped());
}

// set_ind_key derives the card key and copies it (function 0x2080) straight into a DMAC5 keyring
// slot, a device -- not RAM. The Bigmac copy must reach it.
TEST(bigmac_copy_to_dma_keyring) {
    BigmacRig rig;
    const Bytes key = ramp(0x20, 0x40);
    rig.put(kRam, key);
    CHECK(rig.op(0x2080, kRam, 0xE04E0000 + 28 * 0x20, 0x20) == 0);  // slot 28
    CHECK(span_copy(rig.dma_keyring->key(28)) == key);
    CHECK(!rig.diag.stopped());
}

// Secure_kernel writes a bit for each channel to the word that says which are busy.
TEST(bigmac_channel_word) {
    BigmacRig rig;
    for (std::uint32_t v : {3u, 1u, 0u, 2u}) {
        rig.w(0x104, v);
        CHECK(rig.r(0x104) == 0 && !rig.diag.stopped());
    }
    rig.w(0x34, 0x55);
    CHECK(rig.op(0x208C, 0, kRam, 8) == 0 && rig.get(kRam, 8) == Bytes(8, 0x55));
    rig.w(0x104, 4);
    CHECK(rig.diag.stopped() && rig.diag.report().kind == "unknown bigmac setting");
    CHECK(rig.diag.report().detail.find("0x00000004") != std::string::npos);
}

TEST(bigmac_aes_vectors) {
    const Bytes pt = hex("00112233445566778899aabbccddeeff");
    const struct {
        const char* key;
        const char* ct;
        std::uint32_t enc, dec;
    } ecb[] = {
        {"000102030405060708090a0b0c0d0e0f", "69c4e0d86a7b0430d8cdb78070b4c55a", 0x2181, 0x2182},  // FIPS-197 C.1
        {"000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f", "8ea2b7ca516745bfeafc49904b496089", 0x2381,
         0x2382},  // C.3
    };
    for (const auto& v : ecb) {
        BigmacRig rig;
        rig.external_key(hex(v.key));
        rig.put(kRam, pt);
        CHECK(rig.op(v.enc, kRam, kRam + 0x100, 16) == 0);
        CHECK(rig.get(kRam + 0x100, 16) == hex(v.ct));
        CHECK(rig.op(v.dec, kRam + 0x100, kRam + 0x200, 16) == 0);
        CHECK(rig.get(kRam + 0x200, 16) == pt);
    }
    // SP 800-38A F.2.1 / F.2.2 and F.2.5 / F.2.6: two blocks, CBC.
    const Bytes cbc_pt = hex("6bc1bee22e409f96e93d7e117393172aae2d8a571e03ac9c9eb76fac45af8e51");
    const Bytes iv = hex("000102030405060708090a0b0c0d0e0f");
    const struct {
        const char* key;
        const char* ct;
        std::uint32_t enc, dec;
    } cbc[] = {
        {"2b7e151628aed2a6abf7158809cf4f3c", "7649abac8119b246cee98e9b12e9197d5086cb9b507219ee95db113a917678b2", 0x2189,
         0x218A},
        {"603deb1015ca71be2b73aef0857d77811f352c073b6108d72d9810a30914dff4",
         "f58c4c04d6e5f1ba779eabfb5f7bfbd69cfc4e967edb808d679f777bc6702c7d", 0x2389, 0x238A},
    };
    for (const auto& v : cbc) {
        BigmacRig rig;
        const Bytes ct = hex(v.ct);
        rig.external_key(hex(v.key));
        rig.put(kRam, cbc_pt);
        rig.put(kRam + 0x400, iv);
        CHECK(rig.op(v.enc, kRam, kRam + 0x100, 32, 0, kRam + 0x400) == 0);
        CHECK(rig.get(kRam + 0x100, 32) == ct);
        // The IV buffer now holds the value the next block would chain from.
        CHECK(rig.get(kRam + 0x400, 16) == Bytes(ct.begin() + 16, ct.end()));
        rig.put(kRam + 0x400, iv);
        CHECK(rig.op(v.dec, kRam + 0x100, kRam + 0x100, 32, 0, kRam + 0x400) == 0);  // in place
        CHECK(rig.get(kRam + 0x100, 32) == cbc_pt);
        CHECK(rig.get(kRam + 0x400, 16) == Bytes(ct.begin() + 16, ct.end()));
        // Chained: one block, then the next with the IV the device left.
        rig.put(kRam + 0x400, iv);
        CHECK(rig.op(v.enc, kRam, kRam + 0x200, 16, 0, kRam + 0x400) == 0);
        CHECK(rig.op(v.enc, kRam + 16, kRam + 0x210, 16, 0, kRam + 0x400) == 0);
        CHECK(rig.get(kRam + 0x200, 32) == ct);
        // A length that is not whole blocks is refused.
        CHECK(rig.op(v.enc, kRam, kRam + 0x300, 20, 0, kRam + 0x400) != 0);
        CHECK(rig.get(kRam + 0x300, 20) == Bytes(20, 0));
        CHECK(!rig.diag.stopped());
    }
}

TEST(bigmac_cmac_vectors) {
    const Bytes m =
        hex("6bc1bee22e409f96e93d7e117393172aae2d8a571e03ac9c9eb76fac45af8e51"
            "30c81c46a35ce411e5fbc1191a0a52eff69f2445df4f9b17ad2b417be66c3710");
    BigmacRig rig;
    rig.put(kRam, m);
    rig.external_key(hex("2b7e151628aed2a6abf7158809cf4f3c"));
    CHECK(rig.op(0x21BB, kRam, kRam + 0x100, 16) == 0);  // RFC 4493 example 2
    CHECK(rig.get(kRam + 0x100, 16) == hex("070a16b46b4d4144f79bdd9dd04a287c"));
    CHECK(rig.op(0x21BB, kRam, kRam + 0x100, 40) == 0);  // example 3
    CHECK(rig.get(kRam + 0x100, 16) == hex("dfa66747de9ae63030ca32611497c827"));
    CHECK(rig.op(0x21BB, kRam, kRam + 0x100, 64) == 0);  // example 4
    CHECK(rig.get(kRam + 0x100, 16) == hex("51f0bebf7e3b9d92fc49741779363cfe"));
    // SP 800-38B, AES-256, one block.
    const Bytes k256 = hex("603deb1015ca71be2b73aef0857d77811f352c073b6108d72d9810a30914dff4");
    rig.external_key(k256);
    CHECK(rig.op(0x23BB, kRam, kRam + 0x100, 16) == 0);
    CHECK(rig.get(kRam + 0x100, 16) == hex("28a7023f452e8f82bd4bf28d8c37c35c"));
    // The same with the key in a slot, as the loader checks an idstorage leaf.
    rig.keyring.load(0x212, k256);
    rig.external_key(Bytes(32, 0));
    CHECK(rig.op(0x33B, kRam, kRam + 0x200, 16, 0x212) == 0);
    CHECK(rig.get(kRam + 0x200, 16) == hex("28a7023f452e8f82bd4bf28d8c37c35c"));
    CHECK(rig.get(kRam + 0x210, 16) == Bytes(16, 0));  // sixteen bytes, no more
    // SP 800-38B, AES-192: one block, and 40 bytes; the second one in pieces as well, the chain between them in memory.
    rig.external_key(hex("8e73b0f7da0e6452c810f32b809079e562f8ead2522c6b7b"));
    CHECK(rig.op(0x22BB, kRam, kRam + 0x100, 16) == 0);
    CHECK(rig.get(kRam + 0x100, 16) == hex("9e99a7bf31e710900662f65e617c5184"));
    CHECK(rig.op(0x22BB, kRam, kRam + 0x100, 40) == 0);
    CHECK(rig.get(kRam + 0x100, 16) == hex("8a1de5be2eb31aad089a82e6ee908b0e"));
    CHECK(rig.op(0x26BB, kRam, kRam + 0x300, 16, 0, kRam + 0x400) == 0 &&
          rig.op(0x2EBB, kRam + 16, kRam + 0x300, 16, 0, kRam + 0x400) == 0);
    CHECK(rig.get(kRam + 0x300, 16) == Bytes(16, 0));
    CHECK(rig.op(0x2ABB, kRam + 32, kRam + 0x300, 8, 0, kRam + 0x400) == 0 &&
          rig.get(kRam + 0x300, 16) == rig.get(kRam + 0x100, 16));
    CHECK(!rig.diag.stopped());
}

// SHA-1 and SHA-224 with their keyed forms: FIPS 180, RFC 2202, RFC 4231. A result in a slot is zeros behind.
TEST(bigmac_other_hashes) {
    BigmacRig rig;
    const auto text = [](const std::string& s) { return Bytes(s.begin(), s.end()); };
    const Addr out = kRam + 0x100;
    rig.put(kRam, text("abc"));
    CHECK(rig.op(0x2083, kRam, out, 3) == 0 &&
          rig.get(out, 24) == hex("a9993e364706816aba3e25717850c26c9cd0d89d00000000"));
    rig.put(out, Bytes(32, 0));
    CHECK(rig.op(0x208B, kRam, out, 3) == 0 &&
          rig.get(out, 32) == hex("23097d223405d8228642a477bda255b32aadbce4bda0b3f7e36c9da700000000"));
    CHECK(rig.op(0x20CB, kRam, out + 0x20, 3) == 0 &&
          rig.get(out + 0x20, 28) == rig.get(out, 28));  // with a hash the bit for DES says nothing
    Bytes key(64, 0);
    key[0] = 'J';
    key[1] = 'e';
    key[2] = 'f';
    key[3] = 'e';
    rig.external_key(key);
    rig.put(kRam, text("what do ya want for nothing?"));
    CHECK(rig.op(0x20A3, kRam, out, 28) == 0 && rig.get(out, 20) == hex("effcdf6ae5eb2fa2d27416d5f184df9c259a7c79"));
    CHECK(rig.op(0x20AB, kRam, out, 28) == 0 &&
          rig.get(out, 28) == hex("a30e01098bc6dbbf45690f3a7e9e6d0f8bbea2a39e6148008fd05e44"));
    // In pieces, with the hash so far in the forty bytes that the loaders have for it
    const Bytes message = ramp(150, 7);
    rig.put(kRam + 0x1000, message);
    for (const std::uint32_t how : {0x03u, 0x0Bu, 0x13u, 0x23u, 0x2Bu, 0x33u}) {
        CHECK(rig.op(0x2080 | how, kRam + 0x1000, out, 150) == 0);
        rig.put(kRam + 0x400, Bytes(48, 0xEE));
        CHECK(rig.op(0x2480 | how, kRam + 0x1000, out + 0x40, 64, 0, kRam + 0x400) == 0);
        const Bytes kept = rig.get(kRam + 0x400, 48);
        CHECK(rd64(kept, 32) == ((how & 0x20) ? 128u : 64u) && rd64(kept, 40) == 0xEEEE'EEEE'EEEE'EEEE);
        // The other channel can go on with it.
        rig.external_key(key, 1);
        CHECK(rig.op(0x2C80 | how, kRam + 0x1040, out + 0x40, 64, 0, kRam + 0x400, 1) == 0);
        CHECK(rig.op(0x2880 | how, kRam + 0x1080, out + 0x40, 22, 0, kRam + 0x400) == 0);
        CHECK(rig.get(out, 20) == rig.get(out + 0x40, 20) && rig.get(out + 0x40, 20) != Bytes(20, 0));
    }
    // Into a slot, and of nothing
    rig.put(kRam, text("abc"));
    CHECK(rig.op(0x10002013, kRam, 0x30, 3) == 0 && rig.op(0x10002003, kRam, 0x30, 3) == 0);
    Bytes slot = hex("a9993e364706816aba3e25717850c26c9cd0d89d");
    slot.resize(32, 0);
    CHECK(span_copy(rig.keyring.value(0x30)) == slot);
    rig.put(out, Bytes(32, 0xEE));
    CHECK(rig.op(0x2003, kRam, out, 0) == 0 && rig.get(out, 21) == hex("0000000000000000000000000000000000000000ee"));
    CHECK(!rig.diag.stopped());
}

// What else goes into a slot: random numbers, the counter mode, and less than a block, which is made up from
// what the engine still has from the block before.
TEST(bigmac_more_into_slots) {
    BigmacRig rig;
    const Bytes key = ramp(32, 0x21);
    const Bytes seed = ramp(32, 0x90);
    rig.external_key(key);
    rig.put(kRam, seed);
    CHECK(rig.op(0x10000004, 0, 0x30, 32) == 0 && span_copy(rig.keyring.value(0x30)) != Bytes(32, 0));
    CHECK(rig.op(0x10000004, 0, 0x30, 8) == 0);
    const Bytes few = span_copy(rig.keyring.value(0x30));
    CHECK(rd64(few, 0) != 0 && Bytes(few.begin() + 8, few.end()) == Bytes(24, 0));
    CHECK(rig.op(0x10000004, 0, 0x30, 33) == 2);
    const Bytes counter = ramp(16, 1);
    rig.put(kRam + 0x400, counter);
    Bytes big(counter.rbegin(), counter.rend());
    for (const unsigned size : {1u, 2u, 3u}) {
        CHECK(rig.op(0x100020A1 | size << 8, kRam, 0x31, 32, 0, kRam + 0x400) == 0);
        CHECK(span_copy(rig.keyring.value(0x31)) == aes_ctr_crypt(ByteSpan(key).first(8 + 8 * size), big, seed));
    }
    // One word of a block: the other three are the last result's.
    CHECK(rig.op(0x2181, kRam, kRam + 0x200, 32) == 0);
    Bytes made = rig.get(kRam + 0x210, 16);
    std::copy_n(seed.begin(), 4, made.begin());
    CHECK(rig.op(0x10002181, kRam, 0x32, 3) == 0);  // sizes go up to whole words
    Bytes expect = aes_ecb_encrypt(ByteSpan(key).first(16), made);
    expect.resize(32, 0);
    CHECK(span_copy(rig.keyring.value(0x32)) == expect);
    CHECK(!rig.diag.stopped());
}

// A list of transfers in memory, as the DMA controllers have them.
TEST(bigmac_chains) {
    BigmacRig rig;
    rig.w(0x34, 0x5A);
    rig.tag(kRam + 0x1000, 0, kRam + 0x100, 16, 0x0C, kRam + 0x1020);
    rig.tag(kRam + 0x1020, kRam + 0x100, kRam + 0x200, 16, 0x1000, 0xFFFFFFFF);
    rig.w(0x20, 0);
    CHECK(rig.get(kRam + 0x100, 16) == Bytes(16, 0));
    rig.w(0x20, kRam + 0x1000);
    CHECK(rig.r(0x24) == 0 && rig.get(kRam + 0x200, 16) == Bytes(16, 0x5A) && rig.r(0x4C) == kRam + 0x1020 &&
          rig.r(0x28) == 1);
    rig.w(0x28, 1);
    CHECK(rig.r(0x28) == 0 && rig.r(0x0C) == 0);
    // What is refused ends it.
    rig.tag(kRam + 0x1000, kRam, kRam + 0x100, 16, 0x101, kRam + 0x1020, 0x30);
    rig.tag(kRam + 0x1020, kRam, kRam + 0x200, 16, 0, 0xFFFFFFFF);
    rig.w(0x20, kRam + 0x1000);
    CHECK(rig.r(0x24) == 2 && rig.r(0x4C) == kRam + 0x1000 && rig.get(kRam + 0x200, 16) == Bytes(16, 0x5A) &&
          !rig.diag.stopped());
    rig.tag(kRam + 0x1000, kRam, kRam + 0x100, 0, 0, kRam + 0x1000);
    rig.w(0x20, kRam + 0x1000);
    CHECK(rig.diag.stopped());
}

// With bus errors on, what nothing answers ends the operation, with the address in the engine's own words.
TEST(bigmac_unanswered) {
    BigmacRig rig;
    rig.bigmac->report_bus_errors();
    CHECK(rig.op(0x2080, kRam + 0xFFF8, kRam, 0x20) == 0x10002);
    CHECK(rig.r(0x118) == kRam + 0x10000 && rig.r(0x11C) == 0x00160201 && rig.r(0x28) == 2);
    CHECK(rig.r(0x40) == kRam + 0xFFF8 && rig.r(0x44) == kRam && rig.r(0x48) == 0x20);
    // The next one is not told before that is cleared.
    CHECK(rig.op(0x208C, 0, 0x50000000, 0x10) == 0x20002 && rig.r(0x118) == kRam + 0x10000);
    rig.w(0x11C, 0);
    CHECK(rig.r(0x11C) == 0);
    CHECK(rig.op(0x208C, 0, 0x50000000, 0x10) == 0x20002 && rig.r(0x118) == 0x50000000 && rig.r(0x11C) == 0x00160101);
    rig.w(0x20, 0x60000000);
    CHECK(rig.r(0x24) == 0x80002 && rig.r(0x4C) == 0x60000000);
    CHECK(rig.op(0x208C, 0, kRam, 0x10) == 0 && !rig.diag.stopped());
}

TEST(bigmac_sha_hmac_vectors) {
    BigmacRig rig;
    const std::string abc = "abc";
    const std::string two = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    const auto text = [](const std::string& s) { return Bytes(s.begin(), s.end()); };
    rig.put(kRam, text(abc));
    CHECK(rig.op(0x2093, kRam, kRam + 0x100, 3) == 0);  // FIPS 180-2 B.1
    CHECK(rig.get(kRam + 0x100, 32) == hex("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
    rig.put(kRam, text(two));
    CHECK(rig.op(0x2093, kRam, kRam + 0x100, 56) == 0);  // B.2
    CHECK(rig.get(kRam + 0x100, 32) == hex("248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"));

    // RFC 4231 cases 1 and 2; the loader writes a 64-byte key, zero-padded.
    Bytes key(64, 0);
    std::fill(key.begin(), key.begin() + 20, std::uint8_t{0x0b});
    rig.external_key(key);
    rig.put(kRam, text("Hi There"));
    CHECK(rig.op(0x20B3, kRam, kRam + 0x100, 8) == 0);
    CHECK(rig.get(kRam + 0x100, 32) == hex("b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7"));
    key.assign(64, 0);
    key[0] = 'J';
    key[1] = 'e';
    key[2] = 'f';
    key[3] = 'e';
    rig.external_key(key);
    rig.put(kRam, text("what do ya want for nothing?"));
    CHECK(rig.op(0x20B3, kRam, kRam + 0x100, 28) == 0);
    CHECK(rig.get(kRam + 0x100, 32) == hex("5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843"));

    // In chunks: first, middle, last. The result is that of the whole message.
    const Bytes message = ramp(150, 7);
    rig.put(kRam + 0x1000, message);
    const Bytes whole = hmac_sha256(key, message);
    const Addr kept = kRam + 0x800;
    CHECK(rig.op(0x24B3, kRam + 0x1000, kRam + 0x100, 64, 0, kept) == 0);
    CHECK(rig.op(0x28B3, kRam + 0x1040, kRam + 0x100, 86, 0, kept) == 0);
    CHECK(rig.get(kRam + 0x100, 32) == whole);
    CHECK(rig.op(0x24B3, kRam + 0x1000, kRam + 0x200, 64, 0, kept) == 0);
    CHECK(rig.op(0x2CB3, kRam + 0x1040, kRam + 0x200, 64, 0, kept) == 0);
    CHECK(rig.op(0x28B3, kRam + 0x1080, kRam + 0x200, 22, 0, kept) == 0);
    CHECK(rig.get(kRam + 0x200, 32) == whole);
    // A plain hash in chunks too.
    CHECK(rig.op(0x2493, kRam + 0x1000, kRam + 0x300, 128, 0, kept) == 0);
    CHECK(rig.op(0x2893, kRam + 0x1080, kRam + 0x300, 22, 0, kept) == 0);
    CHECK(rig.get(kRam + 0x300, 32) == sha256(message));
    // HMAC keyed from a slot uses all 32 bytes of it.
    rig.keyring.load(0x20, ramp(32, 0x50));
    CHECK(rig.op(0x33, kRam + 0x1000, kRam + 0x500, 150, 0x20) == 0);
    CHECK(rig.get(kRam + 0x500, 32) == hmac_sha256(ramp(32, 0x50), message));
    CHECK(!rig.diag.stopped());
}

TEST(bigmac_slot_rules) {
    BigmacRig rig;
    const Bytes k204 = ramp(32, 0x11);
    const Bytes k206 = ramp(32, 0x33);
    const Bytes k216 = ramp(32, 0x55);
    const Bytes seed = ramp(16, 0xA0);
    rig.keyring.load(0x204, k204);
    rig.keyring.load(0x206, k206);
    rig.keyring.load(0x216, k216);
    rig.put(kRam, seed);

    // The derivation the loader uses for the idstorage MAC key: master 0x204 into slot 0.
    CHECK(rig.op(0x10000001, kRam, 0, 16, 0x204) == 0);
    Bytes derived = bigmac_derive_slot(k204, seed);
    CHECK(derived.size() == 16);
    Bytes stored = derived;
    stored.resize(32, 0);
    CHECK(span_copy(rig.keyring.value(0)) == stored && (rig.keyring.flags(0) & keyflag::has_value));
    // Slot 0 then decrypts to memory.
    const Bytes secret = ramp(16, 0xC0);
    rig.put(kRam + 0x100, aes_ecb_encrypt(derived, secret));
    CHECK(rig.op(0x102, kRam + 0x100, kRam + 0x200, 16, 0) == 0);
    CHECK(rig.get(kRam + 0x200, 16) == secret);

    // A master writes only into its own group, and never to memory.
    CHECK(rig.op(0x10000001, kRam, 8, 16, 0x204) != 0);
    CHECK(span_copy(rig.keyring.value(8)) == Bytes(32, 0) && !(rig.keyring.flags(8) & keyflag::has_value));
    CHECK(rig.op(0x301, kRam, kRam + 0x300, 16, 0x206) != 0);
    CHECK(rig.get(kRam + 0x300, 16) == Bytes(16, 0));
    // first_loader's own derivation: 32 bytes of seed under master 0x206 into slot 8.
    rig.put(kRam + 0x40, ramp(32, 0x70));
    CHECK(rig.op(0x10000301, kRam + 0x40, 8, 32, 0x206) == 0);
    CHECK(span_copy(rig.keyring.value(8)) == aes_ecb_encrypt(k206, ramp(32, 0x70)));
    // A master cannot be the destination, nor a slot Bigmac may not write, nor a missing one.
    CHECK(rig.op(0x10000301, kRam + 0x40, 0x207, 32, 0x206) != 0);
    CHECK(rig.op(0x10002181 & ~0x80u, kRam, 0x502, 16, 0x216) != 0);
    CHECK(rig.op(0x10000101, kRam, 0x80, 16, 0x216) != 0);
    CHECK(span_copy(rig.keyring.value(0x502)) == Bytes(32, 0));

    // An ordinary slot key to memory: the loader's SNVS key derivation.
    const Bytes iv = ramp(16, 0xE0);
    const Bytes table = ramp(0x60, 3);
    rig.put(kRam + 0x400, iv);
    rig.put(kRam + 0x500, table);
    CHECK(rig.op(0x2309, kRam + 0x500, kRam + 0x600, 0x60, 0x216, kRam + 0x400) == 0);
    CHECK(rig.get(kRam + 0x600, 0x60) == aes_cbc_encrypt(k216, iv, table));

    // The flag for the operation is needed.
    rig.keyring.command(0x00020216);  // decrypt
    rig.put(kRam + 0x400, iv);
    CHECK(rig.op(0x30A, kRam + 0x600, kRam + 0x700, 0x60, 0x216, kRam + 0x400) != 0);
    CHECK(rig.get(kRam + 0x700, 0x60) == Bytes(0x60, 0));
    CHECK(rig.op(0x2309, kRam + 0x500, kRam + 0x700, 0x10, 0x216, kRam + 0x400) == 0);  // encrypt still allowed
    rig.keyring.command(0x00080212);
    rig.keyring.load(0x212, k216);
    CHECK(rig.op(0x33B, kRam, kRam + 0x800, 16, 0x212) != 0);
    // An empty slot is not a key, and neither is one that does not exist.
    CHECK(rig.op(0x101, kRam, kRam + 0x800, 16, 0x30) != 0);
    CHECK(rig.op(0x101, kRam, kRam + 0x800, 16, 0x80) != 0);
    CHECK(rig.get(kRam + 0x800, 16) == Bytes(16, 0));
    // Refusals are ordinary failures the guest sees, not stops.
    CHECK(!rig.diag.stopped());
}

TEST(bigmac_unknown_stops) {
    for (std::uint32_t func : {0x2141u, 0x2191u, 0x201Bu, 0x01002181u, 0x80002181u, 0x00042181u, 0x2085u, 0x2090u,
                               0x20BBu, 0x2014u, 0x10002080u, 0x1000208Cu, 0x2493u}) {
        BigmacRig rig;
        rig.diag.set_pc(0x800123);
        rig.external_key(ramp(32, 1));
        rig.put(kRam, ramp(32, 9));
        (void)rig.op(func, kRam, kRam + 0x100, 16);
        CHECK(rig.diag.stopped() && rig.diag.report().kind == "unknown bigmac function");
        CHECK(rig.diag.report().pc == 0x800123);
        CHECK(rig.diag.report().detail.find(std::format("{:08x}", func)) != std::string::npos);
        CHECK(rig.get(kRam + 0x100, 32) == Bytes(32, 0));
    }
    {
        // Memory that is not there.
        BigmacRig rig;
        (void)rig.op(0x2080, kRam, 0x50000000, 16);
        CHECK(rig.diag.stopped() && rig.diag.report().kind == "bigmac bus error");
        CHECK(rig.diag.report().detail.find("50000000") != std::string::npos);
    }
    {
        BigmacRig rig;
        (void)rig.op(0x2093, 0x20000000, kRam, 16);
        CHECK(rig.diag.stopped() && rig.diag.report().kind == "bigmac bus error");
    }
    {
        // Above 24 bits a length says how addresses go on.
        BigmacRig rig;
        (void)rig.op(0x2080, kRam, kRam + 0x100, 0x01000010);
        CHECK(rig.diag.stopped() && rig.diag.report().kind == "unknown bigmac function");
    }
    {
        BigmacRig rig;
        CHECK(!rig.bus.read(kBigmac + 0x50, 4, *std::make_unique<std::uint32_t>()));  // no such register
        CHECK(!rig.bus.write(kBigmac + 0x02, 2, 0));
    }
}

// AES-CTR, which decrypts SELF segments. NIST SP 800-38A F.5.1. The device takes the
// counter least significant byte first and leaves the advanced counter behind.
TEST(bigmac_aes_ctr) {
    const Bytes key = hex("2b7e151628aed2a6abf7158809cf4f3c");
    const Bytes counter = hex("f0f1f2f3f4f5f6f7f8f9fafbfcfdfeff");
    const Bytes plain =
        hex("6bc1bee22e409f96e93d7e117393172aae2d8a571e03ac9c9eb76fac45af8e51"
            "30c81c46a35ce411e5fbc1191a0a52eff69f2445df4f9b17ad2b417be66c3710");
    const Bytes cipher =
        hex("874d6191b620e3261bef6864990db6ce9806f66b7970fdff8617187bb9fffdff"
            "5ae4df3edbd5d35e5b4f09020db03eab1e031dda2fbe03d1792170a0f3009cee");
    const auto reversed = [](Bytes b) {
        std::ranges::reverse(b);
        return b;
    };
    const Addr iv = kRam + 0x400;
    const Addr out = kRam + 0x800;
    {
        BigmacRig rig;
        rig.external_key(key);
        rig.put(kRam, plain);
        rig.put(iv, reversed(counter));
        CHECK(rig.op(0x21A1, kRam, out, 64, 0, iv) == 0);
        CHECK(rig.get(out, 64) == cipher);
        CHECK(rig.get(iv, 16) == reversed(hex("f0f1f2f3f4f5f6f7f8f9fafbfcfdff03")));
        // Decrypting is the same operation.
        rig.put(iv, reversed(counter));
        CHECK(rig.op(0x21A2, out, out, 64, 0, iv) == 0);
        CHECK(rig.get(out, 64) == plain);
    }
    {
        // In two pieces, carrying the counter the device left.
        BigmacRig rig;
        rig.external_key(key);
        rig.put(kRam, plain);
        rig.put(iv, reversed(counter));
        CHECK(rig.op(0x21A1, kRam, out, 32, 0, iv) == 0);
        CHECK(rig.get(iv, 16) == reversed(hex("f0f1f2f3f4f5f6f7f8f9fafbfcfdff01")));
        CHECK(rig.op(0x21A1, kRam + 32, out + 32, 32, 0, iv) == 0);
        CHECK(rig.get(out, 64) == cipher);
    }
    {
        // The counter carries across all sixteen bytes.
        BigmacRig rig;
        rig.external_key(key);
        rig.put(kRam, Bytes(32, 0));
        rig.put(iv, Bytes(16, 0xFF));
        CHECK(rig.op(0x21A1, kRam, out, 32, 0, iv) == 0);
        Bytes next(16, 0);
        next[0] = 1;
        CHECK(rig.get(iv, 16) == next);
    }
    {
        // Whole blocks only, where it goes to memory.
        BigmacRig rig;
        rig.external_key(key);
        rig.put(iv, reversed(counter));
        CHECK(rig.op(0x21A1, kRam, out, 20, 0, iv) == 2 && !rig.diag.stopped());
    }
}

// What the stage's review found.
TEST(bigmac_review_fixes) {
    const Bytes k206 = ramp(32, 0x33);
    const Bytes k344 = ramp(32, 0x44);
    const Bytes k20 = ramp(32, 0x55);
    const Bytes k216 = ramp(32, 0x66);
    const Bytes message = ramp(150, 7);
    {
        // CBC into a slot leaves the IV buffer alone: the chaining value is the slot's new content.
        BigmacRig rig;
        rig.keyring.load(0x206, k206);
        rig.put(kRam, ramp(16, 0xA0));
        CHECK(rig.op(0x10000309, kRam, 8, 16, 0x206, kRam + 0x400) == 0);
        CHECK(rig.keyring.flags(8) & keyflag::has_value);
        CHECK(rig.get(kRam + 0x400, 16) == Bytes(16, 0));
    }
    {
        // A hash in pieces is in memory between them. Where its result goes is judged by the last one's key.
        BigmacRig rig(true);
        rig.keyring.load(0x344, k344);
        rig.keyring.load(0x20, k20);
        rig.put(kRam + 0x1000, message);
        rig.external_key(Bytes(64, 0));
        const Addr kept = kRam + 0x800;
        CHECK(rig.op(0x433, kRam + 0x1000, kRam + 0x100, 64, 0x344, kept) == 0);
        CHECK(rig.op(0x833, kRam + 0x1040, kRam + 0x100, 86, 0x344, kept) == 2);  // a master's output, to memory
        CHECK(rig.get(kRam + 0x100, 32) == Bytes(32, 0));
        CHECK(rig.op(0x433, kRam + 0x1000, kRam + 0x200, 64, 0x20, kept) == 0);
        CHECK(rig.op(0x833, kRam + 0x1040, kRam + 0x200, 86, 0x20, kept) == 0);
        CHECK(rig.get(kRam + 0x200, 32) == hmac_sha256(k20, message));
        // Refusals reach whoever is listening, with no values in them.
        CHECK(rig.refusals.size() == 1 && rig.refusals[0].find("bigmac refused: ") == 0);
        CHECK(!rig.diag.stopped());
    }
    {
        // A fuse or ROM slot nobody filled is not a key.
        BigmacRig rig;
        rig.put(kRam, ramp(16, 1));
        CHECK(rig.op(0x102, kRam, kRam + 0x100, 16, 0x300) == 2);
        CHECK(rig.op(0x33B, kRam, kRam + 0x100, 16, 0x212) == 2);
        CHECK(rig.get(kRam + 0x100, 16) == Bytes(16, 0));
    }
    {
        // A slave slot takes values only from its group's master.
        BigmacRig rig;
        rig.keyring.load(0x216, k216);
        rig.external_key(ramp(32, 1));
        rig.put(kRam, ramp(32, 9));
        CHECK(rig.op(0x10002181, kRam, 8, 16) == 2);         // external key
        CHECK(rig.op(0x10002093, kRam, 0x20, 32) == 2);      // no key at all
        CHECK(rig.op(0x10000101, kRam, 0, 16, 0x216) == 2);  // an ordinary slot key
        for (std::uint32_t slot : {0u, 8u, 0x20u}) {
            CHECK(span_copy(rig.keyring.value(slot)) == Bytes(32, 0) &&
                  !(rig.keyring.flags(slot) & keyflag::has_value));
        }
        // A slot in no group takes them.
        CHECK(rig.op(0x10002181, kRam, 0x30, 16) == 0);
        CHECK(rig.op(0x10000101, kRam, 0x31, 16, 0x216) == 0);
        CHECK(rig.op(0x10002093, kRam, 0x32, 32) == 0);
        CHECK(span_copy(rig.keyring.value(0x32)) == sha256(ramp(32, 9)));
    }
    {
        // SHA-256 over nothing gives zeros (docs/hardware/bigmac.md).
        BigmacRig rig;
        rig.put(kRam + 0x100, Bytes(32, 0xEE));
        CHECK(rig.op(0x2093, kRam, kRam + 0x100, 0) == 0);
        CHECK(rig.get(kRam + 0x100, 32) == Bytes(32, 0));
    }
    // What is not modelled or not there stops the run, before any work is done.
    const auto stops = [](const char* kind, std::uint32_t func, Addr src, Addr dst, std::uint32_t len) {
        BigmacRig rig;
        rig.external_key(ramp(32, 1));
        rig.w(0x34, 0x77);
        (void)rig.op(func, src, dst, len);
        CHECK(rig.diag.stopped() && rig.diag.report().kind == kind);
        CHECK(rig.get(kRam, 0x100) == Bytes(0x100, 0) && rig.get(kRam + 0xFF00, 0x100) == Bytes(0x100, 0));
    };
    stops("bigmac bus error", 0x0C, 0, 0x50000000, 0x200000);
    stops("bigmac bus error", 0x0C, 0, kRam, 0xFFFFFF);
    stops("bigmac bus error", 0x04, 0, kRam + 0x8000, 0xF00000);  // random fill running off the end
    stops("bigmac bus error", 0x2080, kRam, kRam + 0xFF00, 0x200);
    stops("bigmac bus error", 0x2080, kRam + 0xFFF0, kRam, 0x20);
    stops("bigmac bus error", 0x2181, kRam + 0xFFF0, kRam, 0x20);
    stops("bigmac bus error", 0x2093, kRam + 0xFFF0, kRam, 0x20);
}

TEST(bigmac_rng_masked) {
    const auto draw = [](const char* seed) {
        BigmacRig rig;
        rig.random = Random::from_seed(hex(seed));
        return std::vector<std::uint32_t>{rig.r(0x3C), rig.r(0x3C), rig.r(0xBC)};
    };
    const auto a = draw("0a0b0c0d");
    const auto b = draw("0a0b0c0d");
    const auto c = draw("0a0b0c0e");
    CHECK(a == b && a != c && a[0] != a[1] && a[1] != a[2]);

    BigmacRig rig;
    std::vector<std::string> lines;
    rig.diag.set_sink([&](const std::string& line) { lines.push_back(line); });
    rig.diag.enable(Channel::Mmio, true);
    rig.diag.mask_range(kBigmac + 0x200, 0x100);
    rig.diag.mask_range(kBigmac + 0x3C, 4);
    rig.diag.mask_range(kBigmac + 0xBC, 4);
    const std::uint32_t word = rig.r(0x3C);
    rig.external_key(hex("deadbeefcafef00d0123456789abcdef"));
    rig.put(kRam, ramp(16, 0));
    CHECK(rig.op(0x2181, kRam, kRam + 0x100, 16) == 0);
    const std::string text = std::format("{:08x}", word);
    CHECK(lines.size() >= 5);
    for (const std::string& line : lines) {
        CHECK(line.find(text) == std::string::npos);
        CHECK(line.find("efbeadde") == std::string::npos && line.find("0df0feca") == std::string::npos);
        CHECK(line.find("67452301") == std::string::npos && line.find("efcdab89") == std::string::npos);
    }
    CHECK(lines[0].find("<masked>") != std::string::npos && lines[1].find("<masked>") != std::string::npos);
    CHECK(rig.r(0x200) == 0);  // the key registers cannot be read back
    // A refusal says why without saying what was in any slot or key.
    rig.diag.enable(Channel::Event, true);
    lines.clear();
    CHECK(rig.op(0x101, kRam, kRam + 0x100, 16, 0x30) != 0);
    bool said = false;
    for (const std::string& line : lines)
        said = said || line.find("bigmac refused") != std::string::npos;
    CHECK(said);
}

// ---------------------------------------------------------------- small devices

struct Events {
    std::vector<std::pair<std::string, std::string>> list;
    EventSink sink() {
        return [this](const std::string& kind, const std::string& text) { list.emplace_back(kind, text); };
    }
};

TEST(pervasive_readback) {
    Diagnostics diag;
    Events ev;
    Pervasive p(diag, ev.sink(), 0x42);
    std::vector<Addr> storage = {0x30,   0x44,   0x50,   0x124,  0x180,  0x194,  0x10A0, 0x1100, 0x1160, 0x1184,
                                 0x1190, 0x2000, 0x20A0, 0x2100, 0x2160, 0x2180, 0x3000, 0x3050, 0x3090, 0x10C00};
    for (Addr o = 0x1120; o <= 0x113C; o += 4)
        storage.push_back(o);
    for (Addr o = 0x2120; o <= 0x213C; o += 4)
        storage.push_back(o);
    for (Addr o = 0x5000; o <= 0x501C; o += 4)
        storage.push_back(o);
    for (Addr o : storage) {
        CHECK(p.read(o, 4) == 0);
        p.write(o, 4, 0xA5A50000 | o);
        CHECK(p.read(o, 4) == (0xA5A50000 | o));
        p.write(o, 4, 1);
        CHECK(p.read(o, 4) == 1);
    }
    // Nothing else is there: a register nobody listed stops the run.
    for (Addr o : {Addr{0x8}, Addr{0x200}, Addr{0x1008}, Addr{0x1140}, Addr{0x211C}, Addr{0x3048}, Addr{0x4018},
                   Addr{0xC4}, Addr{0x5020}, Addr{0x10C04}}) {
        CHECK(throws<UnmappedOffset>([&] { (void)p.read(o, 4); }));
        CHECK(throws<UnmappedOffset>([&] { p.write(o, 4, 1); }));
        CHECK(!p.poke(o, 1));
    }
    CHECK(throws<UnmappedOffset>([&] { (void)p.read(0x30, 2); }));
    CHECK(throws<UnmappedOffset>([&] { p.write(0x31, 1, 0); }));
    CHECK(ev.list.empty() && !diag.stopped());
    p.reset();
    CHECK(p.read(0x124, 4) == 0);
}

TEST(pervasive_pulls_resets) {
    Diagnostics diag;
    Pervasive p(diag, {}, 0x42);
    std::vector<Addr> pulled;
    p.on_block_reset = [&](Addr word) { pulled.push_back(word); };
    const auto said = [&](const std::vector<Addr>& what) { return std::exchange(pulled, {}) == what; };
    p.write(0x1050, 4, 1);
    CHECK(said({0x1050}));
    p.write(0x1050, 4, 1);  // held already
    p.write(0x1050, 4, 0);
    p.write(0x2050, 4, 1);  // its clock
    p.write(0x10A0, 4, 0);
    CHECK(said({}));
    p.write(0x1050, 4, 1);
    p.write(0x1124, 4, 1);
    CHECK(said({0x1050, 0x1124}));
}

TEST(pervasive_live) {
    Diagnostics diag;
    Events ev;
    Pervasive p(diag, ev.sink(), 0x00000042);
    std::vector<unsigned> clocks;
    p.on_cmep_clock = [&](unsigned mhz) { clocks.push_back(mhz); };
    // The revision is read-only.
    CHECK(p.read(0, 4) == 0x42);
    CHECK(throws<UnmappedOffset>([&] { p.write(0, 4, 7); }));
    // The ARM reset word is storage, and a write is an event.
    CHECK(p.poke(0x1000, 0x0001000F));
    CHECK(ev.list.empty() && p.read(0x1000, 4) == 0x0001000F && p.peek(0x1000) == 0x0001000F);
    p.write(0x1000, 4, 0x00010000);
    CHECK(ev.list.size() == 1 && ev.list[0].first == "arm reset" && ev.list[0].second == "0x00010000");
    CHECK(p.read(0x1000, 4) == 0x00010000);
    // The Cmep clock: the low nibble picks the frequency the timer runs at.
    CHECK(p.poke(0x3040, 0x10004) && clocks.empty());
    p.write(0x3040, 4, 0x10006);
    p.write(0x3040, 4, 0x10004);
    CHECK(clocks == (std::vector<unsigned>{111, 56}) && p.read(0x3040, 4) == 0x10004);
    CHECK(!diag.stopped());
    // A setting nobody has seen stops the run rather than guess a frequency.
    p.write(0x3040, 4, 0x10005);
    CHECK(diag.stopped() && diag.report().kind == "unknown clock setting" && clocks.size() == 2);
}

// A pin whose output latch is already high starts driving the moment it becomes an
// output. The syscon's request line is used that way.
TEST(gpio_output_edge_on_direction) {
    Events ev;
    Gpio g(0, ev.sink());
    std::vector<std::pair<unsigned, bool>> out;
    g.on_output = [&](unsigned pin, bool level) { out.emplace_back(pin, level); };
    g.write(0x08, 4, 0x08);  // latch pin 3 high while it is an input
    CHECK(out.empty() && !g.level(3));
    g.write(0x00, 4, 0x08);
    CHECK(out == (std::vector<std::pair<unsigned, bool>>{{3, true}}) && g.level(3));
    g.write(0x00, 4, 0x08);  // no change
    CHECK(out.size() == 1);
    g.write(0x00, 4, 0x00);  // released: nothing drives it, nothing is reported
    CHECK(out.size() == 1);
    // A pin latched low becoming an output is not an edge.
    g.write(0x00, 4, 0x80);
    CHECK(out.size() == 1);
}

TEST(gpio_pins) {
    Events ev;
    Gpio g(0, ev.sink());
    std::vector<std::pair<unsigned, bool>> out;
    g.on_output = [&](unsigned pin, bool level) { out.emplace_back(pin, level); };
    // The loader's init: read direction, acknowledge the five status words, read the modes and masks.
    CHECK(g.read(0x00, 4) == 0);
    for (Addr o = 0x38; o <= 0x48; o += 4)
        g.write(o, 4, g.read(o, 4));
    for (Addr o = 0x14; o <= 0x2C; o += 4)
        CHECK(g.read(o, 4) == (o < 0x1C ? 0 : ~0u));  // every interrupt is masked
    // Pin 7: output, set, read back.
    g.write(0x00, 4, g.read(0x00, 4) | 0x80);
    g.write(0x08, 4, 0x80);
    CHECK(g.read(0x34, 4) == 0x80 && g.read(0x04, 4) == 0x80 && g.is_output(7) && g.level(7));
    // Pin 3 up and down; setting a pin that is already set is not a change.
    g.write(0x00, 4, 0x88);
    g.write(0x08, 4, 0x08);
    g.write(0x08, 4, 0x08);
    g.write(0x0C, 4, 0x08);
    CHECK(out == (std::vector<std::pair<unsigned, bool>>{{7, true}, {3, true}, {3, false}}));
    CHECK(g.read(0x34, 4) == 0x80);
    // A set bit on an input pin drives nothing.
    g.write(0x08, 4, 0x10);
    CHECK(!g.level(4) && out.size() == 3);
    // Input pin 4: an edge latches status only when the pin's interrupt mode asks for it. In
    // mode 0 the status is the pin's level.
    g.set_input(4, true);
    CHECK(g.read(0x04, 4) == 0x90 && g.read(0x38, 4) == 0x10);
    g.set_input(4, false);
    g.write(0x14, 4, 3u << 8);  // two bits a pin: pin 4, mode 3
    CHECK(g.read(0x14, 4) == 0x300);
    g.set_input(4, true);
    CHECK(g.read(0x38, 4) == 0);  // mode 3 is the falling edge
    g.set_input(4, false);
    for (Addr o = 0x38; o <= 0x48; o += 4)
        CHECK(g.read(o, 4) == 0x10);
    for (Addr o = 0x38; o <= 0x48; o += 4)
        g.write(o, 4, 0x10);
    g.write(0x14, 4, 2u << 8);  // mode 2, the rising edge
    g.set_input(4, true);
    CHECK(g.read(0x3C, 4) == 0x10);
    for (Addr o = 0x38; o <= 0x48; o += 4)
        g.write(o, 4, 0x10);
    for (std::uint32_t level_mode : {0u, 1u}) {  // levels latch nothing
        g.write(0x14, 4, level_mode << 8);
        g.set_input(4, false);
        g.set_input(4, true);
        g.set_input(4, level_mode == 1);  // to where it does not ask
        CHECK(g.read(0x38, 4) == 0);
    }
    g.set_input(4, true);
    g.write(0x14, 4, 3u << 8);
    g.set_input(4, false);
    g.set_input(4, false);  // no change, nothing new
    g.write(0x38, 4, 0x10);
    CHECK(g.read(0x38, 4) == 0 && g.read(0x3C, 4) == 0x10);  // write one to clear, per word
    g.write(0x3C, 4, 0xFFFFFFEF);
    CHECK(g.read(0x3C, 4) == 0x10);
    // Masks are storage.
    g.write(0x1C, 4, 0x10);
    CHECK(g.read(0x1C, 4) == 0x10);
    // Progress codes: only on port 0, in bits 16-23.
    CHECK(ev.list.empty());
    g.write(0x0C, 4, 0x00FF0000);
    g.write(0x08, 4, 0x2A << 16);
    CHECK(ev.list.size() == 1 && ev.list[0].first == "progress" && ev.list[0].second == "0x2a");
    Gpio g1(1, ev.sink());
    g1.write(0x08, 4, 0x2B << 16);
    CHECK(ev.list.size() == 1);
    for (Addr o : {Addr{0x30}, Addr{0x4C}, Addr{0x08}, Addr{0x0C}})
        CHECK(throws<UnmappedOffset>([&] { (void)g.read(o, 4); }));
    CHECK(throws<UnmappedOffset>([&] { g.write(0x04, 4, 1); }));
    CHECK(throws<UnmappedOffset>([&] { g.write(0x34, 4, 1); }));
    CHECK(throws<UnmappedOffset>([&] { g.write(0x00, 1, 1); }));
    CHECK(throws<std::out_of_range>([&] { g.set_input(32, true); }));
}

TEST(uart_text) {
    Events ev;
    Uart u(1, ev.sink());
    // The loader's init.
    u.write(0x64, 4, 0x101);
    CHECK(u.read(0x64, 4) == 0);
    const std::pair<Addr, std::uint32_t> init[] = {{0x10, 1}, {0x20, 3}, {0x40, 0}, {0x50, 0x77F},
                                                   {0x30, 0}, {0x60, 0}, {0x04, 1}};
    for (const auto& [o, v] : init) {
        u.write(o, 4, v);
        CHECK(u.read(o, 4) == v);
    }
    for (char c : std::string("abc\r\nd")) {
        CHECK(u.read(0x28, 4) & 0x100);  // ready to send
        u.write(0x70, 4, static_cast<std::uint8_t>(c));
    }
    CHECK(u.text() == "abc\r\nd");
    CHECK(ev.list.size() == 1 && ev.list[0].first == "uart" && ev.list[0].second == "abc");
    u.write(0x70, 4, '\n');
    u.write(0x70, 4, '\n');  // an empty line is not an event
    CHECK(ev.list.size() == 2 && ev.list[1].second == "d");
    // Bytes that are not text are shown escaped, so a line cannot forge another.
    u.write(0x70, 4, 0x1B);
    u.write(0x70, 4, 0x141);  // only the low byte is sent
    u.write(0x70, 4, '\n');
    CHECK(ev.list.size() == 3 && ev.list[2].second == "\\x1bA");
    CHECK(throws<UnmappedOffset>([&] { (void)u.read(0x70, 4); }));  // no receive side
    CHECK(throws<UnmappedOffset>([&] { (void)u.read(0x00, 4); }));
    CHECK(throws<UnmappedOffset>([&] { u.write(0x28, 4, 0); }));
    CHECK(throws<UnmappedOffset>([&] { u.write(0x70, 1, 'x'); }));
}

// The words the ARM side and the Cmep leave for each other.
TEST(mailbox_arm_words) {
    Mailbox m;
    std::vector<bool> line;
    m.on_request_line = [&](bool level) { line.push_back(level); };
    // Cmep to ARM: the Cmep writes, the ARM is told, and the ARM clears what it has taken.
    m.write(0x00, 4, 0x00040101);
    CHECK(m.writes() == std::vector<std::uint32_t>{0x00040101} && m.read(0x00, 4) == 0x00040101);
    m.arm_clear(0x0000FFFF);
    CHECK(m.read(0x00, 4) == 0x00040000 && m.to_arm() == 0x00040000);
    m.arm_clear(0xFFFF0000);
    CHECK(m.read(0x00, 4) == 0 && m.writes().size() == 1);  // clearing is not a Cmep write
    // ARM to Cmep: the word stays until the Cmep clears it by writing ones, and the
    // request line follows the word's valid bit (bit 0).
    CHECK(m.read(0x10, 4) == 0 && line.empty());
    m.arm_post(0x00080901);
    CHECK(m.read(0x10, 4) == 0x00080901 && m.from_arm() == 0x00080901 && line == std::vector<bool>{true});
    m.write(0x10, 4, 0x00000900);  // some of the bits
    CHECK(m.read(0x10, 4) == 0x00080001 && line.size() == 1);
    m.write(0x10, 4, 0xFFFFFFFF);
    CHECK(m.read(0x10, 4) == 0 && line == (std::vector<bool>{true, false}));
    m.write(0x10, 4, 0xFFFFFFFF);  // nothing there: nothing changes
    CHECK(line.size() == 2);
    // A word without the valid bit is held but asks for nothing.
    m.arm_post(0x1F850000);
    CHECK(m.read(0x10, 4) == 0x1F850000 && line.size() == 2);
    // A second post before the first is taken adds to it: SKBL writes an address and
    // then the valid bit, and secure_kernel reads the two together.
    m.arm_post(0x00000001);
    CHECK(m.read(0x10, 4) == 0x1F850001 && line == (std::vector<bool>{true, false, true}));
    m.arm_post(0x00000501);
    CHECK(m.read(0x10, 4) == 0x1F850501 && line.size() == 3);
    // +0x40 takes back the Cmep's word: the kernel writes ones there at boot.
    m.write(0x40, 4, 0xFFFFFFFF);
    CHECK(throws<UnmappedOffset>([&] { m.write(0x40, 4, 0x1); }));
    CHECK(throws<UnmappedOffset>([&] { (void)m.read(0x40, 4); }));
    // Reset: both words empty, the line low.
    m.reset();
    CHECK(m.read(0x00, 4) == 0 && m.read(0x10, 4) == 0 && line.back() == false);
}

// The same two words as the ARM's bus has them.
TEST(mailbox_arm_side) {
    Mailbox m;
    const std::shared_ptr<Device> arm = m.arm_side();
    std::vector<bool> message;
    std::vector<bool> request;
    int posts = 0;
    m.on_message_line = [&](bool level) { message.push_back(level); };
    m.on_request_line = [&](bool level) { request.push_back(level); };
    m.on_arm_post = [&] { posts++; };
    CHECK(arm->read(0x00, 4) == 0 && arm->read(0x10, 4) == 0);
    // The Cmep's word: the message line is high while it holds anything. The ARM clears
    // the bits it writes as ones.
    m.write(0x00, 4, 0x00040101);
    CHECK(arm->read(0x00, 4) == 0x00040101 && message == std::vector<bool>{true});
    arm->write(0x00, 4, 0x0000FFFF);
    CHECK(m.to_arm() == 0x00040000 && m.writes().size() == 1 && message.size() == 1);
    arm->write(0x00, 4, 0x00040000);
    CHECK(m.to_arm() == 0 && message == (std::vector<bool>{true, false}));
    m.set_to_arm(1);
    m.cmep_reset();
    CHECK(message == (std::vector<bool>{true, false, true, false}));
    // Its own word: a write sets bits.
    CHECK(posts == 0 && request.empty());
    arm->write(0x10, 4, 0x40128000);
    CHECK(posts == 1 && request.empty() && m.read(0x10, 4) == 0x40128000);
    arm->write(0x10, 4, 1);
    CHECK(posts == 2 && request == std::vector<bool>{true} && arm->read(0x10, 4) == 0x40128001);
    m.write(0x10, 4, 0xFFFFFFFF);
    CHECK(arm->read(0x10, 4) == 0 && posts == 2);
    // Nothing else is known on this side.
    for (Addr o : {0x40u, 0x60u}) {
        CHECK(throws<UnmappedOffset>([&] { (void)arm->read(o, 4); }));
        CHECK(throws<UnmappedOffset>([&] { arm->write(o, 4, 0xFFFFFFFF); }));
    }
    CHECK(throws<UnmappedOffset>([&] { (void)arm->read(0, 2); }));
    CHECK(throws<UnmappedOffset>([&] { arm->write(0x10, 1, 1); }));
}

// The second pair, +0x04 and +0x14: what secure_kernel and the kernel's module loader
// talk over. Both lines are high while their word holds anything.
TEST(mailbox_second_word) {
    Mailbox m;
    const std::shared_ptr<Device> arm = m.arm_side();
    std::vector<bool> message;
    std::vector<bool> request;
    std::vector<bool> first;
    int posts = 0;
    m.on_arm_post = [&] { posts++; };
    m.on_second_message_line = [&](bool level) { message.push_back(level); };
    m.on_second_request_line = [&](bool level) { request.push_back(level); };
    m.on_message_line = m.on_request_line = [&](bool level) { first.push_back(level); };
    m.write(0x04, 4, 0x8001);
    CHECK(m.read(0x04, 4) == 0x8001 && arm->read(0x04, 4) == 0x8001 && message == std::vector<bool>{true});
    m.write(0x04, 4, 0x0003);  // the Cmep replaces its word
    CHECK(arm->read(0x04, 4) == 3 && message.size() == 1);
    arm->write(0x04, 4, 1);  // the ARM clears what it has taken
    CHECK(m.second_to_arm() == 2 && message.size() == 1);
    arm->write(0x04, 4, 2);
    CHECK(m.second_to_arm() == 0 && message == (std::vector<bool>{true, false}));
    arm->write(0x14, 4, 0x40100000);  // any bit asks, not only bit 0
    CHECK(request == std::vector<bool>{true} && m.read(0x14, 4) == 0x40100000 && posts == 1);
    arm->write(0x14, 4, 1);        // the ARM's writes add up
    m.write(0x14, 4, 0x40100000);  // only what the Cmep has read goes
    CHECK(arm->read(0x14, 4) == 1 && request.size() == 1);
    m.write(0x14, 4, 1);
    CHECK(m.second_from_arm() == 0 && request == (std::vector<bool>{true, false}));
    // Each side can take back what it wrote.
    m.write(0x04, 4, 7);
    m.write(0x44, 4, 5);
    CHECK(m.second_to_arm() == 2 && message.back());
    m.write(0x44, 4, 0xFFFFFFFF);
    arm->write(0x14, 4, 7);
    arm->write(0x54, 4, 5);
    CHECK(m.second_from_arm() == 2 && request.back());
    arm->write(0x54, 4, 0xFFFFFFFF);
    CHECK(m.second_to_arm() == 0 && m.second_from_arm() == 0 && !message.back() && !request.back());
    CHECK(first.empty() && m.writes().empty());
    m.write(0x00, 4, 0x101);
    m.write(0x40, 4, 0xFFFFFFFF);
    CHECK(m.to_arm() == 0 && first == (std::vector<bool>{true, false}) && m.writes().size() == 1);

    // A Cmep reset takes the Cmep's word and leaves the ARM's.
    m.write(0x04, 4, 1);
    arm->write(0x14, 4, 0x40001);
    m.cmep_reset();
    CHECK(m.second_to_arm() == 0 && !message.back() && m.second_from_arm() == 0x40001 && request.back());
    m.reset();
    CHECK(m.second_from_arm() == 0 && !request.back());
}

// The third and fourth pair are cleared at start and not used. Anything else stops.
TEST(mailbox_unused_words) {
    Mailbox m;
    const std::shared_ptr<Device> arm = m.arm_side();
    const auto refused = [](Device& d, Addr o, std::uint32_t v) {
        CHECK(throws<UnmappedOffset>([&] { d.write(o, 4, v); }));
    };
    for (Addr o : {0x48u, 0x4Cu}) {
        m.write(o, 4, 0xFFFFFFFF);
        refused(m, o, 1);
        refused(*arm, o, 0xFFFFFFFF);
    }
    for (Addr o : {0x58u, 0x5Cu}) {
        arm->write(o, 4, 0xFFFFFFFF);
        refused(*arm, o, 0);
        refused(m, o, 0xFFFFFFFF);
    }
    for (Addr o : {0x18u, 0x1Cu}) {
        arm->write(o, 4, 0);
        refused(*arm, o, 1);
        refused(m, o, 0);
    }
    for (Addr o : {0x08u, 0x0Cu}) {
        refused(m, o, 0);
        refused(*arm, o, 0);
    }
    for (Addr o : {0x40u, 0x44u, 0x50u})
        refused(*arm, o, 0xFFFFFFFF);
    for (Addr o : {0x50u, 0x54u})
        refused(m, o, 0xFFFFFFFF);
    for (Addr o : {0x08u, 0x0Cu, 0x18u, 0x1Cu, 0x40u, 0x44u, 0x48u, 0x4Cu, 0x50u, 0x54u, 0x58u, 0x5Cu}) {
        CHECK(throws<UnmappedOffset>([&] { (void)m.read(o, 4); }));
        CHECK(throws<UnmappedOffset>([&] { (void)arm->read(o, 4); }));
    }
    for (unsigned size : {1u, 2u}) {
        CHECK(throws<UnmappedOffset>([&] { (void)m.read(0x04, size); }));
        CHECK(throws<UnmappedOffset>([&] { arm->write(0x14, size, 1); }));
    }
}

// 0xE0010000 from the ARM's side: the Cmep's reset and its boot status.
TEST(cmep_control_registers) {
    Diagnostics diag;
    std::uint32_t status = 5;
    CmepControl c(diag, [&] { return status; });
    std::vector<bool> held;
    c.on_reset = [&](bool level) { held.push_back(level); };
    CHECK(c.read(0, 4) == 0 && c.read(4, 4) == 5);
    c.write(0, 4, 0);  // not held: nothing to let go
    CHECK(held.empty());
    c.write(0, 4, 1);
    CHECK(c.read(0, 4) == 1 && held == std::vector<bool>{true});
    c.write(0, 4, 0);
    CHECK(c.read(0, 4) == 0 && held == (std::vector<bool>{true, false}));
    status = 0x80000005;
    CHECK(c.read(4, 4) == 0x80000005);
    CHECK(throws<UnmappedOffset>([&] { c.write(4, 4, 0); }));
    CHECK(throws<UnmappedOffset>([&] { (void)c.read(8, 4); }));
    CHECK(throws<UnmappedOffset>([&] { (void)c.read(0, 1); }));
    CHECK(!diag.stopped());
    c.write(0, 4, 3);
    CHECK(diag.stopped() && diag.report().kind == "unknown reset setting" && held.size() == 2);
    CHECK(diag.report().detail.find("0x00000003") != std::string::npos);
}

constexpr Picoseconds kUs = 1'000'000;

struct TimerRig {
    Diagnostics diag;
    Scheduler scheduler;
    Picoseconds ahead = 0;  // of the scheduler's clock: where the processor that asks is
    SocTimer t;
    std::vector<std::pair<Picoseconds, bool>> line;
    int alarms = 0;
    explicit TimerRig(SocTimer::Kind kind)
        : t(kind == SocTimer::Kind::Long ? "long timer 5" : "word timer 7", kind, diag, scheduler,
            [this] { return scheduler.now() + ahead; }) {
        t.on_interrupt = [this](bool level) { line.emplace_back(scheduler.now(), level); };
        t.on_alarm_set = [this] { alarms++; };
    }
    void w(Addr offset, std::uint32_t value) { t.write(offset, 4, value); }
    void limit(std::uint64_t value) {
        w(0x08, static_cast<std::uint32_t>(value));
        w(0x0C, static_cast<std::uint32_t>(value >> 32));
    }
    std::uint64_t count() { return std::uint64_t{t.read(4, 4)} << 32 | t.read(0, 4); }
};
constexpr std::uint32_t kLongStop = 0x2F345008, kLongRun = 0x2F34500D, kWordRun = 0xDD00000D, kFrameStop = 0x00200000,
                        kFrameRun = 0x0020001D;

TEST(soc_timer_counts) {
    TimerRig rig(SocTimer::Kind::Long);
    SocTimer& t = rig.t;
    CHECK(std::string(t.name()) == "long timer 5" && rig.count() == 0);
    rig.scheduler.advance(5 * kUs + 7);
    rig.w(0x1C, kLongStop);
    rig.w(0, 0xFFFFFFFE);
    rig.w(4, 6);
    rig.limit(~std::uint64_t{0});
    rig.scheduler.advance(100 * kUs);
    CHECK(rig.count() == 0x6FFFFFFFE);  // stopped: it stands
    rig.w(0x1C, kLongRun);
    rig.scheduler.advance(kUs - 1);
    CHECK(rig.count() == 0x6FFFFFFFE);
    rig.scheduler.advance(1);
    CHECK(rig.count() == 0x6FFFFFFFF);
    // Started again, or given a limit, in the middle of a count: not a moment is lost.
    for (int i = 0; i < 10; ++i) {
        rig.scheduler.advance(kUs / 10);
        rig.w(0x1C, kLongRun);
        rig.w(0x08, 0xFFFFFFFF);
    }
    CHECK(rig.count() == 0x700000000);  // into the high word
    rig.w(0x1C, kLongStop);
    rig.scheduler.advance(10 * kUs);
    CHECK(rig.count() == 0x700000000);
    // Another processor may be a little behind the one that started it: no count yet,
    // not an enormous one.
    rig.ahead = 3 * kUs;
    rig.w(0x1C, kLongRun);
    rig.ahead = 0;
    CHECK(rig.count() == 0x700000000);
    CHECK(rig.alarms == 0 && rig.scheduler.until_next_event() == UINT64_MAX && rig.line.empty());
    // What nobody has read, and what it does not have.
    for (Addr o : {0x10u, 0x14u, 0x20u})
        CHECK(throws<UnmappedOffset>([&] { (void)t.read(o, 4); }));
    CHECK(t.read(0x1C, 4) == kLongRun && t.read(0x08, 4) == 0xFFFFFFFF && t.read(0x0C, 4) == 0xFFFFFFFF &&
          t.read(0x18, 4) == 0);
    CHECK(throws<UnmappedOffset>([&] { t.write(0x20, 4, 0); }) && throws<UnmappedOffset>([&] { t.write(0x02, 4, 0); }));
    CHECK(throws<UnmappedOffset>([&] { (void)t.read(0, 2); }) && throws<UnmappedOffset>([&] { t.write(0x1C, 1, 0); }));
    t.reset();
    CHECK(rig.count() == 0 && !rig.diag.stopped());

    TimerRig word(SocTimer::Kind::Word);
    word.w(0x00, 0xFFFFFFFF);
    word.w(0x04, 0xFFFFFFFE);
    word.w(0x08, kWordRun);
    word.scheduler.advance(3 * kUs);
    CHECK(word.t.read(0x04, 4) == 1 && word.line.empty());
    for (Addr o : {0x0Cu, 0x10u, 0x18u})
        CHECK(throws<UnmappedOffset>([&] { (void)word.t.read(o, 4); }));
    CHECK(word.t.read(0x00, 4) == 0xFFFFFFFF && word.t.read(0x08, 4) == kWordRun);
    for (Addr o : {0x10u, 0x18u, 0x1Cu})
        CHECK(throws<UnmappedOffset>([&] { word.t.write(o, 4, 0); }));
    word.w(0x08, 0);
    word.w(0x08, kFrameRun);  // 27 counts in a microsecond
    word.scheduler.advance(kUs);
    CHECK(word.t.read(0x04, 4) == 28 && !word.diag.stopped());
}

TEST(soc_timer_interrupts) {
    TimerRig rig(SocTimer::Kind::Long);
    rig.limit(~std::uint64_t{0});
    rig.w(0x1C, kLongRun);
    rig.scheduler.advance(10 * kUs + 5);
    // One count after the limit; the limit is taken while it counts, half by half.
    rig.limit(100);
    CHECK(rig.alarms > 0 && rig.scheduler.until_next_event() == 91 * kUs - 5);
    rig.scheduler.advance(200 * kUs);
    CHECK(rig.line == (std::vector<std::pair<Picoseconds, bool>>{{101 * kUs, true}}));
    // The status stays until bit 1 is written; that lowers the line and is no new alarm.
    rig.w(0x18, 1);
    CHECK(rig.line.size() == 1);
    rig.w(0x18, 2);
    CHECK(rig.line.size() == 2 && !rig.line[1].second && rig.scheduler.until_next_event() == UINT64_MAX);
    // A limit in the past: nothing. One that is changed before it is due counts alone.
    rig.limit(150);
    CHECK(rig.scheduler.until_next_event() == UINT64_MAX);
    rig.limit(300);
    rig.limit(400);
    rig.scheduler.advance(150 * kUs);
    CHECK(rig.line.size() == 2);
    // Stopped, it is not due.
    rig.w(0x1C, kLongStop);
    rig.scheduler.advance(1000 * kUs);
    CHECK(rig.line.size() == 2 && rig.count() == 360);
    rig.w(0x1C, kLongRun);
    rig.ahead = 0;
    rig.scheduler.advance(41 * kUs);
    CHECK(rig.line.size() == 3 && rig.line[2].second);
    rig.t.reset();
    CHECK(rig.line.size() == 4 && !rig.line[3].second);

    // Set by a processor that is ahead of the clock.
    TimerRig ahead(SocTimer::Kind::Word);
    ahead.ahead = 500;
    ahead.w(0x00, 200'000);
    ahead.w(0x04, 0);
    ahead.w(0x08, kWordRun);
    ahead.scheduler.advance(kUs * 300'000);
    CHECK(ahead.line == (std::vector<std::pair<Picoseconds, bool>>{{200'001 * kUs + 500, true}}));

    // The one that repeats: 450450 counts of 27 MHz are 16683333 and a third nanoseconds, and
    // the third is not lost.
    TimerRig frame(SocTimer::Kind::Word);
    frame.w(0x08, kFrameStop);
    frame.w(0x00, 450'450);
    frame.w(0x08, kFrameRun);
    for (int i = 0; i < 3; ++i) {
        frame.scheduler.advance(16'684 * kUs);
        frame.w(0x14, 3);
    }
    CHECK(frame.line.size() == 6 && frame.line[0].first == 16'683'333'334 && frame.line[4].first == 50'050'000'000);
    CHECK(frame.t.read(0x04, 4) == 27 * 2 && !frame.diag.stopped());
}

// Every clock, by a millisecond of it, with and without the divider; and those that are none.
TEST(soc_timer_clocks) {
    struct Clock {
        std::uint32_t control;
        std::uint32_t counts;
    };
    for (const Clock& c : {Clock{0x00000001, 222'000},
                           {0x05000001, 37'000},
                           {0x00100001, 37'000},
                           {0x24100001, 1'000},
                           {0x00200001, 27'000},
                           {0xFF200001, 105},
                           {0x00300001, 48'000},
                           {0x00300701, 48'000},
                           {0x2F300001, 1'000},
                           {0x00200101, 0},
                           {0x00200601, 0},
                           {0x00200701, 0},
                           {0x00600001, 0},
                           {0x00700001, 0},
                           {0x00A0000D, 0},
                           {0x00F0001D, 0}}) {
        TimerRig word(SocTimer::Kind::Word);
        TimerRig wide(SocTimer::Kind::Long);
        word.w(0x00, 0);
        wide.limit(0);
        word.w(0x04, 5);
        wide.w(0x00, 5);
        word.w(0x08, c.control);
        wide.w(0x1C, c.control);
        CHECK(c.counts || word.scheduler.until_next_event() == UINT64_MAX);
        word.scheduler.advance(1'000 * kUs);
        wide.scheduler.advance(1'000 * kUs);
        CHECK(word.t.read(0x04, 4) == 5 + c.counts && wide.count() == 5 + c.counts);
        CHECK(!word.diag.stopped() && !wide.diag.stopped() && word.line.empty() && wide.line.empty());
    }
    // The displays' and the audio clock are there and not modelled.
    for (const std::uint32_t control :
         {0x00200201u, 0x00200301u, 0x00200401u, 0x00200501u, 0x00400001u, 0x00500001u, 0x00800001u, 0x00900001u}) {
        TimerRig word(SocTimer::Kind::Word);
        word.w(0x08, control & ~1u);
        CHECK(!word.diag.stopped());
        word.w(0x08, control);
        CHECK(word.diag.stopped() && word.diag.report().kind == "unknown timer setting");
    }
}

// The ways the kernel's own timers go: again from 0 at the limit, and full.
TEST(soc_timer_modes) {
    TimerRig again(SocTimer::Kind::Word);
    again.w(0x00, 100);
    again.w(0x08, 0x2F30001D);  // 48 MHz by 48: a count each microsecond
    again.scheduler.advance(100 * kUs - 1);
    CHECK(again.line.empty() && again.t.read(0x04, 4) == 99);
    again.scheduler.advance(1);
    CHECK(again.line.size() == 1 && again.t.read(0x04, 4) == 0 && again.t.read(0x14, 4) != 0);
    again.w(0x14, 3);
    again.scheduler.advance(150 * kUs);
    CHECK(again.line.size() == 3 && again.t.read(0x04, 4) == 50 && !again.diag.stopped());

    TimerRig full(SocTimer::Kind::Word);
    full.w(0x04, 0xFFFFFFF6);
    full.w(0x08, 0x2F300003);
    full.scheduler.advance(10 * kUs - 1);
    CHECK(full.line.empty());
    full.scheduler.advance(1);
    CHECK(full.line.size() == 1 && full.t.read(0x04, 4) == 0 && !full.diag.stopped());
    full.w(0x14, 3);
    full.scheduler.advance((1ull << 32) * kUs - 1);  // and again, a round later
    CHECK(full.line.size() == 2);
    full.scheduler.advance(1);
    CHECK(full.line.size() == 3 && full.line[2].second);

    // A long one that repeats, given another limit on its way: the count goes on from where it is.
    TimerRig wide(SocTimer::Kind::Long);
    wide.limit(0x1'0000'0002);
    wide.w(0x00, 0xFFFFFFFF);
    wide.w(0x1C, 0x2F30001D);
    wide.scheduler.advance(3 * kUs - 1);
    CHECK(wide.line.empty() && wide.count() == 0x1'0000'0001);
    wide.scheduler.advance(1);
    CHECK(wide.line.size() == 1 && wide.count() == 0);
    wide.w(0x18, 2);
    wide.scheduler.advance(30 * kUs);
    wide.limit(50);
    wide.scheduler.advance(20 * kUs - 1);
    CHECK(wide.line.size() == 2 && wide.count() == 49);
    wide.scheduler.advance(1);
    CHECK(wide.line.size() == 3 && wide.count() == 0 && !wide.diag.stopped());
    // Stopped on its way it keeps its count, and goes on with it.
    wide.w(0x18, 2);
    wide.scheduler.advance(10 * kUs);
    wide.w(0x1C, 0x2F30001C);
    wide.scheduler.advance(100 * kUs);
    CHECK(wide.count() == 10 && wide.line.size() == 4);
    wide.w(0x1C, 0x2F30001D);
    wide.scheduler.advance(39 * kUs);
    CHECK(wide.count() == 49 && wide.line.size() == 4);
    wide.scheduler.advance(kUs);
    CHECK(wide.line.size() == 5);
}

// A pin's interrupt: on its edge, through the mask, and away once it is cleared.
TEST(gpio_interrupts) {
    Events ev;
    Gpio g(0, ev.sink());
    std::vector<std::pair<unsigned, bool>> lines;
    g.on_interrupt = [&](unsigned word, bool level) { lines.emplace_back(word, level); };
    g.write(0x14, 4, 2u << (2 * 4));  // pin 4: a rising edge
    g.set_input(4, true);
    CHECK(lines.empty());
    g.write(0x20, 4, ~0x10u);
    CHECK((lines == std::vector<std::pair<unsigned, bool>>{{1, true}}));
    g.write(0x3C, 4, 0x10);
    CHECK(lines.size() == 2 && lines[1] == std::make_pair(1u, false));
    g.set_input(4, false);
    CHECK(lines.size() == 2);
    g.set_input(4, true);
    CHECK(lines.size() == 3 && lines[2].second);
}

// A pin's interrupt can also ask for as long as the pin is high, or low.
TEST(gpio_level_interrupts) {
    Events ev;
    Gpio g(0, ev.sink());
    std::vector<bool> lines;
    g.on_interrupt = [&](unsigned word, bool level) {
        word == 0 ? lines.push_back(level) : throw std::runtime_error("another word");
    };
    g.write(0x14, 4, 1u << (2 * 14));  // pin 13: high, pin 14: low
    g.set_input(14, true);
    g.write(0x1C, 4, ~(3u << 13));
    CHECK(lines.empty() && g.read(0x38, 4) == 0);
    g.set_input(13, true);
    CHECK(lines == std::vector<bool>{true} && g.read(0x38, 4) == 1u << 13);
    g.write(0x38, 4, 1u << 13);  // the pin still asks
    CHECK(lines == std::vector<bool>{true} && g.read(0x38, 4) == 1u << 13);
    g.set_input(13, false);
    CHECK((lines == std::vector<bool>{true, false}) && g.read(0x38, 4) == 0);
    g.set_input(14, false);
    CHECK((lines == std::vector<bool>{true, false, true}) && g.read(0x38, 4) == 1u << 14);
    g.write(0x14, 4, 0);  // now the pin is to be high
    CHECK((lines == std::vector<bool>{true, false, true, false}));
}

// The GPU's driver starts its timer again after a sleep and does not set the limit, which
// the reset has cleared: it is back at 0 when its 32 bits are, and not at every count.
TEST(soc_timer_repeats_without_limit) {
    TimerRig word(SocTimer::Kind::Word);
    word.w(0x04, 0);
    word.w(0x08, kFrameRun);
    CHECK(!word.diag.stopped());
    word.scheduler.advance(159'000'000 * kUs);  // 2^32 counts at 27 MHz are 159.07 s
    CHECK(word.line.empty() && word.t.read(4, 4) == 159'000'000ull * 27);
    word.scheduler.advance(100'000 * kUs);
    CHECK(word.line.size() == 1 && word.line[0].second && word.t.read(4, 4) == 159'100'000ull * 27 - (1ull << 32));
    TimerRig wide(SocTimer::Kind::Long);
    wide.w(0x1C, kFrameRun);
    CHECK(!wide.diag.stopped() && wide.scheduler.until_next_event() == UINT64_MAX);
}

TEST(soc_timer_unknown_settings) {
    const auto stops = [](SocTimer::Kind kind, const std::function<void(TimerRig&)>& f) {
        TimerRig rig(kind);
        f(rig);
        return rig.diag.stopped() && rig.diag.report().kind == "unknown timer setting" &&
               rig.diag.report().detail.starts_with(rig.t.name());
    };
    constexpr auto Long = SocTimer::Kind::Long;
    constexpr auto Word = SocTimer::Kind::Word;
    CHECK(stops(Long, [](TimerRig& r) { r.w(0x1C, 0x2F34500F); }));
    CHECK(stops(Long, [](TimerRig& r) {
        r.w(0x1C, kLongRun);
        r.w(0x00, 0);
    }));
    CHECK(stops(Long, [](TimerRig& r) { r.w(0x10, 1); }));
    CHECK(stops(Long, [](TimerRig& r) { r.w(0x18, 4); }));
    CHECK(stops(Word, [](TimerRig& r) { r.w(0x08, 5); }));           // one of the two bits of the limit
    CHECK(stops(Word, [](TimerRig& r) { r.w(0x08, 0x00400001); }));  // a clock that is not known
    CHECK(!stops(Word, [](TimerRig& r) { r.w(0x08, 1); }));          // counts, and never interrupts
    CHECK(stops(Word, [](TimerRig& r) {
        r.w(0x08, kWordRun);
        r.w(0x04, 0);
    }));
    CHECK(stops(Word, [](TimerRig& r) { r.w(0x0C, 1); }));
    CHECK(stops(Long, [](TimerRig& r) { r.w(0x14, 1); }));
    CHECK(stops(Word, [](TimerRig& r) { r.w(0x08, 0x20); }) && stops(Word, [](TimerRig& r) { r.w(0x08, 0x40); }));
    // What the kernel clears at its start is taken.
    CHECK(!stops(Long, [](TimerRig& r) {
        for (Addr o : {0x00, 0x04, 0x08, 0x0C, 0x10, 0x14, 0x1C})
            r.w(o, 0);
        r.w(0x18, 3);
    }));
    CHECK(!stops(Word, [](TimerRig& r) {
        for (Addr o : {0x00, 0x04, 0x08, 0x0C})
            r.w(o, 0);
        r.w(0x14, 3);
    }));
}

TEST(cmep_io_words) {
    Mailbox m;
    CHECK(m.read(0, 4) == 0);
    m.write(0, 4, 1);
    m.write(0, 4, m.read(0, 4) | 0x604);
    CHECK(m.read(0, 4) == 0x605 && m.to_arm() == 0x605);
    for (Addr o = 4; o < 0x50; o += 4) {
        if (o == 0x04 || o == 0x10 || o == 0x14 || o == 0x40 || o == 0x44)
            continue;
        CHECK(throws<UnmappedOffset>([&] { (void)m.read(o, 4); }));
        CHECK(throws<UnmappedOffset>([&] { m.write(o, 4, 0); }));
    }
    CHECK(throws<UnmappedOffset>([&] { (void)m.read(0x10, 2); }));
    CHECK(throws<UnmappedOffset>([&] { m.write(0x12, 4, 0); }));

    BootStatus b;
    b.set(5);
    CHECK(b.read(4, 4) == 5);
    CHECK(throws<UnmappedOffset>([&] { b.write(4, 4, 0); }));
    CHECK(throws<UnmappedOffset>([&] { (void)b.read(0, 4); }));

    StatusBlock s;
    s.write(0x00, 4, 0x00030003);
    s.write(0x04, 4, 0);
    CHECK(s.read(0x00, 4) == 0x00030003 && s.read(0x04, 4) == 0);
    CHECK(s.read(0x20, 4) == 0);
    s.set_bignum_done(1);
    CHECK(s.read(0x20, 4) == 1);
    s.write(0x20, 4, 0);
    CHECK(s.read(0x20, 4) == 1);
    s.write(0x20, 4, 1);
    CHECK(s.read(0x20, 4) == 0);
    for (unsigned i = 0; i < 16; i++) {
        s.write(0x100 + 4 * i, 4, 0xC0DE0000 + i);
        CHECK(s.read(0x100 + 4 * i, 4) == 0);  // write-only
        CHECK(s.key_words()[i] == 0xC0DE0000 + i);
    }
    CHECK(throws<UnmappedOffset>([&] { (void)s.read(0x08, 4); }));
    CHECK(throws<UnmappedOffset>([&] { s.write(0x140, 4, 0); }));

    EmmcEngine e;
    e.write(0x08, 4, 0x020E020F);
    e.write(0x00, 4, 0);
    e.write(0x00, 4, 1);
    e.write(0x14, 4, 6);
    CHECK(e.read(0x08, 4) == 0x020E020F && e.read(0x00, 4) == 1 && e.read(0x14, 4) == 6);
    CHECK(e.key_slots() == 0x020E020F && e.control() == 1 && e.mode() == 6);
    CHECK(throws<UnmappedOffset>([&] { (void)e.read(0x0C, 4); }));
    CHECK(throws<UnmappedOffset>([&] { e.write(0x10, 4, 0); }));
}

// ---------------------------------------------------------------- DDR controller

TEST(ddrc_table_readback) {
    Ddrc d;
    // Every register second_loader's tables write (sl/ddrc.c) holds what was written.
    std::vector<Addr> regs = {0x0000, 0x8030, 0x8038, 0x8040, 0x8048, 0x8050, 0x8058, 0x8060, 0x8068, 0x8070,
                              0x8088, 0x8090, 0x8098, 0x80B0, 0x80C8, 0x80E0, 0x80E8, 0x80F0, 0x8140, 0x8150,
                              0x8158, 0x8160, 0x8168, 0x8178, 0x8180, 0x81A0, 0x81A8, 0x81B0, 0x81B8, 0x8200,
                              0x8208, 0x8210, 0x8218, 0x8220, 0x8228, 0x8230, 0x8238, 0x8260, 0x83B0, 0x83B4};
    for (Addr o = 0x20; o <= 0x90; o += 0x10) {
        regs.push_back(o);
        regs.push_back(o + 4);
    }
    CHECK(regs.size() == 56);
    for (Addr o : regs) {
        CHECK(d.read(o, 4) == 0);
        d.write(o, 4, 0x5A000000 | o);
        CHECK(d.read(o, 4) == (0x5A000000 | o));
    }
    d.reset();
    for (Addr o : regs)
        CHECK(d.read(o, 4) == 0);
}

TEST(ddrc_channel_states) {
    Ddrc d;
    CHECK(d.read(0x8020, 4) == 0);
    // Cold boot: command 2 on every channel, and every status nibble reads 2.
    for (unsigned ch = 0; ch < 4; ch++)
        d.write(0x8000 + 8 * ch, 1, 2);
    CHECK(d.read(0x8020, 4) == 0x2222);
    // One channel at a time.
    d.write(0x8008, 1, 1);
    CHECK(d.read(0x8020, 4) == 0x2212 && d.channel_state(1) == 1 && d.channel_state(0) == 2);
    for (unsigned ch = 0; ch < 4; ch++)
        d.write(0x8000 + 8 * ch, 1, 1);
    CHECK(d.read(0x8020, 4) == 0x1111);
    // Resume: command 5 leads to state 4.
    d.write(0x8018, 1, 5);
    CHECK(d.read(0x8020, 4) == 0x4111);
    // So does 4, which the kernel gives before the console sleeps or restarts.
    d.write(0x8010, 4, 4);
    CHECK(d.read(0x8020, 4) == 0x4411);
    d.write(0x8010, 4, 1);
    // A command that nobody gives is not modelled, and the state is unchanged.
    for (std::uint32_t command : {0u, 3u, 6u, 7u, 8u})
        CHECK(throws<UnmappedOffset>([&] { d.write(0x8000, 1, command); }));
    CHECK(d.read(0x8020, 4) == 0x4111);
    // The command registers are write-only; the status is a word.
    CHECK(throws<UnmappedOffset>([&] { (void)d.read(0x8000, 1); }));
    CHECK(throws<UnmappedOffset>([&] { (void)d.read(0x8020, 1); }));
    CHECK(throws<UnmappedOffset>([&] { d.write(0x8020, 4, 0); }));
    d.reset();
    CHECK(d.read(0x8020, 4) == 0);
}

TEST(ddrc_mode_registers) {
    Ddrc d;
    // Reading: write the register number, read it back with the value in bits 15:8.
    d.write(0x8120, 4, 5);
    CHECK(d.read(0x8120, 4) == 0x0105);  // vendor 1
    d.write(0x8120, 4, 8);
    CHECK(d.read(0x8120, 4) == 0x1408);  // S4 SDRAM, density code 5
    // With four channels that is the loader's configuration 1 and a gigabyte
    // (sl/ddrc.c:273-340): what the machine has.
    const std::uint32_t mr8 = d.read(0x8120, 4) >> 8;
    CHECK((mr8 & 3) == 0 && ((mr8 & 0x3C) >> 2) == 5 && 4u * (0x800000u << ((mr8 & 0x3C) >> 2)) == 1024u * 1024 * 1024);
    CHECK(MachineOptions{}.dram_bytes == std::size_t{4} * (0x800000u << ((mr8 & 0x3C) >> 2)));
    // Every channel answers the same.
    for (unsigned ch = 0; ch < 4; ch++) {
        d.write(0x8120 + 8 * ch, 4, 5);
        CHECK((d.read(0x8120 + 8 * ch, 4) >> 8) == 1);
    }
    // A mode register nobody is known to read is not made up.
    d.write(0x8120, 4, 4);
    CHECK(throws<UnmappedOffset>([&] { (void)d.read(0x8120, 4); }));
    // Writing: value in bits 15:8, register number in the low byte; kept per channel.
    CHECK(d.mode_register(0, 2) == -1);
    d.write(0x8100, 4, (3u << 8) | 2);
    d.write(0x8118, 4, (4u << 8) | 3);
    CHECK(d.mode_register(0, 2) == 3 && d.mode_register(3, 3) == 4 && d.mode_register(1, 2) == -1);
    CHECK(throws<UnmappedOffset>([&] { (void)d.read(0x8100, 4); }));
    // Another part.
    Ddrc other(0x03, 0x18);
    other.write(0x8120, 4, 5);
    CHECK(other.read(0x8120, 4) == 0x0305);
    other.write(0x8120, 4, 8);
    CHECK(other.read(0x8120, 4) == 0x1808);
    d.reset();
    CHECK(d.mode_register(0, 2) == -1);
}

TEST(ddrc_unknown_register_stops) {
    Ddrc d;
    for (Addr o : {Addr{0x0004}, Addr{0x0028}, Addr{0x00A0}, Addr{0x8028}, Addr{0x8080}, Addr{0x8148}, Addr{0x8300},
                   Addr{0x83B8}, Addr{0x9000}, Addr{0x8031}}) {
        CHECK(throws<UnmappedOffset>([&] { (void)d.read(o, 4); }));
        CHECK(throws<UnmappedOffset>([&] { d.write(o, 4, 1); }));
    }
    CHECK(throws<UnmappedOffset>([&] { (void)d.read(0x8030, 2); }));
    CHECK(throws<UnmappedOffset>([&] { d.write(0x8030, 1, 0); }));
}

TEST(pervasive_bus_idle_handshake) {
    Diagnostics diag;
    Events ev;
    Pervasive p(diag, ev.sink(), 0x42);
    // 0xC0 reads 1 until 1 is written to it, then 0 (sl/pervasive_clk.c, the ARM clock sequence).
    CHECK(p.read(0xC0, 4) == 1 && p.read(0xC0, 4) == 1);
    p.write(0xC0, 4, 0);
    CHECK(p.read(0xC0, 4) == 1);
    p.write(0xC0, 4, 1);
    CHECK(p.read(0xC0, 4) == 0 && p.read(0xC0, 4) == 0);
    p.reset();
    CHECK(p.read(0xC0, 4) == 1);
    // The DSP's reset and gate, beside the ARM's.
    for (Addr o : {Addr{0x1004}, Addr{0x2004}}) {
        p.write(o, 4, 1);
        CHECK(p.read(o, 4) == 1);
    }
    // Voltage calibration words: read-only, zero ("not calibrated": the loader then
    // leaves the rails alone).
    for (Addr o = 0x4000; o <= 0x4014; o += 4)
        CHECK(p.read(o, 4) == 0);
    for (Addr o = 0x40A4; o <= 0x40AC; o += 4)
        CHECK(p.read(o, 4) == 0);
    CHECK(throws<UnmappedOffset>([&] { p.write(0x4008, 4, 1); }));
    CHECK(throws<UnmappedOffset>([&] { (void)p.read(0x4018, 4); }));
    CHECK(throws<UnmappedOffset>([&] { (void)p.read(0x40A0, 4); }));
    CHECK(throws<UnmappedOffset>([&] { (void)p.read(0x40B0, 4); }));
    CHECK(ev.list.empty() && !diag.stopped());
}

TEST(emmc_engine_status_reads_zero) {
    EmmcEngine e;
    // +4 bit 0 must read 0 for the loader to go on (sl/boot.c:216); it is read-only.
    CHECK(e.read(0x04, 4) == 0);
    CHECK(throws<UnmappedOffset>([&] { e.write(0x04, 4, 1); }));
    e.write(0x00, 4, 1);
    CHECK(e.read(0x04, 4) == 0);
}

// The snoop control unit: the five words SKBL's reset code touches, and nothing else.
TEST(scu_registers) {
    Scu scu;
    CHECK(std::string(scu.name()) == "scu");
    for (Addr o : {Addr{0x00}, Addr{0x30}, Addr{0x50}, Addr{0x54}}) {
        CHECK(scu.read(o, 4) == (o == 0x50 ? 0xFu : 0u));
        scu.write(o, 4, 0xA5A50000 | o);
        CHECK(scu.read(o, 4) == (0xA5A50000 | o));
    }
    scu.write(0x0C, 4, 0xFFFF);  // write only
    CHECK(scu.read(0x0C, 4) == 0);
    // The reset code's sequence: off, invalidate, access for every core, erratum bit, on.
    scu.reset();
    scu.write(0x00, 4, 0);
    scu.write(0x0C, 4, 0xFFFFFFFF);
    scu.write(0x50, 4, scu.read(0x50, 4) | 0xF);
    scu.write(0x54, 4, scu.read(0x54, 4) | 0xFFF);
    scu.write(0x30, 4, scu.read(0x30, 4) | 1);
    scu.write(0x00, 4, scu.read(0x00, 4) | 0x61);
    CHECK(scu.read(0x00, 4) == 0x61 && scu.read(0x50, 4) == 0xF && scu.read(0x54, 4) == 0xFFF &&
          scu.read(0x30, 4) == 1);
    for (Addr o : {Addr{0x10}, Addr{0x2C}, Addr{0x34}, Addr{0x40}, Addr{0x44}, Addr{0x58}, Addr{0xFC}}) {
        CHECK(throws<UnmappedOffset>([&] { (void)scu.read(o, 4); }));
        CHECK(throws<UnmappedOffset>([&] { scu.write(o, 4, 1); }));
    }
    CHECK(throws<UnmappedOffset>([&] { (void)scu.read(0x00, 2); }));
    CHECK(throws<UnmappedOffset>([&] { scu.write(0x00, 2, 0); }));
    CHECK(throws<UnmappedOffset>([&] { (void)scu.read(0x01, 4); }));
    // Every register can be reached by the byte.
    scu.write(0x55, 1, 0xA5);
    CHECK(scu.read(0x54, 4) == 0xA5FF && scu.read(0x55, 1) == 0xA5 && scu.read(0x54, 1) == 0xFF);
    scu.reset();
    CHECK(scu.read(0x00, 4) == 0 && scu.read(0x54, 4) == 0);
}

// What the cores are: four, each with first caches of 32 KB, and which of them take part in coherency. And what
// they say of their power.
TEST(scu_cores) {
    Scu scu;
    CHECK(scu.read(0x04, 4) == 0x5503);
    scu.coherent_cores = [] { return 0b1011u; };
    CHECK(scu.read(0x04, 4) == 0x55B3 && scu.read(0x04, 1) == 0xB3 && scu.read(0x05, 1) == 0x55);
    CHECK(throws<UnmappedOffset>([&] { scu.write(0x04, 4, 0); }));
    CHECK(scu.read(0x08, 4) == 0);
    scu.write(0x08 + 2, 1, 0xFF);  // core 2 is about to be off
    scu.write(0x08 + 3, 1, 2);
    CHECK(scu.read(0x08, 4) == 0x0203'0000 && scu.read(0x08 + 2, 1) == 3);
    scu.write(0x08, 4, 0xFFFF'FFFF);
    CHECK(scu.read(0x08, 4) == 0x0303'0303);
    scu.reset();
    CHECK(scu.read(0x08, 4) == 0);
}

// The level 2 cache controller as SKBL sets it up.
TEST(pl310_registers) {
    Pl310 l2;
    CHECK(std::string(l2.name()) == "pl310");
    // Which controller it is: read-only.
    CHECK(l2.read(0x000, 4) == 0x410000C7);
    CHECK(throws<UnmappedOffset>([&] { l2.write(0x000, 4, 0); }));
    for (Addr o : {Addr{0x100}, Addr{0x104}, Addr{0x108}, Addr{0x10C}, Addr{0xF60}, Addr{0xF80}}) {
        CHECK(l2.read(o, 4) == 0);
        l2.write(o, 4, 0x5A000000 | o);
        CHECK(l2.read(o, 4) == (0x5A000000 | o));
    }
    // Sync, invalidate a line, invalidate by way, clean a line, clean and invalidate by
    // way: done as soon as they are asked for.
    for (Addr o : {Addr{0x730}, Addr{0x770}, Addr{0x77C}, Addr{0x7B0}, Addr{0x7B8}, Addr{0x7BC}, Addr{0x7F0},
                   Addr{0x7F8}, Addr{0x7FC}}) {
        l2.write(o, 4, 0xFFFF);
        CHECK(l2.read(o, 4) == 0);
    }
    for (Addr o :
         {Addr{0x004}, Addr{0x0FC}, Addr{0x110}, Addr{0x734}, Addr{0x7F4}, Addr{0xC00}, Addr{0xF40}, Addr{0xFFC}}) {
        CHECK(throws<UnmappedOffset>([&] { (void)l2.read(o, 4); }));
        CHECK(throws<UnmappedOffset>([&] { l2.write(o, 4, 0); }));
    }
    CHECK(throws<UnmappedOffset>([&] { (void)l2.read(0x100, 2); }));
    CHECK(throws<UnmappedOffset>([&] { l2.write(0x100, 1, 0); }));
    CHECK(throws<UnmappedOffset>([&] { (void)l2.read(0x101, 4); }));
    // The event counters as ScePamgr uses them. There is nothing to count.
    l2.write(0x200, 4, 0);
    l2.write(0x208, 4, l2.read(0x208, 4) | 0x08);
    l2.write(0x204, 4, l2.read(0x204, 4) | 0x3C);
    l2.write(0x210, 4, 7);
    l2.write(0x20C, 4, 8);
    CHECK(l2.read(0x208, 4) == 0x08 && l2.read(0x204, 4) == 0x3C && l2.read(0x210, 4) == 7 && l2.read(0x20C, 4) == 8);
    l2.write(0x200, 4, 1);
    l2.write(0x210, 4, 9);  // not while they count
    CHECK(l2.read(0x200, 4) == 1 && l2.read(0x210, 4) == 7);
    l2.write(0x200, 4, 3);
    CHECK(l2.read(0x200, 4) == 1 && l2.read(0x210, 4) == 0 && l2.read(0x20C, 4) == 8);
    l2.write(0x200, 4, 4);
    CHECK(l2.read(0x200, 4) == 0 && l2.read(0x20C, 4) == 0);
    CHECK(throws<UnmappedOffset>([&] { l2.write(0x200, 4, 8); }) &&
          throws<UnmappedOffset>([&] { l2.write(0x208, 4, 0x40); }));
    l2.reset();
    CHECK(l2.read(0x100, 4) == 0 && l2.read(0x104, 4) == 0 && l2.read(0x208, 4) == 0);
}

// The ways that nothing new goes to. Only the first of the eight pairs is there if masters cannot be told apart, and
// whether they can is not known of the console: the others may be cleared.
TEST(pl310_lockdown) {
    Pl310 l2;
    std::uint32_t data = 0;
    std::uint32_t code = 0;
    l2.on_lock = [&](std::uint32_t for_data, std::uint32_t for_code) {
        data = for_data;
        code = for_code;
    };
    l2.write(0x900, 4, 0xABCD'00F0);
    CHECK(l2.read(0x900, 4) == 0xF0 && l2.read(0x904, 4) == 0 && data == 0xF0 && code == 0);
    l2.write(0x904, 4, 0xFFFF);
    CHECK(l2.read(0x904, 4) == 0xFFFF && data == 0xF0 && code == 0xFFFF);
    for (Addr o = 0x908; o < 0x940; o += 4) {
        l2.write(o, 4, 0);
        CHECK(throws<UnmappedOffset>([&] { l2.write(o, 4, 1); }) &&
              throws<UnmappedOffset>([&] { (void)l2.read(o, 4); }));
    }
    CHECK(throws<UnmappedOffset>([&] { l2.write(0x940, 4, 0); }));
    l2.reset();
    CHECK(l2.read(0x900, 4) == 0 && data == 0 && code == 0);
}

// Of its interrupts only the counters' can come; which one of the console's it is, is not known.
TEST(pl310_interrupts) {
    Pl310 l2;
    std::uint64_t hits = 0;
    l2.count = [&](unsigned event) { return event == 2 ? hits : 0; };
    constexpr Addr kMask = 0x214;
    constexpr Addr kMasked = 0x218;
    constexpr Addr kRaw = 0x21C;
    constexpr Addr kClear = 0x220;
    const auto counts = [&](std::uint32_t when, std::uint32_t from) {
        l2.write(0x200, 4, 0);
        l2.write(0x210, 4, from);
        l2.write(0x208, 4, 2 << 2 | when);
        l2.write(0x200, 4, 1);
        l2.write(kClear, 4, 0x1FF);
    };
    l2.write(kMask, 4, 0xFFFF'FFFE);
    CHECK(l2.read(kMask, 4) == 0x1FE && l2.read(kMasked, 4) == 0 && l2.read(kRaw, 4) == 0);
    CHECK(throws<UnmappedOffset>([&] { l2.write(kMask, 4, 1); }) && l2.read(kMask, 4) == 0x1FE);
    counts(1, 0);  // as it counts
    CHECK(l2.read(kRaw, 4) == 0);
    hits++;
    CHECK(l2.read(kRaw, 4) == 1 && l2.read(kMasked, 4) == 0);
    l2.write(kClear, 4, 0x1FE);
    CHECK(l2.read(kRaw, 4) == 1);
    l2.write(kClear, 4, 1);
    CHECK(l2.read(kRaw, 4) == 0);
    counts(2, 0xFFFF'FFFE);  // as it is at its end and is to count on
    hits++;
    CHECK(l2.read(kRaw, 4) == 0 && l2.read(0x210, 4) == 0xFFFF'FFFF);
    hits++;
    CHECK(l2.read(kRaw, 4) == 1 && l2.read(0x210, 4) == 0xFFFF'FFFF);
    for (const std::uint32_t never : {0u, 3u}) {
        counts(never, 0xFFFF'FFFF);
        hits++;
        CHECK(l2.read(kRaw, 4) == 0);
    }
    for (Addr o : {kMasked, kRaw})
        CHECK(throws<UnmappedOffset>([&] { l2.write(o, 4, 0); }));
    CHECK(throws<UnmappedOffset>([&] { (void)l2.read(kClear, 4); }));
    counts(1, 0);
    hits++;
    l2.reset();
    CHECK(l2.read(kRaw, 4) == 0 && l2.read(kMask, 4) == 0);
}

TEST(register_list_kinds) {
    using Kind = RegisterList::Kind;
    RegisterList list("some block", {{0x10, Kind::ReadWrite}, {0x14, Kind::WriteOnly}});
    CHECK(std::string(list.name()) == "some block");
    CHECK(list.read(0x10, 4) == 0 && list.peek(0x10) == 0 && list.peek(0x14) == 0);
    list.write(0x10, 4, 0x12345678);
    list.write(0x14, 4, 0x9ABCDEF0);
    CHECK(list.read(0x10, 4) == 0x12345678 && list.peek(0x14) == 0x9ABCDEF0);
    CHECK(throws<UnmappedOffset>([&] { (void)list.read(0x14, 4); }));  // nobody has seen what it reads as
    for (Addr o : {Addr{0x0C}, Addr{0x11}, Addr{0x18}}) {
        CHECK(throws<UnmappedOffset>([&] { (void)list.read(o, 4); }));
        CHECK(throws<UnmappedOffset>([&] { list.write(o, 4, 1); }));
    }
    for (unsigned size : {1u, 2u}) {
        CHECK(throws<UnmappedOffset>([&] { (void)list.read(0x10, size); }));
        CHECK(throws<UnmappedOffset>([&] { list.write(0x10, size, 1); }));
    }
    CHECK(list.read(0x10, 4) == 0x12345678);
    list.reset();
    CHECK(list.read(0x10, 4) == 0 && list.peek(0x14) == 0);
}

// The two bus operations SKBL starts and waits for, in its order.
TEST(pervasive_bus_operations) {
    Diagnostics diag;
    Events ev;
    Pervasive p(diag, ev.sink(), 0x42);
    p.write(0xC0, 4, 1);  // second_loader has been here
    CHECK(p.read(0xC0, 4) == 0);
    for (const auto& [start, done] : {std::pair<Addr, std::uint32_t>{0x5C, 8}, {0x60, 0x10}}) {
        CHECK(p.read(start, 4) == 0);
        p.write(start, 4, 1);
        CHECK(p.read(start, 4) == 0);  // finished
        CHECK(p.read(0xC0, 4) == done);
        p.write(0xC0, 4, 0x18 & ~done);  // only the bits written with one go
        CHECK(p.read(0xC0, 4) == done);
        p.write(0xC0, 4, done);
        CHECK(p.read(0xC0, 4) == 0);
        CHECK(!p.poke(start, 1));
    }
    // Both at once, beside bit 0, which second_loader's handshake uses.
    p.reset();
    p.write(0x5C, 4, 1);
    p.write(0x60, 4, 1);
    CHECK(p.read(0xC0, 4) == 0x19);
    p.reset();
    CHECK(p.read(0xC0, 4) == 1 && !diag.stopped());
    // Any other operation is one nobody has seen.
    p.write(0x60, 4, 3);
    CHECK(diag.stopped() && diag.report().kind == "unknown bus operation" && p.read(0xC0, 4) == 1);
}

// A host at the other end of a USB cable, and what the CPU sees and hears of it.
TEST(pervasive_usb_ports) {
    Diagnostics diag;
    Pervasive p(diag, {}, 0x42);
    std::vector<std::string> told;
    p.on_vbus_interrupt = [&](unsigned port, bool level) {
        told.push_back("vbus " + std::to_string(port) + (level ? " up" : " down"));
    };
    p.on_usb_device = [&](unsigned port, bool held, bool clocked) {
        told.push_back("device " + std::to_string(port) + (held ? " held" : " free") +
                       (clocked ? " clocked" : " still"));
    };
    const auto said = [&](const std::vector<std::string>& what) { return std::exchange(told, {}) == what; };
    CHECK(p.read(0x10F50, 4) == 0 && p.read(0x10F54, 4) == 0);
    CHECK(throws<UnmappedOffset>([&] { p.write(0x10F50, 4, 1); }));

    p.write(0x10F58, 4, 0x333);  // nobody listens
    p.set_vbus(2, true);
    CHECK(p.read(0x10F50, 4) == 4 && p.read(0x10F54, 4) == 0x100 && said({}));
    p.write(0x10F58, 4, 0x033);  // for port 2 somebody does, and hears what was before
    CHECK(said({"vbus 2 up"}));
    p.set_vbus(2, true);
    CHECK(said({}));
    p.write(0x10F54, 4, 0x0FF);  // other ports' bits clear nothing here
    CHECK(p.read(0x10F54, 4) == 0x100 && said({}));
    p.set_vbus(2, false);
    CHECK(p.read(0x10F50, 4) == 0 && p.read(0x10F54, 4) == 0x300 && said({}));
    p.write(0x10F54, 4, 0x100);
    CHECK(said({}));  // it still has the other to tell
    p.write(0x10F54, 4, 0x200);
    CHECK(p.read(0x10F54, 4) == 0 && said({"vbus 2 down"}));

    p.write(0x1098, 4, 0xA);
    p.write(0x2098, 4, 0xA);
    p.write(0x1098, 4, 0);
    p.write(0x1094, 4, 0);
    CHECK(said({"device 2 held still", "device 2 held clocked", "device 2 free clocked", "device 1 free still"}));

    p.set_vbus(2, true);
    p.write(0x10F58, 4, 0);
    said({});
    p.reset();  // the cable is still in
    CHECK(p.read(0x10F50, 4) == 4 && p.read(0x10F54, 4) == 0 && said({"vbus 2 down"}));
    CHECK(throws<std::out_of_range>([&] { p.set_vbus(3, true); }));
}

// The other registers SKBL touches between 0x83 and 0x88.
TEST(pervasive_skbl_registers) {
    Diagnostics diag;
    Events ev;
    Pervasive p(diag, ev.sink(), 0x42);
    for (Addr o : {Addr{0x2F0}, Addr{0x300}, Addr{0x304}, Addr{0x308}, Addr{0x10F40}}) {
        CHECK(p.read(o, 4) == 0);
        CHECK(throws<UnmappedOffset>([&] { p.write(o, 4, 1); }));
        CHECK(!p.poke(o, 1));
    }
    std::vector<Addr> storage = {0x3C, 0x40, 0x48, 0xB0, 0xB4, 0x2F8, 0x3010, 0x3094, 0x30C0, 0x30C4, 0x10FC0};
    for (Addr base : {Addr{0x1000}, Addr{0x2000}}) {
        for (Addr o : {0x24, 0x28, 0x40, 0x44, 0x48, 0x50, 0x54, 0x58, 0x5C, 0x60, 0x64, 0x68, 0x154, 0x158, 0x164,
                       0x170, 0x174})
            storage.push_back(base + o);
    }
    CHECK(storage.size() == 45);
    for (Addr o : storage) {
        CHECK(p.read(o, 4) == 0);
        p.write(o, 4, 0xA5A50000 | o);
        CHECK(p.read(o, 4) == (0xA5A50000 | o));
    }
    CHECK(ev.list.empty() && !diag.stopped());
    p.reset();
    for (Addr o : storage)
        CHECK(p.read(o, 4) == 0);
}

// Every word that is only kept, those for the kernel, the GPU, Venezia, the VIP, the displays and
// the PSP's side included: first and last of each row.
TEST(pervasive_kept_words) {
    static constexpr std::pair<Addr, Addr> kRows[] = {
        {0x0020, 0x0020},   {0x0030, 0x0048},   {0x0050, 0x0050},   {0x0084, 0x008C},   {0x00B0, 0x00B4},
        {0x0110, 0x0114},   {0x0124, 0x0124},   {0x0140, 0x0144},   {0x017C, 0x0180},   {0x0188, 0x0188},
        {0x0190, 0x0194},   {0x02F8, 0x02FC},   {0x1000, 0x1004},   {0x1010, 0x1010},   {0x1020, 0x1028},
        {0x1030, 0x1034},   {0x1040, 0x1048},   {0x1050, 0x1068},   {0x1070, 0x1074},   {0x1080, 0x1098},
        {0x10A0, 0x10B0},   {0x10C0, 0x10E8},   {0x10F0, 0x10F0},   {0x1100, 0x1114},   {0x1120, 0x113C},
        {0x1154, 0x1158},   {0x1160, 0x1164},   {0x1170, 0x1184},   {0x1190, 0x1190},   {0x2000, 0x2004},
        {0x2010, 0x2010},   {0x2020, 0x2028},   {0x2030, 0x2034},   {0x2040, 0x2048},   {0x2050, 0x2068},
        {0x2070, 0x2074},   {0x2080, 0x2098},   {0x20A0, 0x20B0},   {0x20C0, 0x20E8},   {0x20F0, 0x20F0},
        {0x2100, 0x2114},   {0x2120, 0x213C},   {0x2154, 0x2158},   {0x2160, 0x2164},   {0x2170, 0x2180},
        {0x3000, 0x3004},   {0x3010, 0x3010},   {0x3020, 0x3020},   {0x3030, 0x3030},   {0x3040, 0x3044},
        {0x3050, 0x3050},   {0x3060, 0x3068},   {0x3070, 0x3070},   {0x3090, 0x3094},   {0x30A0, 0x30A4},
        {0x30B0, 0x30B0},   {0x30C0, 0x30C4},   {0x3100, 0x31C8},   {0x31D0, 0x31D0},   {0x31E0, 0x31E0},
        {0x31F0, 0x31F0},   {0x3210, 0x3214},   {0x5000, 0x501C},   {0x10100, 0x10100}, {0x10110, 0x10120},
        {0x10200, 0x10210}, {0x10248, 0x10268}, {0x10300, 0x10310}, {0x10380, 0x10380}, {0x10390, 0x103BC},
        {0x10400, 0x10400}, {0x10C00, 0x10C00}, {0x10E08, 0x10E08}, {0x10E44, 0x10E44}, {0x10F58, 0x10F58},
        {0x10F60, 0x10F70}, {0x10FC0, 0x10FC0},
    };
    Diagnostics diag;
    Pervasive p(diag, {}, 0x42);
    // The Cmep's clock and the VIP's take only what is known. The PSP is held from the start.
    const auto value = [](Addr o) {
        if (o == 0x3040)
            return 0x10004u;
        return o == 0x3030 || o == 0x3020 ? 6u : 0xA5A0'0000u | static_cast<std::uint32_t>(o);
    };
    const auto each = [](auto&& what) {
        for (const auto& [first, last] : kRows) {
            for (Addr o = first; o <= last; o += 4)
                what(o);
        }
    };
    const auto here = [](Addr o, bool good) {
        if (!good)
            throw TestFailure("pervasive " + std::to_string(o));
    };
    each([&](Addr o) {
        here(o, p.read(o, 4) == (o == 0x1020 ? 1u : 0u));
        p.write(o, 4, value(o));
    });
    each([&](Addr o) { here(o, p.read(o, 4) == value(o) && p.peek(o) == value(o)); });  // each has a place of its own
    p.reset();
    each([&](Addr o) { here(o, p.read(o, 4) == (o == 0x1020 ? 1u : 0u)); });
    CHECK(!diag.stopped());
    // Beside them: words that take a write and stay 0, and calibration words.
    for (const Addr o : {Addr{0x10F34}, Addr{0x10F44}}) {
        p.write(o, 4, 0xFFFF'FFFF);
        CHECK(p.read(o, 4) == 0 && !p.poke(o, 1));
    }
    for (const Addr first : {Addr{0x4040}, Addr{0x4060}}) {
        for (Addr o = first; o <= first + 0xC; o += 4) {
            CHECK(p.read(o, 4) == 0);
            CHECK(throws<UnmappedOffset>([&] { p.write(o, 4, 1); }));
        }
    }
    // The first two bus operations, beside the ones SKBL starts.
    p.write(0xC0, 4, 1);
    p.write(0x54, 4, 1);
    CHECK(p.read(0xC0, 4) == 2 && p.read(0x54, 4) == 0);
    p.write(0x58, 4, 1);
    CHECK(p.read(0xC0, 4) == 6 && p.read(0x58, 4) == 0);
    p.write(0xC0, 4, 2);
    CHECK(p.read(0xC0, 4) == 4 && !diag.stopped());
}

// The words that somebody hears of, and what they are told.
TEST(pervasive_told) {
    Diagnostics diag;
    Pervasive p(diag, {}, 0x42);
    std::vector<std::string> told;
    const auto note = [&](const std::string& what, auto value) { told.push_back(what + " " + std::to_string(value)); };
    p.on_vip_reset = [&](bool held) { note("vip reset", held); };
    p.on_vip_clock = [&](unsigned level) { note("vip clock", level); };
    p.on_venezia_reset = [&](bool held) { note("venezia reset", held); };
    p.on_venezia_clock = [&](unsigned mhz) { note("venezia", mhz); };
    p.on_usb_host = [&](unsigned port, bool held) { note("usb host " + std::to_string(port), held); };
    p.on_arm_clock = [&](unsigned hz) { note("arm", hz); };
    p.on_gpu_clock = [&](unsigned mhz) { note("gpu", mhz); };
    p.on_psp = [&] { told.emplace_back("psp"); };
    const auto said = [&](const std::vector<std::string>& what) { return std::exchange(told, {}) == what; };
    p.write(0x1034, 4, 1);
    p.write(0x1034, 4, 2);
    CHECK(said({"vip reset 1", "vip reset 0"}));
    p.write(0x3030, 4, 6);
    p.write(0x3030, 4, 0);
    CHECK(said({"vip clock 6", "vip clock 0"}));
    for (const auto& [level, mhz] : {std::pair{0u, 41}, {1u, 55}, {2u, 83}, {3u, 111}, {5u, 166}, {7u, 222}}) {
        p.write(0x3010, 4, level * 0x10001);
        CHECK(said({"gpu " + std::to_string(mhz)}) && p.read(0x3010, 4) == level * 0x10001);
    }
    for (const auto& [level, mhz] :
         {std::pair{1u, 41}, {2u, 55}, {3u, 83}, {4u, 111}, {5u, 166}, {6u, 222}, {7u, 333}, {0u, 0}}) {
        p.write(0x3020, 4, level);
        CHECK(said({"venezia " + std::to_string(mhz)}) && p.read(0x3020, 4) == level);
    }
    p.write(0x1030, 4, 1);
    p.write(0x1030, 4, 0xFE);
    CHECK(said({"venezia reset 1", "venezia reset 0"}));
    p.write(0x1090, 4, 1);
    p.write(0x1094, 4, 2);
    p.write(0x1098, 4, 3);
    p.write(0x2098, 4, 1);
    CHECK(said({"usb host 0 1", "usb host 1 0", "usb host 2 1", "usb host 2 1"}));
    // A port is ready once its clock runs.
    CHECK(p.read(0x10F30, 4) == 4);
    p.write(0x2090, 4, 8);
    CHECK(p.read(0x10F30, 4) == 5 && said({"usb host 0 1"}));
    CHECK(throws<UnmappedOffset>([&] { p.write(0x10F30, 4, 1); }));
    for (const Addr o : {0x02FCu, 0x1020u, 0x2020u, 0x30A0u, 0x30C0u, 0x30C4u, 0x1024u}) {
        p.write(o, 4, 1);
        CHECK(said({"psp"}));
    }
    p.write(0x2024, 4, 1);
    CHECK(said({}));
    // The ARM's clock: a frequency for each number, and sixteenths of it.
    const std::pair<unsigned, unsigned> clocks[] = {{1, 41},   {3, 83},   {4, 111}, {5, 166},  {6, 222},
                                                    {7, 333},  {8, 444},  {9, 500}, {10, 333}, {12, 125},
                                                    {13, 250}, {14, 444}, {15, 500}};
    for (const auto& [number, mhz] : clocks) {
        p.write(0x3000, 4, number);
        CHECK(said({"arm " + std::to_string(mhz * 1'000'000)}));
    }
    p.write(0x3004, 4, 8);
    p.write(0x3004, 4, 15);
    CHECK(said({"arm 250000000", "arm 31250000"}) && !diag.stopped());
    p.reset();
    CHECK(said({"psp"}));
    const std::pair<Addr, std::uint32_t> unknown[] = {
        {0x3000, 0},       {0x3000, 2},       {0x3000, 11},      {0x3000, 16},      {0x3004, 1}, {0x3030, 7},
        {0x3010, 0x40004}, {0x3010, 0x60006}, {0x3010, 0x80008}, {0x3010, 0x30002}, {0x3020, 8}, {0x3020, 0x10005}};
    for (const auto& [at, value] : unknown) {  // the divider: with no clock chosen
        Diagnostics own;
        Pervasive other(own, {}, 0x42);
        bool heard = false;
        other.on_arm_clock = other.on_vip_clock = other.on_gpu_clock =
            other.on_venezia_clock = [&](unsigned) { heard = true; };
        other.write(at, 4, value);
        CHECK(own.stopped() && own.report().kind == "unknown clock setting" && !heard && other.read(at, 4) == 0);
    }
}

// The second DDR controller, as SKBL starts it: two channels, commands of 32 bits.
TEST(ddrc_second_controller) {
    Ddrc d(0x01, 0x14, "ddrc 1");
    CHECK(std::string(d.name()) == "ddrc 1" && std::string(Ddrc().name()) == "ddrc");
    d.write(0x80A8, 4, 0x2475);
    CHECK(d.read(0x80A8, 4) == 0x2475);
    d.write(0x8000, 4, 1);
    d.write(0x8008, 4, 1);
    CHECK(d.read(0x8020, 4) == 0x11);
    d.write(0x8000, 4, 5);
    d.write(0x8008, 4, 5);
    CHECK(d.read(0x8020, 4) == 0x44);
    CHECK(throws<UnmappedOffset>([&] { d.write(0x8000, 4, 3); }));
    CHECK(throws<UnmappedOffset>([&] { d.write(0x8000, 2, 1); }));
    CHECK(d.read(0x8020, 4) == 0x44);
}

// Port 0 the way the ARM boot loader drives the progress display.
TEST(gpio_arm_side) {
    Events ev;
    Gpio g(0, ev.sink());
    // Bits 16-23 become outputs and are enabled.
    g.write(0x00, 4, g.read(0x00, 4) | 0xFF0000);
    CHECK(g.read(0x00, 4) == 0xFF0000);
    CHECK(g.read(0x10, 4) == 0);
    g.write(0x10, 4, 0xFF0000);
    CHECK(g.read(0x10, 4) == 0xFF0000);
    CHECK(ev.list.empty());
    // A code: the bits that are not in it cleared, then the bits that are in it set.
    const auto show = [&](std::uint32_t code) {
        const std::uint32_t bits = code << 16;
        g.write(0x0C, 4, ~bits & 0xFF0000);
        g.write(0x08, 4, bits & 0xFF0000);
    };
    show(0x81);
    CHECK(ev.list.size() == 1 && ev.list[0].first == "progress" && ev.list[0].second == "0x81");
    CHECK(g.read(0x04, 4) == 0x810000);
    show(0x82);
    CHECK(ev.list.size() == 2 && ev.list[1].first == "progress" && ev.list[1].second == "0x82");
    CHECK(g.read(0x04, 4) == 0x820000 && g.read(0x34, 4) == 0x820000);
    // The direction word keeps what else was in it.
    g.reset();
    g.write(0x00, 4, 0x80);
    g.write(0x00, 4, g.read(0x00, 4) | 0xFF0000);
    CHECK(g.read(0x00, 4) == 0xFF0080 && g.read(0x10, 4) == 0);
    // Who drives a pin from outside does not see the block's reset.
    g.set_input(3, true);
    g.reset();
    CHECK(g.read(0x00, 4) == 0 && g.level(3));
    // Only port 0's enable word is known to be used.
    Gpio g1(1, ev.sink());
    CHECK(throws<UnmappedOffset>([&] { (void)g1.read(0x10, 4); }));
    CHECK(throws<UnmappedOffset>([&] { g1.write(0x10, 4, 0xFF0000); }));
    CHECK(throws<UnmappedOffset>([&] { g.write(0x10, 2, 0); }));
    CHECK(throws<UnmappedOffset>([&] { (void)g.read(0x30, 4); }));
}

// The transmitter is ready and idle whenever it is asked: a byte is gone as it is written.
// Ten bits for each character, one after the other; 64 wait at most.
TEST(uart_takes_time) {
    Events ev;
    Uart u(0, ev.sink());
    Picoseconds now = 1000;
    Picoseconds each = 86'666'666;
    u.take_time([&] { return now; }, [&] { return each; });
    CHECK(u.read(0x28, 4) == 0x300);
    u.write(0x70, 4, 'a');
    CHECK(u.read(0x28, 4) == 0x100);
    now += each - 1;
    CHECK(u.read(0x28, 4) == 0x100);
    now += 1;
    CHECK(u.read(0x28, 4) == 0x300);
    for (unsigned n = 0; n < 65; n++) {  // one is on its way, the others wait
        CHECK(u.read(0x28, 4) & 0x100);
        u.write(0x70, 4, n == 64 ? '\n' : 'b');
    }
    CHECK(u.read(0x28, 4) == 0);
    now += each;
    CHECK(u.read(0x28, 4) == 0x100);
    now += 63 * each;
    CHECK(u.read(0x28, 4) == 0x100);
    now += each;
    CHECK(u.read(0x28, 4) == 0x300 && ev.list.size() == 1 && u.text().size() == 66);
    // With its clock off nothing is waited for: nobody would come back from that.
    each = 0;
    u.write(0x70, 4, 'c');
    CHECK(u.read(0x28, 4) == 0x300);
    each = 1000;
    u.write(0x70, 4, 'd');
    u.write(0x64, 4, 0x101);  // a reset empties it
    CHECK(u.read(0x28, 4) == 0x300);
}

TEST(uart_idle_status) {
    Events ev;
    Uart u(1, ev.sink());
    CHECK(u.read(0x28, 4) == 0x300);
    // The ARM boot loader's set-up, in its order.
    const std::pair<Addr, std::uint32_t> init[] = {{0x04, 0},     {0x20, 3}, {0x10, 1},     {0x30, 0},
                                                   {0x60, 0x300}, {0x40, 0}, {0x50, 0x77E}, {0x04, 1}};
    for (const auto& [o, v] : init) {
        u.write(o, 4, v);
        CHECK(u.read(o, 4) == v);
    }
    // The FIFO control word takes the write; it reads 0, which is what the Cmep's loader waits for.
    u.write(0x64, 4, 0x10001);
    CHECK(u.read(0x64, 4) == 0);
    CHECK(u.read(0x28, 4) == 0x300);  // the wait for idle after set-up
    for (char c : std::string("Hi\r\n")) {
        CHECK(u.read(0x28, 4) & 0x100);
        u.write(0x70, 4, static_cast<std::uint8_t>(c));
        CHECK(u.read(0x28, 4) & 0x200);
    }
    CHECK(u.text() == "Hi\r\n" && u.read(0x28, 4) == 0x300);
    CHECK(ev.list.size() == 1 && ev.list[0].first == "uart" && ev.list[0].second == "Hi");
    for (Addr o : {Addr{0x00}, Addr{0x08}, Addr{0x0C}, Addr{0x14}, Addr{0x24}, Addr{0x2C}, Addr{0x44}, Addr{0x54},
                   Addr{0x58}, Addr{0x5C}, Addr{0x68}, Addr{0x6C}, Addr{0x74}, Addr{0x78}}) {
        CHECK(throws<UnmappedOffset>([&] { (void)u.read(o, 4); }));
        CHECK(throws<UnmappedOffset>([&] { u.write(o, 4, 0); }));
    }
    CHECK(throws<UnmappedOffset>([&] { u.write(0x28, 4, 0); }));
    CHECK(throws<UnmappedOffset>([&] { (void)u.read(0x28, 2); }));
}

// What the non-secure kernel boot loader sets for the three SD controllers.
TEST(pervasive_storage_controllers) {
    Diagnostics diag;
    Events ev;
    Pervasive p(diag, ev.sink(), 0x42);
    for (Addr o : {0x0110u, 0x0114u, 0x0118u, 0x10A4u, 0x10A8u, 0x20A4u, 0x20A8u}) {
        CHECK(p.read(o, 4) == 0);
        p.write(o, 4, 0x200);
        CHECK(p.read(o, 4) == 0x200);
        p.reset();
        CHECK(p.read(o, 4) == 0);
    }
    for (Addr o : {0x011Cu, 0x111Cu, 0x211Cu}) {
        CHECK(throws<UnmappedOffset>([&] { (void)p.read(o, 4); }));
        CHECK(throws<UnmappedOffset>([&] { p.write(o, 4, 1); }));
    }
}

// What the ARM boot loader asks of pervasive before 0x83.
TEST(pervasive_arm_side) {
    Diagnostics diag;
    Events ev;
    Pervasive p(diag, ev.sink(), 0x42);
    // The second misc word: bit 1 would say the level 2 cache is defective. Read-only.
    CHECK(p.read(0x0000, 4) == 0x42);
    CHECK(p.read(0x0004, 4) == 0);
    CHECK(throws<UnmappedOffset>([&] { p.write(0x0004, 4, 2); }));
    CHECK(!p.poke(0x0004, 2));
    CHECK(throws<UnmappedOffset>([&] { (void)p.read(0x0004, 2); }));
    CHECK(p.read(0x0004, 4) == 0);
    Pervasive defective(diag, ev.sink(), 0x42, 2);
    CHECK(defective.read(0x0004, 4) == 2);
    defective.reset();
    CHECK(defective.read(0x0004, 4) == 2);
    // The GPIO gate: read, set bit 0, read back.
    p.write(0x2100, 4, p.read(0x2100, 4) | 1);
    CHECK(p.read(0x2100, 4) == 1);
    // Each UART: into reset, clocked, out of reset, each read back; then its clock generator.
    for (Addr n = 0; n < 7; n++) {
        const Addr reset = 0x1120 + 4 * n;
        const Addr gate = 0x2120 + 4 * n;
        const Addr clock = 0x5000 + 4 * n;
        p.write(reset, 4, p.read(reset, 4) | 1);
        CHECK(p.read(reset, 4) == 1);
        p.write(gate, 4, p.read(gate, 4) | 1);
        CHECK(p.read(gate, 4) == 1);
        p.write(reset, 4, p.read(reset, 4) & ~1u);
        CHECK(p.read(reset, 4) == 0);
        p.write(clock, 4, 0x1001A);
        CHECK(p.read(clock, 4) == 0x1001A);
    }
    // An offset nobody listed still stops.
    for (Addr o : {Addr{0x0008}, Addr{0x000C}, Addr{0x1140}, Addr{0x2140}, Addr{0x5020}}) {
        CHECK(throws<UnmappedOffset>([&] { (void)p.read(o, 4); }));
        CHECK(throws<UnmappedOffset>([&] { p.write(o, 4, 1); }));
    }
    CHECK(ev.list.empty() && !diag.stopped());
}

}  // namespace

}  // namespace vitaemu
