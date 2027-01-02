#include "machine/sleeping_console.h"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

#include "crypto/crypto.h"

namespace vitaemu {
namespace {

constexpr std::string_view kMagic("VitaEMU sleeps\n\0", 16);
constexpr std::uint32_t kVersion = 3;
constexpr std::size_t kPage = 0x1000;
constexpr std::uint64_t kMostMemory = 0x40000000,
                        kMostState = 0x1000000;  // what any console has, and more than a syscon

bool empty(ByteSpan page) {
    std::uint64_t any = 0;
    std::uint64_t word;
    for (std::size_t i = 0; i < page.size(); i += sizeof word) {
        std::memcpy(&word, page.data() + i, sizeof word);
        any |= word;
    }
    return any == 0;
}

struct Out {
    std::ofstream file;
    Sha256Stream sum;
    void bytes(ByteSpan data) {
        sum.update(data);
        file.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
    }
    void number(std::uint64_t v) {
        Bytes b(8);
        wr64(b, 0, v);
        bytes(b);
    }
    // Its size, then each stretch of pages that hold something: where, how long, what. 0, 0 ends it.
    void memory(const std::shared_ptr<Ram>& ram) {
        const ByteSpan all = ram ? std::as_const(*ram).bytes() : ByteSpan{};
        if (all.size() % kPage)
            throw std::logic_error("write_sleeping_console: a memory that is not whole pages");
        number(all.size());
        for (std::size_t at = 0; at < all.size();) {
            if (empty(all.subspan(at, kPage))) {
                at += kPage;
                continue;
            }
            std::size_t end = at + kPage;
            while (end < all.size() && !empty(all.subspan(end, kPage)))
                end += kPage;
            number(at);
            number(end - at);
            bytes(all.subspan(at, end - at));
            at = end;
        }
        number(0);
        number(0);
    }
};

struct In {
    std::ifstream file;
    Sha256Stream sum;
    void bytes(std::span<std::uint8_t> data) {
        if (!file.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(data.size())))
            throw FormatError("the sleeping console's file ends early");
        sum.update(data);
    }
    std::uint64_t number() {
        Bytes b(8);
        bytes(b);
        return rd64(b, 0);
    }
    std::shared_ptr<Ram> memory() {
        const std::uint64_t size = number();
        if (size % kPage || size > kMostMemory)
            throw FormatError("the sleeping console's file has a memory that no console has");
        std::shared_ptr<Ram> ram =
            size ? std::make_shared<Ram>(static_cast<std::size_t>(size), Ram::Kind::Gated) : nullptr;
        for (;;) {
            const std::uint64_t at = number();
            const std::uint64_t length = number();
            if (!length)
                return ram;
            if (at > size || length > size - at)
                throw FormatError("the sleeping console's file has a piece outside its memory");
            bytes(ram->bytes().subspan(static_cast<std::size_t>(at), static_cast<std::size_t>(length)));
        }
    }
};

}  // namespace

void write_sleeping_console(const std::filesystem::path& path, const SleepingConsole& console, const SleepsOver& over) {
    std::filesystem::path unfinished = path;
    unfinished += ".new";
    {
        Out out{std::ofstream(unfinished, std::ios::binary | std::ios::trunc)};
        out.bytes(bytes_in(kMagic));
        out.number(kVersion);
        out.bytes(over);
        out.number(console.cp_clock.seconds);
        out.number(console.cp_clock.difference);
        out.number(console.syscon.size());
        out.bytes(console.syscon);
        for (const auto* memory : {&console.memory.dram, &console.memory.dram2, &console.memory.video_ram})
            out.memory(*memory);
        const Bytes sum = out.sum.finish();
        out.sum = {};
        out.bytes(sum);
        out.file.close();
        if (!out.file) {
            std::error_code ignored;
            std::filesystem::remove(unfinished, ignored);
            throw std::runtime_error("cannot write " + path.string());
        }
    }
    std::filesystem::rename(unfinished, path);
}

SleepingConsole read_sleeping_console(const std::filesystem::path& path, const SleepsOver& over) {
    In in{std::ifstream(path, std::ios::binary)};
    if (!in.file)
        throw FormatError("cannot read " + path.string());
    std::array<std::uint8_t, kMagic.size()> magic{};
    in.bytes(magic);
    if (text_in(magic) != kMagic)
        throw FormatError(path.string() + " is no sleeping console");
    if (in.number() != kVersion)
        throw FormatError("the sleeping console is from another version of the emulator");
    SleepsOver its;
    in.bytes(its);
    if (its != over) {
        throw FormatError(
            "the sleeping console does not go with this storage as it is now, or with this console or what is plugged "
            "in");
    }
    SleepingConsole console;
    console.cp_clock.seconds = static_cast<std::uint32_t>(in.number());
    console.cp_clock.difference = static_cast<std::uint32_t>(in.number());
    const std::uint64_t size = in.number();
    if (size > kMostState)
        throw FormatError("the sleeping console's file has a syscon that cannot be");
    console.syscon.resize(static_cast<std::size_t>(size));
    in.bytes(console.syscon);
    console.memory.dram = in.memory();
    console.memory.dram2 = in.memory();
    console.memory.video_ram = in.memory();
    const Bytes sum = in.sum.finish();
    Bytes its_sum(sum.size());
    in.sum = {};
    in.bytes(its_sum);
    if (its_sum != sum)
        throw FormatError("the sleeping console's file is damaged");
    if (in.file.peek() != std::ifstream::traits_type::eof())
        throw FormatError("the sleeping console's file has more than belongs into it");
    return console;
}

}  // namespace vitaemu
