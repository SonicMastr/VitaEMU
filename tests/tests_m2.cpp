// Milestone 2 tests: crypto additions, key page, storage, console, loader checks, install, stage 0.
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <memory>
#include <thread>
#ifdef _WIN32
#include <excpt.h>
#include <format>
#endif

#include "boot/install.h"
#include "boot/loader_image.h"
#include "common/crash_report.h"
#include "common/held_file.h"
#include "common/io.h"
#include "console/console.h"
#include "console/console_data.h"
#include "console/idstorage.h"
#include "crypto/crypto.h"
#include "firmware/installer.h"
#include "firmware/keys_page.h"
#include "firmware/sce.h"
#include "firmware/slb2.h"
#include "firmware/slsk.h"
#include "storage/block_device.h"
#include "storage/emmc_layout.h"
#include "storage/exfat_volume.h"
#include "storage/volume_format.h"
#include "test_firmware.h"
#include "test_util.h"

namespace vitaemu {

namespace fs = std::filesystem;

namespace {

// One RSA key for all tests in a run: generation is the slow part.
const RsaPrivateKey& test_rsa() {
    static const RsaPrivateKey key = [] {
        Random random = Random::from_seed(bytes_in("vitaemu test rsa"));
        return rsa_generate_2048(random);
    }();
    return key;
}

// ---------------------------------------------------------------- crypto

// FIPS-197 appendix C.3 (AES-256).
TEST(aes_ecb) {
    const Bytes key = hex("000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f");
    const Bytes plain = hex("00112233445566778899aabbccddeeff");
    const Bytes cipher = hex("8ea2b7ca516745bfeafc49904b496089");
    CHECK(aes_ecb_encrypt(key, plain) == cipher);
    CHECK(aes_ecb_decrypt(key, cipher) == plain);
    Bytes two = plain;
    two.insert(two.end(), plain.begin(), plain.end());
    Bytes both = cipher;
    both.insert(both.end(), cipher.begin(), cipher.end());
    CHECK(aes_ecb_encrypt(key, two) == both);
    CHECK(throws<std::invalid_argument>([&] { aes_ecb_encrypt(key, Bytes(17)); }));
}

// RFC 4231 test case 2.
// FIPS 180's examples.
TEST(sha1_vectors) {
    CHECK(sha1(bytes_in("abc")) == hex("a9993e364706816aba3e25717850c26c9cd0d89d"));
    CHECK(sha1({}) == hex("da39a3ee5e6b4b0d3255bfef95601890afd80709"));
    CHECK(sha1(Bytes(1000000, 'a')) == hex("34aa973cd4c4daa4f61eeb2bdbad27316534016f"));
}

TEST(hmac_sha256) {
    CHECK(hmac_sha256(bytes_in("Jefe"), bytes_in("what do ya want for nothing?")) ==
          hex("5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843"));
}

TEST(random_seeded) {
    Random a = Random::from_seed(bytes_in("seed one"));
    Random b = Random::from_seed(bytes_in("seed one"));
    Random c = Random::from_seed(bytes_in("seed two"));
    const Bytes x = a.bytes(64);
    CHECK(x == b.bytes(64));
    CHECK(x != c.bytes(64));
    CHECK(a.bytes(64) != x);
    CHECK(a.bytes(5000).size() == 5000);
    Random h1 = Random::from_host();
    Random h2 = Random::from_host();
    CHECK(h1.bytes(32) != h2.bytes(32));
}

TEST(rsa_roundtrip) {
    const RsaPrivateKey& key = test_rsa();
    CHECK(key.pub.modulus.size() == 256 && key.pub.exponent == 65537);
    const Bytes digest = sha256(bytes_in("message"));
    const Bytes signature = rsa_sign_sha256(key, digest);
    CHECK(rsa_verify_sha256(key.pub, digest, signature));
    Bytes bad = signature;
    bad[100] ^= 1;
    CHECK(!rsa_verify_sha256(key.pub, digest, bad));
    const Bytes block = rsa_public(key.pub, signature);
    CHECK(block[0] == 0 && block[1] == 1 && block[2] == 0xFF);
    CHECK(Bytes(block.end() - 32, block.end()) == digest);
    // The raw operations invert each other.
    Bytes raw(256, 0x5A);
    raw[0] = 0;
    CHECK(rsa_public(key.pub, rsa_private(key, raw)) == raw);
    // The DER form loads back to the same key.
    const RsaPrivateKey again = rsa_load_der(key.der);
    CHECK(again.pub.modulus == key.pub.modulus);
    CHECK(rsa_sign_sha256(again, digest) == signature);
    CHECK(throws<FormatError>([] { rsa_load_der(Bytes(40, 7)); }));
}

// ---------------------------------------------------------------- keys page

// Made-up bytes: `count` bytes starting at `first`, each one higher than the last.
Bytes ramp(std::size_t count, std::uint8_t first) {
    Bytes out(count);
    for (std::size_t i = 0; i < count; i++)
        out[i] = static_cast<std::uint8_t>(first + i);
    return out;
}

std::string dump(ByteSpan data, bool spaced, std::size_t per_line = 16) {
    std::string out;
    for (std::size_t i = 0; i < data.size(); i++) {
        out += std::format("{:02X}", data[i]);
        if ((i + 1) % per_line == 0 && i + 1 != data.size()) {
            out += "\n";
        } else if (spaced && i + 1 != data.size()) {
            out += ' ';
        }
    }
    return out;
}

std::string pre(const std::string& body) { return "<pre>\n" + body + "\n</pre>\n\n"; }

// A page with the real headings and made-up values. `omit` leaves one section out.
std::string synthetic_keys_page(const std::string& omit = "") {
    std::string page = "Intro text.\n\n";
    const auto section = [&](const std::string& heading, const std::string& body, int level = 2) {
        if (heading == omit)
            return;
        const std::string bar(level, '=');
        page += bar + " " + heading + " " + bar + "\n\n" + body;
    };
    for (int set = 0; set < 2; set++) {
        for (int slot = 0x208; slot <= 0x20D; slot++) {
            section(std::format("Static Keyslot 0x{:03X} (Type {})", slot, set + 2),
                    pre(dump(ramp(32, static_cast<std::uint8_t>(slot + set * 0x40)), true)) + "* credits\n\n");
        }
    }
    {
        std::string rom;
        for (int slot = 0; slot < 256; slot++) {
            const Bytes value = ramp(32, static_cast<std::uint8_t>(slot));
            rom += dump(ByteSpan(value).first(16), true) + (slot % 4 == 0 ? " <- 0x3" : "") + "\n";
            rom += dump(ByteSpan(value).subspan(16), true) + " \n";
        }
        section("Static Keyslots 0x3XX (ROM)", pre(rom));
    }
    section("Static Keyslot 0x605 (OTP, ALL Types)", pre(dump(ramp(32, 0x65), true)) + "* Universal\n\n");
    section("SLSK Verification RSA Keys (Static Keyslots 0x7XX)",
            pre(dump(ramp(256, 0x70), false) + "\n\n" + dump(ramp(256, 0x71), false)));
    section("Keyseed 0 (Proto)", pre(dump(ramp(32, 0x80), false)), 3);
    section("Keyseed 1 (Proto)", pre(dump(ramp(32, 0x81), false)), 3);
    section("Keyseed 2 (Proto)", pre(dump(ramp(32, 0x82), false)), 3);
    section("Personalization removal IV for SLSK (Proto) (Perconsole) (Slot 8)", pre(dump(ramp(16, 0x88), false)), 3);
    section("Personalization removal IV for SLSK (Proto) (Perconsole) (Slot 9) (JigKick)",
            pre(dump(ramp(16, 0x89), false)), 3);
    section("SLSK Header HMAC/CBC KEY/IV",
            "* key\n\n" + pre(dump(ramp(32, 0x90), false, 32)) + "* iv\n\n" + pre(dump(ramp(16, 0x91), false)) +
                "* decrypts something\n\n",
            3);
    section("SLSK IV (Confirmed)", pre(dump(ramp(16, 0x92), false)), 3);
    {
        std::string ivs;
        std::string aux;
        for (int i = 0; i < 6; i++) {
            ivs += dump(ramp(16, static_cast<std::uint8_t>(0xA0 + i)), false) + " Index " + std::to_string(i) + "\n";
        }
        for (int i = 0; i < 5; i++)
            aux += dump(ramp(16, static_cast<std::uint8_t>(0xB0 + i)), false) + " \n";
        section("SLSK KEY IVs", pre(ivs), 3);
        section("Auxiliary IVs", pre(aux) + "* Never seen used\n\n", 3);
    }
    section("SMI Modulus", pre(dump(ramp(256, 0xC0), false)), 3);
    if (omit != "SMI (Slot 0x213)") {
        page += std::string("=== SMI (Slot 0x213) ===\n<pre>\n") + dump(ramp(32, 0xD0), false, 32) +
                " Seed First Derivation SMI\n\n" + dump(ramp(16, 0xD1), false) + " IV First Derivation SMI \n\n" +
                dump(ramp(16, 0xD2), false) + " IV First Decryption SMI\n\n" + dump(ramp(32, 0xD3), false, 32) +
                " Seed Second Derivation SMI\n\n" + dump(ramp(16, 0xD4), false) + " IV Second Derivation SMI\n\n" +
                dump(ramp(16, 0xD5), false) + " IV Second Decryption SMI\n</pre>\n\n";
    }
    section("Keyset 0xB (command 0xA0)", "", 4);
    section("SharedKey_B_A", pre(dump(ramp(16, 0xE0), false) + " (2F1C)") + "Initial key.\n\n", 5);
    section("SharedKey_B_B", pre(dump(ramp(16, 0xE1), false) + " (2F2C)"), 5);
    section("SharedData_B", pre(dump(ramp(16, 0xE2), false) + " (2F0C)"), 5);
    section("Keyset 0xF (command 0xD0)", "", 4);
    section("SharedKey_F_A", pre(dump(ramp(16, 0xF0), false) + " (2F5C)"), 5);
    section("SharedKey_F_B", pre(dump(ramp(16, 0xF1), false) + " (2F6C)"), 5);
    section("SharedKey_F_Master", pre(dump(ramp(16, 0xF2), false) + " (2F7C)"), 5);
    section("SharedData_F", pre(dump(ramp(16, 0xF3), false) + " (2F3C)"), 5);
    // "Updater" is something else than "Update".
    const auto update_key = [&](const std::string& heading, std::uint8_t key, std::uint8_t iv) {
        section(heading, pre("key: " + dump(ramp(16, key), false) + "\niv : " + dump(ramp(16, iv), false)), 3);
    };
    update_key("Ernie Updater AES128CBC Key 0x10/0x30/0x31/0x40/0x41 (PHAT)", 0x11, 0x12);
    update_key("Ernie Update AES128CBC Key 0x10/0x30/0x31/0x40/0x41 (PHAT)", 0x13, 0x14);
    update_key("Ernie Update AES128CBC Key 0x60 (PHAT)", 0x15, 0x16);
    update_key("Ernie Update AES128CBC Key 0x70/0x72 (PSTV)", 0x17, 0x18);
    // A later section that reuses a heading must not replace the first.
    page += "== Static Keyslot 0x605 (OTP, ALL Types) ==\n<pre>00</pre>\n";
    return page;
}

// The same page with Windows line ends, which must not matter.
std::string with_crlf(const std::string& text) {
    std::string crlf;
    for (char c : text) {
        if (c == '\n')
            crlf += '\r';
        crlf += c;
    }
    return crlf;
}

TEST(keys_page_syscon_update) {
    const std::string text = synthetic_keys_page();
    for (const std::string& source : {text, with_crlf(text)}) {
        const KeysPage page = KeysPage::parse(source);
        for (std::uint32_t board : {0x00102603u, 0x00301000u, 0x00311000u, 0x00401000u, 0x00415200u, 0x00416000u}) {
            const KeyIv k = page.syscon_update_key(board);
            CHECK(k.key == ramp(16, 0x13) && k.iv == ramp(16, 0x14));
        }
        CHECK(page.syscon_update_key(0x00601000).key == ramp(16, 0x15));
        CHECK(page.syscon_update_key(0x00601000).iv == ramp(16, 0x16));
        for (const std::uint32_t board : {0x00703030u, 0x00723030u}) {  // PS TV
            CHECK(page.syscon_update_key(board).key == ramp(16, 0x17) &&
                  page.syscon_update_key(board).iv == ramp(16, 0x18));
        }
        CHECK(throws<KeyError>([&] { page.syscon_update_key(0x00823000); }));  // slim: not on this page
        CHECK(throws<KeyError>([&] { page.syscon_update_key(0x01416000); }));  // the top byte counts too
        CHECK(KeysPage::knows_syscon_board(0x00416000) && KeysPage::knows_syscon_board(0x00601000));
        CHECK(KeysPage::knows_syscon_board(0x00703030) && KeysPage::knows_syscon_board(0x00823000));
        CHECK(!KeysPage::knows_syscon_board(0x00903030) && !KeysPage::knows_syscon_board(0x01416000));
    }
}

TEST(keys_page_parse) {
    const std::string text = synthetic_keys_page();
    for (const std::string& source : {text, with_crlf(text)}) {
        const KeysPage page = KeysPage::parse(source);
        CHECK(page.common_slot(0, 0x208) == ramp(32, 0x08));
        CHECK(page.common_slot(1, 0x20D) == ramp(32, 0x4D));
        CHECK(page.rom_slot_count() == 256);
        CHECK(page.rom_slot(0x300) == ramp(32, 0x00));
        CHECK(page.rom_slot(0x344) == ramp(32, 0x44));
        CHECK(page.slot_605() == ramp(32, 0x65));
        CHECK(page.rsa_modulus_count() == 2);
        CHECK(page.rsa_modulus(0) == ramp(256, 0x70));
        CHECK(page.rsa_modulus(1) == ramp(256, 0x71));
        CHECK(throws<KeyError>([&] { page.rsa_modulus(2); }));
        CHECK(page.seed_slot8() == ramp(32, 0x80));
        CHECK(page.seed_slot9() == ramp(32, 0x81));
        CHECK(page.seed_slot20() == ramp(32, 0x82));
        CHECK(page.iv_layer_slot8() == ramp(16, 0x88));
        CHECK(page.iv_layer_slot9() == ramp(16, 0x89));
        CHECK(page.iv_stored_hmac() == ramp(16, 0x91));
        CHECK(page.iv_body() == ramp(16, 0x92));
        CHECK(page.iv_loader_key(0) == ramp(16, 0xA0));
        CHECK(page.iv_loader_key(5) == ramp(16, 0xA5));
        CHECK(page.iv_aux_key(4) == ramp(16, 0xB4));
        CHECK(page.smi_modulus() == ramp(256, 0xC0));
        CHECK(page.smi_outer_seed() == ramp(32, 0xD0));
        CHECK(page.smi_outer_key_iv() == ramp(16, 0xD1));
        CHECK(page.smi_outer_iv() == ramp(16, 0xD2));
        CHECK(page.smi_inner_seed() == ramp(32, 0xD3));
        CHECK(page.smi_inner_key_iv() == ramp(16, 0xD4));
        CHECK(page.smi_inner_iv() == ramp(16, 0xD5));
        CHECK(page.keyset(0xB).key_a == ramp(16, 0xE0));
        CHECK(page.keyset(0xB).key_b == ramp(16, 0xE1));
        CHECK(page.keyset(0xB).master.empty());
        CHECK(page.keyset(0xB).data == ramp(16, 0xE2));
        CHECK(page.keyset(0xF).master == ramp(16, 0xF2));
        CHECK(page.keyset(0xF).data == ramp(16, 0xF3));
        CHECK(throws<std::out_of_range>([&] { page.keyset(3); }));
    }
}

bool has_hex_run(const std::string& s) {
    std::size_t run = 0;
    for (char c : s) {
        run = std::isxdigit(static_cast<unsigned char>(c)) ? run + 1 : 0;
        if (run >= 8)
            return true;
    }
    return false;
}

TEST(keys_page_errors) {
    const auto message = [](const std::function<void()>& f) -> std::string {
        try {
            f();
        } catch (const KeyError& e) {
            return e.what();
        }
        return "";
    };
    // Not wikitext: empty, and a rendered page with no headings.
    CHECK(message([] { KeysPage::parse(""); }).find("psdevwiki.com/vita/edit/Keys") != std::string::npos);
    CHECK(message([] { KeysPage::parse("Keys\nStatic Keyslot 0x208\n00112233445566778899\n"); }).find("wikitext") !=
          std::string::npos);
    // One section missing: only that item fails, and the message names it without any key bytes.
    const KeysPage page = KeysPage::parse(synthetic_keys_page("SLSK IV (Confirmed)"));
    CHECK(page.seed_slot8().size() == 32);
    const std::string missing = message([&] { page.iv_body(); });
    CHECK(missing.find("loader body IV") != std::string::npos);
    CHECK(missing.find("SLSK IV (Confirmed)") != std::string::npos);
    CHECK(!has_hex_run(missing));
    // A value of the wrong length is refused, again without echoing it.
    std::string text = synthetic_keys_page();
    const std::string heading = "=== Keyseed 0 (Proto) ===\n\n<pre>\n";
    const std::size_t at = text.find(heading);
    CHECK(at != std::string::npos);
    text.insert(at + heading.size(), "AABBCCDDEEFF0011 ");
    const KeysPage longer = KeysPage::parse(text);
    const std::string wrong = message([&] { longer.seed_slot8(); });
    CHECK(wrong.find("seed for slot 8") != std::string::npos && !has_hex_run(wrong));
    // The syscon's update keys: each on its own, and "Updater" does not stand in for "Update".
    const std::string update = "Ernie Update AES128CBC Key 0x10/0x30/0x31/0x40/0x41 (PHAT)";
    const KeysPage without = KeysPage::parse(synthetic_keys_page(update));
    const std::string no_update = message([&] { without.syscon_update_key(0x00416000); });
    CHECK(no_update.find("syscon update key") != std::string::npos && no_update.find(update) != std::string::npos);
    CHECK(!has_hex_run(no_update) && without.syscon_update_key(0x00601000).key == ramp(16, 0x15));
    std::string cut = synthetic_keys_page();
    const std::string update_heading = "=== " + update + " ===\n\n<pre>\nkey: ";
    const std::size_t digits = cut.find(update_heading);
    CHECK(digits != std::string::npos);
    cut.erase(digits + update_heading.size(), 2);
    const std::string short_key = message([&] { KeysPage::parse(cut).syscon_update_key(0x00416000); });
    CHECK(!short_key.empty() && !has_hex_run(short_key));
    CHECK(message([] {
              KeysPage::load(fs::temp_directory_path() / "vitaemu-no-such-keys-page.txt");
          }).find("cannot read") != std::string::npos);
}

// The user's saved page: sizes only, never values.
TEST(keys_page_real) {
    const KeysPage page = KeysPage::load(fs::path(env_or_skip("VITAEMU_KEYS")) / "keys_page.txt");
    for (int set = 0; set < 2; set++) {
        for (std::uint32_t slot = 0x208; slot <= 0x20D; slot++)
            CHECK(page.common_slot(set, slot).size() == 32);
    }
    CHECK(page.common_slot(0, 0x208) != page.common_slot(1, 0x208));
    std::printf("  ROM slots: %zu, loader RSA keys: %zu\n", page.rom_slot_count(), page.rsa_modulus_count());
    CHECK(page.rom_slot_count() == 256);
    CHECK(page.rom_slot(0x344).size() == 32);
    CHECK(page.slot_605().size() == 32);
    CHECK(page.rsa_modulus_count() >= 1 && page.rsa_modulus(0).size() == 256);
    CHECK(page.seed_slot8().size() == 32 && page.seed_slot9().size() == 32 && page.seed_slot20().size() == 32);
    CHECK(page.iv_layer_slot8().size() == 16 && page.iv_layer_slot9().size() == 16);
    for (unsigned i = 0; i < 6; i++)
        CHECK(page.iv_loader_key(i).size() == 16);
    for (unsigned i = 0; i < 5; i++)
        CHECK(page.iv_aux_key(i).size() == 16);
    CHECK(page.iv_body().size() == 16 && page.iv_stored_hmac().size() == 16);
    CHECK(page.smi_modulus().size() == 256);
    CHECK(page.smi_outer_seed().size() == 32 && page.smi_inner_seed().size() == 32);
    CHECK(page.smi_outer_key_iv().size() == 16 && page.smi_outer_iv().size() == 16);
    CHECK(page.smi_inner_key_iv().size() == 16 && page.smi_inner_iv().size() == 16);
    CHECK(page.keyset(0xB).key_a.size() == 16 && page.keyset(0xB).key_b.size() == 16);
    CHECK(page.keyset(0xF).key_a.size() == 16 && page.keyset(0xF).master.size() == 16);
    const KeyIv ours = page.syscon_update_key(0x00416000);
    const KeyIv other = page.syscon_update_key(0x00601000);
    CHECK(ours.key.size() == 16 && ours.iv.size() == 16 && other.key.size() == 16 && other.iv.size() == 16);
    CHECK(ours.key != other.key);
}

// ---------------------------------------------------------------- storage

Bytes sector_of(std::uint8_t value) {
    Bytes sector(kSectorSize, value);
    return sector;
}

TEST(blockdev_memory) {
    MemoryBlockDevice dev(16);
    CHECK(dev.sector_count() == 16);
    Bytes out(2 * kSectorSize, 0xEE);
    dev.read(3, 2, out);
    CHECK(out == Bytes(2 * kSectorSize, 0));
    Bytes two = sector_of(0x11);
    two.insert(two.end(), kSectorSize, 0x22);
    dev.write(3, 2, two);
    dev.read(3, 2, out);
    CHECK(out == two);
    CHECK(dev.read_bytes(3 * kSectorSize + 510, 4) == Bytes({0x11, 0x11, 0x22, 0x22}));
    CHECK(throws<std::out_of_range>([&] { dev.read(15, 2, out); }));
    CHECK(throws<std::out_of_range>([&] { dev.write(16, 1, sector_of(1)); }));
    CHECK(throws<std::invalid_argument>([&] { dev.read(0, 1, out); }));
    CHECK(throws<FormatError>([&] { dev.read_bytes(15 * kSectorSize, 1000); }));
    dev.write_bytes(8, Bytes(700, 0x33));  // a short last sector is padded with zeros
    CHECK(dev.read_bytes(8 * kSectorSize + 699, 2) == Bytes({0x33, 0x00}));
}

// An image read a sector or a few at a time, forwards, backwards and past the end of what is read ahead, with writes in
// between: always what the file holds.
TEST(file_device_reads_in_any_order) {
    const fs::path dir = scratch_dir("file_device_reads_in_any_order");
    constexpr std::uint32_t kSectors = 200;
    {
        const auto dev = FileBlockDevice::create(dir / "image.bin", kSectors);
        Bytes all(kSectors * kSectorSize);
        const auto fill = [&](std::uint32_t lba, std::uint32_t count, std::uint32_t seed) {
            for (std::size_t i = lba * kSectorSize; i < (lba + count) * kSectorSize; i++)
                all[i] = static_cast<std::uint8_t>(i * 7 + (i >> 9) * 31 + seed);
            dev->write(lba, count, ByteSpan(all).subspan(lba * kSectorSize, count * kSectorSize));
        };
        const auto read = [&](std::uint32_t lba, std::uint32_t count) {
            Bytes out(count * kSectorSize);
            dev->read(lba, count, out);
            CHECK(std::equal(out.begin(), out.end(), all.begin() + static_cast<std::ptrdiff_t>(lba * kSectorSize)));
        };
        fill(0, kSectors, 0);
        for (std::uint32_t lba = 0; lba < kSectors; lba++)
            read(lba, 1);
        for (std::uint32_t lba = 0; lba + 3 <= kSectors; lba += 3)
            read(lba, 3);
        for (std::uint32_t lba = kSectors; lba-- > 0;)
            read(lba, 1);
        read(10, 1);
        read(11, 1);      // from here on it is read ahead
        fill(12, 2, 99);  // some of that
        read(12, 1);
        read(13, 4);
        read(17, 100);  // more than is read ahead
        read(117, 80);
        read(197, 2);
        read(199, 1);
        CHECK(throws<std::out_of_range>([&] { read(199, 2); }));
        read(0, 1);
    }
    fs::remove_all(dir);
}

TEST(blockdev_file) {
    const fs::path dir = scratch_dir("blockdev_file");
    {
        auto dev = FileBlockDevice::create(dir / "image.bin", 64);
        CHECK(dev->sector_count() == 64);
        dev->write(63, 1, sector_of(0x7A));
        CHECK(throws<std::out_of_range>([&] { dev->write(64, 1, sector_of(1)); }));
    }
    CHECK(fs::file_size(dir / "image.bin") == 64 * kSectorSize);
    {
        auto dev = FileBlockDevice::open(dir / "image.bin", false);
        Bytes out(kSectorSize);
        dev->read(63, 1, out);
        CHECK(out == sector_of(0x7A));
        dev->read(0, 1, out);
        CHECK(out == sector_of(0));
        CHECK(throws<std::runtime_error>([&] { dev->write(0, 1, sector_of(1)); }));
    }
    write_file(dir / "odd.bin", Bytes(513, 0));
    CHECK(throws<FormatError>([&] { FileBlockDevice::open(dir / "odd.bin", false); }));
    CHECK(throws<std::runtime_error>([&] { FileBlockDevice::open(dir / "missing.bin", false); }));
    {  // One writes at a time, and others may read meanwhile.
        const auto writer = FileBlockDevice::open(dir / "image.bin", true);
        CHECK(FileBlockDevice::open(dir / "image.bin", false)->sector_count() == 64);
#ifdef _WIN32
        CHECK(throws<std::runtime_error>([&] { FileBlockDevice::open(dir / "image.bin", true); }));
#endif
    }
    CHECK(FileBlockDevice::open(dir / "image.bin", true)->sector_count() == 64);
    fs::remove_all(dir);
}

#ifdef _WIN32
// Its name is looked for in the report.
__declspec(noinline) int reads_from_nowhere(const volatile int* where) { return *where + 1; }

int note(std::string* to, void* exception) {
    *to = crash_report(exception);
    return EXCEPTION_EXECUTE_HANDLER;
}

__declspec(noinline) int report_of_a_fault(std::string* to) {
    __try {
        // NOLINTNEXTLINE(performance-no-int-to-ptr): a read of an address where nothing is is what is wanted
        return reads_from_nowhere(reinterpret_cast<const int*>(std::uintptr_t{0x1238}));
    } __except (note(to, GetExceptionInformation())) {
        return -1;
    }
}
#endif

TEST(crash_report_names_the_place) {
#ifdef _WIN32
    std::string report;
    CHECK(report_of_a_fault(&report) == -1);
    std::fputs(report.c_str(), stderr);
    const auto has = [&](const char* what) { return report.find(what) != std::string::npos; };
    CHECK(has("exception c0000005") && has("reading 0000000000001238"));
    // The function that failed, then who called it
    const std::size_t first = report.find("reads_from_nowhere (tests_m2.cpp:");
    const std::size_t second = report.find("report_of_a_fault (tests_m2.cpp:");
    CHECK(first != std::string::npos && second != std::string::npos && first < second);
    CHECK(report.find("crash_report_names_the_place", second) != std::string::npos);
    CHECK(has("  rax ") && has("r15 ") && has("the memory there: free") && has("the code there: "));
#endif
}

TEST(held_file) {
    const fs::path dir = scratch_dir("held_file");
    const fs::path file = dir / "sign";
    CHECK(throws<std::runtime_error>([&] { HeldFile none(file); }));
    write_file(file, Bytes{1, 2, 3});
    unsigned waits = 0;
    const auto waiting = [&] { waits++; };
    {
        const HeldFile mine(file, {}, waiting);
        CHECK(waits == 0 && throws<std::runtime_error>([&] { HeldFile other(file, {}, waiting); }) && waits == 1);
        CHECK(read_file(file) == Bytes({1, 2, 3}));
    }
    auto first = std::make_unique<HeldFile>(file);
    std::thread soon([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        first.reset();
    });
    {
        const HeldFile second(file, std::chrono::seconds(20), waiting);
        soon.join();
        CHECK(waits == 2 && !first);
    }
    fs::remove_all(dir);
}

TEST(blockdev_overlay) {
    const fs::path dir = scratch_dir("blockdev_overlay");
    const fs::path file = dir / "changes.vemu-overlay";
    const Bytes mark_a(32, 0xA1);
    const Bytes mark_b(32, 0xB2);
    auto base = std::make_shared<MemoryBlockDevice>(32);
    base->write(4, 1, sector_of(0x44));
    Bytes out(kSectorSize);
    {
        OverlayBlockDevice dev(base, file, mark_a);
        dev.read(4, 1, out);
        CHECK(out == sector_of(0x44));
        dev.write(4, 1, sector_of(0x55));
        dev.write(9, 1, sector_of(0x99));
        dev.write(4, 1, sector_of(0x66));  // the later write wins
        dev.read(4, 1, out);
        CHECK(out == sector_of(0x66));
        CHECK(dev.changed_sectors() == 2);
        CHECK(throws<std::out_of_range>([&] { dev.write(32, 1, sector_of(1)); }));
    }
    base->read(4, 1, out);
    CHECK(out == sector_of(0x44));  // the base never changes
    {
        OverlayBlockDevice dev(base, file, mark_a);
        Bytes three(3 * kSectorSize);
        dev.read(3, 3, three);
        CHECK(Bytes(three.begin() + kSectorSize, three.begin() + 2 * kSectorSize) == sector_of(0x66));
        CHECK(Bytes(three.begin(), three.begin() + kSectorSize) == sector_of(0));
        dev.read(9, 1, out);
        CHECK(out == sector_of(0x99));
    }
    // Another base or console: refused.
    CHECK(throws<FormatError>([&] { OverlayBlockDevice dev(base, file, mark_b); }));
    // A record cut short is ignored; the ones before it still load.
    fs::resize_file(file, fs::file_size(file) - 100);
    {
        OverlayBlockDevice dev(base, file, mark_a);
        CHECK(dev.changed_sectors() == 1);
        dev.read(4, 1, out);
        CHECK(out == sector_of(0x66));
        dev.read(9, 1, out);
        CHECK(out == sector_of(0));
        dev.write(10, 1, sector_of(0x10));
    }
    {
        OverlayBlockDevice dev(base, file, mark_a);
        dev.read(10, 1, out);
        CHECK(out == sector_of(0x10));
    }
    write_file(dir / "junk.bin", Bytes(100, 7));
    CHECK(throws<FormatError>([&] { OverlayBlockDevice dev(base, dir / "junk.bin", mark_a); }));
    fs::remove_all(dir);
}

MasterBlock sample_master_block() {
    MasterBlock mb = make_layout({{PartCode::IdStorage, PartType::Raw, false, 1024},
                                  {PartCode::Slb2, PartType::Raw, true, 0x2000},
                                  {PartCode::Slb2, PartType::Raw, false, 0x2000},
                                  {PartCode::Os0, PartType::Fat16, true, 0x8000}},
                                 0x40000);
    mb.loader_start = 0x810;
    mb.loader_count = 0x6A;
    mb.current_bl_lba = 0x800;
    mb.bank0_lba = 0x800;
    mb.bank1_lba = 0x2800;
    mb.current_os_lba = 0x4800;
    mb.partitions[3].flags = 0x12345678;
    return mb;
}

TEST(mbr_roundtrip) {
    const MasterBlock mb = sample_master_block();
    const Bytes raw = mb.serialise();
    CHECK(raw.size() == 0x200);
    CHECK(std::memcmp(raw.data(), "Sony Computer Entertainment Inc.", 32) == 0);
    CHECK(raw[0x1FE] == 0x55 && raw[0x1FF] == 0xAA);
    CHECK(rd32(raw, 0x20) == 3 && rd32(raw, 0x24) == 0x40000);
    CHECK(rd32(raw, 0x30) == 0x810 && rd32(raw, 0x34) == 0x6A && rd32(raw, 0x38) == 0x800);
    CHECK(rd32(raw, 0x3C) == 0x800 && rd32(raw, 0x40) == 0x2800 && rd32(raw, 0x44) == 0x4800);
    // Entry 0 at 0x50, entry 1 at 0x61: offset, size, code, type, active, flags.
    CHECK(rd32(raw, 0x50) == 0x200 && rd32(raw, 0x54) == 1024 && raw[0x58] == 1 && raw[0x59] == 0xDA && raw[0x5A] == 0);
    CHECK(rd32(raw, 0x61) == 0x800 && raw[0x69] == 2 && raw[0x6B] == 1);
    CHECK(rd32(raw, 0x50 + 3 * 0x11 + 11) == 0x12345678);
    // Everything after the four entries is zero up to the signature.
    for (std::size_t i = 0x50 + 4 * 0x11; i < 0x1FE; i++)
        CHECK(raw[i] == 0);
    CHECK(MasterBlock::parse(raw) == mb);
    CHECK(mb.find(PartCode::Slb2, true)->offset == 0x800);
    CHECK(mb.find(PartCode::Slb2, false)->offset == 0x2800);
    CHECK(mb.find(PartCode::Vs0, false) == nullptr);
}

TEST(mbr_rejects) {
    const Bytes good = sample_master_block().serialise();
    const auto rejected = [&](std::size_t at, std::uint8_t value) {
        Bytes bad = good;
        bad[at] = value;
        return throws<FormatError>([&] { MasterBlock::parse(bad); });
    };
    CHECK(rejected(0, 'X'));          // magic
    CHECK(rejected(0x20, 2));         // version
    CHECK(rejected(0x1FF, 0));        // signature
    CHECK(rejected(0x58, 0x0F));      // unknown code
    CHECK(rejected(0x59, 0x55));      // unknown type
    CHECK(rejected(0x57, 0x7F));      // size past the end of the device
    CHECK(rejected(0x54 + 1, 0x40));  // idstorage now overlaps the first SLB2
    CHECK(throws<FormatError>([&] { MasterBlock::parse(ByteSpan(good).first(0x100)); }));
    // HENkaku Enso's os0, from the third sector on over what is there, is taken as it is; no other place or kind is.
    const auto moved = [&](PartCode code, std::uint32_t to) {
        MasterBlock mb = sample_master_block();
        const auto it = std::ranges::find(mb.partitions, code, &Partition::code);
        CHECK(it != mb.partitions.end());
        it->offset = to;
        it->size = 0x8000;
        return mb;
    };
    const MasterBlock enso = moved(PartCode::Os0, kEnsoSector);
    CHECK(MasterBlock::parse(enso.serialise()) == enso);
    CHECK(throws<FormatError>([&] { MasterBlock::parse(moved(PartCode::Os0, kEnsoSector + 1).serialise()); }));
    CHECK(throws<FormatError>([&] { MasterBlock::parse(moved(PartCode::Slb2, kEnsoSector).serialise()); }));
    // An unused entry with a junk code is still refused, as sceutils refuses it.
    CHECK(rejected(0x50 + 10 * 0x11 + 8, 0x33));
}

TEST(layout_basic) {
    const std::vector<LayoutRequest> three = {{PartCode::IdStorage, PartType::Raw, false, 1024},
                                              {PartCode::Slb2, PartType::Raw, true, 100},
                                              {PartCode::Os0, PartType::Fat16, true, 0x801}};
    CHECK(layout_sectors(three) == 0x2000);
    const MasterBlock mb = make_layout(three, 0x2000);
    CHECK(mb.partitions[0].offset == 0x200 && mb.partitions[1].offset == 0x800 && mb.partitions[2].offset == 0x1000);
    CHECK(mb.partitions[2].size == 0x801 && mb.size == 0x2000);
    CHECK(MasterBlock::parse(mb.serialise()) == mb);
    CHECK(throws<std::invalid_argument>([&] { make_layout(three, 0x1FFF); }));
    CHECK(throws<std::invalid_argument>([&] { make_layout(std::vector<LayoutRequest>(17, three[1]), 0x100000); }));
    CHECK(throws<std::invalid_argument>([&] { make_layout({{PartCode::Os0, PartType::Fat16, true, 0}}, 0x10000); }));
}

// ---------------------------------------------------------------- idstorage and console

ConsoleSeeds fake_console_seeds() { return ConsoleSeeds{ramp(16, 0x61), ramp(0x60, 0x62), ramp(16, 0x63)}; }

SmiKeys fake_smi_keys() {
    return SmiKeys{ramp(32, 0x10), ramp(16, 0x11), ramp(16, 0x12), ramp(32, 0x13), ramp(16, 0x14), ramp(16, 0x15)};
}

TEST(idstorage_table) {
    IdStorage ids;
    CHECK(ids.bytes().size() == kIdStorageSize);
    CHECK(rd16(ids.bytes(), 0) == 0xFFF5 && rd16(ids.bytes(), 31 * 2) == 0xFFF5 && rd16(ids.bytes(), 32 * 2) == 0xFFFF);
    CHECK(!ids.leaf(0x80));
    ids.set_leaf(0x80, Bytes{1, 2, 3});
    CHECK(rd16(ids.bytes(), 32 * 2) == 0x0080);
    CHECK(*ids.sector_of(0x80) == 32);
    const Bytes leaf = *ids.leaf(0x80);
    CHECK(leaf.size() == 512 && leaf[0] == 1 && leaf[2] == 3 && leaf[3] == 0xFF && leaf[511] == 0xFF);
    CHECK(Bytes(ids.bytes().begin() + 32 * 512, ids.bytes().begin() + 33 * 512) == leaf);
    ids.set_leaf(0x81, Bytes{9});
    ids.set_leaf(0x80, Bytes{7});  // rewriting keeps the sector
    CHECK(*ids.sector_of(0x80) == 32 && *ids.sector_of(0x81) == 33);
    CHECK((*ids.leaf(0x80))[0] == 7 && (*ids.leaf(0x80))[1] == 0xFF);
    CHECK(!ids.leaf(0x82));
    CHECK(IdStorage::from_bytes(ids.bytes()).bytes() == ids.bytes());
    CHECK(throws<FormatError>([] { IdStorage::from_bytes(Bytes(1000)); }));
    CHECK(throws<FormatError>([] { IdStorage::from_bytes(Bytes(kIdStorageSize, 0)); }));
    CHECK(throws<std::invalid_argument>([&] { ids.set_leaf(0xFFF5, Bytes{1}); }));
    CHECK(throws<std::invalid_argument>([&] { ids.set_leaf(5, Bytes(513)); }));
    IdStorage full;
    for (std::uint16_t id = 0; id < 992; id++)
        full.set_leaf(id, Bytes{1});
    CHECK(throws<std::length_error>([&] { full.set_leaf(2000, Bytes{1}); }));
}

TEST(smi_roundtrip) {
    const SmiKeys keys = fake_smi_keys();
    const Bytes slot213 = ramp(32, 0x21);
    const Bytes other213 = ramp(32, 0x22);
    const Bytes leaf = build_smi_leaf(0x03650000, slot213, keys, test_rsa());
    {
        // The layer keys are the seeds ENCRYPTED with slot 0x213: second_loader starts
        // Bigmac with direction 1 (encrypt), CBC, a 256-bit slot key (sl/bigmac.c,
        // the call at sl/slb2.c:329). Opening the leaf by hand that way must work.
        const Bytes outer_key = aes_cbc_encrypt(slot213, keys.outer_key_iv, keys.outer_seed);
        const Bytes opened = aes_cbc_decrypt(outer_key, keys.outer_iv, ByteSpan(leaf).subspan(0x80, 0x180));
        Bytes signed_part(leaf.begin(), leaf.begin() + 0x80);
        signed_part.insert(signed_part.end(), opened.begin(), opened.begin() + 0x80);
        CHECK(rsa_verify_sha256(test_rsa().pub, sha256(signed_part), ByteSpan(opened).subspan(0x80, 0x100)));
        const Bytes inner_key = aes_cbc_encrypt(slot213, keys.inner_key_iv, keys.inner_seed);
        const Bytes payload = aes_cbc_decrypt(inner_key, keys.inner_iv, ByteSpan(opened).first(0x80));
        CHECK(rd32(payload, 0) == 0x03650000);
    }
    CHECK(leaf.size() == 512);
    CHECK(leaf[0] == 'S' && leaf[1] == 'M' && leaf[2] == 'I' && leaf[3] == 0);
    CHECK(rd16(leaf, 4) == 1 && rd16(leaf, 6) == 0 && rd32(leaf, 8) == 0x03650000);
    for (std::size_t i = 0x0C; i < 0x80; i++)
        CHECK(leaf[i] == 0);
    // The payload is not stored in the clear.
    CHECK(rd32(leaf, 0x80) != 0x03650000);

    const SmiContents opened = open_smi_leaf(leaf, slot213, keys, test_rsa().pub);
    CHECK(opened.min_fw == 0x03650000 && opened.signature_ok);

    CHECK(!open_smi_leaf(leaf, other213, keys, test_rsa().pub).signature_ok);
    RsaPublicKey other = test_rsa().pub;
    other.modulus[200] ^= 0x10;
    other.modulus[255] |= 1;
    CHECK(!open_smi_leaf(leaf, slot213, keys, other).signature_ok);
    Bytes bad = leaf;
    bad[0x10] = 1;
    CHECK(throws<FormatError>([&] { open_smi_leaf(bad, slot213, keys, test_rsa().pub); }));
    bad = leaf;
    bad[0] = 'X';
    CHECK(throws<FormatError>([&] { open_smi_leaf(bad, slot213, keys, test_rsa().pub); }));
    bad = leaf;
    bad[0x90] ^= 1;  // inside the signed, encrypted payload
    CHECK(!open_smi_leaf(bad, slot213, keys, test_rsa().pub).signature_ok);
    CHECK(throws<std::invalid_argument>([&] { build_smi_leaf(1, Bytes(16), keys, test_rsa()); }));
}

TEST(idstorage_defaults) {
    IdStorage ids;
    write_default_leaves(ids);
    const Bytes product = *ids.leaf(0x115);
    CHECK(std::memcmp(product.data(), "PDEL100000010000", 16) == 0 && product[16] == 0xFF);
    CHECK(!ids.leaf(0x100) && !ids.leaf(0x80));
    CHECK(*ids.leaf(0x07E) == Bytes(512, 0) && *ids.leaf(0x000) == Bytes(512, 0));
    CHECK((*ids.leaf(0x11A))[0] == 1 && (*ids.leaf(0x11A))[1] == 0xFF);
    // Everything fits in the first 256 sectors, where sceutils' extractor looks.
    for (std::uint16_t id : {std::uint16_t{0x7F}, std::uint16_t{0x115}, std::uint16_t{0x11C}})
        CHECK(*ids.sector_of(id) < 255);
}

// Consoles are slow to make (an RSA key each); tests share these two.
const Console& console_a() {
    static const Console c = [] {
        Random r = Random::from_seed(bytes_in("console a"));
        return Console::create(r);
    }();
    return c;
}
const Console& console_b() {
    static const Console c = [] {
        Random r = Random::from_seed(bytes_in("console b"));
        return Console::create(r);
    }();
    return c;
}

TEST(console_create) {
    const Console& a = console_a();
    const Console& b = console_b();
    CHECK(a.slot(0x206).size() == 32);
    CHECK(Bytes(a.slot(0x206).begin(), a.slot(0x206).end()) != Bytes(b.slot(0x206).begin(), b.slot(0x206).end()));
    CHECK(Bytes(a.slot(0x206).begin(), a.slot(0x206).end()) != Bytes(a.slot(0x207).begin(), a.slot(0x207).end()));
    CHECK(a.fingerprint() != b.fingerprint() && a.fingerprint().size() == 32);
    CHECK(a.smi_key().pub.modulus != b.smi_key().pub.modulus);
    Random again = Random::from_seed(bytes_in("console a"));
    const Console a2 = Console::create(again);
    CHECK(a2.fingerprint() == a.fingerprint() && a2.smi_key().der == a.smi_key().der);
    CHECK(throws<std::out_of_range>([&] { a.slot(0x208); }));
    CHECK(throws<std::out_of_range>([&] { a.slot(0x344); }));
    CHECK(Console::owned_slots().size() == 23);
    CHECK(a.nvs().size() == kNvsSize && a.nvs()[0x480] == 1 && a.nvs()[0x4C4] == 0 && a.nvs()[0x400] == 0xFF);
    CHECK(a.installed_version() == 0 && !a.idstorage().leaf(0x80) && a.idstorage().leaf(0x115));
}

// DIP switches are bits of the syscon's scratchpad, where second_loader reads them
// (docs/boot/kbl-param.md).
TEST(console_memory_card) {
    const fs::path dir = scratch_dir("console_memory_card");
    Random random = Random::from_seed(hex("0c"));
    Console c = Console::create(random);
    CHECK(!c.memory_card() && c.nvs()[0x486] == 0xFF);
    c.set_memory_card(true);
    CHECK(c.memory_card() && c.nvs()[0x486] == 0xFE);
    c.save(dir);
    c = Console::load(dir);
    CHECK(c.memory_card());
    c.set_memory_card(false);
    CHECK(!c.memory_card() && c.nvs()[0x486] == 0xFF);
}

// What a development kit's CP puts into the scratchpad before the kit starts.
TEST(console_cp_words) {
    const auto word = [](const Bytes& pad, unsigned n) { return rd32(pad, kDipSwitchOffset + 4 * n); };
    const auto is = [&](const Bytes& pad, std::initializer_list<std::uint32_t> words) {
        unsigned n = 0;
        for (std::uint32_t w : words) {
            if (word(pad, n++) != w)
                return false;
        }
        return true;
    };
    // One that has heard nothing yet: development mode and the memory size, as a CP is shipped.
    Bytes pad(kScratchpadSize, 0);
    pad[3] = 9;
    Console::give_cp_words(pad, 1'700'000'100, 1'700'000'000);
    CHECK(is(pad, {1'700'000'100, 0x00041301, 1'700'000'000, 0, 0x80000001, 0, 0, 0}) && pad[3] == 9);
    // Again, later: the settings are as they are now.
    wr32(pad, kDipSwitchOffset + 16, 0x00000001);
    wr32(pad, kDipSwitchOffset + 24, 0x20);
    Console::give_cp_words(pad, 1'800'000'000, 1'800'000'000);
    CHECK(is(pad, {1'800'000'000, 0x00041301, 1'800'000'000, 0, 1, 0, 0x20, 0}));
    // Release mode: only 159 is another.
    Random random = Random::from_seed(Bytes(32, 5));
    Console c = Console::create(random);
    c.set_development_mode(false);
    CHECK(is(c.scratchpad(), {0, 0x00041301, 0, 0, 1, 0, 0, 0}) && !c.dip_switch(159) && c.dip_switch(128));
    // A console made with --dip 32 before there was --release stays in it.
    Bytes old(kScratchpadSize, 0);
    wr32(old, kDipSwitchOffset + 4, 1);
    Console::give_cp_words(old, 5, 5);
    CHECK(is(old, {5, 0x00041301, 5, 0, 0, 0, 0, 0}));
}

TEST(console_mode) {
    Console c = console_a();
    CHECK(c.development_mode() && !c.dip_switch(159));  // from the first start on, and asking changes nothing
    c.set_development_mode(false);
    CHECK(!c.development_mode());
    c.set_development_mode(true);
    CHECK(c.development_mode() && c.dip_switch(128) && c.dip_switch(159));
    // Made with switches 32, 197 and 203: in release mode, and 203 would keep the loader from setting its own.
    Console old = console_a();
    for (const unsigned n : {32, 197, 203})
        old.set_dip_switch(n, true);
    CHECK(!old.development_mode());
    old.set_development_mode(true);
    CHECK(old.development_mode() && old.dip_switch(128) && old.dip_switch(197) && !old.dip_switch(203));
}

// Switch 152 counts in development mode, which a new console has once it was switched on.
TEST(console_plays_ps_tv) {
    Console c = console_a();
    CHECK(!c.plays_ps_tv());
    c.set_dip_switch(152, true);
    CHECK(c.plays_ps_tv());
    CHECK(!c.dip_switch(159));  // asking changes nothing
    c.set_development_mode(false);
    CHECK(!c.plays_ps_tv());
    c.set_dip_switch(159, true);
    CHECK(c.plays_ps_tv());
    c.set_dip_switch(152, false);
    CHECK(!c.plays_ps_tv());
}

TEST(console_dip_switches) {
    const fs::path dir = scratch_dir("console_dip_switches");
    Console c = console_a();
    // A console as it is made has every switch off.
    CHECK(c.scratchpad() == Bytes(kScratchpadSize, 0));
    for (unsigned n = 0; n < 256; n++)
        CHECK(!c.dip_switch(n));
    c.set_dip_switch(197, true);
    CHECK(c.dip_switch(197) && !c.dip_switch(196) && !c.dip_switch(198));
    // Switch n is bit n & 31 of word n >> 5, the words little-endian from offset 0xE0.
    Bytes expected(kScratchpadSize, 0);
    expected[0xE0 + 4 * 6 + 0] = 0x20;  // 197 = word 6, bit 5
    CHECK(c.scratchpad() == expected);
    c.set_dip_switch(159, true);  // word 4, bit 31
    c.set_dip_switch(0, true);
    c.set_dip_switch(255, true);
    expected[0xE0 + 4 * 4 + 3] = 0x80;
    expected[0xE0] = 0x01;
    expected[0xFF] = 0x80;
    CHECK(c.scratchpad() == expected);
    c.set_dip_switch(0, false);
    c.set_dip_switch(255, false);
    c.set_dip_switch(255, false);  // off twice is off
    CHECK(!c.dip_switch(0) && !c.dip_switch(255) && c.dip_switch(159) && c.dip_switch(197));
    // Word 3 is the ASLR seed, which second_loader draws itself: not a switch to set.
    for (unsigned n : {96u, 97u, 111u, 127u}) {
        const Bytes before = c.scratchpad();
        try {
            c.set_dip_switch(n, true);
            CHECK(false);
        } catch (const std::invalid_argument& e) {
            CHECK(std::string(e.what()).find("ASLR") != std::string::npos);
        }
        CHECK(throws<std::invalid_argument>([&] { c.set_dip_switch(n, false); }));
        CHECK(c.scratchpad() == before && !c.dip_switch(n));
    }
    c.set_dip_switch(95, true);
    c.set_dip_switch(128, true);
    CHECK(c.dip_switch(95) && c.dip_switch(128));
    c.set_dip_switch(95, false);
    c.set_dip_switch(128, false);
    // There are 256.
    CHECK(throws<std::invalid_argument>([&] { c.set_dip_switch(256, true); }));
    CHECK(throws<std::invalid_argument>([&] { (void)c.dip_switch(256); }));

    c.save(dir / "one");
    const Console loaded = Console::load(dir / "one");
    CHECK(loaded.dip_switch(197) && loaded.dip_switch(159) && !loaded.dip_switch(196) && !loaded.dip_switch(0));
    CHECK(loaded.scratchpad() == c.scratchpad() && loaded.fingerprint() == c.fingerprint());
    // What an installation writes back keeps them.
    loaded.save_state(dir / "one");
    CHECK(Console::load(dir / "one").dip_switch(197));
    // And a console saved without any is as before: a scratchpad of zeros.
    console_a().save(dir / "plain");
    CHECK(read_file(dir / "plain" / "scratchpad.bin") == Bytes(kScratchpadSize, 0));
    for (unsigned n = 0; n < 256; n++)
        CHECK(!Console::load(dir / "plain").dip_switch(n));
}

TEST(console_save_load) {
    const fs::path dir = scratch_dir("console_save_load");
    Console c = console_a();
    c.set_installed_version(0x03650000, fake_smi_keys());
    c.save(dir / "one");
    CHECK(fs::file_size(dir / "one" / "keyring.bin") == 736);
    const Console loaded = Console::load(dir / "one");
    CHECK(loaded.installed_version() == 0x03650000);
    loaded.save(dir / "two");
    for (const char* name : {"console.json", "keyring.bin", "idstorage.bin", "nvs.bin", "smi_key.der"})
        CHECK(read_file(dir / "one" / name) == read_file(dir / "two" / name));
    // What a run leaves in the syscon; the rest of the directory stays.
    CHECK(!loaded.clock() && !fs::exists(dir / "two" / "clock.bin"));
    Console used = loaded;
    used.nvs()[0x500] ^= 0xFF;
    used.scratchpad()[3] ^= 0xFF;
    used.clock() = Console::Clock{1000, 0x1'0000'0005};
    used.save_syscon(dir / "two");
    const Console back = Console::load(dir / "two");
    CHECK(back.nvs() == used.nvs() && back.scratchpad() == used.scratchpad() && back.clock());
    CHECK(back.clock()->half_seconds == 1000 && back.clock()->stopped == 0x1'0000'0005);
    CHECK(back.clock()->at(0x1'0000'000F) == 1020 && back.clock()->at(0x1'0000'0001) == 1000);
    CHECK(read_file(dir / "one" / "idstorage.bin") == read_file(dir / "two" / "idstorage.bin"));
    // Which program its communication processor has. There is none but the emulator's before an update brings one.
    CHECK(!back.cp_firmware() && !fs::exists(dir / "two" / "cp.bin"));
    used.cp_firmware() = 0x01040002;
    used.save_cp(dir / "two");
    CHECK(Console::load(dir / "two").cp_firmware() == 0x01040002u);
    used.cp_firmware() = 0x01040003;
    used.save_state(dir / "two");
    CHECK(Console::load(dir / "two").cp_firmware() == 0x01040003u);
    const std::string json = [&] {
        const Bytes b = read_file(dir / "one" / "console.json");
        return std::string(b.begin(), b.end());
    }();
    CHECK(json.find("not_generated") != std::string::npos && json.find("0x03650000") != std::string::npos);

    const auto message = [&](const fs::path& d) -> std::string {
        try {
            Console::load(d);
        } catch (const FormatError& e) {
            return e.what();
        }
        return "";
    };
    fs::remove(dir / "two" / "nvs.bin");
    CHECK(message(dir / "two").find("nvs.bin") != std::string::npos);
    c.save(dir / "two");
    fs::resize_file(dir / "two" / "keyring.bin", 700);
    const std::string truncated = message(dir / "two");
    CHECK(truncated.find("keyring.bin") != std::string::npos && truncated.find("736") != std::string::npos);
    c.save(dir / "two");
    write_file(dir / "two" / "smi_key.der", Bytes(50, 1));
    CHECK(message(dir / "two").find("smi_key.der") != std::string::npos);
    c.save(dir / "two");
    write_file(dir / "two" / "idstorage.bin", Bytes(kIdStorageSize, 0));
    CHECK(message(dir / "two").find("idstorage.bin") != std::string::npos);
    CHECK(message(dir / "none").find("console.json") != std::string::npos);
    fs::remove_all(dir);
}

TEST(console_install_version) {
    Console c = console_a();
    const SmiKeys keys = fake_smi_keys();
    c.set_installed_version(0x03650000, keys);
    const SmiContents smi = open_smi_leaf(*c.idstorage().leaf(0x80), c.slot(0x213), keys, c.smi_key().pub);
    CHECK(smi.min_fw == 0x03650000 && smi.signature_ok);
    // The version sector of the syscon's storage is sealed separately (console_format2
    // in tests_m3.cpp); set_installed_version leaves the storage alone.
    CHECK(c.nvs() == console_a().nvs() && c.nvs()[0x40] == 0xFF);
    c.set_installed_version(0x03700000, keys);
    CHECK(open_smi_leaf(*c.idstorage().leaf(0x80), c.slot(0x213), keys, c.smi_key().pub).min_fw == 0x03700000);
    CHECK(c.installed_version() == 0x03700000);
    // Another console cannot open this one's leaf.
    CHECK(!open_smi_leaf(*c.idstorage().leaf(0x80), console_b().slot(0x213), keys, c.smi_key().pub).signature_ok);
}

// ---------------------------------------------------------------- loader images

// Made-up loader keys. Set 1 of slots 0x208-0x20D differs from set 0.
LoaderKeys fake_loader_keys() {
    LoaderKeys k;
    k.seed_slot8 = ramp(32, 0x30);
    k.iv_layer_slot8 = ramp(16, 0x31);
    k.seed_slot20 = ramp(32, 0x32);
    k.slot_344 = ramp(32, 0x33);
    for (int set = 0; set < 2; set++) {
        for (int rev = 0; rev < 6; rev++)
            k.slot_208[set][rev] = ramp(32, static_cast<std::uint8_t>(0x40 + set * 0x10 + rev));
    }
    for (int rev = 0; rev < 6; rev++)
        k.iv_loader_key[rev] = ramp(16, static_cast<std::uint8_t>(0x60 + rev));
    for (int i = 0; i < 5; i++)
        k.iv_aux_key[i] = ramp(16, static_cast<std::uint8_t>(0x68 + i));
    k.iv_stored_hmac = ramp(16, 0x70);
    k.iv_body = ramp(16, 0x71);
    k.rsa_moduli = {test_rsa().pub.modulus, test_rsa().pub.modulus};
    return k;
}

struct LoaderShape {
    int set = 0;
    std::uint16_t key_rev = 0, sig_rev = 0;
    std::size_t records = 0;  // size of the records after the key policy block
};

// A complete .enc image that passes first_loader's checks: the inverse of load_loader.
Bytes build_signed_loader(const Bytes& body, const LoaderKeys& k, const LoaderShape& shape = {}) {
    const std::size_t version_size = 0x10;
    const std::size_t header_size = 0x2B0 + version_size + shape.records;
    const std::size_t auth = header_size - 0x1E0;
    Bytes image(header_size + body.size(), 0);
    wr32(image, 0x00, 0x64B2C8E5);
    wr32(image, 0x04, static_cast<std::uint32_t>(header_size));
    wr32(image, 0x08, static_cast<std::uint32_t>(version_size));
    wr32(image, 0x0C, static_cast<std::uint32_t>(shape.records));
    wr32(image, 0x10, static_cast<std::uint32_t>(body.size()));
    wr16(image, 0x14, shape.key_rev);
    wr16(image, 0x16, shape.sig_rev);
    put(image, 0x20, sha256(body));
    put(image, 0x40, bytes_in("test loader 1.0"));
    put(image, 0x50, ramp(0x90 + shape.records, 0xC0));  // key policy block and records

    const Bytes slot_a = ramp(32, 0x90);
    const Bytes& master = k.slot_208[shape.set][shape.key_rev];
    put(image, auth, aes_cbc_encrypt(master, k.iv_loader_key[shape.key_rev], slot_a));
    for (int i = 0; i < 5; i++) {
        put(image, auth + 32 * (i + 1),
            aes_cbc_encrypt(master, k.iv_aux_key[i], ramp(32, static_cast<std::uint8_t>(0x91 + i))));
    }
    const Bytes encrypted = aes_cbc_encrypt(ByteSpan(slot_a).first(16), k.iv_body, body);
    put(image, header_size, encrypted);
    const Bytes slot20 = aes_ecb_encrypt(k.slot_344, k.seed_slot20);
    put(image, auth + 0xC0, aes_cbc_encrypt(slot_a, k.iv_stored_hmac, hmac_sha256(slot20, encrypted)));

    Bytes block(256, 0xFF);
    block[0] = 0;
    block[1] = 1;
    block[0xCD] = 0;
    put(block, 0xCE, loader_signature_prefix());
    put(block, 0xE0, hmac_sha256(slot20, ByteSpan(image).first(header_size - 0x100)));
    put(image, auth + 0xE0, rsa_private(test_rsa(), block));
    return image;
}

Bytes loader_body(std::size_t size = 0x400, std::uint8_t first = 0) {
    Bytes body(size);
    for (std::size_t i = 0; i < size; i++)
        body[i] = static_cast<std::uint8_t>(first + i * 13 + (i >> 4));
    return body;
}

Bytes own(ByteSpan s) { return {s.begin(), s.end()}; }

TEST(personalise_roundtrip) {
    const LoaderKeys k = fake_loader_keys();
    const Bytes enc = build_signed_loader(loader_body(), k);
    const Bytes slot8_a = derive_slot8(console_a().slot(0x206), k);
    const Bytes slot8_b = derive_slot8(console_b().slot(0x206), k);
    CHECK(slot8_a != slot8_b);
    CHECK(Bytes(slot8_a.begin(), slot8_a.begin() + 32) == aes_ecb_encrypt(console_a().slot(0x206), k.seed_slot8));
    const Bytes enp = personalise(enc, slot8_a);
    CHECK(enp.size() == enc.size() && enp != enc);
    CHECK(depersonalise(enp, slot8_a) == enc);
    CHECK(personalise(enc, slot8_b) != enp);
    // Only the authentication block and the body change: header size 0x2C0, so from 0xE0.
    CHECK(Bytes(enp.begin(), enp.begin() + 0xE0) == Bytes(enc.begin(), enc.begin() + 0xE0));
    CHECK(enp[0xE0] != enc[0xE0] || enp[0xE1] != enc[0xE1]);
    // The layer is AES-128-CBC with the first half of slot 8.
    CHECK(Bytes(enp.begin() + 0xE0, enp.end()) ==
          aes_cbc_encrypt(ByteSpan(slot8_a).first(16), k.iv_layer_slot8, ByteSpan(enc).subspan(0xE0)));
    // Trailing bytes after the body are left alone.
    Bytes padded = enc;
    padded.insert(padded.end(), 0x30, 0xEE);
    const Bytes padded_enp = personalise(padded, slot8_a);
    CHECK(Bytes(padded_enp.end() - 0x30, padded_enp.end()) == Bytes(0x30, 0xEE));
    CHECK(throws<std::invalid_argument>([&] { personalise(enc, Bytes(32)); }));
}

TEST(loader_checks_pass) {
    const LoaderKeys k = fake_loader_keys();
    const Bytes slot206 = own(console_a().slot(0x206));
    for (const LoaderShape& shape : {LoaderShape{0, 0, 0, 0}, LoaderShape{1, 3, 1, 0x20}}) {
        const Bytes body = loader_body(0x800, static_cast<std::uint8_t>(shape.set));
        const Bytes enp = personalise(build_signed_loader(body, k, shape), derive_slot8(slot206, k));
        const LoadedLoader got = load_loader(enp, slot206, k);
        CHECK(got.body == body);
        CHECK(got.key_revision == shape.key_rev && got.signature_revision == shape.sig_rev);
        CHECK(got.slot208_set == shape.set);
        CHECK(got.hmac_key_bytes == 32 && got.rsa_byte_order == "big-endian");
        CHECK(got.keyring.at(0xA).value == ramp(32, 0x90) && got.keyring.at(0xA).verified);
        CHECK(got.keyring.at(0xB).value == ramp(32, 0x91) && !got.keyring.at(0xB).verified);
        CHECK(got.keyring.at(0xF).value == ramp(32, 0x95));
        CHECK(got.keyring.at(0x20).value == aes_ecb_encrypt(k.slot_344, k.seed_slot20));
        CHECK(got.keyring.at(8).value == aes_ecb_encrypt(slot206, k.seed_slot8));
        CHECK(got.key_policy == ramp(0x90 + shape.records, 0xC0));
        CHECK(got.protect_commands.size() == 5 + 128 + 6 + 1);
        CHECK(got.protect_commands.front() == 0x1C1E0008 && got.protect_commands[4] == 0x1C1F0344);
        CHECK(got.protect_commands[5] == 0x10000700 && got.protect_commands[132] == 0x1000077F);
        CHECK(got.protect_commands[133] == 0x1C1F0208 && got.protect_commands.back() == 0x1C1F0020);
        // Slot 0xA is locked last, after the image's key policy has been applied.
        CHECK(got.protect_after_policy == std::vector<std::uint32_t>{0x1C1F000A});
    }
    // Sony's images and the key file hold the signature and the modulus least significant
    // byte first; that form verifies too, and the result says which was found.
    LoaderKeys swapped = k;
    swapped.rsa_moduli[0] = Bytes(k.rsa_moduli[0].rbegin(), k.rsa_moduli[0].rend());
    Bytes enc = build_signed_loader(loader_body(), k);
    std::reverse(enc.begin() + 0x1C0, enc.begin() + 0x2C0);
    const Bytes enp = personalise(enc, derive_slot8(slot206, k));
    CHECK(load_loader(enp, slot206, swapped).rsa_byte_order == "little-endian");
    // Mixed orders are not a real case and do not verify.
    CHECK(throws<Stage0Error>([&] { load_loader(enp, slot206, k); }));
}

TEST(loader_checks_fail) {
    const LoaderKeys k = fake_loader_keys();
    const Bytes slot206 = own(console_a().slot(0x206));
    const Bytes slot8 = derive_slot8(slot206, k);
    const Bytes enc = build_signed_loader(loader_body(), k);
    const Bytes enp = personalise(enc, slot8);
    std::string last;
    const auto step = [&](const Bytes& image, const Bytes& slot, const LoaderKeys& keys) -> int {
        try {
            load_loader(image, slot, keys);
        } catch (const Stage0Error& e) {
            last = e.what();
            CHECK(!has_hex_run(last));
            return static_cast<int>(e.step);
        }
        return 0;
    };
    const auto damaged = [&](std::size_t at) {  // damage under the console layer
        Bytes bad = enc;
        bad[at] ^= 0x01;
        return personalise(bad, slot8);
    };
    CHECK(step(enp, slot206, k) == 0);
    CHECK(step(damaged(0x2C0 + 0x100), slot206, k) == static_cast<int>(Stage0Step::BodyHmac));
    CHECK(step(damaged(0x50), slot206, k) == static_cast<int>(Stage0Step::Signature));             // key policy block
    CHECK(step(damaged(0x18), slot206, k) == static_cast<int>(Stage0Step::Signature));             // header word
    CHECK(step(damaged(0xE0 + 0xE0 + 5), slot206, k) == static_cast<int>(Stage0Step::Signature));  // signature
    // The stored body HMAC lies inside the signed part of the header.
    CHECK(step(damaged(0xE0 + 0xC0), slot206, k) == static_cast<int>(Stage0Step::Signature));
    CHECK(step(enp, own(console_b().slot(0x206)), k) == static_cast<int>(Stage0Step::Signature));
    CHECK(last.find("another console") != std::string::npos);

    LoaderKeys wrong = k;
    wrong.slot_344[0] ^= 1;
    CHECK(step(enp, slot206, wrong) == static_cast<int>(Stage0Step::Signature));
    wrong = k;
    wrong.slot_208[0][0][0] ^= 1;
    CHECK(step(enp, slot206, wrong) == static_cast<int>(Stage0Step::BodyHmac));
    wrong = k;
    wrong.iv_body[0] ^= 1;
    CHECK(step(enp, slot206, wrong) == static_cast<int>(Stage0Step::Body));
    wrong = k;
    wrong.rsa_moduli.clear();
    CHECK(step(enp, slot206, wrong) == static_cast<int>(Stage0Step::Signature));

    Bytes bad = enp;
    wr32(bad, 0x04, 0x2C4);  // header parts no longer add up
    CHECK(step(bad, slot206, k) == static_cast<int>(Stage0Step::Header));
    bad = enp;
    wr16(bad, 0x14, 6);
    CHECK(step(bad, slot206, k) == static_cast<int>(Stage0Step::Header));
    bad = enp;
    bad[0] ^= 1;
    CHECK(step(bad, slot206, k) == static_cast<int>(Stage0Step::Header));
    CHECK(step(Bytes(enp.begin(), enp.begin() + 0x300), slot206, k) == static_cast<int>(Stage0Step::Header));
}

TEST(slsk_limits) {
    SlskHeader h{};
    h.magic = 0x64B2C8E5;
    h.image_size = 0x2C0;
    h.first_part_size = 0x10;
    h.second_part_size = 0;
    h.decoded_size = 0x8000;
    const auto bad = [](SlskHeader x) { return throws<FormatError>([&] { check_first_loader_limits(x); }); };
    CHECK(!bad(h));
    SlskHeader x = h;
    x.image_size = 0x2A0;
    CHECK(bad(x));
    x = h;
    x.first_part_size = 0x20;
    CHECK(bad(x));
    x = h;
    x.image_size = 0x10000;
    x.first_part_size = 0x10000 - 0x2B0;
    CHECK(bad(x));
    x = h;
    x.decoded_size = 0x1BC00 - 0x2C0;
    CHECK(bad(x));
    x.decoded_size = 0x1BC00 - 0x2C0 - 0x10;
    CHECK(!bad(x));
    x = h;
    x.key_index = 6;
    CHECK(bad(x));
    x = h;
    x.signing_key_index = 16;
    CHECK(bad(x));
    x.signing_key_index = 15;
    x.key_index = 5;
    CHECK(!bad(x));
    // parse_slsk itself still reads headers first_loader would refuse.
    Bytes image(0x40 + 0x20, 0);
    wr32(image, 0, 0x64B2C8E5);
    wr32(image, 4, 0x40);
    wr32(image, 0x10, 0x20);
    CHECK(parse_slsk(image).image_size == 0x40);
}

// Sony's own 3.65 loaders through first_loader's checks, with the user's key file.
TEST(loader_real_365) {
    const fs::path fw = env_or_skip("VITAEMU_FW_365");
    const KeysPage page = KeysPage::load(fs::path(env_or_skip("VITAEMU_KEYS")) / "keys_page.txt");
    const LoaderKeys k = loader_keys_from(page);
    const Bytes slot206 = own(console_a().slot(0x206));
    for (const char* name : {"second_loader", "secure_kernel"}) {
        const Bytes enc = read_file(fw / "SLB2" / (std::string(name) + ".enc"));
        const Bytes enp = personalise(enc, derive_slot8(slot206, k));
        const LoadedLoader got = load_loader(enp, slot206, k);
        std::printf("  %s: key revision %u, signature revision %u, slot 0x208 set %d, HMAC key %d bytes, RSA key %s\n",
                    name, got.key_revision, got.signature_revision, got.slot208_set, got.hmac_key_bytes,
                    got.rsa_byte_order.c_str());
        CHECK(got.body == read_file(fw / "SLB2_dec" / (std::string(name) + ".bin")));
    }
}

// ---------------------------------------------------------------- install and stage 0

// An SLB2 image: a one-sector directory, then each file on a sector boundary.
Bytes build_slb2(const std::vector<std::pair<std::string, Bytes>>& files) {
    Bytes image(0x200, 0);
    wr32(image, 0, 0x32424C53);
    wr32(image, 0x0C, static_cast<std::uint32_t>(files.size()));
    for (std::size_t i = 0; i < files.size(); i++) {
        const std::size_t at = (image.size() + 511) / 512 * 512;
        image.resize(at);
        wr32(image, 0x20 + i * 0x30, static_cast<std::uint32_t>(at / 512));
        wr32(image, 0x24 + i * 0x30, static_cast<std::uint32_t>(files[i].second.size()));
        std::memcpy(image.data() + 0x30 + i * 0x30, files[i].first.data(), files[i].first.size());
        put(image, at, files[i].second);
    }
    image.resize((image.size() + 511) / 512 * 512);
    return image;
}

// A FAT boot sector declaring `sectors`, followed by `fill`.
Bytes fat_image(std::uint32_t sectors, std::size_t size, std::uint8_t fill) {
    Bytes image(size, fill);
    std::fill(image.begin(), image.begin() + 0x200, std::uint8_t{0});
    wr16(image, 0x0B, 512);
    if (sectors < 0x10000) {
        wr16(image, 0x13, static_cast<std::uint16_t>(sectors));
    } else {
        wr32(image, 0x20, sectors);
    }
    image[0x1FE] = 0x55;
    image[0x1FF] = 0xAA;
    return image;
}

struct SyntheticFirmware {
    Bytes second_loader, secure_kernel;  // the loaders' code
    Bytes os0, vs0;
    Bytes slb2;  // as the update ships it
    PupImages pup;
};

// What unpack_pup_to_memory would give for a small made-up update.
SyntheticFirmware synthetic_firmware(std::uint32_t version = 0x03650000, std::uint8_t tag = 0,
                                     const Bytes* second_loader = nullptr) {
    const LoaderKeys k = fake_loader_keys();
    SyntheticFirmware fw;
    fw.second_loader = second_loader ? *second_loader : loader_body(0x1200, static_cast<std::uint8_t>(0x10 + tag));
    fw.secure_kernel = loader_body(0x900, static_cast<std::uint8_t>(0x20 + tag));
    const Bytes sl = build_signed_loader(fw.second_loader, k);
    const Bytes sk = build_signed_loader(fw.secure_kernel, k, {1, 2, 1, 0});
    fw.slb2 = build_slb2({{"second_loader.enp", Bytes(sl.size(), 0xEE)},  // someone else's layer: must be replaced
                          {"second_loader.enc", sl},
                          {"secure_kernel.enp", Bytes(sk.size(), 0xEE)},
                          {"secure_kernel.enc", sk},
                          {"kernel_boot_loader.self", Bytes(700, 0x4B)}});
    fw.os0 = fat_image(0x3000, 0x1800 * 512, static_cast<std::uint8_t>(0xA0 + tag));  // declares twice its length
    fw.vs0 = fat_image(0x20000, 0x400 * 512, static_cast<std::uint8_t>(0xB0 + tag));
    fw.pup.version = version;
    fw.pup.images["boot_slb2"] = fw.slb2;
    fw.pup.images["os0"] = fw.os0;
    fw.pup.images["vs0"] = fw.vs0;
    fw.pup.skipped = {"devkit_cp"};
    return fw;
}

Bytes partition_bytes(BlockDevice& dev, const Partition& p, std::size_t size) {
    return dev.read_bytes(std::uint64_t{p.offset} * 512, size);
}

TEST(slb2_replace) {
    const Bytes original = build_slb2({{"a.enp", Bytes(600, 1)}, {"b.bin", Bytes(100, 2)}});
    Bytes image = original;
    slb2_replace(image, "a.enp", Bytes(600, 9));
    CHECK(slb2_read(image, "a.enp") == Bytes(600, 9));
    CHECK(slb2_read(image, "b.bin") == Bytes(100, 2));
    CHECK(Bytes(image.begin(), image.begin() + 0x200) == Bytes(original.begin(), original.begin() + 0x200));
    CHECK(image.size() == original.size());
    std::string what;
    try {
        slb2_replace(image, "a.enp", Bytes(601, 9));
    } catch (const FormatError& e) {
        what = e.what();
    }
    CHECK(what.find("600") != std::string::npos && what.find("601") != std::string::npos);
    CHECK(throws<FormatError>([&] { slb2_replace(image, "c.bin", Bytes(1)); }));
    CHECK(throws<FormatError>([&] { slb2_read(image, "c.bin"); }));

    // A new name goes into the directory and nowhere else, and nothing of a longer one stays.
    slb2_rename(image, "a.enp", "a.enp_");
    slb2_rename(image, "b.bin", "b");
    CHECK(slb2_read(image, "a.enp_") == Bytes(600, 9) && slb2_read(image, "b") == Bytes(100, 2));
    CHECK(image[0x60] == 'b' &&
          std::all_of(image.begin() + 0x61, image.begin() + 0x80, [](std::uint8_t b) { return b == 0; }));
    CHECK(image.size() == original.size());
    CHECK(throws<FormatError>([&] { slb2_rename(image, "a.enp", "c"); }));
    CHECK(throws<FormatError>([&] { slb2_rename(image, "b", ""); }));
    CHECK(throws<FormatError>([&] { slb2_rename(image, "b", std::string(32, 'x')); }));
    slb2_rename(image, "b", std::string(31, 'x'));
    CHECK(slb2_read(image, std::string(31, 'x')) == Bytes(100, 2));

    // What follows the last file, as in a partition, is not of the image.
    Bytes partition = original;
    partition.resize(original.size() + 4096, 0x77);
    const ByteSpan contents = slb2_contents(partition);
    CHECK(Bytes(contents.begin(), contents.end()) == original);
}

TEST(unpack_memory_matches_disk) {
    const fs::path dir = scratch_dir("unpack_memory");
    const Bytes slb2 = build_slb2({{"prog_rvk.bin", Bytes(300, 5)}});
    const Bytes pup = testfw::update_file({
        {0x301, testfw::update_package(Bytes(3000, 0xB2), 0x0A, 2, 2)},  // vs0 part 2, stored first
        {0x302, testfw::update_package(Bytes(2000, 0xB1), 0x0A, 1, 2)},
        {0x303, testfw::update_package(Bytes(500, 0xA0), 0x01, 1, 1)},  // os0
        {0x304, testfw::update_package(Bytes(400, 0xC0), 0x16, 1, 2)},  // vs0_tarpatch
        {0x305, testfw::update_package(Bytes(64, 0xD0), 0x0B, 1, 1)},   // cp firmware
        {0x306, testfw::update_package(slb2, 0x09, 1, 1)},
    });
    write_file(dir / "test.pup", pup);
    const KeyStore keys = testfw::update_keys();
    const PupImages mem = unpack_pup_to_memory(dir / "test.pup", keys);
    unpack_pup(dir / "test.pup", dir / "out", keys);
    CHECK(mem.version == 0x03650000 && mem.report.failures.empty());
    CHECK(mem.images.size() == 3);
    CHECK(mem.images.at("vs0") == read_file(dir / "out" / "PUP_dec" / "vs0.bin"));
    CHECK(mem.images.at("os0") == read_file(dir / "out" / "PUP_dec" / "os0.bin"));
    CHECK(mem.images.at("boot_slb2") == read_file(dir / "out" / "PUP_dec" / "boot_slb2-00.bin"));
    CHECK(mem.skipped.size() == 1 && mem.syscon_updates.empty());
    CHECK(mem.vs0_tars == std::vector<Bytes>{Bytes(400, 0xC0)} && mem.vs0_lists.empty());
    // A package with no key is reported and the rest still come through.
    KeyStore none;
    const PupImages failed = unpack_pup_to_memory(dir / "test.pup", none);
    CHECK(failed.images.empty() && failed.report.failures.size() == 5);
    fs::remove_all(dir);
}

// The syscon's packages, one for each board: kept apart, and still not for the storage.
TEST(unpack_syscon_updates) {
    const fs::path dir = scratch_dir("unpack_syscon_updates");
    const Bytes first(700, 0x51);
    const Bytes second(900, 0x52);
    write_file(dir / "test.pup", testfw::update_file({
                                     {0x301, testfw::update_package(first, 0x08, 1, 1)},
                                     {0x302, testfw::update_package(Bytes(500, 0xA0), 0x01, 1, 1)},  // os0
                                     {0x303, testfw::update_package(second, 0x08, 1, 1)},
                                 }));
    const PupImages mem = unpack_pup_to_memory(dir / "test.pup", testfw::update_keys());
    CHECK(mem.report.failures.empty() && mem.images.size() == 1);
    CHECK(mem.syscon_updates == (std::vector<Bytes>{first, second}));
    CHECK(std::count(mem.skipped.begin(), mem.skipped.end(), "pervasive8") == 1);
    const PupImages failed = unpack_pup_to_memory(dir / "test.pup", KeyStore{});
    CHECK(failed.syscon_updates.empty() && failed.report.failures.size() == 3);
    fs::remove_all(dir);
}

// The whole install sequence on a loader build the constants table does not know (the
// synthetic one is in no table): refused, naming the hash, with the console directory
// and an image already at the path left exactly as they were.
TEST(install_refuses_unknown_loader) {
    const fs::path dir = scratch_dir("install_refuses_unknown_loader");
    const SyntheticFirmware fw = synthetic_firmware();
    Console console = console_a();
    console.save(dir / "c");
    const fs::path image = dir / "emmc.img";
    const Bytes old_image = {'o', 'l', 'd', ' ', 'i', 'm', 'a', 'g', 'e'};
    write_file(image, old_image);
    const auto snapshot = [&] {
        std::map<std::string, Bytes> files;
        for (const auto& item : fs::recursive_directory_iterator(dir)) {
            if (item.is_regular_file())
                files[fs::relative(item.path(), dir).generic_string()] = read_file(item.path());
        }
        return files;
    };
    const auto before = snapshot();
    const Bytes idstorage = console.idstorage().bytes();
    const Bytes nvs = console.nvs();
    std::string message;
    try {
        install_console_image(console, dir / "c", fw.pup, fake_loader_keys(), fake_smi_keys(), image);
    } catch (const FormatError& e) {
        message = e.what();
    }
    CHECK(message.find("not a known build") != std::string::npos);
    std::size_t run = 0;
    std::size_t longest = 0;
    for (char ch : message) {
        run = std::isxdigit(static_cast<unsigned char>(ch)) ? run + 1 : 0;
        longest = std::max(longest, run);
    }
    CHECK(longest == 64);  // the SHA-256 of the body, so a new build can be added
    CHECK(snapshot() == before);
    CHECK(console.idstorage().bytes() == idstorage && console.nvs() == nvs && console.installed_version() == 0);
    fs::remove_all(dir);
}

// An empty FAT16 volume, read back the way a driver does.
TEST(volume_fat16) {
    struct {
        std::uint32_t sectors, cluster;
    } const sizes[] = {{0x10000, 8}, {0x8001, 8}, {0x80000, 8}, {0x100000, 16}};
    for (const auto& size : sizes) {
        MemoryBlockDevice dev(0x800 + size.sectors + 1);
        dev.write_bytes(0x800 + size.sectors, Bytes(512, 0x77));
        format_fat16(dev, 0x800, size.sectors, 0x12345678);
        const Bytes boot = dev.read_bytes(0x800 * 512, 512);
        CHECK(rd16(boot, 0x1FE) == 0xAA55 && rd16(boot, 0x0B) == 512 && boot[0x0D] == size.cluster);
        CHECK(std::string(boot.begin() + 0x36, boot.begin() + 0x3E) == "FAT16   " && rd32(boot, 0x27) == 0x12345678);
        CHECK((rd16(boot, 0x13) != 0 ? rd16(boot, 0x13) : rd32(boot, 0x20)) == size.sectors);
        CHECK((rd16(boot, 0x13) != 0) != (rd32(boot, 0x20) != 0) && rd32(boot, 0x1C) == 0x800);
        const std::uint32_t reserved = rd16(boot, 0x0E);
        const std::uint32_t fats = boot[0x10];
        const std::uint32_t fat = rd16(boot, 0x16);
        const std::uint32_t data = reserved + fats * fat + rd16(boot, 0x11) * 32 / 512;
        const std::uint32_t clusters = (size.sectors - data) / size.cluster;
        CHECK(clusters >= 4085 && clusters < 65525 && fat * 256 >= clusters + 2);
        for (std::uint32_t copy = 0; copy < fats; copy++) {
            const Bytes table = dev.read_bytes((0x800ull + reserved + copy * fat) * 512, fat * 512ull);
            CHECK(rd32(table, 0) == 0xFFFFFFF8);  // no cluster is in use
            CHECK(std::all_of(table.begin() + 4, table.end(), [](std::uint8_t b) { return b == 0; }));
        }
        const Bytes root = dev.read_bytes((0x800ull + reserved + fats * fat) * 512, rd16(boot, 0x11) * 32);
        CHECK(root == Bytes(root.size(), 0));
        CHECK(dev.read_bytes((0x800ull + size.sectors) * 512, 512) == Bytes(512, 0x77));
    }
    MemoryBlockDevice dev(0x800000);
    CHECK(throws<std::invalid_argument>([&] { format_fat16(dev, 0, 0x2000, 1); }));
    CHECK(throws<std::invalid_argument>([&] { format_fat16(dev, 0, 0x800000, 1); }));  // 4 GiB
}

// An empty exFAT volume, read back by following its own records.
TEST(volume_exfat) {
    for (const std::uint32_t sectors : {0x4000u, 0x80000u, 0x100001u, 0x2000000u}) {
        MemoryBlockDevice dev(0x800ull + sectors + 1);
        dev.write_bytes(0x800ull + sectors, Bytes(512, 0x77));
        format_exfat(dev, 0x800, sectors, 0x12345678);
        const auto at = [&](std::uint64_t sector, std::uint64_t bytes) {
            return dev.read_bytes((0x800 + sector) * 512, bytes);
        };
        const Bytes boot = at(0, 12 * 512);
        CHECK(boot == at(12, 12 * 512));  // the spare copy
        CHECK(std::string(boot.begin() + 3, boot.begin() + 11) == "EXFAT   " && rd16(boot, 0x1FE) == 0xAA55);
        CHECK(std::all_of(boot.begin() + 11, boot.begin() + 64, [](std::uint8_t b) { return b == 0; }));
        CHECK(rd64(boot, 0x40) == 0x800 && rd64(boot, 0x48) == sectors && rd32(boot, 0x64) == 0x12345678);
        CHECK(rd16(boot, 0x68) == 0x100 && rd16(boot, 0x6A) == 0 && boot[0x6C] == 9 && boot[0x6E] == 1);
        std::uint32_t sum = 0;
        for (std::size_t i = 0; i < 11 * 512; i++) {
            if (i != 106 && i != 107 && i != 112)
                sum = (sum << 31 | sum >> 1) + boot[i];
        }
        for (std::size_t i = 11 * 512; i < 12 * 512; i += 4)
            CHECK(rd32(boot, i) == sum);

        const std::uint32_t fat_at = rd32(boot, 0x50);
        const std::uint32_t fat_length = rd32(boot, 0x54);
        const std::uint32_t heap = rd32(boot, 0x58);
        const std::uint32_t clusters = rd32(boot, 0x5C);
        const std::uint32_t per_cluster = 1u << boot[0x6D];
        CHECK(fat_at >= 24 && fat_at + fat_length <= heap && fat_length * 128 >= clusters + 2);
        CHECK(heap + std::uint64_t{clusters} * per_cluster <= sectors);
        const Bytes fat = at(fat_at, fat_length * 512ull);
        CHECK(rd32(fat, 0) == 0xFFFFFFF8 && rd32(fat, 4) == 0xFFFFFFFF);
        std::uint32_t reached = 0;
        const auto chain = [&](std::uint32_t cluster) {
            Bytes data;
            for (std::uint32_t c = cluster; c != 0xFFFFFFFF && reached < 1000; c = rd32(fat, c * 4ull), reached++) {
                const Bytes part = at(heap + std::uint64_t{c - 2} * per_cluster, per_cluster * 512ull);
                data.insert(data.end(), part.begin(), part.end());
            }
            return data;
        };
        const Bytes root = chain(rd32(boot, 0x60));
        CHECK(root[0] == 0x81 && root[0x20] == 0x82);
        CHECK(std::all_of(root.begin() + 0x40, root.end(), [](std::uint8_t b) { return b == 0; }));
        const Bytes bitmap = chain(rd32(root, 0x14));
        const Bytes upcase = chain(rd32(root, 0x34));
        CHECK(rd64(root, 0x18) == (clusters + 7) / 8 && bitmap.size() >= rd64(root, 0x18));
        // Exactly the clusters those three chains hold are in use.
        for (std::uint32_t c = 0; c < bitmap.size() * 8 && c < 4096; c++)
            CHECK(((bitmap[c / 8] >> (c % 8) & 1) != 0) == (c < reached));
        std::uint32_t upcase_sum = 0;
        for (std::size_t i = 0; i < rd64(root, 0x38); i++)
            upcase_sum = (upcase_sum << 31 | upcase_sum >> 1) + upcase[i];
        CHECK(rd32(root, 0x24) == upcase_sum && rd16(upcase, 'a' * 2) == 'A' && rd16(upcase, '{' * 2) == '{');
        // Two bytes a character for 128 of them, and then a run over all the rest.
        CHECK(rd64(root, 0x38) == 260 && rd16(upcase, 256) == 0xFFFF && 128 + rd16(upcase, 258) == 0x10000);
        CHECK(at(sectors, 512) == Bytes(512, 0x77));
    }
    MemoryBlockDevice dev(0x4000);
    CHECK(throws<std::invalid_argument>([&] { format_exfat(dev, 0, 0x3FFF, 1); }));
}

// Files on an exFAT volume, found again by following its records.
TEST(volume_files) {
    constexpr std::uint32_t kFirst = 0x800;
    constexpr std::uint32_t kSectors = 0x4800;
    constexpr std::uint32_t kEach = 0x8000;
    MemoryBlockDevice dev(kFirst + kSectors);
    format_exfat(dev, kFirst, kSectors, 1);
    const Bytes boot = dev.read_bytes(kFirst * 512, 512);
    const auto sector = [&](std::uint32_t cluster) { return kFirst + rd32(boot, 0x58) + (cluster - 2) * 64ull; };
    const auto chain = [&](std::uint32_t cluster) {
        Bytes data;
        for (unsigned n = 0; cluster != 0xFFFFFFFF && n < 1000; n++) {
            const Bytes part = dev.read_bytes(sector(cluster) * 512, kEach);
            data.insert(data.end(), part.begin(), part.end());
            cluster = rd32(dev.read_bytes((kFirst + rd32(boot, 0x50)) * 512ull + cluster * 4ull, 4), 0);
        }
        return data;
    };
    // The set of entries with this name, checked against its own sums; empty when it is missing.
    const auto entry = [&](ByteSpan directory, const std::string& name) {
        for (std::size_t at = 0; directory[at] != 0; at += 32) {
            if (directory[at] != 0x85)
                continue;
            const Bytes set = own(directory.subspan(at, (directory[at + 1] + std::size_t{1}) * 32));
            CHECK(set[32] == 0xC0 && set[1] == 1 + (set[35] + 14) / 15);
            std::string found;
            std::uint16_t hash = 0;
            std::uint16_t sum = 0;
            for (std::size_t i = 0; i < set[35]; i++) {
                CHECK(set[64 + i / 15 * 32] == 0xC1);
                const std::uint16_t c = rd16(set, 66 + i / 15 * 32 + i % 15 * 2);
                found += static_cast<char>(c);
                const std::uint16_t up = c >= 'a' && c <= 'z' ? c - 32 : c;
                for (const int b : {up & 0xFF, up >> 8})
                    hash = static_cast<std::uint16_t>((hash << 15 | hash >> 1) + b);
            }
            for (std::size_t i = 0; i < set.size(); i++) {
                if (i != 2 && i != 3)
                    sum = static_cast<std::uint16_t>((sum << 15 | sum >> 1) + set[i]);
            }
            CHECK(rd16(set, 36) == hash && rd16(set, 2) == sum);
            if (found == name)
                return set;
        }
        return Bytes();
    };
    const auto content = [&](const Bytes& set) {
        CHECK(!set.empty() && rd64(set, 40) == rd64(set, 56));
        Bytes data = rd64(set, 56) ? chain(rd32(set, 52)) : Bytes();
        CHECK(data.size() == (rd64(set, 56) + kEach - 1) / kEach * kEach);
        data.resize(static_cast<std::size_t>(rd64(set, 56)));
        return data;
    };
    const auto pattern = [](std::size_t size, unsigned seed) {
        Bytes data(size);
        for (std::size_t i = 0; i < size; i++)
            data[i] = static_cast<std::uint8_t>((i * 7 + i / 251) ^ seed);
        return data;
    };
    // One free cluster between used ones, so that a file is in two pieces.
    Bytes bitmap = dev.read_bytes(sector(2) * 512, 512);
    CHECK(bitmap[0] == 7);
    bitmap[0] = 0x0F | 0x20 | 0x80;
    dev.write_bytes(sector(2), bitmap);

    const std::uint32_t when = exfat_time(2026, 12, 23, 14, 5, 58);
    CHECK((when >> 25) + 1980 == 2026 && (when >> 21 & 15) == 12 && (when >> 16 & 31) == 23 &&
          (when >> 11 & 31) == 14 && (when >> 5 & 63) == 5 && (when & 31) == 29);
    const Bytes a = pattern(3 * kEach + 5, 1);
    const Bytes b = pattern(kEach, 2);
    ExFatVolume volume(dev, kFirst);
    const std::uint64_t before = volume.free_bytes();
    volume.add_file("video/A holiday by the sea, 2.mp4", a, when);
    volume.add_file("VIDEO/b.mp4", b, when);  // the same directory
    ExFatVolume(dev, kFirst).add_file("empty", Bytes(), when);
    CHECK(before - volume.free_bytes() == 6 * kEach && ExFatVolume(dev, kFirst).free_bytes() == volume.free_bytes());

    const Bytes root = chain(rd32(boot, 0x60));
    const Bytes directory = entry(root, "video");
    CHECK(!directory.empty() && rd16(directory, 4) == 0x10 && rd32(directory, 8) == when &&
          entry(root, "VIDEO").empty());
    const Bytes files = content(directory);
    CHECK(rd16(entry(files, "b.mp4"), 4) == 0x20 && content(entry(files, "b.mp4")) == b);
    CHECK(content(entry(files, "A holiday by the sea, 2.mp4")) == a);
    CHECK(content(entry(root, "empty")).empty());
    bitmap = dev.read_bytes(sector(2) * 512, 512);
    CHECK(bitmap[0] == 0xFF && bitmap[1] == 0x0F && bitmap[2] == 0);  // 3 + 3 there already, 6 now

    const std::uint64_t left = volume.free_bytes();
    CHECK(throws<std::runtime_error>([&] { volume.add_file("video/B.MP4", b, when); }));
    CHECK(throws<std::runtime_error>([&] { volume.add_file("video/b.mp4/c", b, when); }));
    CHECK(throws<std::runtime_error>(
        [&] { volume.add_file("new/large", Bytes(static_cast<std::size_t>(left) + 1), when); }));
    for (const char* name : {"", "a//b", "/a", "a/", "a/../b", "what?", "\xC3\xA9"})
        CHECK(throws<std::invalid_argument>([&] { volume.add_file(name, b, when); }));
    CHECK(volume.free_bytes() == left);
    // A directory of one cluster holds 1,024 entries, three for each of these.
    for (unsigned i = 0; i < 341; i++)
        volume.add_file("many/" + std::to_string(i), Bytes(), when);
    CHECK(throws<std::runtime_error>([&] { volume.add_file("many/more", Bytes(), when); }));
    CHECK(!entry(content(entry(chain(rd32(boot, 0x60)), "many")), "340").empty());
    MemoryBlockDevice nothing(0x4000);
    CHECK(throws<FormatError>([&] { ExFatVolume(nothing, 0); }));
}

TEST(install_synthetic) {
    const LoaderKeys k = fake_loader_keys();
    const SmiKeys smi = fake_smi_keys();
    const SyntheticFirmware fw = synthetic_firmware();
    Console console = console_a();
    adopt_firmware(console, fw.pup, smi, fake_console_seeds(), fake_loader_keys());
    CHECK(console.installed_version() == 0x03650000);
    MemoryBlockDevice dev(required_sectors(fw.pup));
    const Bytes before_idstorage = console.idstorage().bytes();
    const Bytes before_nvs = console.nvs();
    const InstallResult result = write_firmware(fw.pup, console, k, dev);
    // write_firmware reads the console and leaves it alone.
    CHECK(console.idstorage().bytes() == before_idstorage && console.nvs() == before_nvs);

    const MasterBlock mb = MasterBlock::parse(dev.read_bytes(0, 512));
    CHECK(mb == result.layout && mb.size == dev.sector_count() && mb.partitions.size() == 13);
    CHECK(mb.partitions[0].code == PartCode::IdStorage && mb.partitions[0].offset == 0x200);
    // The rights, without which the kernel's access manager refuses a program that asks for what is there
    for (const Partition& p : mb.partitions) {
        const bool firmware = p.code == PartCode::Slb2 || p.code == PartCode::Os0 || p.code == PartCode::Vs0;
        CHECK(p.flags == (p.code == PartCode::IdStorage ? 0x0F1Fu : firmware ? 0x0F0Fu : 0x0FFFu));
    }
    const Partition boot = *mb.find(PartCode::Slb2, true);
    const Partition boot2 = *mb.find(PartCode::Slb2, false);
    const Partition os = *mb.find(PartCode::Os0, true);
    const Partition os2 = *mb.find(PartCode::Os0, false);
    CHECK(boot.offset < boot2.offset && os.offset < os2.offset);  // the active one comes first
    CHECK(mb.current_bl_lba == boot.offset && mb.bank0_lba == boot.offset && mb.bank1_lba == boot2.offset);
    CHECK(mb.current_os_lba == os.offset);
    CHECK(boot.size == 0x2000);
    // Sized by what the volume declares, not by the image's length.
    CHECK(os.size == 0x3000 && mb.find(PartCode::Vs0, false)->size == 0x20000);
    CHECK(mb.find(PartCode::Ux0, false)->type == PartType::ExFat && mb.find(PartCode::Pd0, false)->size == 0x98000);
    // What a factory formats is formatted: small ones as FAT16, those with large files as exFAT.
    for (const PartCode code :
         {PartCode::Vd0, PartCode::Tm0, PartCode::Ud0, PartCode::Sa0}) {  // sa0 is not in this update
        const Bytes volume = partition_bytes(dev, *mb.find(code, false), 512);
        CHECK(mb.find(code, false)->type == PartType::Fat16 && rd32(volume, 0x1C) == mb.find(code, false)->offset);
        CHECK(std::string(volume.begin() + 0x36, volume.begin() + 0x3E) == "FAT16   ");
    }
    for (const PartCode code : {PartCode::Ur0, PartCode::Ux0, PartCode::Pd0}) {
        const Bytes volume = partition_bytes(dev, *mb.find(code, false), 512);
        CHECK(mb.find(code, false)->type == PartType::ExFat && rd64(volume, 0x48) == mb.find(code, false)->size);
        CHECK(std::string(volume.begin() + 3, volume.begin() + 11) == "EXFAT   ");
    }

    CHECK(partition_bytes(dev, *mb.find(PartCode::IdStorage, false), kIdStorageSize) == console.idstorage().bytes());
    CHECK(partition_bytes(dev, os, fw.os0.size()) == fw.os0 && partition_bytes(dev, os2, fw.os0.size()) == fw.os0);
    CHECK(partition_bytes(dev, os, std::size_t{os.size} * 512) == [&] {
        Bytes padded = fw.os0;
        padded.resize(std::size_t{os.size} * 512, 0);
        return padded;
    }());
    CHECK(partition_bytes(dev, *mb.find(PartCode::Vs0, false), fw.vs0.size()) == fw.vs0);

    // The boot partition, as the updater leaves it: the .enc files personalised where they were
    // and now called .enp, the update's own .enp files kept as .enp_, the other files the same.
    const Bytes stored = partition_bytes(dev, boot, fw.slb2.size());
    CHECK(stored == partition_bytes(dev, boot2, fw.slb2.size()));
    const std::vector<Slb2Entry> now = parse_slb2(stored);
    const std::vector<Slb2Entry> shipped = parse_slb2(fw.slb2);
    constexpr std::string_view names[] = {"second_loader.enp_", "second_loader.enp", "secure_kernel.enp_",
                                          "secure_kernel.enp", "kernel_boot_loader.self"};
    CHECK(now.size() == shipped.size() && now.size() == std::size(names));
    for (std::size_t i = 0; i < now.size(); i++)
        CHECK(now[i].name == names[i] && now[i].offset == shipped[i].offset && now[i].size == shipped[i].size);
    CHECK(slb2_read(stored, "second_loader.enp_") == slb2_read(fw.slb2, "second_loader.enp"));
    CHECK(slb2_read(stored, "secure_kernel.enp_") == slb2_read(fw.slb2, "secure_kernel.enp"));
    CHECK(slb2_read(stored, "kernel_boot_loader.self") == Bytes(700, 0x4B));
    const Bytes enp = slb2_read(stored, "second_loader.enp");
    CHECK(enp == personalise(slb2_read(fw.slb2, "second_loader.enc"), derive_slot8(console.slot(0x206), k)));
    // Its digest is in the sealed storage, for either bank.
    const DerivedConsoleKeys sealed = derive_console_keys(console, fake_console_seeds());
    for (const std::uint32_t sector : {5u, 6u})
        CHECK(open_snvs_sector(sector, ByteSpan(console.nvs()).subspan(sector * 32, 32), sealed) == sha256(stored));
    // The master block points the first loader at that file.
    CHECK(mb.loader_count == (enp.size() + 511) / 512);
    CHECK(dev.read_bytes(std::uint64_t{mb.loader_start} * 512, enp.size()) == enp);
    CHECK(load_loader(enp, console.slot(0x206), k).body == fw.second_loader);
    CHECK(throws<Stage0Error>([&] { load_loader(enp, console_b().slot(0x206), k); }));

    // A second update over the same device and console: nothing stale is kept.
    const SyntheticFirmware next = synthetic_firmware(0x03700000, 5);
    adopt_firmware(console, next.pup, smi, fake_console_seeds(), fake_loader_keys());
    write_firmware(next.pup, console, k, dev);
    CHECK(open_smi_leaf(*console.idstorage().leaf(0x80), console.slot(0x213), smi, console.smi_key().pub).min_fw ==
          0x03700000);
    const MasterBlock mb2 = MasterBlock::parse(dev.read_bytes(0, 512));
    CHECK(run_stage0(dev, console, k).body == next.second_loader);
    CHECK(partition_bytes(dev, *mb2.find(PartCode::IdStorage, false), kIdStorageSize) == console.idstorage().bytes());
}

// The fonts and pd0 of Sony's separate packages go where an update has nothing.
TEST(install_system_data) {
    SyntheticFirmware fw = synthetic_firmware();
    PupImages fonts;
    PupImages factory;
    fonts.images["sa0"] = Bytes(0x3000, 0x5A);
    fonts.images["os0"] = Bytes(0x200, 0x11);  // not taken
    fonts.package_versions[0x17] = 0x01000010;
    factory.images["pd0"] = Bytes(0x2000, 0x7D);
    const Bytes os0 = fw.pup.images.at("os0");
    add_system_data(fw.pup, fonts);
    add_system_data(fw.pup, factory);
    CHECK(fw.pup.images.at("os0") == os0 && fw.pup.package_versions.at(0x17) == 0x01000010 &&
          fw.pup.version == 0x03650000);
    CHECK(throws<FormatError>([&] { add_system_data(fw.pup, PupImages{}); }));
    Console console = console_a();
    adopt_firmware(console, fw.pup, fake_smi_keys(), fake_console_seeds(), fake_loader_keys());
    MemoryBlockDevice dev(required_sectors(fw.pup));
    const MasterBlock mb = write_firmware(fw.pup, console, fake_loader_keys(), dev).layout;
    CHECK(partition_bytes(dev, *mb.find(PartCode::Sa0, false), 0x3000) == Bytes(0x3000, 0x5A));
    CHECK(partition_bytes(dev, *mb.find(PartCode::Pd0, false), 0x2000) == Bytes(0x2000, 0x7D));

    // An exFAT image cut off after its last cluster in use: the partition is as large as the volume.
    Bytes& pd0 = fw.pup.images.at("pd0");
    const std::string_view name = "EXFAT   ";
    std::ranges::copy(name, pd0.begin() + 3);
    wr64(pd0, 0x48, 0x98000);
    pd0[0x6C] = 9;
    pd0[0x1FE] = 0x55;
    pd0[0x1FF] = 0xAA;
    const auto pd0_sectors = [&] {
        MemoryBlockDevice storage(required_sectors(fw.pup));
        return write_firmware(fw.pup, console, fake_loader_keys(), storage).layout.find(PartCode::Pd0, false)->size;
    };
    CHECK(pd0_sectors() == 0x98000);
    wr64(pd0, 0x48, 0x98000 / 8);  // sectors of 4096 bytes
    pd0[0x6C] = 12;
    CHECK(pd0_sectors() == 0x98000);
    pd0[0x6C] = 13;  // no such size: the image's own is left
    CHECK(pd0_sectors() == 0x2000 / 512);
    pd0[0x6C] = 9;
    wr64(pd0, 0x48, 0x100000000);
    CHECK(throws<FormatError>([&] { required_sectors(fw.pup); }));
}

// The kit's syscon firmware if an update has it, else the first handhelds'.
TEST(install_syscon_board) {
    const auto package = [](std::uint32_t board) {
        Bytes p(0x20);
        p[0] = 0x01;
        p[1] = 0x10;
        p[0x10] = 0x02;
        p[0x11] = 0x10;
        wr32(p, 4, 0x0100060D);
        wr32(p, 8, board);
        wr32(p, 0x18, 1);
        return p;
    };
    const auto installed = [&](std::vector<Bytes> packages, bool television = false) {
        SyntheticFirmware fw = synthetic_firmware();
        fw.pup.syscon_updates = std::move(packages);
        Console console = console_a();
        if (television)
            console.make_television();
        adopt_firmware(console, fw.pup, fake_smi_keys(), fake_console_seeds(), fake_loader_keys());
        return console.syscon_update();
    };
    const Bytes kit = package(0x00416000);
    const Bytes handheld = package(0x00406000);
    const Bytes other = package(0x00601000);
    CHECK(installed({other, handheld}) == handheld);
    CHECK(installed({handheld, kit, other}) == kit);
    CHECK(installed({other}).empty());
    const Bytes tv = package(0x00703030);
    CHECK(installed({handheld, kit, tv}, true) == tv && installed({handheld, kit}, true).empty());
    CHECK(installed({tv, handheld}) == handheld);
}

TEST(console_handheld) {
    const fs::path dir = scratch_dir("console_handheld");
    Console c = console_a();
    CHECK(!c.from_shop() && c.ps_code()[5] == 0x01);
    c.make_handheld();
    const Bytes code = c.ps_code();
    CHECK(c.from_shop() && code[3] == 1 && code[4] == 0x01 && code[5] == 0x05 && code[7] == 0x10);
    CHECK(c.scratchpad() == Bytes(c.scratchpad().size(), 0) && !c.plays_ps_tv());
    const Bytes product = *c.idstorage().leaf(0x115);
    CHECK(std::string(product.begin(), product.begin() + 8) == "PCH01004");
    c.save(dir / "c");
    CHECK(Console::load(dir / "c").from_shop() && !c.television());

    Console tv = console_a();
    tv.make_television();
    CHECK(tv.from_shop() && tv.television() && tv.ps_code()[5] == 0x05 && (tv.ps_code()[6] & 2) && !tv.plays_ps_tv());
    tv.save(dir / "tv");
    CHECK(Console::load(dir / "tv").television());
}

// A failed installation leaves the image that was there, and a console's keys are
// never rewritten once created.
TEST(install_is_safe) {
    const fs::path dir = scratch_dir("install_is_safe");
    const LoaderKeys k = fake_loader_keys();
    const SyntheticFirmware fw = synthetic_firmware();
    Console console = console_a();
    console.save(dir / "c");
    const fs::path image = dir / "emmc.img";
    write_file(image, Bytes(4096, 0x77));  // stands for an earlier, working image

    PupImages broken = fw.pup;
    broken.images.erase("boot_slb2");
    CHECK(throws<FormatError>([&] { install_image(broken, console, k, image, [] {}); }));
    CHECK(read_file(image) == Bytes(4096, 0x77));
    // A failure in the step before the commit also leaves it alone.
    CHECK(throws<std::runtime_error>(
        [&] { install_image(fw.pup, console, k, image, [] { throw std::runtime_error("console not saved"); }); }));
    CHECK(read_file(image) == Bytes(4096, 0x77));
    for (const auto& item : fs::directory_iterator(dir))
        CHECK(item.path().filename() == "emmc.img" || item.path().filename() == "c");  // no temporary file left

    bool committed = false;
    adopt_firmware(console, fw.pup, fake_smi_keys(), fake_console_seeds(), fake_loader_keys());
    const InstallResult result = install_image(fw.pup, console, k, image, [&] { committed = true; });
    CHECK(committed && fs::file_size(image) == std::uint64_t{required_sectors(fw.pup)} * 512);
    auto dev = FileBlockDevice::open(image, false);
    CHECK(run_stage0(*dev, console, k).body == fw.second_loader);
    CHECK(MasterBlock::parse(dev->read_bytes(0, 512)) == result.layout);

    // save_state writes what an installation changes and leaves the keys untouched.
    const Bytes keyring = read_file(dir / "c" / "keyring.bin");
    write_file(dir / "c" / "keyring.bin", Bytes(736, 0x5A));
    write_file(dir / "c" / "smi_key.der", Bytes(10, 0x5A));
    CHECK(!fs::exists(dir / "c" / "syscon_update.bin"));  // this update has none
    console.syscon_update() = Bytes(100, 0x77);
    console.save_state(dir / "c");
    CHECK(read_file(dir / "c" / "syscon_update.bin") == console.syscon_update());
    CHECK(read_file(dir / "c" / "keyring.bin") == Bytes(736, 0x5A));
    CHECK(read_file(dir / "c" / "smi_key.der") == Bytes(10, 0x5A));
    CHECK(read_file(dir / "c" / "idstorage.bin") == console.idstorage().bytes());
    CHECK(read_file(dir / "c" / "nvs.bin") == console.nvs());
    write_file(dir / "c" / "keyring.bin", keyring);
    write_file(dir / "c" / "smi_key.der", console.smi_key().der);
    CHECK(Console::load(dir / "c").installed_version() == 0x03650000);
    CHECK(Console::load(dir / "c").syscon_update() == Bytes(100, 0x77));
    for (const auto& item : fs::directory_iterator(dir / "c"))
        CHECK(item.path().extension() != ".tmp");
    CHECK(throws<FormatError>([&] { console.save_state(dir / "not-a-console"); }));
    dev.reset();
    fs::remove_all(dir);
}

TEST(install_errors) {
    const LoaderKeys k = fake_loader_keys();
    const Console& console = console_a();
    const auto message = [&](const PupImages& pup, std::uint64_t sectors) -> std::string {
        MemoryBlockDevice dev(sectors);
        try {
            write_firmware(pup, console, k, dev);
        } catch (const FormatError& e) {
            return e.what();
        }
        return "";
    };
    SyntheticFirmware fw = synthetic_firmware();
    const std::uint32_t need = required_sectors(fw.pup);
    CHECK(message(fw.pup, need).empty());
    CHECK(message(fw.pup, need - 1).find("too small") != std::string::npos);

    const Bytes sl = slb2_read(fw.slb2, "second_loader.enc");
    PupImages no_boot = fw.pup;
    no_boot.images.erase("boot_slb2");
    CHECK(message(no_boot, need).find("boot_slb2") != std::string::npos);
    PupImages no_loader = fw.pup;
    no_loader.images["boot_slb2"] = build_slb2({{"second_loader.enp", sl}});
    CHECK(message(no_loader, need).find("second_loader.enc") != std::string::npos);
}

TEST(stage0_synthetic) {
    const fs::path dir = scratch_dir("stage0_synthetic");
    const LoaderKeys k = fake_loader_keys();
    const SyntheticFirmware fw = synthetic_firmware();
    Console console = console_a();
    adopt_firmware(console, fw.pup, fake_smi_keys(), fake_console_seeds(), fake_loader_keys());
    auto base = std::make_shared<MemoryBlockDevice>(required_sectors(fw.pup));
    const InstallResult installed = write_firmware(fw.pup, console, k, *base);

    const LoadedLoader sl = run_stage0(*base, console, k);
    CHECK(sl.body == fw.second_loader && sl.key_revision == 0 && sl.slot208_set == 0);
    const LoadedLoader sk = run_stage0(*base, console, k, LoaderName::SecureKernel);
    CHECK(sk.body == fw.secure_kernel && sk.key_revision == 2 && sk.signature_revision == 1 && sk.slot208_set == 1);

    // Another console cannot boot this storage.
    try {
        run_stage0(*base, console_b(), k);
        CHECK(false);
    } catch (const Stage0Error& e) {
        CHECK(e.step == Stage0Step::Signature);
    }

    // The same through an overlay, which is tied to this base and this console.
    const Bytes mark = base_fingerprint(installed, console);
    CHECK(mark.size() == 32 && mark != base_fingerprint(installed, console_b()));
    {
        // Another update with the same layout and the same loader sizes is a different base,
        // and rebuilding the same one gives the same fingerprint.
        MemoryBlockDevice again(base->sector_count());
        MemoryBlockDevice other(base->sector_count());
        CHECK(base_fingerprint(write_firmware(fw.pup, console, k, again), console) == mark);
        const SyntheticFirmware next = synthetic_firmware(0x03650000, 5);
        const InstallResult other_result = write_firmware(next.pup, console, k, other);
        CHECK(other_result.layout == installed.layout);
        CHECK(base_fingerprint(other_result, console) != mark);
    }
    const MasterBlock mb = MasterBlock::parse(base->read_bytes(0, 512));
    {
        OverlayBlockDevice overlay(base, dir / "run.vemu-overlay", mark);
        CHECK(run_stage0(overlay, console, k).body == fw.second_loader);
        // Damage to the stored loader's body is caught, and only the overlay holds it.
        const std::uint64_t body_sector = mb.loader_start + 4;
        Bytes sector(512);
        overlay.read(body_sector, 1, sector);
        sector[7] ^= 1;
        overlay.write(body_sector, 1, sector);
        try {
            run_stage0(overlay, console, k);
            CHECK(false);
        } catch (const Stage0Error& e) {
            CHECK(e.step == Stage0Step::BodyHmac);
        }
    }
    CHECK(run_stage0(*base, console, k).body == fw.second_loader);
    CHECK(throws<FormatError>(
        [&] { OverlayBlockDevice other(base, dir / "run.vemu-overlay", base_fingerprint(installed, console_b())); }));

    // Opened again, the overlay is put over the storage it was made over: today's, or for one
    // made before 2026-12-27 the layout of that time, which starts as well.
    {
        MemoryBlockDevice former(base->sector_count());
        const InstallResult then = write_firmware(fw.pup, console, k, former, BootBanks::Former);
        const MasterBlock words = MasterBlock::parse(former.read_bytes(0, 512));
        CHECK(words.current_bl_lba == mb.current_bl_lba && words.bank0_lba == mb.bank1_lba &&
              words.bank1_lba == mb.bank0_lba);
        CHECK(run_stage0(former, console, k).body == fw.second_loader);
        CHECK(base_fingerprint(then, console) != mark);
        auto under = std::make_shared<MemoryBlockDevice>(base->sector_count());
        write_firmware(fw.pup, console, k, *under, BootBanks::Former);
        OverlayBlockDevice(under, dir / "former.vemu-overlay", base_fingerprint(then, console))
            .write(5, 1, Bytes(512, 0x5A));

        CHECK(open_overlay(fw.pup, console, k, dir / "run.vemu-overlay")->read_bytes(0, 512) ==
              base->read_bytes(0, 512));
        const auto old = open_overlay(fw.pup, console, k, dir / "former.vemu-overlay");
        CHECK(old->read_bytes(0, 512) == former.read_bytes(0, 512) &&
              old->read_bytes(5 * 512, 512) == Bytes(512, 0x5A));
        CHECK(run_stage0(*old, console, k).body == fw.second_loader);
        CHECK(throws<FormatError>(
            [&] { open_overlay(synthetic_firmware(0x03650000, 5).pup, console, k, dir / "run.vemu-overlay"); }));
        CHECK(throws<std::runtime_error>(
            [&] { open_overlay(synthetic_firmware(0x03700000).pup, console, k, dir / "run.vemu-overlay"); }));
        CHECK(throws<std::runtime_error>([&] { open_overlay(fw.pup, console, k, dir / "none.vemu-overlay"); }));
        CHECK(!fs::exists(dir / "none.vemu-overlay"));
    }

    // Storage cut short: reported as such.
    const auto ends_early = [&](std::uint64_t sectors) {
        MemoryBlockDevice cut(sectors);
        Bytes chunk(512);
        for (std::uint64_t i = 0; i < std::min<std::uint64_t>(sectors, 0x3000); i++) {
            base->read(i, 1, chunk);
            cut.write(i, 1, chunk);
        }
        try {
            run_stage0(cut, console, k);
        } catch (const FormatError& e) {
            return std::string(e.what()).find("image ends before") != std::string::npos;
        }
        return false;
    };
    CHECK(ends_early(base->sector_count() / 2));
    CHECK(ends_early(mb.loader_start + 2));
    MemoryBlockDevice blank(64);
    CHECK(throws<FormatError>([&] { run_stage0(blank, console, k); }));
    // A master block whose loader count the first loader would refuse.
    {
        MemoryBlockDevice copy(base->sector_count());
        MasterBlock bad = mb;
        bad.loader_count = 0xDF;
        copy.write_bytes(0, bad.serialise());
        CHECK(throws<FormatError>([&] { run_stage0(copy, console, k); }));
    }
    fs::remove_all(dir);
}

// The real thing: the 3.65 update installed for a generated console, then read back as
// the first loader reads it.
TEST(stage0_365) {
    const fs::path fw = env_or_skip("VITAEMU_FW_365");
    const fs::path key_dir = env_or_skip("VITAEMU_KEYS");
    const KeysPage page = KeysPage::load(key_dir / "keys_page.txt");
    const LoaderKeys k = loader_keys_from(page);
    const KeyStore store = KeyStore::load_sceutils_dir(key_dir);
    const PupImages pup = unpack_pup_to_memory(fw / "PSP2UPDAT.PUP", store);
    for (const auto& f : pup.report.failures)
        std::printf("  failure: %s\n", f.c_str());
    CHECK(pup.report.failures.empty() && pup.version == 0x03650000);
    std::printf("  skipped:");
    for (const auto& s : pup.skipped)
        std::printf(" %s", s.c_str());
    std::printf("\n");

    Console console = console_a();
    adopt_firmware(console, pup, smi_keys_from(page), console_seeds_for(pup, console, k), k);
    const SmiContents smi =
        open_smi_leaf(*console.idstorage().leaf(0x80), console.slot(0x213), smi_keys_from(page), console.smi_key().pub);
    CHECK(smi.signature_ok && smi.min_fw == 0x03650000);

    MemoryBlockDevice dev(required_sectors(pup));
    const InstallResult result = write_firmware(pup, console, k, dev);
    for (const auto& line : result.log)
        std::printf("  %s\n", line.c_str());

    const LoadedLoader sl = run_stage0(dev, console, k);
    CHECK(sl.body == read_file(fw / "SLB2_dec" / "second_loader.bin"));
    const LoadedLoader sk = run_stage0(dev, console, k, LoaderName::SecureKernel);
    CHECK(sk.body == read_file(fw / "SLB2_dec" / "secure_kernel.bin"));
    std::printf("  second_loader: %zu bytes, slot 0x208 set %d; secure_kernel: %zu bytes\n", sl.body.size(),
                sl.slot208_set, sk.body.size());
    try {
        run_stage0(dev, console_b(), k);
        CHECK(false);
    } catch (const Stage0Error& e) {
        CHECK(e.step == Stage0Step::Signature);
    }

    // The system partitions hold the update's images, and nothing after them.
    const MasterBlock mb = MasterBlock::parse(dev.read_bytes(0, 512));
    const struct {
        const char* file;
        PartCode code;
        bool active;
        std::uint32_t sectors;
    } parts[] = {{"os0.bin", PartCode::Os0, true, 0x8000},
                 {"vs0.bin", PartCode::Vs0, false, 0x80000},
                 {"sa0.bin", PartCode::Sa0, false, 0x30000}};
    for (const auto& part : parts) {
        const Partition p = *mb.find(part.code, part.active);
        CHECK(p.size == part.sectors);
        const Bytes image = read_file(fw / "PUP_dec" / part.file);
        Bytes stored = dev.read_bytes(std::uint64_t{p.offset} * 512, std::uint64_t{p.size} * 512);
        CHECK(std::equal(image.begin(), image.end(), stored.begin()));
        CHECK(std::all_of(stored.begin() + image.size(), stored.end(), [](std::uint8_t b) { return b == 0; }));
    }
    // The boot partition has the update's files, but its two loaders are this console's.
    const Bytes shipped = read_file(fw / "PUP_dec" / "boot_slb2-00.bin");
    const Bytes stored = dev.read_bytes(std::uint64_t{mb.current_bl_lba} * 512, shipped.size());
    const std::vector<Slb2Entry> before = parse_slb2(shipped);
    const std::vector<Slb2Entry> after = parse_slb2(stored);
    CHECK(before.size() == after.size());
    int loaders = 0;
    for (std::size_t i = 0; i < before.size(); i++) {
        const std::string& name = before[i].name;
        const bool enc = name.ends_with(".enc");
        const bool enp = name.ends_with(".enp");
        const bool ours = enc && (name == "second_loader.enc" || name == "secure_kernel.enc");
        CHECK(after[i].name == (ours ? name.substr(0, name.size() - 4) + ".enp" : enp ? name + "_" : name));
        CHECK((slb2_read(stored, after[i].name) == slb2_read(shipped, name)) == !ours);
        loaders += ours;
    }
    CHECK(loaders == 2);
}

}  // namespace

namespace testfw {

Firmware firmware(const Bytes* second_loader) {
    SyntheticFirmware fw = synthetic_firmware(0x03650000, 0, second_loader);
    return Firmware{fw.second_loader, fw.secure_kernel, fw.pup};
}
Bytes signed_loader(const Bytes& body) { return build_signed_loader(body, fake_loader_keys()); }
LoaderKeys loader_keys() { return fake_loader_keys(); }
SmiKeys smi_keys() { return fake_smi_keys(); }
ConsoleSeeds console_seeds() { return fake_console_seeds(); }
const Console& console_a() { return vitaemu::console_a(); }
const Console& console_b() { return vitaemu::console_b(); }
}  // namespace testfw

}  // namespace vitaemu
