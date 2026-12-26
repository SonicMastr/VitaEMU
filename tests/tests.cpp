// VitaEMU tests. `vitaemu_tests <name>` runs one test; exit code 0 passes, 77 skips.
// Tests that need Sony firmware read VITAEMU_FW_365 / VITAEMU_FW_400 and skip when unset.
#ifdef _MSC_VER
#ifdef _MSC_VER
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif
#include <crtdbg.h>
#include <cstdlib>
#else
#include <unistd.h>
#endif
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <string>

#include "common/crash_report.h"
#include "common/io.h"
#include "crypto/crypto.h"
#include "firmware/installer.h"
#include "firmware/keys.h"
#include "firmware/pup.h"
#include "firmware/sce.h"
#include "firmware/slb2.h"
#include "firmware/slsk.h"

#include "test_util.h"

using namespace vitaemu;
namespace fs = std::filesystem;

namespace {

// Made-up keys for the synthetic containers below; they protect nothing.
const char* const kFakeKey32 = "1111111111111111111111111111111122222222222222222222222222222222";
const char* const kFakeIv = "33333333333333333333333333333333";
const char* const kOtherKey32 = "4444444444444444444444444444444455555555555555555555555555555555";

// ---------------------------------------------------------------- common / crypto

void bytes_bounds() {
    const Bytes data = {1, 2, 3, 4, 5};
    CHECK(rd32(data, 0) == 0x04030201u);
    CHECK(rd16(data, 3) == 0x0504u);
    CHECK(throws<FormatError>([&] { rd32(data, 2); }));
    CHECK(throws<FormatError>([&] { rd8(data, 5); }));
    CHECK(throws<FormatError>([&] { sub(data, 1, ~0ull); }));
}

// NIST SP 800-38A, F.2.1/F.2.2 (CBC-AES128) and F.2.5/F.2.6 (CBC-AES256), first block.
void aes_cbc() {
    const Bytes iv = hex("000102030405060708090a0b0c0d0e0f");
    const Bytes plain = hex("6bc1bee22e409f96e93d7e117393172a");
    const Bytes key128 = hex("2b7e151628aed2a6abf7158809cf4f3c");
    const Bytes key256 = hex("603deb1015ca71be2b73aef0857d77811f352c073b6108d72d9810a30914dff4");
    const Bytes cipher128 = hex("7649abac8119b246cee98e9b12e9197d");
    const Bytes cipher256 = hex("f58c4c04d6e5f1ba779eabfb5f7bfbd6");
    CHECK(aes_cbc_encrypt(key128, iv, plain) == cipher128);
    CHECK(aes_cbc_decrypt(key128, iv, cipher128) == plain);
    CHECK(aes_cbc_encrypt(key256, iv, plain) == cipher256);
    CHECK(aes_cbc_decrypt(key256, iv, cipher256) == plain);
    CHECK(throws<std::invalid_argument>([&] { aes_cbc_decrypt(key128, iv, Bytes(15)); }));
    CHECK(throws<std::invalid_argument>([&] { aes_cbc_decrypt(Bytes(5), iv, Bytes(16)); }));
}

// NIST SP 800-38A, F.5.1 (CTR-AES128), first two blocks: the second checks the counter step.
void aes_ctr() {
    const Bytes key = hex("2b7e151628aed2a6abf7158809cf4f3c");
    const Bytes counter = hex("f0f1f2f3f4f5f6f7f8f9fafbfcfdfeff");
    const Bytes plain = hex("6bc1bee22e409f96e93d7e117393172aae2d8a571e03ac9c9eb76fac45af8e51");
    const Bytes cipher = hex("874d6191b620e3261bef6864990db6ce9806f66b7970fdff8617187bb9fffdff");
    CHECK(aes128_ctr(key, counter, plain) == cipher);
    CHECK(aes128_ctr(key, counter, cipher) == plain);
}

void inflate_roundtrip() {
    Bytes plain(200000);
    for (std::size_t i = 0; i < plain.size(); i++)
        plain[i] = static_cast<std::uint8_t>((i * 7) ^ (i >> 5));
    Bytes packed = zlib_deflate(plain);
    CHECK(packed.size() < plain.size());
    CHECK(zlib_inflate(packed) == plain);
    Bytes with_tail = packed;
    with_tail.insert(with_tail.end(), 32, 0xEE);  // bytes after the stream are ignored
    CHECK(zlib_inflate(with_tail) == plain);
    // An output limit stops a stream that expands too far.
    CHECK(zlib_inflate(packed, plain.size()) == plain);
    CHECK(throws<FormatError>([&] { zlib_inflate(packed, plain.size() - 1); }));
    packed.resize(packed.size() / 2);
    CHECK(throws<FormatError>([&] { zlib_inflate(packed); }));
    CHECK(throws<FormatError>([&] { zlib_inflate(Bytes{}); }));
}

// ---------------------------------------------------------------- keys

void keys_parse() {
    const std::string text = std::string("from scetypes import *\n") +
        "ENC_KEY = binascii.a2b_hex('00000000000000000000000000000000')\n"
        "ENC_IV =  binascii.a2b_hex('00000000000000000000000000000000')\n"
        "SCE_KEYS = KeyStore()\n"
        "SCE_KEYS.register(\n    KeyType.METADATA,\n    SceType.SPKG, \n    0, \n    '" + kFakeKey32 + "', \n    '" +
        kFakeIv + "', \n    0x10000000000, \n    0x20000000000, \n    SelfType.NONE\n)\n"
        "SCE_KEYS.register(KeyType.METADATA, SceType.SRVK, 2, '" + kOtherKey32 + "', '" + kFakeIv + "')\n"
        "SCE_KEYS.register(KeyType.METADATA, SceType.FUTURE, 0, 'zz', 'zz')\n"
        // an upper limit wider than 64 bits means "no limit"
        "SCE_KEYS.register(KeyType.NPDRM, SceType.SELF, 1, '" + kFakeIv + "', '" + kFakeIv +
        "', 0x00000000000, 0xFFFFFFFFFFFFFFFFFFFFFFFF, SelfType.APP)\n"
        // the PSP crypto engine's keys go by their whole name; the first of a name wins
        "KIRK1_KEY = binascii.a2b_hex('" + kFakeIv + "')\n"
        "KIRK7_KEY_43 = binascii.a2b_hex( \"" + kFakeKey32 + "\" )\n"
        "KIRK7_KEY_43 = binascii.a2b_hex('" + kFakeIv + "')\n";
    KeyStore keys;
    std::vector<std::string> warnings;
    keys.load_sceutils_text(text, &warnings);

    CHECK(keys.size() == 3);
    CHECK(warnings.size() == 1);
    CHECK(keys.candidates(KeyType::Npdrm, SceType::Self, ~0ull, 1, SelfType::App).size() == 1);
    CHECK(keys.loader_keys().size() == 1);
    CHECK(keys.loader_keys()[0].key == Bytes(16, 0));
    CHECK(keys.named("KIRK1_KEY") && *keys.named("KIRK1_KEY") == hex(kFakeIv));
    CHECK(keys.named("KIRK7_KEY_43") && *keys.named("KIRK7_KEY_43") == hex(kFakeKey32));
    CHECK(!keys.named("KIRK7_KEY_5B") && !keys.named("ENC_KEY"));

    // version range
    CHECK(keys.candidates(KeyType::Metadata, SceType::Spkg, 0x18000000000, 0, SelfType::None).size() == 1);
    CHECK(keys.candidates(KeyType::Metadata, SceType::Spkg, 0x10000000000, 0, SelfType::None).size() == 1);
    CHECK(keys.candidates(KeyType::Metadata, SceType::Spkg, 0x20000000001, 0, SelfType::None).empty());
    CHECK(keys.candidates(KeyType::Metadata, SceType::Spkg, 0x0FFFFFFFFFF, 0, SelfType::None).empty());
    // key revision, with -1 matching any
    CHECK(keys.candidates(KeyType::Metadata, SceType::Spkg, 0x18000000000, 1, SelfType::None).empty());
    CHECK(keys.candidates(KeyType::Metadata, SceType::Srvk, 5, 2, SelfType::None).size() == 1);
    CHECK(keys.candidates(KeyType::Metadata, SceType::Srvk, 5, -1, SelfType::None).size() == 1);
    CHECK(keys.candidates(KeyType::Metadata, SceType::Srvk, 5, 0, SelfType::None).empty());
    // other container and SELF types do not match
    CHECK(keys.candidates(KeyType::Metadata, SceType::Self, 5, -1, SelfType::None).empty());
    CHECK(keys.candidates(KeyType::Metadata, SceType::Srvk, 5, 2, SelfType::Kernel).empty());
    CHECK(keys.candidates(KeyType::Npdrm, SceType::Srvk, 5, 2, SelfType::None).empty());
    const auto found = keys.candidates(KeyType::Metadata, SceType::Srvk, 5, 2, SelfType::None);
    CHECK(found[0].key == hex(kOtherKey32) && found[0].iv == hex(kFakeIv));

    CHECK(throws<std::runtime_error>([] { KeyStore::load_sceutils_dir(fs::temp_directory_path() / "vitaemu-no-such-dir"); }));
}

// ---------------------------------------------------------------- PUP

// An SCE-headed blob that parse_pup recognises as a system package of the given kind.
Bytes fake_package_stub(std::uint8_t kind) {
    Bytes p(0x40, 0);
    wr32(p, 0, 0x00454353);
    wr32(p, 4, 3);
    wr32(p, 8, 0x00030040);  // platform 0x40, key revision 0, type 3
    wr64(p, 16, 0x20);       // header length
    p[0x24] = kind;
    return p;
}

Bytes build_pup(const std::vector<std::pair<std::uint64_t, Bytes>>& entries) {
    Bytes pup(0x80 + entries.size() * 0x20, 0);
    std::memcpy(pup.data(), "SCEUF", 5);
    wr32(pup, 0x08, 2);
    wr32(pup, 0x10, 0x03650000);
    wr32(pup, 0x14, 570280);
    wr32(pup, 0x18, static_cast<std::uint32_t>(entries.size()));
    for (std::size_t i = 0; i < entries.size(); i++) {
        const std::size_t offset = pup.size();
        put(pup, offset, entries[i].second);
        wr64(pup, 0x80 + i * 0x20, entries[i].first);
        wr64(pup, 0x80 + i * 0x20 + 8, offset);
        wr64(pup, 0x80 + i * 0x20 + 16, entries[i].second.size());
    }
    return pup;
}

void pup_names() {
    const Bytes pup = build_pup({{0x100, Bytes{'3', '.', '6', '5', '\n'}},
                                 {0x303, fake_package_stub(1)},
                                 {0x304, fake_package_stub(1)},
                                 {0x302, fake_package_stub(9)},
                                 {0x999, Bytes(16, 0xAB)},
                                 {0x998, fake_package_stub(200)}});
    const Pup parsed = parse_pup(pup);
    CHECK(parsed.format_version == 2 && parsed.firmware_version == 0x03650000 && parsed.build == 570280);
    CHECK(parsed.entries.size() == 6);
    CHECK(parsed.entries[0].name == "version.txt" && parsed.entries[0].size == 5);
    CHECK(parsed.entries[1].name == "os0-00.pkg");
    CHECK(parsed.entries[2].name == "os0-01.pkg");
    CHECK(parsed.entries[3].name == "boot_slb2-00.pkg");
    CHECK(parsed.entries[4].name == "unknown-0x999.pkg");  // not an SCE container
    CHECK(parsed.entries[5].name == "unknown-0x998.pkg");  // a package kind outside the table
}

void pup_truncated() {
    Bytes pup = build_pup({{0x100, Bytes(64, 1)}});
    CHECK(throws<FormatError>([&] { parse_pup(ByteSpan(pup).first(pup.size() - 1)); }));  // entry past the end
    CHECK(throws<FormatError>([&] { parse_pup(ByteSpan(pup).first(0x40)); }));           // header cut short
    Bytes huge_count = pup;
    wr32(huge_count, 0x18, 0xFFFFFFFF);
    CHECK(throws<FormatError>([&] { parse_pup(huge_count); }));
    Bytes wrapping = pup;
    wr64(wrapping, 0x88, ~0ull - 8);  // offset + size overflows
    CHECK(throws<FormatError>([&] { parse_pup(wrapping); }));
    Bytes bad_magic = pup;
    bad_magic[0] = 'X';
    CHECK(throws<FormatError>([&] { parse_pup(bad_magic); }));
}

// ---------------------------------------------------------------- SCE

struct SpkgShape {
    int payload_section = 0;      // sections before it are unencrypted and produce no segment
    std::uint8_t kind = 1;        // package type: os0
    std::uint64_t part_index = 3, total_parts = 5;
    bool nothing = false;         // the section has no bytes at all, and is still marked compressed
};

// A system package whose payload is one compressed AES-CTR section, encrypted with made-up keys.
Bytes build_spkg(const Bytes& payload, const Bytes& store_key, const Bytes& store_iv, const SpkgShape& shape = {}) {
    const Bytes info_key = hex("66666666666666666666666666666666"), info_iv = hex("77777777777777777777777777777777");
    const Bytes seg_key = hex("88888888888888888888888888888888"), seg_iv = hex("000000000000000000000000000000fe");
    const std::size_t sections = static_cast<std::size_t>(shape.payload_section) + 1;
    const std::size_t body_size = (32 + sections * 48 + 32 + 15) / 16 * 16;
    const std::size_t metadata_offset = 0x20, header_length = metadata_offset + 48 + 64 + body_size;
    const std::size_t data_at = header_length + 0x80;

    const Bytes packed = shape.nothing ? Bytes() : zlib_deflate(payload);
    const Bytes segment = aes128_ctr(seg_key, seg_iv, packed);

    Bytes info(64, 0);
    put(info, 0, info_key);
    put(info, 32, info_iv);

    Bytes body(body_size, 0);
    wr32(body, 0x0C, static_cast<std::uint32_t>(sections));
    wr32(body, 0x10, 2);  // key count
    for (std::size_t i = 0; i + 1 < sections; i++)
        wr32(body, 32 + i * 48 + 0x20, 1);  // not encrypted
    const std::size_t section = 32 + (sections - 1) * 48;
    wr64(body, section + 0x00, data_at);
    wr64(body, section + 0x08, segment.size());
    wr32(body, section + 0x20, 3);  // AES-128-CTR
    wr32(body, section + 0x24, 0);  // key index
    wr32(body, section + 0x28, 1);  // IV index
    wr32(body, section + 0x2C, 2);  // deflate
    put(body, 32 + sections * 48, seg_key);
    put(body, 32 + sections * 48 + 16, seg_iv);

    Bytes file(data_at, 0);
    wr32(file, 0, 0x00454353);
    wr32(file, 4, 3);
    wr32(file, 8, 0x00030040);
    wr32(file, 12, static_cast<std::uint32_t>(metadata_offset));
    wr64(file, 16, header_length);
    wr64(file, 24, segment.size());
    put(file, metadata_offset + 48, aes_cbc_encrypt(store_key, store_iv, info));
    put(file, metadata_offset + 48 + 64, aes_cbc_encrypt(info_key, info_iv, body));
    wr32(file, header_length + 0x04, shape.kind);
    wr64(file, header_length + 0x10, 0x03650000);  // update version
    wr64(file, header_length + 0x60, shape.part_index);
    wr64(file, header_length + 0x68, shape.total_parts);
    put(file, data_at, segment);
    return file;
}

KeyStore store_with_spkg_key(const char* key_hex) {
    KeyStore keys;
    keys.load_sceutils_text(std::string("SCE_KEYS.register(KeyType.METADATA, SceType.SPKG, 0, '") + key_hex + "', '" +
                            kFakeIv + "', 0x0, 0xFFF00000000, SelfType.NONE)\n");
    return keys;
}

Bytes sample_payload() {
    Bytes payload(70000);
    for (std::size_t i = 0; i < payload.size(); i++)
        payload[i] = static_cast<std::uint8_t>(i % 251);
    return payload;
}

void sce_roundtrip() {
    const Bytes payload = sample_payload();
    const Bytes file = build_spkg(payload, hex(kFakeKey32), hex(kFakeIv));

    // The right key is found even when a wrong one is tried first.
    KeyStore keys = store_with_spkg_key(kOtherKey32);
    keys.load_sceutils_text(std::string("SCE_KEYS.register(KeyType.METADATA, SceType.SPKG, 0, '") + kFakeKey32 +
                            "', '" + kFakeIv + "', 0x0, 0xFFF00000000, SelfType.NONE)\n");
    const auto segments = sce_decrypt(file, keys);
    CHECK(segments.size() == 1);
    CHECK(segments[0].index == 0);
    CHECK(segments[0].data == payload);

    const SpkgInfo info = spkg_info(file);
    CHECK(info.type == 1 && info.update_version == 0x03650000 && info.part_index == 3 && info.total_parts == 5);

    // Cut off inside the segment data: a format error, not a crash.
    CHECK(throws<FormatError>([&] { sce_decrypt(ByteSpan(file).first(file.size() - 8), keys); }));
    CHECK(throws<FormatError>([&] { sce_decrypt(ByteSpan(file).first(0x30), keys); }));
}

// A module without initialized data has such a segment, as the 3.65 msif.skprx.
void sce_empty_section() {
    SpkgShape shape;
    shape.nothing = true;
    const Bytes file = build_spkg({}, hex(kFakeKey32), hex(kFakeIv), shape);
    const auto segments = sce_decrypt(file, store_with_spkg_key(kFakeKey32));
    CHECK(segments.size() == 1 && segments[0].index == 0 && segments[0].data.empty());
}

void sce_no_matching_key() {
    const Bytes file = build_spkg(sample_payload(), hex(kFakeKey32), hex(kFakeIv));
    CHECK(throws<KeyError>([&] { sce_decrypt(file, store_with_spkg_key(kOtherKey32)); }));
    CHECK(throws<KeyError>([&] { sce_decrypt(file, KeyStore{}); }));
}

// ---------------------------------------------------------------- SLB2 / loader images

void slb2_parse() {
    Bytes image(0x600, 0);
    wr32(image, 0, 0x32424C53);
    wr32(image, 4, 1);
    wr32(image, 0x0C, 2);
    wr32(image, 0x20, 1);  // sector
    wr32(image, 0x24, 0x10);
    std::memcpy(image.data() + 0x30, "second_loader.enc", 17);
    wr32(image, 0x50, 2);
    wr32(image, 0x54, 0x200);
    std::memcpy(image.data() + 0x60, "prog_rvk.srvk", 13);

    const auto entries = parse_slb2(image);
    CHECK(entries.size() == 2);
    CHECK(entries[0].name == "second_loader.enc" && entries[0].offset == 0x200 && entries[0].size == 0x10);
    CHECK(entries[1].name == "prog_rvk.srvk" && entries[1].offset == 0x400 && entries[1].size == 0x200);

    CHECK(throws<FormatError>([&] { parse_slb2(ByteSpan(image).first(0x5FF)); }));  // last file cut short
    Bytes bad_name = image;
    std::memcpy(bad_name.data() + 0x30, "..\\evil", 8);
    CHECK(throws<FormatError>([&] { parse_slb2(bad_name); }));
    Bytes bad_magic = image;
    bad_magic[0] = 0;
    CHECK(throws<FormatError>([&] { parse_slb2(bad_magic); }));
}

Bytes loader_plain() {
    Bytes plain(0x2000);
    for (std::size_t i = 0; i < plain.size(); i++)
        plain[i] = static_cast<std::uint8_t>((i % 24) * 5);  // repetitive, like code
    return plain;
}

Bytes build_loader_image(const Bytes& plain, const Bytes& key, const Bytes& iv) {
    Bytes file(0x2C0, 0);
    wr32(file, 0x00, 0x64B2C8E5);
    wr32(file, 0x04, 0x2C0);
    wr32(file, 0x08, 0x10);
    wr32(file, 0x10, static_cast<std::uint32_t>(plain.size()));
    put(file, 0x20, sha256(plain));  // digest of the decrypted body
    put(file, 0x2C0, aes_cbc_encrypt(key, iv, plain));
    file.resize(file.size() + 0x140, 0);  // sector padding after the body
    return file;
}

void slsk_roundtrip() {
    const Bytes plain = loader_plain();
    const KeyIv right{hex("99999999999999999999999999999999"), hex(kFakeIv)};
    const KeyIv wrong{hex("abababababababababababababababab"), hex(kFakeIv)};
    const Bytes file = build_loader_image(plain, right.key, right.iv);

    const SlskHeader header = parse_slsk(file);
    CHECK(header.image_size == 0x2C0 && header.decoded_size == plain.size() && header.first_part_size == 0x10);
    CHECK(slsk_decrypt_factory(file, {wrong, right}) == plain);
    CHECK(throws<FormatError>([&] { slsk_decrypt_factory(ByteSpan(file).first(0x1000), {right}); }));

    // A body that looks random is still accepted with the right key.
    Bytes noisy(0x400);
    std::uint32_t state = 12345;
    for (auto& b : noisy) {
        state = state * 1664525u + 1013904223u;
        b = static_cast<std::uint8_t>(state >> 24);
    }
    CHECK(slsk_decrypt_factory(build_loader_image(noisy, right.key, right.iv), {wrong, right}) == noisy);
}

void slsk_wrong_key() {
    const KeyIv right{hex("99999999999999999999999999999999"), hex(kFakeIv)};
    const KeyIv wrong{hex("abababababababababababababababab"), hex(kFakeIv)};
    const KeyIv wrong_iv{right.key, hex("00000000000000000000000000000001")};
    const Bytes file = build_loader_image(loader_plain(), right.key, right.iv);
    CHECK(throws<KeyError>([&] { slsk_decrypt_factory(file, {wrong}); }));
    CHECK(throws<KeyError>([&] { slsk_decrypt_factory(file, {}); }));
    // The right key with the wrong IV garbles only the first block; it must not pass.
    CHECK(throws<KeyError>([&] { slsk_decrypt_factory(file, {wrong_iv}); }));
    // Neither must a wrong key on a body too short for any statistical test.
    const Bytes tiny = build_loader_image(Bytes(0x20, 0x5A), right.key, right.iv);
    CHECK(throws<KeyError>([&] { slsk_decrypt_factory(tiny, {wrong}); }));
    CHECK(slsk_decrypt_factory(tiny, {right}) == Bytes(0x20, 0x5A));
    // A header whose stored digest is wrong is refused even with the right key.
    Bytes tampered = file;
    tampered[0x20] ^= 1;
    CHECK(throws<KeyError>([&] { slsk_decrypt_factory(tampered, {right}); }));
}

// ---------------------------------------------------------------- golden: the user's sceutils extraction

fs::path env_dir(const char* name) {
    const char* value = std::getenv(name);
    if (!value || !*value)
        throw TestSkip(std::string(name) + " is not set");
    return value;
}

KeyStore golden_keys(const fs::path& fallback) {
    const char* value = std::getenv("VITAEMU_KEYS");
    return KeyStore::load_sceutils_dir(value && *value ? fs::path(value) : fallback);
}

bool same_content(const fs::path& a, const fs::path& b) {
    if (fs::file_size(a) != fs::file_size(b))
        return false;
    std::ifstream fa(a, std::ios::binary), fb(b, std::ios::binary);
    std::vector<char> ba(1 << 20), bb(1 << 20);
    while (fa && fb) {
        fa.read(ba.data(), static_cast<std::streamsize>(ba.size()));
        fb.read(bb.data(), static_cast<std::streamsize>(bb.size()));
        if (fa.gcount() != fb.gcount() || std::memcmp(ba.data(), bb.data(), static_cast<std::size_t>(fa.gcount())) != 0)
            return false;
    }
    return true;
}

// Compares every file under `ours` with the same-named file under `reference`.
// Returns the number compared; prints and counts mismatches into `bad`.
int compare_tree(const fs::path& ours, const fs::path& reference, int& bad) {
    int compared = 0;
    for (const auto& item : fs::recursive_directory_iterator(ours)) {
        if (!item.is_regular_file())
            continue;
        const fs::path rel = fs::relative(item.path(), ours);
        const fs::path ref = reference / rel;
        compared++;
        if (!fs::exists(ref)) {
            std::printf("  no reference for %s\n", rel.string().c_str());
            bad++;
        } else if (!same_content(item.path(), ref)) {
            std::printf("  DIFFERS: %s\n", rel.string().c_str());
            bad++;
        }
    }
    return compared;
}

// Counts reference files, chosen by `wanted`, that have no counterpart under `ours`.
int count_missing(const fs::path& ours, const fs::path& reference, const std::function<bool(const std::string&)>& wanted) {
    int missing = 0;
    for (const auto& item : fs::directory_iterator(reference)) {
        if (!item.is_regular_file())
            continue;
        const std::string name = item.path().filename().string();
        if (wanted(name) && !fs::exists(ours / name)) {
            std::printf("  NOT PRODUCED: %s\n", (reference.filename() / name).string().c_str());
            missing++;
        }
    }
    return missing;
}

bool is_payload_or_segment(const std::string& name) {
    return name.find(".seg") != std::string::npos || (name.size() > 4 && name.compare(name.size() - 4, 4, ".bin") == 0);
}

// What the tool is expected to produce in SLB2_dec: loader code and container segments.
// (ELF conversion and ARZL unpacking are not part of this tool yet.)
bool is_slb2_dec_output(const std::string& name) {
    return name == "second_loader.bin" || name == "secure_kernel.bin" || name.find(".seg") != std::string::npos;
}

void print_failures(const UnpackReport& report) {
    for (const auto& f : report.failures)
        std::printf("  failure: %s\n", f.c_str());
}

void golden_365() {
    const fs::path fw = env_dir("VITAEMU_FW_365");
    const KeyStore keys = golden_keys(fw / "tools_py3");
    const fs::path out = fs::temp_directory_path() / "vitaemu_golden_365";
    fs::remove_all(out);

    const UnpackReport report = unpack_pup(fw / "PSP2UPDAT.PUP", out, keys);
    print_failures(report);

    int bad = 0, compared = 0;
    for (const char* dir : {"PUP", "PUP_dec", "SLB2", "SLB2_dec"}) {
        const int n = compare_tree(out / dir, fw / dir, bad);
        std::printf("  %s: %d files compared\n", dir, n);
        compared += n;
    }
    // And the other way: nothing the reference has, of the kinds this tool makes, is absent.
    const auto any = [](const std::string&) { return true; };
    int missing = count_missing(out / "PUP", fw / "PUP", any);
    missing += count_missing(out / "PUP_dec", fw / "PUP_dec", is_payload_or_segment);
    missing += count_missing(out / "SLB2", fw / "SLB2", any);
    missing += count_missing(out / "SLB2_dec", fw / "SLB2_dec", is_slb2_dec_output);
    fs::remove_all(out);
    CHECK(report.failures.empty());
    CHECK(bad == 0);
    CHECK(missing == 0);
    CHECK(compared > 100);
}

void golden_400() {
    const fs::path fw = env_dir("VITAEMU_FW_400");
    const KeyStore keys = golden_keys(fw / "tools_py3");
    const fs::path out = fs::temp_directory_path() / "vitaemu_golden_400";
    fs::remove_all(out);

    const UnpackReport report = unpack_slb2(fw / "slb2", out, keys);
    print_failures(report);

    int bad = 0;
    const int raw = compare_tree(out / "SLB2", fw / "extracted" / "slb2", bad);
    const int dec = compare_tree(out / "SLB2_dec", fw / "decrypted" / "slb2", bad);
    std::printf("  SLB2: %d files compared, SLB2_dec: %d files compared\n", raw, dec);
    int missing = count_missing(out / "SLB2", fw / "extracted" / "slb2", [](const std::string&) { return true; });
    missing += count_missing(out / "SLB2_dec", fw / "decrypted" / "slb2", is_slb2_dec_output);
    fs::remove_all(out);
    CHECK(report.failures.empty());
    CHECK(bad == 0);
    CHECK(missing == 0);
    CHECK(raw == 7 && dec >= 5);
}

// ---------------------------------------------------------------- pipeline, no firmware needed

bool any_contains(const std::vector<std::string>& lines, const std::string& text) {
    for (const auto& l : lines)
        if (l.find(text) != std::string::npos)
            return true;
    return false;
}

// A package that cannot be decrypted is reported by name and the rest is still written.
void unpack_failures() {
    const fs::path dir = fs::temp_directory_path() / "vitaemu_unpack_failures";
    fs::remove_all(dir);
    fs::create_directories(dir);

    const Bytes payload = sample_payload();
    const Bytes pup = build_pup({{0x100, Bytes{'3', '.', '6', '5', '\n'}},
                                 {0x303, build_spkg(payload, hex(kFakeKey32), hex(kFakeIv))},
                                 {0x999, Bytes(16, 0xAB)}});
    write_file(dir / "test.pup", pup);

    // No usable key: the package fails, everything else is written.
    UnpackReport report = unpack_pup(dir / "test.pup", dir / "nokey", store_with_spkg_key(kOtherKey32));
    CHECK(read_file(dir / "nokey" / "PUP" / "version.txt") == (Bytes{'3', '.', '6', '5', '\n'}));
    CHECK(fs::exists(dir / "nokey" / "PUP" / "os0-00.pkg"));
    CHECK(fs::exists(dir / "nokey" / "PUP" / "unknown-0x999.pkg"));
    CHECK(any_contains(report.failures, "os0-00.pkg"));
    CHECK(any_contains(report.failures, "boot_slb2"));
    CHECK(!any_contains(report.failures, "unknown-0x999"));  // not a package: skipped, not a failure
    CHECK(!fs::exists(dir / "nokey" / "PUP_dec" / "os0-00.pkg.seg00"));

    // With the key, the package decrypts; the PUP still has no boot partition, and that is reported.
    report = unpack_pup(dir / "test.pup", dir / "key", store_with_spkg_key(kFakeKey32));
    CHECK(read_file(dir / "key" / "PUP_dec" / "os0-00.pkg.seg00") == payload);
    CHECK(!any_contains(report.failures, "os0-00.pkg"));
    CHECK(any_contains(report.failures, "boot_slb2"));

    // An SLB2 whose loader image no key opens: the file is still extracted, the loader is named.
    const KeyIv right{hex("99999999999999999999999999999999"), hex(kFakeIv)};
    const Bytes loader = build_loader_image(loader_plain(), right.key, right.iv);
    Bytes image(0x200, 0);
    wr32(image, 0, 0x32424C53);
    wr32(image, 0x0C, 1);
    wr32(image, 0x20, 1);
    wr32(image, 0x24, static_cast<std::uint32_t>(loader.size()));
    std::memcpy(image.data() + 0x30, "second_loader.enc", 17);
    put(image, 0x200, loader);
    write_file(dir / "slb2.img", image);

    report = unpack_slb2(dir / "slb2.img", dir / "slb2", KeyStore{});
    CHECK(read_file(dir / "slb2" / "SLB2" / "second_loader.enc") == loader);
    CHECK(any_contains(report.failures, "second_loader.enc"));
    CHECK(!fs::exists(dir / "slb2" / "SLB2_dec" / "second_loader.bin"));

    KeyStore with_loader_key;
    with_loader_key.load_sceutils_text(std::string("ENC_KEY = binascii.a2b_hex('99999999999999999999999999999999')\n") +
                                       "ENC_IV = binascii.a2b_hex('" + kFakeIv + "')\n");
    report = unpack_slb2(dir / "slb2.img", dir / "slb2ok", with_loader_key);
    CHECK(report.failures.empty());
    CHECK(read_file(dir / "slb2ok" / "SLB2_dec" / "second_loader.bin") == loader_plain());

    CHECK(throws<std::runtime_error>([&] { unpack_pup(dir / "missing.pup", dir / "x", KeyStore{}); }));
    CHECK(throws<std::runtime_error>([&] { read_file(dir); }));  // a directory, not a file
    fs::remove_all(dir);
}

Bytes filled(std::size_t size, std::uint8_t value) { return Bytes(size, value); }

// Payload grouping and joining, the rename of single-package partitions, the boot
// partition hand-off, and carrying on after a package that cannot be decrypted.
void unpack_join() {
    const fs::path dir = fs::temp_directory_path() / "vitaemu_unpack_join";
    fs::remove_all(dir);
    fs::create_directories(dir);
    const Bytes key = hex(kFakeKey32), iv = hex(kFakeIv);

    // The boot partition: an SLB2 holding one loader image.
    const KeyIv loader_key{hex("99999999999999999999999999999999"), iv};
    const Bytes loader = build_loader_image(loader_plain(), loader_key.key, loader_key.iv);
    Bytes slb2(0x200, 0);
    wr32(slb2, 0, 0x32424C53);
    wr32(slb2, 0x0C, 1);
    wr32(slb2, 0x20, 1);
    wr32(slb2, 0x24, static_cast<std::uint32_t>(loader.size()));
    std::memcpy(slb2.data() + 0x30, "second_loader.enc", 17);
    put(slb2, 0x200, loader);

    const auto pkg = [&](const Bytes& payload, std::uint8_t kind, std::uint64_t part, std::uint64_t total,
                         const Bytes& with_key) {
        return build_spkg(payload, with_key, iv, SpkgShape{2, kind, part, total});
    };
    const Bytes pup = build_pup({
        {0x300, pkg(filled(100, 0xEE), 0x0D, 1, 1, hex(kOtherKey32))},  // bbmc: no key for it
        {0x301, pkg(filled(3000, 0xB2), 0x0A, 2, 2, key)},               // vs0 part 2, stored first
        {0x302, pkg(filled(2000, 0xB1), 0x0A, 1, 2, key)},               // vs0 part 1
        {0x303, pkg(filled(500, 0xA0), 0x01, 1, 1, key)},                // os0, single package
        {0x304, pkg(filled(400, 0xC0), 0x16, 1, 2, key)},                // vs0_tarpatch: never joined
        {0x305, pkg(Bytes{}, 0x17, 1, 1, key)},                          // sa0 with an empty payload
        {0x306, pkg(slb2, 0x09, 1, 1, key)},                             // boot_slb2, after all the above
    });
    write_file(dir / "test.pup", pup);

    KeyStore keys = store_with_spkg_key(kFakeKey32);
    keys.load_sceutils_text(std::string("ENC_KEY = binascii.a2b_hex('99999999999999999999999999999999')\n") +
                            "ENC_IV = binascii.a2b_hex('" + kFakeIv + "')\n");
    const UnpackReport report = unpack_pup(dir / "test.pup", dir / "out", keys);
    for (const auto& f : report.failures)
        std::printf("  failure: %s\n", f.c_str());
    const fs::path dec = dir / "out" / "PUP_dec";

    // Only the package without a key failed, and everything after it was still processed.
    CHECK(report.failures.size() == 1);
    CHECK(any_contains(report.failures, "bbmc-00.pkg"));
    CHECK(!fs::exists(dec / "bbmc-00.bin"));

    // Multi-part: joined in part order, whatever order the packages are stored in.
    Bytes vs0 = filled(2000, 0xB1);
    vs0.insert(vs0.end(), 3000, 0xB2);
    CHECK(read_file(dec / "vs0.bin") == vs0);
    CHECK(read_file(dec / "vs0-00.pkg.seg02") == filled(3000, 0xB2));

    // Single package of a partition: "<kind>-00.bin" becomes "<kind>.bin".
    CHECK(read_file(dec / "os0.bin") == filled(500, 0xA0));
    CHECK(!fs::exists(dec / "os0-00.bin"));

    // Tar patches are decrypted but never joined.
    CHECK(read_file(dec / "vs0_tarpatch-00.pkg.seg02") == filled(400, 0xC0));
    CHECK(!fs::exists(dec / "vs0_tarpatch.bin") && !fs::exists(dec / "vs0_tarpatch-00.bin"));

    // An empty payload gives an empty image and does not stop the run.
    CHECK(fs::exists(dec / "sa0.bin") && fs::file_size(dec / "sa0.bin") == 0);

    // The boot partition is unpacked from its payload image.
    CHECK(read_file(dec / "boot_slb2-00.bin") == slb2);
    CHECK(read_file(dir / "out" / "SLB2" / "second_loader.enc") == loader);
    CHECK(read_file(dir / "out" / "SLB2_dec" / "second_loader.bin") == loader_plain());
    fs::remove_all(dir);
}

const std::map<std::string, std::function<void()>> kTests = {
    {"bytes_bounds", bytes_bounds},
    {"aes_cbc", aes_cbc},
    {"aes_ctr", aes_ctr},
    {"inflate_roundtrip", inflate_roundtrip},
    {"keys_parse", keys_parse},
    {"pup_names", pup_names},
    {"pup_truncated", pup_truncated},
    {"sce_roundtrip", sce_roundtrip},
    {"sce_no_matching_key", sce_no_matching_key},
    {"sce_empty_section", sce_empty_section},
    {"slb2_parse", slb2_parse},
    {"slsk_roundtrip", slsk_roundtrip},
    {"slsk_wrong_key", slsk_wrong_key},
    {"unpack_failures", unpack_failures},
    {"unpack_join", unpack_join},
    {"golden_365", golden_365},
    {"golden_400", golden_400},
};

}  // namespace

// Builders shared with tests_m2.cpp.
Bytes tu_spkg(const Bytes& payload, std::uint8_t kind, std::uint64_t part, std::uint64_t total) {
    return build_spkg(payload, hex(kFakeKey32), hex(kFakeIv), SpkgShape{2, kind, part, total});
}
Bytes tu_pup(const std::vector<std::pair<std::uint64_t, Bytes>>& entries) { return build_pup(entries); }
KeyStore tu_keys() { return store_with_spkg_key(kFakeKey32); }

// Temporary files of this process alone, gone when it ends: another build's tests can run beside it.
struct OwnTemp {
    fs::path dir;
    OwnTemp() {
        // What a run that was killed left behind, after a day
        std::error_code ignored;
        // (others make and delete files there meanwhile, with any name: nothing here may throw)
        for (fs::directory_iterator old(fs::temp_directory_path(), ignored), end; !ignored && old != end; old.increment(ignored)) {
            std::error_code gone;
            if (old->path().filename().u8string().starts_with(u8"vitaemu_tests_") && fs::last_write_time(old->path(), gone) < fs::file_time_type::clock::now() - std::chrono::hours(24) && !gone)
                fs::remove_all(old->path(), gone);
        }
#ifdef _WIN32
        dir = fs::temp_directory_path() / ("vitaemu_tests_" + std::to_string(GetCurrentProcessId()));
        fs::create_directories(dir);
        _putenv_s("TMP", dir.string().c_str());
        _putenv_s("TEMP", dir.string().c_str());
#else
        dir = fs::temp_directory_path() / ("vitaemu_tests_" + std::to_string(getpid()));
        fs::create_directories(dir);
        setenv("TMPDIR", dir.c_str(), 1);
#endif
    }
    ~OwnTemp() {
        std::error_code ignored;
        fs::remove_all(dir, ignored);
    }
};

int main(int argc, char** argv) {
#ifdef _MSC_VER
    // A failing run must end with an exit status, never a dialog box waiting for a click.
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);  // nor the system's own fault box
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    _set_error_mode(_OUT_TO_STDERR);
    for ([[maybe_unused]] int kind : {_CRT_WARN, _CRT_ERROR, _CRT_ASSERT}) {
        _CrtSetReportMode(kind, _CRTDBG_MODE_FILE);
        _CrtSetReportFile(kind, _CRTDBG_FILE_STDERR);
    }
#endif
    report_crashes();
    std::map<std::string, std::function<void()>> all = kTests;
    register_m2_tests(all);
    register_vs0patch_tests(all);
    register_console_backup_tests(all);
    register_m3_tests(all);
    register_mep_tests(all);
    register_mep_run_tests(all);
    register_allegrex_tests(all);
    register_vfpu_tests(all);
    register_psp_tests(all);
    register_psp_bench_tests(all);
    register_psp_kernel_tests(all);
    register_ge_tests(all);
    register_kirk_tests(all);
    register_sound_tests(all);
    register_hw_tests(all);
    register_gic_tests(all);
    register_machine_tests(all);
    register_storage_hw_tests(all);
    register_syscon_tests(all);
    register_secure_tests(all);
    register_arm_tests(all);
    register_skbl_tests(all);
    register_syscon_update_tests(all);
    register_k0r_tests(all);
    register_ernie_tests(all);
    register_gpu_tests(all);
    register_cortexm_tests(all);
    register_motion_chip_tests(all);
    register_motion_sensors_tests(all);
    register_motion_update_tests(all);
    register_motion_tests(all);
    register_gpu_transfer_tests(all);
    register_gpu_event_tests(all);
    register_gpu_unit_tests(all);
    register_gpu_time_tests(all);
    register_gpu_texture_tests(all);
    register_usse_tests(all);
    register_gpu_draw_tests(all);
    register_board_tests(all);
    register_display_tests(all);
    register_hdmi_tests(all);
    register_msif_tests(all);
    register_sd_adapter_tests(all);
    register_venezia_tests(all);
    register_venezia_sound_tests(all);
    register_venezia_jpeg_tests(all);
    register_venezia_video_tests(all);
    register_venezia_voice_tests(all);
    register_venezia_synthesis_tests(all);
    register_video_tests(all);
    register_avcenc_tests(all);
    register_vip_tests(all);
    register_vip_firmware_tests(all);
    register_dmac_driver_tests(all);
    register_vip_bits_tests(all);
    register_ivc2_tests(all);
    register_m4v_tests(all);
    register_devkit_tests(all);
    register_kit_tests(all);
    register_h264_tests(all);
    register_usb_udc_tests(all);
    register_usb_ports_tests(all);
    register_usb_host_tests(all);
    register_usb_bridge_tests(all);
    register_usb_folder_tests(all);
    register_ehci_tests(all);
    register_ohci_tests(all);
    register_lan9500_tests(all);
    register_rtl8152_tests(all);
    register_router_tests(all);
    register_network_tests(all);
    register_router_udp_tests(all);
    register_router_tcp_tests(all);
    register_net_record_tests(all);
    if (argc != 2 || !all.count(argv[1])) {
        std::fprintf(stderr, "usage: vitaemu_tests <test>\ntests:");
        for (const auto& [name, fn] : all)
            std::fprintf(stderr, " %s", name.c_str());
        std::fprintf(stderr, "\n");
        return 2;
    }
    const OwnTemp temp;
    try {
        all.at(argv[1])();
    } catch (const TestSkip& e) {
        std::printf("SKIP %s: %s\n", argv[1], e.what());
        return 77;
    } catch (const std::exception& e) {
        std::printf("FAIL %s: %s\n", argv[1], e.what());
        return 1;
    }
    std::printf("PASS %s\n", argv[1]);
    return 0;
}
