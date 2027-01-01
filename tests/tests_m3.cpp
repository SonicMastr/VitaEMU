// Milestone 3 tests.
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

#include "test_firmware.h"
#include "test_util.h"

#include "boot/image_constants.h"
#include "boot/install.h"
#include "common/io.h"
#include "console/console.h"
#include "console/console_data.h"
#include "core/bus.h"
#include "core/cpu.h"
#include "core/diagnostics.h"
#include "core/scheduler.h"
#include "crypto/crypto.h"
#include "firmware/installer.h"
#include "firmware/keys.h"
#include "firmware/keys_page.h"

#ifdef _WIN32
#include <windows.h>

#include <psapi.h>
#endif

namespace vitaemu {

namespace fs = std::filesystem;

namespace {

Bytes ramp3(std::size_t n, std::uint8_t start) {
    Bytes out(n);
    for (std::size_t i = 0; i < n; i++)
        out[i] = static_cast<std::uint8_t>(start + i * 7);
    return out;
}

Bytes slice(const Bytes& b, std::size_t off, std::size_t n) {
    const ByteSpan part = ByteSpan(b).subspan(off, n);
    return {part.begin(), part.end()};
}

// ---- Task 1: constants from the loader image ----

TEST(image_constants_lookup) {
    const Bytes body = ramp3(0x400, 3);
    const std::string hash = hex_text(sha256(body));
    const std::vector<KnownImage> table = {
        {hash.c_str(), "test", {{"slot204_seed", 0x100, 16}, {"snvs_seeds", 0x120, 0x60}, {"snvs_iv", 0x180, 16}}}};
    const ConsoleSeeds seeds = console_seeds_from(body, table);
    CHECK(seeds.slot204_seed == slice(body, 0x100, 16));
    CHECK(seeds.snvs_seeds == slice(body, 0x120, 0x60));
    CHECK(seeds.snvs_iv == slice(body, 0x180, 16));
}

TEST(image_constants_unknown) {
    Bytes body = ramp3(0x400, 3);
    const std::string hash = hex_text(sha256(body));
    const std::vector<KnownImage> table = {
        {hash.c_str(), "test", {{"slot204_seed", 0x100, 16}, {"snvs_seeds", 0x120, 0x60}, {"snvs_iv", 0x180, 16}}}};
    body[5] ^= 1;
    const std::string other = hex_text(sha256(body));
    try {
        console_seeds_from(body, table);
        CHECK(!"an unknown image must be refused");
    } catch (const FormatError& e) {
        const std::string what = e.what();
        CHECK(what.find(other) != std::string::npos);
        CHECK(what.find("not a known build") != std::string::npos);
    }
    // An entry that reaches past the body, a missing entry and a wrong size are table errors.
    body[5] ^= 1;
    const std::vector<KnownImage> past = {
        {hash.c_str(), "test", {{"slot204_seed", 0x3F8, 16}, {"snvs_seeds", 0x120, 0x60}, {"snvs_iv", 0x180, 16}}}};
    CHECK(throws<FormatError>([&] { console_seeds_from(body, past); }));
    const std::vector<KnownImage> missing = {{hash.c_str(), "test", {{"slot204_seed", 0x100, 16}}}};
    CHECK(throws<FormatError>([&] { console_seeds_from(body, missing); }));
    const std::vector<KnownImage> wrong = {
        {hash.c_str(), "test", {{"slot204_seed", 0x100, 8}, {"snvs_seeds", 0x120, 0x60}, {"snvs_iv", 0x180, 16}}}};
    CHECK(throws<FormatError>([&] { console_seeds_from(body, wrong); }));
}

TEST(image_constants_real_365) {
    const fs::path fw = env_or_skip("VITAEMU_FW_365");
    const Bytes body = read_file(fw / "SLB2_dec" / "second_loader.bin");
    const ConsoleSeeds seeds = console_seeds_from(body);
    const auto nonzero = [](const Bytes& b) { return std::ranges::any_of(b, [](std::uint8_t v) { return v != 0; }); };
    CHECK(seeds.slot204_seed.size() == 16 && nonzero(seeds.slot204_seed));
    CHECK(seeds.snvs_seeds.size() == 0x60 && nonzero(seeds.snvs_seeds));
    CHECK(seeds.snvs_iv.size() == 16 && nonzero(seeds.snvs_iv));
}

// The consumer firmware that Sony gave for development kits: another build of the loader, with the
// same constants at the same places. VITAEMU_FW_365_CEX is a folder with its PSP2UPDAT.PUP.
TEST(image_constants_real_cex) {
    const fs::path cex = env_or_skip("VITAEMU_FW_365_CEX");
    const fs::path fw = env_or_skip("VITAEMU_FW_365");
    const fs::path key_dir = env_or_skip("VITAEMU_KEYS");
    const testfw::RealFirmware consumer(cex, key_dir);
    const testfw::RealFirmware kit(fw, key_dir);
    const ConsoleSeeds a = console_seeds_for(consumer.pup, consumer.console, consumer.keys.loader);
    const ConsoleSeeds b = console_seeds_for(kit.pup, kit.console, kit.keys.loader);
    CHECK(a.slot204_seed == b.slot204_seed && a.snvs_seeds == b.snvs_seeds && a.snvs_iv == b.snvs_iv);
    CHECK(consumer.pup.version == kit.pup.version);
}

// ---- Task 2: AES-CMAC and XTS (published vectors) ----

TEST(aes_cmac_vectors) {
    // RFC 4493, AES-128.
    const Bytes k = hex("2b7e151628aed2a6abf7158809cf4f3c");
    const Bytes m =
        hex("6bc1bee22e409f96e93d7e117393172aae2d8a571e03ac9c9eb76fac45af8e51"
            "30c81c46a35ce411e5fbc1191a0a52eff69f2445df4f9b17ad2b417be66c3710");
    CHECK(aes_cmac(k, ByteSpan(m).first(0)) == hex("bb1d6929e95937287fa37d129b756746"));
    CHECK(aes_cmac(k, ByteSpan(m).first(16)) == hex("070a16b46b4d4144f79bdd9dd04a287c"));
    CHECK(aes_cmac(k, ByteSpan(m).first(40)) == hex("dfa66747de9ae63030ca32611497c827"));
    CHECK(aes_cmac(k, m) == hex("51f0bebf7e3b9d92fc49741779363cfe"));
    // NIST SP 800-38B, AES-256.
    const Bytes k256 = hex("603deb1015ca71be2b73aef0857d77811f352c073b6108d72d9810a30914dff4");
    CHECK(aes_cmac(k256, ByteSpan(m).first(0)) == hex("028962f61b7bf89efc6b551f4667d983"));
    CHECK(aes_cmac(k256, ByteSpan(m).first(40)) == hex("aaf3d8f1de5640c232f5b169b9c911e6"));
    CHECK(throws<std::invalid_argument>([&] { aes_cmac(ByteSpan(k).first(8), m); }));
}

TEST(aes_xts_vectors) {
    // IEEE 1619-2007 vector 1.
    const Bytes zero16(16, 0);
    const Bytes zero32(32, 0);
    const Bytes c1 = hex("917cf69ebd68b2ec9b9fe9a3eadda692cd43d2f59598ed858c02c2652fbf922e");
    CHECK(aes_xts128_encrypt(zero16, zero16, zero16, zero32) == c1);
    CHECK(aes_xts128_decrypt(zero16, zero16, zero16, c1) == zero32);
    // Vector 2.
    const Bytes k1(16, 0x11);
    const Bytes k2(16, 0x22);
    const Bytes p(32, 0x44);
    Bytes tweak = hex("33333333330000000000000000000000");
    const Bytes c2 = hex("c454185e6a16936e39334038acef838bfb186fff7480adc4289382ecd6d394f0");
    CHECK(aes_xts128_encrypt(k1, k2, tweak, p) == c2);
    CHECK(aes_xts128_decrypt(k1, k2, tweak, c2) == p);
    CHECK(throws<std::invalid_argument>([&] { aes_xts128_encrypt(k1, k2, tweak, ByteSpan(p).first(20)); }));
    CHECK(throws<std::invalid_argument>([&] { aes_xts128_encrypt(k1, k2, ByteSpan(tweak).first(8), p); }));
}

// ---- Task 3: console format 2 ----

ConsoleSeeds fake_seeds(std::uint8_t tag = 0) {
    return ConsoleSeeds{ramp3(16, static_cast<std::uint8_t>(0x31 + tag)),
                        ramp3(0x60, static_cast<std::uint8_t>(0x47 + tag)),
                        ramp3(16, static_cast<std::uint8_t>(0x59 + tag))};
}

Console seeded_console(std::string_view seed) {
    Random random = Random::from_seed(bytes_in(seed));
    return Console::create(random);
}

const Console& m3_console_a() {
    static const Console c = seeded_console("m3 console a");
    return c;
}
const Console& m3_console_b() {
    static const Console c = seeded_console("m3 console b");
    return c;
}

TEST(console_keys_derive) {
    const Console& a = m3_console_a();
    const Console& b = m3_console_b();
    const DerivedConsoleKeys ka = derive_console_keys(a, fake_seeds());
    CHECK(ka.leaf_mac_key.size() == 16 && ka.snvs_data.size() == 32 && ka.snvs_tweak.size() == 32 &&
          ka.snvs_cmac.size() == 32);
    CHECK(ka.snvs_data != ka.snvs_tweak && ka.snvs_tweak != ka.snvs_cmac && ka.snvs_data != ka.snvs_cmac);
    // Definitions, checked against the primitives directly.
    CHECK(ka.leaf_mac_key == aes_ecb_encrypt(a.slot(0x204).first(16), fake_seeds().slot204_seed));
    const Bytes all = aes_cbc_encrypt(a.slot(0x216), fake_seeds().snvs_iv, fake_seeds().snvs_seeds);
    CHECK(ka.snvs_data == slice(all, 0, 32) && ka.snvs_tweak == slice(all, 32, 32) &&
          ka.snvs_cmac == slice(all, 64, 32));
    const DerivedConsoleKeys kb = derive_console_keys(b, fake_seeds());
    CHECK(kb.leaf_mac_key != ka.leaf_mac_key && kb.snvs_data != ka.snvs_data);
    const DerivedConsoleKeys other_seeds = derive_console_keys(a, fake_seeds(1));
    CHECK(other_seeds.leaf_mac_key != ka.leaf_mac_key && other_seeds.snvs_cmac != ka.snvs_cmac);
}

TEST(leaf_section_roundtrip) {
    const Console& a = m3_console_a();
    const DerivedConsoleKeys ka = derive_console_keys(a, fake_seeds());
    const Bytes first = ramp3(16, 0x90);
    const Bytes section = build_leaf_section(first, a, ka);
    CHECK(section.size() == 0x100 && slice(section, 0, 16) == first);
    for (std::size_t i = 0x10; i < 0xD8; i++)
        CHECK(section[i] == 0);
    for (std::size_t i = 0xE8; i < 0x100; i++)
        CHECK(section[i] == 0);
    CHECK(slice(section, 0xD8, 16) ==
          aes_ecb_encrypt(ka.leaf_mac_key, aes_cmac(a.slot(0x212), ByteSpan(section).first(0xD8))));
    CHECK(verify_leaf_section(section, a, ka));
    for (std::size_t at : {std::size_t{0}, std::size_t{0xD7}, std::size_t{0xD8}, std::size_t{0xE7}}) {
        Bytes bad = section;
        bad[at] ^= 0x40;
        CHECK(!verify_leaf_section(bad, a, ka));
    }
    Bytes unread = section;
    unread[0xE8] ^= 0x40;
    CHECK(verify_leaf_section(unread, a, ka));
    const Console& b = m3_console_b();
    CHECK(!verify_leaf_section(section, b, derive_console_keys(b, fake_seeds())));
    CHECK(!verify_leaf_section(ByteSpan(section).first(0xFF), a, ka));
}

// The versions of what went onto storage are where the updater keeps them.
TEST(snvs_package_versions) {
    Console console = m3_console_a();
    seal_console_data(console, fake_seeds(), 0x03650000, {{0x0A, 0x03650001}, {0x17, 0x01000010}});
    const DerivedConsoleKeys k = derive_console_keys(console, fake_seeds());
    const auto word = [&](std::uint32_t sector, std::size_t n) {
        return rd32(
            open_snvs_sector(sector, ByteSpan(console.nvs()).subspan(sector * kSnvsSectorSize, kSnvsSectorSize), k),
            4 * n);
    };
    constexpr std::uint32_t kUnset = 0xDEADBEEF;
    CHECK(word(1, 0) == 0x03650000 && word(1, 3) == 0x03650000 && word(1, 4) == kUnset);
    CHECK(word(2, 0) == 0x03650001 && word(2, 1) == kUnset);
    CHECK(word(3, 0) == kUnset && word(3, 2) == 0x01000010 && word(3, 3) == kUnset);
    CHECK(word(4, 0) == kUnset && word(4, 2) == kUnset && word(5, 0) == kUnset && word(20, 7) == kUnset);

    // The syscon's, the motion chip's and the communication processor's are kept too, pd0's takes back the version of
    // what changes it later, and the digest of the boot banks is there once for each.
    const Bytes digest = ramp3(32, 0x40);
    seal_console_data(console, fake_seeds(), 0x03650000,
                      {{0x08, 0x0100060D}, {0x0B, 0x01030001}, {0x0C, 0x1010}, {0x18, 0x03650002}}, digest);
    CHECK(word(2, 0) == kUnset && word(2, 1) == 0x0100060D && word(2, 2) == 0x1010 && word(2, 3) == 0x01030001);
    CHECK(word(3, 3) == 0x03650002 && word(4, 1) == kUnset && word(4, 2) == 0 && word(4, 3) == kUnset);
    for (std::uint32_t n = 0; n < 8; n++)
        CHECK(word(5, n) == rd32(digest, 4 * n) && word(6, n) == rd32(digest, 4 * n) && word(7, n) == kUnset);
    CHECK(throws<std::invalid_argument>([&] { seal_console_data(console, fake_seeds(), 0x03650000, {}, Bytes(20)); }));
}

TEST(snvs_seal_open) {
    const DerivedConsoleKeys k = derive_console_keys(m3_console_a(), fake_seeds());
    const Bytes plain = ramp3(32, 0x21);
    for (std::uint32_t index : {1u, 21u}) {
        const Bytes stored = seal_snvs_sector(index, plain, k);
        CHECK(stored.size() == 32 && stored != plain);
        CHECK(open_snvs_sector(index, stored, k) == plain);
    }
    CHECK(seal_snvs_sector(1, plain, k) != seal_snvs_sector(2, plain, k));
    // The stored form is XTS with the sector number shifted left once as the tweak.
    Bytes tweak(16, 0);
    tweak[0] = 21 << 1;
    CHECK(seal_snvs_sector(21, plain, k) ==
          aes_xts128_encrypt(ByteSpan(k.snvs_data).first(16), ByteSpan(k.snvs_tweak).first(16), tweak, plain));

    const Bytes mgmt = seal_snvs_management(0x00000001, 0x00000002, k);
    const Bytes open = open_snvs_sector(0, mgmt, k);
    CHECK(rd32(open, 8) == 1 && rd32(open, 12) == 2);
    Bytes input(64, 0);
    std::copy(open.begin(), open.begin() + 16, input.begin());
    CHECK(slice(open, 16, 16) == aes_cmac(ByteSpan(k.snvs_cmac).first(16), input));
    CHECK(snvs_management_ok(mgmt, k));
    Bytes bad = mgmt;
    bad[3] ^= 1;
    CHECK(!snvs_management_ok(bad, k));
    CHECK(!snvs_management_ok(mgmt, derive_console_keys(m3_console_b(), fake_seeds())));
}

TEST(console_format2) {
    const fs::path dir = scratch_dir("console_format2");
    Console c = seeded_console("m3 format2");
    const Bytes pscode = c.ps_code();
    const Bytes openpsid = c.open_psid();
    CHECK(pscode.size() == 16 && openpsid.size() == 16);
    CHECK(slice(pscode, 0, 8) == hex("0000000101010010"));  // the high byte of each field first
    CHECK(c.scratchpad().size() == 0x100);
    const ConsoleDataReport before = verify_console_data(c, fake_seeds());
    CHECK(!before.pscode_ok && !before.openpsid_ok && !before.snvs_management_ok);

    const SmiKeys smi{ramp3(32, 1), ramp3(16, 2), ramp3(16, 3), ramp3(32, 4), ramp3(16, 5), ramp3(16, 6)};
    PupImages pup;
    pup.version = 0x03650000;
    pup.cp_version = 0x01040002;
    adopt_firmware(c, pup, smi, fake_seeds(), LoaderKeys{});
    CHECK(c.cp_firmware() == 0x01040002u);
    CHECK(rd32(open_snvs_sector(2, ByteSpan(c.nvs()).subspan(0x40, 0x20), derive_console_keys(c, fake_seeds())), 12) ==
          0x01040002);
    const ConsoleDataReport report = verify_console_data(c, fake_seeds());
    CHECK(report.pscode_ok && report.openpsid_ok && report.snvs_management_ok);
    CHECK(report.os_version == 0x03650000);
    CHECK(c.ps_code() == pscode && c.open_psid() == openpsid);
    // Where the loader looks: PsCode at 0xA0 of leaf 0x44, OpenPSID from 0x128 of leaf 0x46 into 0x47.
    CHECK(slice(*c.idstorage().leaf(0x44), 0xA0, 16) == pscode);
    CHECK(slice(*c.idstorage().leaf(0x46), 0x128, 16) == openpsid);
    Bytes joined = *c.idstorage().leaf(0x46);
    const Bytes second = *c.idstorage().leaf(0x47);
    joined.insert(joined.end(), second.begin(), second.end());
    CHECK(verify_leaf_section(ByteSpan(joined).subspan(0x128, 0x100), c, derive_console_keys(c, fake_seeds())));
    // Other seeds (another loader build) do not verify.
    CHECK(!verify_console_data(c, fake_seeds(1)).pscode_ok);
    // Sector 1: four version words, then four unset.
    const Bytes versions =
        open_snvs_sector(1, ByteSpan(c.nvs()).subspan(0x20, 0x20), derive_console_keys(c, fake_seeds()));
    for (int i = 0; i < 4; i++)
        CHECK(rd32(versions, i * 4) == 0x03650000 && rd32(versions, 16 + i * 4) == 0xDEADBEEF);

    c.scratchpad()[0x0C] = 0x5A;
    c.save(dir / "c");
    CHECK(fs::file_size(dir / "c" / "scratchpad.bin") == 0x100);
    const Console loaded = Console::load(dir / "c");
    CHECK(loaded.nvs() == c.nvs() && loaded.idstorage().bytes() == c.idstorage().bytes());
    CHECK(loaded.scratchpad() == c.scratchpad() && loaded.installed_version() == 0x03650000);
    CHECK(verify_console_data(loaded, fake_seeds()).snvs_management_ok);
    fs::remove(dir / "c" / "scratchpad.bin");
    CHECK(throws<FormatError>([&] { Console::load(dir / "c"); }));
    fs::remove_all(dir);
}

TEST(console_format1_refused) {
    const fs::path dir = scratch_dir("console_format1");
    seeded_console("m3 format1").save(dir / "c");
    const Bytes json = read_file(dir / "c" / "console.json");
    std::string text(json.begin(), json.end());
    const std::size_t at = text.find("\"format\": 2");
    CHECK(at != std::string::npos);
    text[at + 10] = '1';
    write_file(dir / "c" / "console.json", bytes_in(text));
    std::map<std::string, Bytes> before;
    for (const auto& item : fs::directory_iterator(dir / "c"))
        before[item.path().filename().string()] = read_file(item.path());
    try {
        Console::load(dir / "c");
        CHECK(!"a format 1 console must be refused");
    } catch (const FormatError& e) {
        const std::string what = e.what();
        CHECK(what.find("format 1") != std::string::npos && what.find("console new") != std::string::npos);
    }
    std::map<std::string, Bytes> after;
    for (const auto& item : fs::directory_iterator(dir / "c"))
        after[item.path().filename().string()] = read_file(item.path());
    CHECK(before == after);
    fs::remove_all(dir);
}

// A loader build the constants table does not know is refused before anything changes.
TEST(install_unknown_loader) {
    const fs::path fw = env_or_skip("VITAEMU_FW_365");
    const fs::path keys_dir = env_or_skip("VITAEMU_KEYS");
    const KeysPage page = KeysPage::load(keys_dir / "keys_page.txt");
    const LoaderKeys keys = loader_keys_from(page);
    const PupImages pup =
        unpack_pup_to_memory(fw / "PSP2UPDAT.PUP", KeyStore::load_sceutils_dir(keys_dir.string(), nullptr));
    const Console c = seeded_console("m3 unknown loader");
    const Bytes idstorage = c.idstorage().bytes();
    // NOLINTNEXTLINE(performance-unnecessary-copy-initialization): a copy, to see that nothing changes it
    const Bytes nvs = c.nvs();
    const std::vector<KnownImage> empty;
    try {
        console_seeds_for(pup, c, keys, empty);
        CHECK(!"an unknown loader must be refused");
    } catch (const FormatError& e) {
        CHECK(std::string(e.what()).find("not a known build") != std::string::npos);
    }
    CHECK(c.idstorage().bytes() == idstorage && c.nvs() == nvs);
    PupImages none;
    CHECK(throws<FormatError>([&] { console_seeds_for(none, c, keys, empty); }));
}

TEST(console_data_real_365) {
    const fs::path fw = env_or_skip("VITAEMU_FW_365");
    const fs::path keys_dir = env_or_skip("VITAEMU_KEYS");
    const KeysPage page = KeysPage::load(keys_dir / "keys_page.txt");
    const LoaderKeys keys = loader_keys_from(page);
    const PupImages pup =
        unpack_pup_to_memory(fw / "PSP2UPDAT.PUP", KeyStore::load_sceutils_dir(keys_dir.string(), nullptr));
    Console c = seeded_console("m3 real 365");
    const ConsoleSeeds seeds = console_seeds_for(pup, c, keys);
    adopt_firmware(c, pup, smi_keys_from(page), seeds, keys);
    const ConsoleDataReport report = verify_console_data(c, seeds);
    CHECK(report.pscode_ok && report.openpsid_ok && report.snvs_management_ok);
    CHECK(report.os_version == 0x03650000);
    // What the update has for this console's syscon and motion chip.
    const Bytes others = open_snvs_sector(2, ByteSpan(c.nvs()).subspan(2 * kSnvsSectorSize, kSnvsSectorSize),
                                          derive_console_keys(c, seeds));
    CHECK(rd32(others, 0) == 0x03650000 && rd32(others, 4) == 0x0100060D && rd32(others, 8) == 0x1010);
}

// ---- Task 4: bus, devices, scheduler ----

struct CountingDevice : Device {
    struct Call {
        Addr offset;
        unsigned size;
        bool write;
        std::uint32_t value;
    };
    std::vector<Call> calls;
    std::uint32_t next = 0x11223344;
    const char* name() const override { return "counting"; }
    std::uint32_t read(Addr offset, unsigned size) override {
        if (offset >= 0x100)
            throw UnmappedOffset("counting", offset);
        calls.push_back({offset, size, false, 0});
        return next;
    }
    void write(Addr offset, unsigned size, std::uint32_t value) override {
        if (offset >= 0x100)
            throw UnmappedOffset("counting", offset);
        calls.push_back({offset, size, true, value});
    }
};

#ifdef _WIN32
// How much of the PC's memory this process holds.
std::size_t working_set() {
    PROCESS_MEMORY_COUNTERS counters{};
    CHECK(K32GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof counters));
    return counters.WorkingSetSize;
}
#endif

// A gigabyte the guest never touches is not taken from the PC.
TEST(ram_costs_what_it_uses) {
    Ram three(3);
    CHECK(three.bytes().size() == 3 && three.bytes()[0] == 0 && three.bytes()[2] == 0);
    // More than any PC has: an error that says what was wanted.
    std::string said;
    try {
        Ram huge(std::size_t{1} << 46);
    } catch (const std::runtime_error& e) {
        said = e.what();
    } catch (const std::exception& e) {
        said = std::string("not the error wanted: ") + e.what();
    }
    std::printf("  %s\n", said.c_str());
    CHECK(said == "cannot get 67108864 MiB of memory for the emulated console");
    CHECK(throws<std::logic_error>([] { Ram none(0); }));
#ifdef _WIN32
    const std::size_t before = working_set();
    Ram big(0x40000000);
    big.bytes()[0x3FFFFFFF] = 7;
    CHECK(big.bytes()[0x3FFFFFFF] == 7 && big.bytes()[0x20000000] == 0 && big.bytes()[0] == 0);
    CHECK(working_set() < before + 0x1000000);
#endif
}

TEST(bus_ram_alias) {
    Bus bus;
    auto ram = std::make_shared<Ram>(0x1000);
    bus.map_ram(0x40000, ram, 0, 0x1000, "sram");
    bus.map_ram(0x800000, ram, 0, 0x1000, "sram alias");
    BusFault fault{};
    std::uint32_t v = 0;
    CHECK(bus.write(0x40010, 4, 0xA1B2C3D4, &fault));
    CHECK(bus.read(0x800010, 4, v, &fault) && v == 0xA1B2C3D4);
    CHECK(bus.read(0x800010, 2, v, &fault) && v == 0xC3D4);
    CHECK(bus.read(0x800012, 2, v, &fault) && v == 0xA1B2);
    CHECK(bus.read(0x800013, 1, v, &fault) && v == 0xA1);
    CHECK(bus.write(0x800011, 1, 0x5A, &fault));
    CHECK(bus.read(0x40010, 4, v, &fault) && v == 0xA1B25AD4);
    CHECK(ram->bytes()[0x10] == 0xD4);
    CHECK(std::string(bus.region_name(0x800010)) == "sram alias" &&
          std::string(bus.region_name(0x900000)) == "unmapped");
    // A window into the middle of a RAM.
    bus.map_ram(0x900000, ram, 0x800, 0x100, "window");
    CHECK(bus.write(0x900000, 2, 0xBEEF, &fault) && ram->bytes()[0x800] == 0xEF && ram->bytes()[0x801] == 0xBE);
    CHECK(throws<std::logic_error>([&] { bus.map_ram(0xA00000, ram, 0xF80, 0x100, "past the end"); }));
}

TEST(bus_device) {
    Bus bus;
    auto dev = std::make_shared<CountingDevice>();
    bus.map_device(0xE0000000, 0x1000, dev);
    BusFault fault{};
    std::uint32_t v = 0;
    CHECK(bus.read(0xE0000024, 4, v, &fault) && v == 0x11223344);
    CHECK(bus.write(0xE000002C, 2, 0xABCD, &fault));
    CHECK(bus.write(0xE0000003, 1, 0x7F, &fault));
    CHECK(dev->calls.size() == 3);
    CHECK(dev->calls[0].offset == 0x24 && dev->calls[0].size == 4 && !dev->calls[0].write);
    CHECK(dev->calls[1].offset == 0x2C && dev->calls[1].size == 2 && dev->calls[1].write &&
          dev->calls[1].value == 0xABCD);
    CHECK(dev->calls[2].offset == 3 && dev->calls[2].size == 1 && dev->calls[2].value == 0x7F);
    // An offset the device does not model is a fault carrying the full address.
    CHECK(!bus.read(0xE0000200, 4, v, &fault));
    CHECK(fault.addr == 0xE0000200 && fault.size == 4 && fault.access == Access::Read);
    CHECK(!bus.write(0xE0000204, 4, 1, &fault) && fault.addr == 0xE0000204 && fault.access == Access::Write);
    CHECK(std::string(bus.region_name(0xE0000200)) == "counting");
}

TEST(bus_unmapped) {
    Bus bus;
    auto ram = std::make_shared<Ram>(0x100);
    bus.map_ram(0x1000, ram, 0, 0x100, "a");
    bus.map_ram(0x1100, std::make_shared<Ram>(0x100), 0, 0x100, "b");
    BusFault fault{};
    std::uint32_t v = 0x55AA55AA;
    CHECK(!bus.read(0x2000, 4, v, &fault));
    CHECK(v == 0x55AA55AA);  // no default value is produced
    CHECK(fault.addr == 0x2000 && fault.size == 4 && fault.access == Access::Read);
    CHECK(!bus.write(0x0FFF, 1, 1, &fault) && fault.addr == 0x0FFF && fault.access == Access::Write);
    // An access must lie inside one mapping.
    CHECK(!bus.read(0x10FE, 4, v, &fault) && fault.addr == 0x10FE);
    CHECK(!bus.read(0x11FE, 4, v, &fault));
    CHECK(bus.read(0x11FC, 4, v, &fault));
    CHECK(!bus.read(0xFFFFFFFE, 4, v, &fault));
    CHECK(!bus.read(0x1000, 3, v, &fault));  // only 1, 2 and 4
}

// The bus tries the mapping of the last access first: it must be the right one, and still be there.
TEST(bus_last_mapping) {
    Bus bus;
    auto low = std::make_shared<Ram>(0x100);
    auto high = std::make_shared<Ram>(0x100);
    low->bytes()[0xFF] = 1;
    high->bytes()[0] = 2;
    high->bytes()[0xFF] = 3;
    bus.map_ram(0x2000, high, 0, 0x100, "high");
    std::uint32_t v = 0;
    CHECK(bus.read(0x2000, 1, v) && v == 2);
    CHECK(bus.window(0x2080).has(0x20FC, 4) && !bus.window(0x2080).has(0x20FE, 4) &&
          !bus.window(0x2080).has(0x1FFF, 1));
    CHECK(!bus.window(0x20FF).has(0xFFFFFFFE, 4) && !bus.window(0x1000).bytes);
    const std::size_t mappings = bus.mappings();
    bus.map_ram(0x1000, low, 0, 0x100, "low");  // it takes the place of the other in the list
    CHECK(bus.mappings() != mappings);
    CHECK(bus.read(0x2000, 1, v) && v == 2);
    CHECK(bus.read(0x10FF, 1, v) && v == 1);
    CHECK(bus.read(0x20FF, 1, v) && v == 3);
    CHECK(!bus.read(0x10FD, 4, v) && !bus.read(0x1100, 1, v) && !bus.read(0x1FFF, 1, v) && !bus.read(0x20FD, 4, v));
    CHECK(bus.read(0x20FF, 1, v) && v == 3 && bus.window(0x20FF).bytes == high->bytes().data());
    bus.map_device(0x3000, 0x100, std::make_shared<CountingDevice>());
    CHECK(!bus.window(0x3000).bytes);  // a device is asked every time
}

TEST(bus_overlap_throws) {
    Bus bus;
    bus.map_ram(0x1000, std::make_shared<Ram>(0x100), 0, 0x100, "a");
    CHECK(throws<std::logic_error>([&] { bus.map_ram(0x10FF, std::make_shared<Ram>(0x100), 0, 0x100, "b"); }));
    CHECK(throws<std::logic_error>([&] { bus.map_device(0x0F01, 0x100, std::make_shared<CountingDevice>()); }));
    CHECK(throws<std::logic_error>([&] { bus.map_device(0x5000, 0, std::make_shared<CountingDevice>()); }));
    CHECK(throws<std::logic_error>([&] { bus.map_device(0xFFFFFF00, 0x200, std::make_shared<CountingDevice>()); }));
    bus.map_device(0x1100, 0x100, std::make_shared<CountingDevice>());  // adjacent is fine
}

TEST(bus_blocks) {
    Bus bus;
    auto ram = std::make_shared<Ram>(0x200);
    bus.map_ram(0x1000, ram, 0, 0x200, "ram");
    bus.map_device(0x1200, 0x100, std::make_shared<CountingDevice>());
    const Bytes data = ramp3(0x80, 9);
    CHECK(bus.write_block(0x1040, data));
    Bytes back(0x80);
    CHECK(bus.read_block(0x1040, back) && back == data);
    CHECK(!bus.write_block(0x11C0, data));  // runs into the device
    CHECK(!bus.read_block(0x1200, back));
    CHECK(!bus.read_block(0x3000, back));
    CHECK(bus.read_block(0x1000, std::span<std::uint8_t>()));
}

// Who has to know of them is told before the memory changes, and not of those that fail.
TEST(bus_blocks_observed) {
    struct Seen : BlockObserver {
        const Ram* ram = nullptr;
        std::string told;
        void on_block(Addr addr, std::size_t size, bool write, Via via, const std::source_location& who) override {
            CHECK(std::string_view(who.file_name()).ends_with("tests_m3.cpp"));
            told += std::format("{} {:x} {} {}{} ", write ? "write" : "read", addr, size, ram->bytes()[0],
                                via == Via::Caches ? " by the caches" : "");
        }
    } seen;
    Bus bus;
    const auto ram = std::make_shared<Ram>(0x100);
    seen.ram = ram.get();
    bus.map_ram(0x1000, ram, 0, 0x100, "ram");
    bus.set_block_observer(&seen);
    Bytes bytes(16, 7);
    CHECK(bus.write_block(0x1000, bytes) && bus.read_block(0x1000, bytes, Via::Caches));
    CHECK(!bus.read_block(0x10F8, bytes));
    CHECK(seen.told == "write 1000 16 0 read 1000 16 7 by the caches ");
}

TEST(scheduler_order) {
    Scheduler s;
    std::string log;
    s.schedule(300, [&] { log += "c"; });
    s.schedule(100, [&] { log += "a"; });
    s.schedule(100, [&] { log += "b"; });
    const std::uint64_t dropped = s.schedule(200, [&] { log += "X"; });
    s.schedule(250, [&] {
        log += "d";
        s.schedule(10, [&] { log += "e"; });    // due at 260, inside this advance
        s.schedule(1000, [&] { log += "f"; });  // not yet
    });
    s.cancel(dropped);
    CHECK(s.until_next_event() == 100);
    s.advance(50);
    CHECK(log.empty() && s.now() == 50 && s.until_next_event() == 50);
    s.advance(250);
    CHECK(log == "abdec" && s.now() == 300);
    CHECK(s.until_next_event() == 950);
    s.advance(950);
    CHECK(log == "abdecf");
    CHECK(s.until_next_event() == UINT64_MAX);
}

// When the first event is due is kept beside the list of them.
TEST(scheduler_first_due) {
    Scheduler s;
    unsigned fired = 0;
    const std::uint64_t first = s.schedule(100, [&] { fired += 1; });
    s.schedule(200, [&] { fired += 10; });
    s.cancel(first);
    CHECK(s.until_next_event() == 200);
    s.schedule(50, [&] {
        fired += 100;
        CHECK(s.until_next_event() == 150);  // this one is no longer among them
        s.schedule(0, [&] { fired += 1000; });
        CHECK(s.until_next_event() == 0);
    });
    s.advance(49);
    CHECK(fired == 0 && s.until_next_event() == 1);
    s.advance(1);  // to the very moment
    CHECK(fired == 1100 && s.now() == 50 && s.until_next_event() == 150);
    s.advance(150);
    CHECK(fired == 1110 && s.until_next_event() == UINT64_MAX);
}

// ---- Task 5: diagnostics ----

TEST(diag_mask) {
    Diagnostics d;
    std::vector<std::string> lines;
    d.set_sink([&](const std::string& line) { lines.push_back(line); });
    d.mask_range(0xE0030000, 0x20);
    d.on_access(0x800100, 0xE0030004, 4, true, 0xCAFEF00D);
    CHECK(lines.empty());  // channel off
    d.enable(Channel::Mmio, true);
    d.on_access(0x800100, 0xE0030004, 4, true, 0xCAFEF00D);
    d.on_access(0x800104, 0xE0030020, 4, true, 0x00000501);
    d.on_access(0x800108, 0xE003002C, 2, false, 0x1234);
    CHECK(lines.size() == 3);
    CHECK(lines[0].find("cafef00d") == std::string::npos && lines[0].find("CAFEF00D") == std::string::npos);
    CHECK(lines[0].find("e0030004") != std::string::npos && lines[0].find("<masked>") != std::string::npos);
    CHECK(lines[0].find("W32") != std::string::npos && lines[0].find("00800100") != std::string::npos);
    CHECK(lines[1].find("00000501") != std::string::npos);  // just past the masked range
    CHECK(lines[2].find("R16") != std::string::npos && lines[2].find("1234") != std::string::npos);
    // The record kept for stop reports never holds a masked value either.
    d.stop("unmapped access", 0x80010C, "test");
    CHECK(d.report().recent.size() == 4);
    CHECK(d.report().recent[0].masked && d.report().recent[0].value == 0);
    CHECK(!d.report().recent[2].masked && d.report().recent[2].value == 0x501);
    // Payloads are reported by length only.
    d.enable(Channel::Syscon, true);
    d.payload(Channel::Syscon, "handshake reply", 40);
    CHECK(lines.back().find("handshake reply: 40 bytes") != std::string::npos);
}

// One read of a device, then a long computation: not a wait.
TEST(diag_stale_read) {
    Diagnostics d;
    d.set_stuck_window(1000);
    d.on_access(0x800200, 0xE0050024, 4, false, 1);
    for (int i = 0; i < 100 && !d.stopped(); i++)
        d.note_instructions(64);
    CHECK(!d.stopped());
    // Polling slowly (a software delay between reads) is still a wait.
    Diagnostics slow;
    slow.set_stuck_window(1000);
    for (int i = 0; i < 100 && !slow.stopped(); i++) {
        slow.on_access(0x800200, 0xE0050024, 4, false, 1);
        slow.note_instructions(100);
    }
    CHECK(slow.stopped() && slow.report().kind == "stuck wait");
    // A wait on something still running (told so by the device) is not stuck.
    Diagnostics pending;
    pending.set_stuck_window(1000);
    for (int i = 0; i < 5000; i++) {
        pending.on_control_bus(0x800200, 0x404, false, 0, true);
        pending.note_instructions(1);
    }
    CHECK(!pending.stopped());
}

// An access is masked if any byte of it is in a masked range.
TEST(diag_mask_straddle) {
    Diagnostics d;
    std::vector<std::string> lines;
    d.set_sink([&](const std::string& line) { lines.push_back(line); });
    d.enable(Channel::Mmio, true);
    d.mask_range(0xE0000004, 4);
    d.on_access(0x800200, 0xE0000002, 4, false, 0xDEADC0DE);
    d.on_access(0x800200, 0xE0000007, 1, false, 0xAB);
    d.on_access(0x800200, 0xE0000008, 4, false, 0x11223344);
    d.on_access(0x800200, 0xE0000000, 4, false, 0x55667788);
    CHECK(lines.size() == 4);
    CHECK(lines[0].find("<masked>") != std::string::npos && lines[0].find("deadc0de") == std::string::npos);
    CHECK(lines[1].find("<masked>") != std::string::npos);
    CHECK(lines[2].find("11223344") != std::string::npos && lines[3].find("55667788") != std::string::npos);
    CHECK(d.masked(0xE0000002, 4) && !d.masked(0xE0000000, 4) && !d.masked(0xE0000008, 2));
}

TEST(diag_stuck_wait) {
    const auto run = [](const std::function<void(Diagnostics&, std::uint64_t)>& step) -> std::optional<StopReport> {
        Diagnostics d;
        d.set_stuck_window(1000);
        for (std::uint64_t i = 0; i < 5000 && !d.stopped(); i++) {
            step(d, i);
            d.note_instructions(1);
        }
        if (!d.stopped())
            return std::nullopt;
        return d.report();
    };
    // One register polled forever.
    const auto one = run([](Diagnostics& d, std::uint64_t i) {
        if (i % 3 == 0)
            d.on_access(0x800200, 0xE0050024, 4, false, 1);
    });
    CHECK(one && one->kind == "stuck wait");
    CHECK(one->detail.find("e0050024") != std::string::npos);
    // Two registers.
    const auto two = run(
        [](Diagnostics& d, std::uint64_t i) { d.on_access(0x800200, i % 2 ? 0xE0030028 : 0xE003002C, 4, false, 0); });
    CHECK(two && two->detail.find("e0030028") != std::string::npos &&
          two->detail.find("e003002c") != std::string::npos);
    // Three addresses: progress.
    CHECK(!run([](Diagnostics& d, std::uint64_t i) { d.on_access(0x800200, 0xE0000000 + 4 * (i % 3), 4, false, 0); }));
    // A write now and then: progress.
    CHECK(!run([](Diagnostics& d, std::uint64_t i) {
        d.on_access(0x800200, 0xE0050024, 4, false, 1);
        if (i % 900 == 0)
            d.on_access(0x800204, 0xE0050024, 4, true, 0);
    }));
    // No device access at all: a computation, not a wait.
    CHECK(!run([](Diagnostics&, std::uint64_t) {}));
    // A long wait that ends in time is not reported.
    Diagnostics ends;
    ends.set_stuck_window(1000);
    for (int i = 0; i < 900; i++) {
        ends.on_access(0x800200, 0xE0050024, 4, false, 1);
        ends.note_instructions(1);
    }
    ends.on_access(0x800204, 0xE0050000, 4, true, 0);
    for (int i = 0; i < 900; i++) {
        ends.on_access(0x800200, 0xE0050024, 4, false, 1);
        ends.note_instructions(1);
    }
    CHECK(!ends.stopped());
}

// With several processors on one list, each access says whose it was.
TEST(diag_accesses_name_processor) {
    const auto access = [](Diagnostics& d) {
        for (const unsigned processor : {0u, 1u, 3u}) {
            d.select_processor(processor);
            d.on_access(0x100 + processor, 0xE0000010, 4, true, 0x55);
        }
        d.select_processor(0);
        d.on_control_bus(0x200, 0x404, false, 1);
        d.stop("test", 0, "over");
    };
    Diagnostics d;
    d.name_processor(0, "cmep");
    d.name_processor(1, "core 0");
    d.name_processor(3, "core 2");
    std::vector<std::string> lines;
    d.enable(Channel::Mmio, true);
    d.set_sink([&](const std::string& line) { lines.push_back(line); });
    access(d);
    const std::vector<MmioRecord>& recent = d.report().recent;
    CHECK(recent.size() == 4 && lines.size() == 4);
    const char* const names[] = {"cmep: ", "core 0: ", "core 2: ", "cmep: "};
    for (std::size_t i = 0; i < recent.size(); i++) {
        CHECK(d.describe(recent[i]) == names[i] + Diagnostics::format(recent[i]));
        CHECK(lines[i] == d.describe(recent[i]));
    }
    CHECK(recent[2].processor == 3);

    // Nobody named: the text a machine with one processor always had.
    Diagnostics plain;
    access(plain);
    for (const MmioRecord& r : plain.report().recent)
        CHECK(plain.describe(r) == Diagnostics::format(r));
}

// Another processor at work excuses a wait, but not for ever: it may be at work on
// something else altogether.
TEST(diag_stuck_wait_bounded) {
    const auto set_up = [](Diagnostics& d) {
        d.set_stuck_window(1000);
        d.name_processor(1, "core 0");
        d.name_processor(2, "core 1");
        d.set_processor_running(1, true);
        d.set_processor_running(2, true);
    };
    // Processor 1 polls, one instruction at a time; processor 2 computes in between.
    const auto poll = [](Diagnostics& d, std::uint64_t instructions) {
        for (std::uint64_t i = 0; i < instructions && !d.stopped(); i++) {
            d.select_processor(1);
            if (i % 4 == 0)
                d.on_access(0x40000100, 0xE3100030, 4, false, 0);
            d.note_instructions(1);
            d.select_processor(2);
            d.note_instructions(1);
        }
    };
    static_assert(Diagnostics::kPatience == 4);
    Diagnostics d;
    set_up(d);
    poll(d, 3999);
    CHECK(!d.stopped());
    poll(d, 257);
    CHECK(d.stopped() && d.report().kind == "stuck wait" && d.report().pc == 0x40000100);
    const std::string& detail = d.report().detail;
    CHECK(detail.find("core 0: ") == 0 && detail.find("e3100030") != std::string::npos);
    CHECK(detail.ends_with("; core 1 was busy all along"));

    // Something else done in between: a new wait.
    Diagnostics e;
    set_up(e);
    poll(e, 3900);
    e.select_processor(1);
    e.on_access(0x40000200, 0xE3100034, 4, true, 1);
    poll(e, 3900);
    CHECK(!e.stopped());
}

// A processor that works with devices is busy also when each of its turns happens to
// end just after a read, which alone looks like the start of a wait.
TEST(diag_busy_between_looks) {
    Diagnostics d;
    d.set_stuck_window(1000);
    d.name_processor(2, "core 1");
    d.set_processor_running(1, true);
    d.set_processor_running(2, true);
    std::uint64_t waited = 0;
    for (; waited < 10000 && !d.stopped(); waited += 100) {
        d.select_processor(2);
        d.on_access(0x200, 0xE20A0000, 4, false, 0);
        d.on_access(0x204, 0xE20A000C, 4, true, 1);
        d.on_access(0x200, 0xE20A0000, 4, false, 0);
        d.note_instructions(3);
        d.select_processor(1);
        d.on_access(0x100, 0xE3100030, 4, false, 0);
        for (int i = 0; i < 4; i++)  // it looks more than once in a turn of its own
            d.note_instructions(25);
    }
    CHECK(d.stopped() && waited >= 4000 && waited <= 4100);
    CHECK(d.report().detail.ends_with("; core 1 was busy all along"));
}

// One that read a device, got on and has read nothing since is busy at every look, not only at
// the first one after that.
TEST(diag_busy_without_reads) {
    Diagnostics d;
    d.set_stuck_window(1000);
    d.name_processor(2, "core 1");
    d.set_processors_running(~0u, 1u << 1 | 1u << 2);
    d.select_processor(2);
    d.on_access(0x200, 0xE20A0000, 4, false, 0);
    d.on_access(0x204, 0xE20A000C, 4, true, 1);
    d.select_processor(1);
    std::uint64_t waited = 0;
    for (; waited < 10000 && !d.stopped(); waited += 100) {
        d.on_access(0x100, 0xE3100030, 4, false, 0);
        d.note_instructions(100);
    }
    CHECK(d.stopped() && waited >= 4000 && waited <= 4100);
    CHECK(d.report().detail.ends_with("; core 1 was busy all along"));
}

TEST(diag_stop_report) {
    Diagnostics d;
    for (std::uint32_t i = 0; i < 20; i++)
        d.on_access(0x800000 + i, 0xE0000000 + 4 * i, 4, false, i);
    CHECK(!d.stopped());
    d.stop("unknown instruction", 0x800123, "word f00d");
    d.stop("unmapped access", 0x800999, "later");  // the first stop is the one that is kept
    CHECK(d.stopped() && d.report().kind == "unknown instruction" && d.report().pc == 0x800123);
    CHECK(d.report().detail == "word f00d");
    CHECK(d.report().recent.size() == 16);
    CHECK(d.report().recent.front().value == 4 && d.report().recent.back().value == 19);
    CHECK(Diagnostics::format(d.report().recent.back()).find("e000004c") != std::string::npos);

    // One that is apart has its own last accesses, and its own report shows only those.
    for (const unsigned stopping : {0u, 2u}) {
        Diagnostics two;
        two.set_apart(2);
        two.on_access(0x100, 0xE0000000, 4, false, 7);
        two.select_processor(2);
        two.on_access(0x200, 0xE0000004, 4, false, 8);
        two.select_processor(stopping);
        two.stop("unknown value", "x");
        CHECK(two.report().recent.size() == 1 && two.report().recent[0].value == (stopping ? 8u : 7u));
    }
}

}  // namespace

}  // namespace vitaemu
