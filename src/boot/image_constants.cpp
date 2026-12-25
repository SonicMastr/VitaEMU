#include "boot/image_constants.h"

#include <cstring>
#include <string>

#include "crypto/crypto.h"

namespace vitaemu {
namespace {

std::string hex_string(ByteSpan data) {
    static const char* digits = "0123456789abcdef";
    std::string out;
    for (std::uint8_t b : data) {
        out += digits[b >> 4];
        out += digits[b & 15];
    }
    return out;
}

Bytes take(ByteSpan body, const KnownImage& image, const char* name, std::uint32_t size) {
    for (const ImageConstantEntry& e : image.entries) {
        if (std::strcmp(e.name, name) != 0)
            continue;
        if (e.size != size || std::uint64_t{e.offset} + e.size > body.size())
            throw FormatError(std::string("constants table for ") + image.label + ": entry " + name +
                              " does not fit the image");
        return Bytes(body.begin() + e.offset, body.begin() + e.offset + e.size);
    }
    throw FormatError(std::string("constants table for ") + image.label + ": no entry " + name);
}

}  // namespace

const std::vector<KnownImage>& known_second_loaders() {
    // Offsets found by comparing psp2's source tables with the user's decrypted image
    // (a development script outside the repository); see docs/boot/key-material.md.
    static const std::vector<KnownImage> table = {
        {"d76d163e05dfdbf48024b6bd52a474949da3a06a166864cc40d49cb98dcf275b",
         "3.65 TOOL",
         // The 0x60-byte seed table also appears, byte for byte, at 0xC990; either copy serves.
         {{"slot204_seed", 0xC194, 16}, {"snvs_seeds", 0xC900, 0x60}, {"snvs_iv", 0xC980, 16}}},
        // The consumer firmware for the same kits (build 570052). It differs in its version text and some
        // data; these are the same, at the same places.
        {"0fc24e0b9ce0dfd6d0436e9eeff32c09aa85fc7b3e792bd96ed8d42145c95bb6",
         "3.65 CEX for TOOL",
         {{"slot204_seed", 0xC194, 16}, {"snvs_seeds", 0xC900, 0x60}, {"snvs_iv", 0xC980, 16}}},
    };
    return table;
}

ConsoleSeeds console_seeds_from(ByteSpan body) { return console_seeds_from(body, known_second_loaders()); }

ConsoleSeeds console_seeds_from(ByteSpan body, const std::vector<KnownImage>& table) {
    const std::string hash = hex_string(sha256(body));
    for (const KnownImage& image : table) {
        if (hash != image.sha256_hex)
            continue;
        ConsoleSeeds seeds;
        seeds.slot204_seed = take(body, image, "slot204_seed", 16);
        seeds.snvs_seeds = take(body, image, "snvs_seeds", 0x60);
        seeds.snvs_iv = take(body, image, "snvs_iv", 16);
        return seeds;
    }
    throw FormatError("second_loader " + hash +
                      " is not a known build: the emulator does not know where this image keeps the "
                      "constants a console's data is derived from");
}

}  // namespace vitaemu
