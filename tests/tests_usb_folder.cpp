// The folder host against a made-up console: no firmware, only its own files.
#include <algorithm>
#include <chrono>
#include <fstream>
#include <optional>

#include "host/usb/folder_host.h"
#include "test_util.h"

namespace {

namespace fs = std::filesystem;
using namespace vitaemu;

constexpr std::int64_t kNow = 1'700'000'000;  // the made-up machine's date
constexpr std::uint32_t kTarget = 0x2C000005;  // a made-up folder handle of the console

struct Sent {
    std::uint16_t code;
    std::vector<std::uint32_t> parameters;
    std::optional<Bytes> data;
    Picoseconds at;
    bool operator==(const Sent&) const = default;
};

void add32(Bytes& out, std::uint32_t v) {
    out.resize(out.size() + 4);
    wr32(out, out.size() - 4, v);
}
Bytes words(std::initializer_list<std::uint32_t> values) {
    Bytes out;
    for (std::uint32_t v : values)
        add32(out, v);
    return out;
}
Bytes text_bytes(const std::string& s) { return Bytes(s.begin(), s.end()); }

struct Console final : MtpLink {
    Scheduler scheduler;
    std::vector<std::string> log;
    std::vector<Sent> sent;
    std::map<std::uint16_t, Bytes> answers;  // the data the console gives for a request
    std::map<std::uint16_t, std::uint16_t> codes;  // its answer, if that is not OK
    std::function<void(Result)> done;
    fs::path root;
    FolderHost host;

    explicit Console(const fs::path& folder)
        : root(folder),
          host(folder, scheduler, [this](const std::string& line) { log.push_back(line); }, [] { return kNow; }) {}

    void transact(const MtpMessage& command, const Bytes* data, std::function<void(Result)> then) override {
        CHECK(!done);
        sent.push_back({command.code, command.parameters,
                        data ? std::optional<Bytes>(*data) : std::nullopt, scheduler.now()});
        done = std::move(then);
    }
    bool busy() const override { return static_cast<bool>(done); }

    void run() {
        for (int i = 0; i < 1000; i++) {
            scheduler.advance(1'000'000'000);  // 1 ms
            if (!done)
                return;
            Result result;
            const std::uint16_t code = sent.back().code;
            result.response.code = codes.count(code) ? codes[code] : 0x2001;
            if (code == 0x100C)
                result.response.parameters = {0x10001, sent.back().parameters.at(1), 0x1234};
            if (answers.count(code))
                result.data = answers[code];
            auto then = std::move(done);
            done = nullptr;
            then(std::move(result));
        }
        CHECK(!"the host never stops");
    }
    void connect() {
        host.attached(*this);
        run();
        sent.clear();
    }
    void event(std::uint16_t code, std::vector<std::uint32_t> parameters) {
        sent.clear();
        host.event({code, 0, std::move(parameters)});
        run();
    }
    // The console's task ended with this report.
    bool reported(std::uint16_t result, std::uint32_t context = 7) const {
        return !sent.empty() && sent.back().code == 0x9518 && sent.back().parameters.size() >= 2 &&
               sent.back().parameters[0] == context && sent.back().parameters[1] == result;
    }
    const Sent* request(std::uint16_t code) const {
        for (const Sent& s : sent)
            if (s.code == code)
                return &s;
        return nullptr;
    }
    // The XML of a data phase that starts with its length.
    std::string xml(std::uint16_t code) const {
        const Sent* s = request(code);
        CHECK(s && s->data);
        const Bytes& d = *s->data;
        const std::uint32_t length = rd32(d, 0);
        CHECK(length > 0 && 4 + std::size_t(length) <= d.size() && d[3 + length] == 0);
        return std::string(d.begin() + 4, d.begin() + 3 + length);
    }
    std::string list(std::uint32_t parent, std::uint32_t index = 0, std::uint32_t count = 100) {
        answers[0x9514] = words({parent, 0, index, count, 0});
        event(0xC105, {7});
        CHECK(reported(0x2001));
        return xml(0x9515);
    }
};

void write_file(const fs::path& path, const Bytes& data) {
    fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary);
    out.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
    out.close();
    const auto at = std::chrono::sys_seconds(std::chrono::seconds(1'600'000'000));  // 2020-09-13 12:26:40
    fs::last_write_time(path, std::chrono::clock_cast<std::chrono::file_clock>(at));
}

Bytes read_all(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return Bytes(std::istreambuf_iterator<char>(in), {});
}

bool has(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }

// Made-up media: only the headers the parsers read.
Bytes jpeg(unsigned width, unsigned height) {
    Bytes b{0xFF, 0xD8, 0xFF, 0xE0, 0, 4, 1, 2, 0xFF, 0xC0, 0, 11, 8};
    for (unsigned v : {height, width}) {
        b.push_back(static_cast<std::uint8_t>(v >> 8));
        b.push_back(static_cast<std::uint8_t>(v));
    }
    b.insert(b.end(), {1, 1, 0x11, 0, 0xFF, 0xD9});
    return b;
}
void add_be32(Bytes& out, std::uint32_t v) {
    for (int shift = 24; shift >= 0; shift -= 8)
        out.push_back(static_cast<std::uint8_t>(v >> shift));
}
Bytes box(const char* name, const Bytes& body) {
    Bytes out;
    add_be32(out, static_cast<std::uint32_t>(8 + body.size()));
    out.insert(out.end(), name, name + 4);
    out.insert(out.end(), body.begin(), body.end());
    return out;
}
Bytes mp4() {
    Bytes mvhd;
    for (std::uint32_t v : {0u, 0u, 0u, 600u, 1500u})  // flags, two times, 600 a second, 2.5 s
        add_be32(mvhd, v);
    Bytes entry(36, 0);  // one video sample entry of 640 by 360
    entry[3] = 36;
    std::memcpy(entry.data() + 4, "avc1", 4);
    entry[32] = 640 >> 8, entry[33] = 640 & 255, entry[34] = 360 >> 8, entry[35] = 360 & 255;
    Bytes stsd{0, 0, 0, 0, 0, 0, 0, 1};
    stsd.insert(stsd.end(), entry.begin(), entry.end());
    Bytes moov = box("mvhd", mvhd);
    const Bytes trak = box("trak", box("mdia", box("minf", box("stbl", box("stsd", stsd)))));
    moov.insert(moov.end(), trak.begin(), trak.end());
    Bytes file = box("ftyp", text_bytes("isom"));
    for (const Bytes& b : {box("mdat", Bytes(5000, 0x5A)), box("moov", moov)})  // the index is at the end
        file.insert(file.end(), b.begin(), b.end());
    return file;
}

// Photos: the folder of the loose ones 256, p.jpg 257. Videos: the loose ones 258, a.mp4 259, b.mp4 260, sub 261,
// sub/c.mp4 262. No Music.
fs::path make_folder(const std::string& name) {
    const fs::path root = scratch_dir(name);
    write_file(root / "Videos" / "sub" / "c.mp4", Bytes(300, 3));
    write_file(root / "Videos" / "b.mp4", Bytes(200, 2));
    write_file(root / "Videos" / "a.mp4", mp4());
    write_file(root / "Videos" / "note.txt", Bytes(10, 1));
    write_file(root / "Photos" / "p.jpg", jpeg(64, 48));
    return root;
}

void folder_host_connects() {
    const fs::path root = make_folder("usb_connects");
    Console c(root);
    c.host.attached(c);
    CHECK(c.sent.empty());  // the first request comes at a machine time, not from inside
    c.run();
    std::vector<std::uint16_t> codes;
    for (const Sent& s : c.sent)
        codes.push_back(s.code);
    CHECK((codes == std::vector<std::uint16_t>{0x1001, 0x1002, 0x9511, 0x951C, 0x953B, 0x953C, 0x952A}));
    CHECK(c.sent[1].parameters.size() == 1 && c.sent[6].parameters == std::vector<std::uint32_t>{0});
    CHECK(has(c.xml(0x951C), "protocolVersion=\"01900010\"") && has(c.xml(0x951C), "platformType=\"PC\""));
    CHECK(has(c.xml(0x953C), "<capabilityInfo version=\"1.0\""));
    // no PC is chosen on the console yet: it is on the bus to charge, and the log says what to do
    c.codes[0x9511] = 0x2005;
    c.connect();
    CHECK(has(c.log.back(), "choose the PC in Content Manager"));
    c.codes.clear();
    // the cable out in the middle of the greeting: nothing more comes
    c.sent.clear();
    c.host.attached(c);
    c.host.detached();
    c.run();
    CHECK(c.sent.empty());
    fs::remove_all(root);
}

void folder_host_lists() {
    const fs::path root = make_folder("usb_lists");
    Console c(root);
    c.connect();
    c.event(0xC104, {7, 3, 0});
    CHECK(c.request(0x9513)->parameters == (std::vector<std::uint32_t>{7, 2}) && c.reported(0x2001));
    c.event(0xC104, {7, 1, 0});  // there is no Music folder
    CHECK(c.request(0x9513)->parameters.at(1) == 0);
    c.event(0xC104, {7, 6, 0});  // backups: refused
    CHECK(!c.request(0x9513) && c.reported(0xA003));
    c.answers[0x9514] = words({6, 0, 0, 10, 0});
    c.event(0xC105, {7});
    CHECK(!c.request(0x9515) && c.reported(0xA003));

    // Files beside a folder are in a folder of their own, the first: for a list that begins with a folder the
    // applications offer no copying.
    const std::string top = c.list(3);
    CHECK(has(top, "<folder index=\"0\" ohfiParent=\"3\" ohfi=\"258\"") && has(top, "name=\"Videos\"") && !has(top, "<video"));
    CHECK(has(top, "<folder index=\"1\" ohfiParent=\"3\" ohfi=\"261\" size=\"300\"") && has(top, "name=\"sub\""));
    CHECK(has(top, "type=\"67108865\"") && has(top, "numOfItems=\"1\"") && has(top, "numOfItems=\"2\""));
    const std::string videos = c.list(258);
    const std::size_t a = videos.find("a.mp4"), b = videos.find("b.mp4");
    CHECK(a < b && b != std::string::npos && !has(videos, "note.txt") && !has(videos, "c.mp4") && !has(videos, "<folder"));
    CHECK(has(videos, "<video index=\"0\" ohfiParent=\"258\" ohfi=\"259\""));
    CHECK(has(videos, "title=\"a\" fileName=\"a.mp4\" fileFormatType=\"1\" statusType=\"1\""));
    CHECK(has(videos, "dateTimeCreated=\"2020-09-13T12:26:40+00:00\""));
    CHECK(has(videos, "codecType=\"3\" width=\"640\" height=\"360\"") && has(videos, "duration=\"2500\""));
    const std::string second = c.list(258, 1, 1);
    CHECK(has(second, "index=\"1\"") && has(second, "b.mp4") && !has(second, "a.mp4"));
    CHECK(has(c.list(261), "fileName=\"c.mp4\"") && !has(c.list(3, 9, 1), "<video"));
    // The Photos application opens the first entry as a folder: loose pictures are in one.
    const std::string photos = c.list(2);
    CHECK(has(photos, "<folder index=\"0\" ohfiParent=\"2\" ohfi=\"256\"") && has(photos, "name=\"Photos\""));
    CHECK(!has(photos, "<photo") && has(photos, "numOfItems=\"1\""));
    CHECK(has(c.list(256), "width=\"64\" height=\"48\"") && has(c.list(256), "ohfiParent=\"256\""));

    c.answers[0x9536] = words({260, 0});
    c.event(0xC124, {7});
    CHECK(has(c.xml(0x9515), "b.mp4") && !has(c.xml(0x9515), "a.mp4") && c.reported(0x2001));

    c.answers[0x9537] = words({2, 260, 261});
    c.event(0xC123, {7});
    Bytes total = words({500, 0, 2, 260, 261});
    CHECK(c.request(0x9535)->data == total && c.reported(0x2001));
    c.answers[0x9537] = words({0x40000000, 259});  // a count the data does not hold
    c.event(0xC123, {7});
    CHECK(c.reported(0x2002));

    Bytes search = words({3, 6});
    search.insert(search.end(), {'c', '.', 'm', 'p', '4', 0});
    c.answers[0x9528] = search;
    c.event(0xC10F, {7});
    CHECK(has(c.xml(0x9515), "c.mp4") && c.reported(0x2001));
    c.answers[0x9528][8] = 'z';  // no such file: only the OK
    c.event(0xC10F, {7});
    CHECK(!c.request(0x9515) && c.reported(0x2001));

    c.event(0xC119, {7, 3});
    const Bytes& space = *c.request(0x9533)->data;
    CHECK(space.size() == 28 && rd64(space, 0) == 64ull << 30 && rd64(space, 8) <= 32ull << 30);
    fs::remove_all(root);
}

void folder_host_sends_object() {
    const fs::path root = make_folder("usb_sends");
    Bytes big(3 * 1024 * 1024 + 17);
    for (std::size_t i = 0; i < big.size(); i++)
        big[i] = static_cast<std::uint8_t>(i * 31 + (i >> 11));
    write_file(root / "Photos" / "q.png", big);
    Console c(root);
    c.connect();
    c.event(0xC107, {7, 258, kTarget});  // q.png
    const Sent* info = c.request(0x100C);
    const Sent* object = c.request(0x100D);
    CHECK(info && object && info->parameters == (std::vector<std::uint32_t>{0x20002, kTarget}));
    CHECK(rd16(*info->data, 4) == 0x3000 && rd32(*info->data, 8) == big.size() && rd32(*info->data, 38) == kTarget);
    CHECK(rd8(*info->data, 52) == 6 && rd16(*info->data, 53) == 'q');  // "q.png" and its NUL
    CHECK(object->data == big);
    const std::size_t date = 53 + 2 * 6;  // its letters: "20200913T122640Z" and the NUL
    CHECK(rd8(*info->data, date) == 17 && rd16(*info->data, date + 1) == '2' && rd16(*info->data, date + 1 + 2 * 15) == 'Z');
    CHECK(c.reported(0x2001) && c.sent.back().parameters == (std::vector<std::uint32_t>{7, 0x2001, 0x1234}));
    CHECK(has(c.log.back(), "q.png"));

    c.event(0xC107, {7, 262, kTarget});  // a folder
    CHECK(!c.request(0x100C) && c.reported(0xA01F));
    c.event(0xC107, {7, 9999, kTarget});
    CHECK(c.reported(0xA003));

    c.event(0xC110, {7, 257, 0});  // the small JPEG is its own thumbnail
    const Bytes thumb = *c.request(0x9516)->data;
    const std::size_t at = 4 + rd32(thumb, 0);
    CHECK(has(c.xml(0x9516), "<thumbnail") && has(c.xml(0x9516), "width=\"64\""));
    CHECK(has(c.xml(0x9516), " type=\"0\"") && has(c.xml(0x9516), "fromType=\"2\""));
    CHECK(rd64(thumb, at) == jpeg(64, 48).size() && Bytes(thumb.begin() + at + 8, thumb.end()) == jpeg(64, 48));
    CHECK(c.reported(0x2001));
    c.event(0xC110, {7, 258, 0});  // a PNG: there is none
    CHECK(!c.request(0x9516) && c.reported(0xA004));

    Bytes part = words({258, 1000, 0, 64, 0});  // handle, 64-bit offset, 64-bit size
    c.answers[0x952B] = part;
    c.event(0xC115, {7});
    const Bytes& piece = *c.request(0x952C)->data;
    CHECK(rd64(piece, 0) == 64 && Bytes(piece.begin() + 8, piece.end()) == Bytes(big.begin() + 1000, big.begin() + 1064));
    fs::remove_all(root);
}

// A name of ASCII, or any as UTF-16.
Bytes object_info(const std::u16string& name, std::uint32_t size) {
    Bytes info(52);
    wr16(info, 4, 0x3000);
    wr32(info, 8, size);
    info.push_back(static_cast<std::uint8_t>(name.size() + 1));
    for (char16_t ch : name)
        info.insert(info.end(), {static_cast<std::uint8_t>(ch), static_cast<std::uint8_t>(ch >> 8)});
    info.insert(info.end(), {0, 0});
    return info;
}
Bytes object_info(const std::string& name, std::uint32_t size) {
    return object_info(std::u16string(name.begin(), name.end()), size);
}

void folder_host_receives_object() {
    const fs::path root = make_folder("usb_receives");
    Console c(root);
    c.connect();
    const Bytes photo = jpeg(8, 8);
    c.answers[0x9534] = words({2, 0, 0x55});  // into Photos, the console's object 0x55
    c.answers[0x1008] = object_info("p.jpg", static_cast<std::uint32_t>(photo.size()));
    c.answers[0x1009] = photo;
    c.event(0xC122, {7});
    CHECK(c.request(0x1009)->parameters == std::vector<std::uint32_t>{0x55} && c.reported(0x2001));
    CHECK(read_all(root / "Photos" / "p (2).jpg") == photo);
    CHECK(read_all(root / "Photos" / "p.jpg") == jpeg(64, 48));  // what was there stays
    c.event(0xC104, {7, 256, 0});
    CHECK(c.request(0x9513)->parameters.at(1) == 2);
    c.answers[0x9534] = words({261, 0, 0x55});  // into Videos/sub
    c.answers[0x1008] = object_info("d.mp4", 3);
    c.answers[0x1009] = Bytes{1, 2, 3};
    c.event(0xC122, {7});
    CHECK(read_all(root / "Videos" / "sub" / "d.mp4") == (Bytes{1, 2, 3}));

    // one of 0 bytes, and one with letters of all kinds, which is then offered back
    c.answers[0x9534] = words({3, 0, 0x55});
    c.answers[0x1008] = object_info(u"\u6620\u753B \u00FC.mp4", 0);
    c.answers[0x1009] = {};
    c.event(0xC122, {7});
    CHECK(c.reported(0x2001) && fs::file_size(root / "Videos" / fs::path(u"\u6620\u753B \u00FC.mp4")) == 0);
    CHECK(has(c.list(258), "fileName=\"\xE6\x98\xA0\xE7\x94\xBB \xC3\xBC.mp4\""));  // among the loose ones
    CHECK(!has(c.list(3), "<video"));

    // fewer bytes than were announced are no file
    c.answers[0x1008] = object_info("short.mp4", 10);
    c.answers[0x1009] = Bytes(9, 1);
    c.event(0xC122, {7});
    CHECK(c.reported(0x2002) && !fs::exists(root / "Videos" / "short.mp4"));
    fs::remove_all(root);
}

// Videos that are only files are a plain list; a folder beside them changes that.
void folder_host_mixed_lists() {
    const fs::path root = scratch_dir("usb_mixed");
    write_file(root / "Videos" / "a.mp4", Bytes(10, 1));
    Console c(root);
    c.connect();
    CHECK(has(c.list(3), "<video index=\"0\" ohfiParent=\"3\" ohfi=\"256\"") && !has(c.list(3), "<folder"));
    c.answers[0x9534] = words({3, 0, 0x55});
    c.answers[0x1008] = object_info("b.mp4", 1);
    c.answers[0x1009] = Bytes{1};
    c.event(0xC122, {7});
    CHECK(has(c.list(3), "fileName=\"b.mp4\"") && !has(c.list(3), "<folder"));

    write_file(root / "Videos" / "x" / "c.mp4", Bytes(10, 1));
    c.connect();  // loose 256, a 257, b 258, x 259, c 260
    CHECK(has(c.list(3), "ohfi=\"256\"") && has(c.list(3), "ohfi=\"259\"") && !has(c.list(3), "<video"));
    CHECK(has(c.list(259), "c.mp4"));
    c.event(0xC122, {7});  // into the top folder, then into x
    CHECK(has(c.list(256), "fileName=\"b (2).mp4\"") && fs::exists(root / "Videos" / "b (2).mp4"));
    c.answers[0x9534] = words({259, 0, 0x55});
    c.event(0xC122, {7});
    CHECK(has(c.list(259), "fileName=\"b.mp4\"") && fs::exists(root / "Videos" / "x" / "b.mp4"));

    // the first file to arrive beside nothing but folders
    fs::remove_all(root / "Videos");
    write_file(root / "Videos" / "x" / "c.mp4", Bytes(10, 1));
    c.connect();
    c.answers[0x9534] = words({3, 0, 0x55});
    c.event(0xC122, {7});
    CHECK(!has(c.list(3), "<video") && has(c.list(3), "name=\"Videos\"") && c.reported(0x2001));

    c.answers[0x9534] = words({2, 0, 0x55});  // the first picture of all, with no folder there
    c.answers[0x1008] = object_info("p.jpg", 1);
    c.event(0xC122, {7});
    CHECK(!has(c.list(2), "<photo") && has(c.list(2), "name=\"Photos\"") && fs::exists(root / "Photos" / "p.jpg"));
    fs::remove_all(root);
}

// Below the top list the applications copy whatever is ticked as a file, a folder too. So every folder with
// media is in the top list, however deep it lies, and none is in another.
void folder_host_flat() {
    const fs::path root = scratch_dir("usb_flat");
    for (const fs::path sub : {fs::path("trip"), fs::path("trip") / "day 1"}) {
        write_file(root / "Photos" / sub / "p.jpg", jpeg(8, 8));
        write_file(root / "Videos" / sub / "v.mp4", Bytes(10, 1));
    }
    write_file(root / "Music" / "z.mp3", Bytes(10, 1));
    write_file(root / "Music" / "Band" / "b.mp3", Bytes(10, 1));
    write_file(root / "Music" / "Band" / "First" / "a.mp3", Bytes(10, 1));
    write_file(root / "Music" / "Empty" / "note.txt", Bytes(10, 1));
    write_file(root / "Music" / "Only" / "Inside" / "c.mp3", Bytes(10, 1));
    Console c(root);
    c.connect();  // of Music: loose 256, Band 257, First 258, a 259, b 260, Inside 261, c 262, z 263
    const std::string top = c.list(1);
    for (const char* name : {"Music", "Band", "Band - First", "Only - Inside"})
        CHECK(has(top, std::string(" name=\"") + name + "\" title=\"" + name + "\""));
    // of the kind "album" (5): Music opens no plain folder (1)
    CHECK(has(top, "ohfi=\"261\"") && has(top, "type=\"16777221\"") && !has(top, "type=\"16777217\""));
    CHECK(!has(top, "<music") && !has(top, "\"Only\"") && !has(top, "Empty"));
    c.event(0xC104, {7, 1, 0});
    CHECK(c.request(0x9513)->parameters.at(1) == 4);
    for (const std::uint32_t album : {256u, 257u, 258u, 261u})
        CHECK(has(c.list(album), "<music") && !has(c.list(album), "<folder"));
    CHECK(has(c.list(257), "b.mp3") && !has(c.list(257), "a.mp3") && has(c.list(258), "a.mp3"));
    for (const std::uint32_t category : {2u, 3u}) {
        const std::string list = c.list(category);
        CHECK(has(list, "name=\"trip\"") && has(list, "name=\"trip - day 1\"") && has(list, category == 2 ? "type=\"33554433\"" : "type=\"67108865\""));
        c.event(0xC104, {7, category, 0});
        CHECK(c.request(0x9513)->parameters.at(1) == 2);
    }

    c.answers[0x9534] = words({257, 0, 0x55});  // a song for Band goes into its folder and its list
    c.answers[0x1008] = object_info("n.mp3", 1);
    c.answers[0x1009] = Bytes{1};
    c.event(0xC122, {7});
    CHECK(has(c.list(257), "n.mp3") && fs::exists(root / "Music" / "Band" / "n.mp3"));
    fs::remove_all(root);
}

// The PC cannot keep what comes: the console hears of it, no piece is left, and the next task is answered.
void folder_host_cannot_write() {
    const fs::path root = scratch_dir("usb_cannot_write");
    write_file(root / "Photos", Bytes{1});  // a file where the folder should be
    Console c(root);
    c.connect();
    c.answers[0x9534] = words({2, 0, 0x55});
    c.answers[0x1008] = object_info("p.jpg", 3);
    c.answers[0x1009] = Bytes{1, 2, 3};
    c.event(0xC122, {7});
    CHECK(c.reported(0xA01F) && has(c.log.back(), "cannot write p.jpg"));
    CHECK(read_all(root / "Photos") == Bytes{1});
    c.event(0xC104, {8, 2, 0});
    CHECK(c.reported(0x2001, 8) && c.request(0x9513)->parameters.at(1) == 0);  // nothing is offered that is not there
    fs::remove_all(root);
}

void folder_host_unknown_event() {
    const fs::path root = make_folder("usb_unknown");
    Console c(root);
    c.connect();
    const std::size_t lines = c.log.size();
    c.event(0xC1FF, {7, 1, 2});
    CHECK(c.log.size() == lines + 1 && has(c.log.back(), "C1FF"));
    CHECK(c.sent.size() == 1 && c.reported(0x2002));
    c.event(0xC10D, {7, 1});  // the account: nothing is given
    CHECK(c.sent.size() == 1 && c.reported(0xA021));
    c.answers[0x9514] = Bytes(3);  // shorter than it must be
    c.event(0xC105, {7});
    CHECK(c.reported(0x2002));
    c.event(0xC104, {8, 3});  // and the next one is answered
    CHECK(c.reported(0x2001, 8));
    // MTP's own events ("an object has changed") are news and no tasks: no answer, not even while a task runs
    c.sent.clear();
    for (const std::uint16_t code : std::initializer_list<std::uint16_t>{0x4002, 0x4004, 0xC801, 0xC802, 0xC803})
        c.host.event({code, 0, {7}});
    c.run();
    CHECK(c.sent.empty() && !has(c.log.back(), "C80"));
    // a task cancelled while it waits is never started, one under way ends as cancelled
    c.sent.clear();
    c.host.event({0xC104, 0, {7, 3}});
    c.host.event({0xC104, 0, {9, 3}});
    c.host.event({0xC108, 0, {9}});
    c.host.event({0xC108, 0, {7}});
    c.run();
    CHECK(c.sent.size() == 2 && c.reported(0xA020));
    fs::remove_all(root);
}

void folder_host_paths() {
    CHECK(clean_file_name("a.jpg") == "a.jpg");
    CHECK(clean_file_name("../../x/y.jpg") == "y.jpg" && clean_file_name("..\\..\\z.png") == "z.png");
    CHECK(clean_file_name("C:evil.mp4") == "Cevil.mp4");
    CHECK(clean_file_name("..").empty() && clean_file_name(". .").empty() && clean_file_name("a/").empty());
    CHECK(clean_file_name("CON.jpg") == "_CON.jpg" && clean_file_name("lpt1") == "_lpt1");
    CHECK(clean_file_name("nul .mp4") == "_nul .mp4" && clean_file_name("console.mp3") == "console.mp3");
    CHECK(clean_file_name(std::string("a\x01<b>.gif")) == "ab.gif");
    CHECK(clean_file_name("conout$.wav") == "_conout$.wav" && clean_file_name("CONIN$") == "_CONIN$" &&
          clean_file_name("Com\xC2\xB9.wav") == "_Com\xC2\xB9.wav");
    // too long for a folder: shorter, in whole letters, with its ending
    std::string many;
    for (int i = 0; i < 100; i++)
        many += "\xE6\x97\xA5";
    const std::string cut = clean_file_name(many + ".mp3");
    CHECK(cut.size() == 78 * 3 + 4 && cut == many.substr(0, 78 * 3) + ".mp3");
    CHECK(clean_file_name(std::string(300, 'a')).size() == 240 && clean_file_name("a." + std::string(300, 'b')).size() <= 240);

    const fs::path root = make_folder("usb_paths"), outside = scratch_dir("usb_paths_outside");
    write_file(outside / "secret.jpg", jpeg(1, 1));
    std::error_code ec;
    fs::create_directory_symlink(outside, root / "Photos" / "link", ec);  // needs a right on Windows
    Console c(root);
    c.connect();
    CHECK(!has(c.list(2), "link"));
    c.answers[0x9534] = words({2, 0, 0x55});
    c.answers[0x1009] = Bytes{9};
    for (const char* name : {"../../escape.jpg", "..\\..\\escape.png", "C:\\escape.gif"}) {
        c.answers[0x1008] = object_info(name, 1);
        c.event(0xC122, {7});
        CHECK(c.reported(0x2001));
    }
    CHECK(fs::exists(root / "Photos" / "escape.jpg") && fs::exists(root / "Photos" / "escape.png"));
    CHECK(!fs::exists(root / "escape.jpg") && !fs::exists(root.parent_path() / "escape.jpg"));
    for (const char* name : {"game.bin", "..", "x.rif"}) {
        c.answers[0x1008] = object_info(name, 1);
        c.event(0xC122, {7});
        CHECK(!c.request(0x1009) && c.reported(0xA012));
    }
    fs::remove_all(root);
    fs::remove_all(outside);
}

void folder_host_repeatable() {
    const fs::path root = make_folder("usb_repeat");
    auto talk = [&] {
        Console c(root);
        c.host.attached(c);
        c.run();
        std::vector<Sent> all = c.sent;
        c.answers[0x9514] = words({3, 0, 0, 100, 0});
        for (const std::uint16_t code : std::initializer_list<std::uint16_t>{0xC105, 0xC119}) {
            c.event(code, {7, 3});
            all.insert(all.end(), c.sent.begin(), c.sent.end());
        }
        for (Sent& s : all)
            if (s.code == 0x9533)
                std::fill_n(s.data->begin() + 8, 8, std::uint8_t{0});  // what is free on this PC, which others change meanwhile
        return all;
    };
    const std::vector<Sent> first = talk();
    CHECK(first == talk() && first.size() > 10 && first.back().at > first.front().at);
    // a file the machine's clock has not reached is dated "now"
    fs::last_write_time(root / "Videos" / "b.mp4", fs::file_time_type::clock::now());
    Console c(root);
    c.connect();
    CHECK(has(c.list(258, 1, 1), "dateTimeCreated=\"2023-11-14T22:13:20+00:00\""));
    fs::remove_all(root);
}

void folder_host_parsers() {
    const Bytes j = jpeg(1920, 1080);
    CHECK(media_info(".jpg", j, j.size()).width == 1920 && media_info(".jpg", j, j.size()).height == 1080);

    Bytes png{0x89, 'P', 'N', 'G', 13, 10, 26, 10, 0, 0, 0, 13, 'I', 'H', 'D', 'R'};
    add_be32(png, 800);
    add_be32(png, 600);
    CHECK(media_info(".png", png, png.size()).width == 800 && media_info(".png", png, png.size()).height == 600);

    const Bytes movie = mp4();
    const MediaInfo m = media_info(".mp4", movie, movie.size());
    CHECK(m.width == 640 && m.height == 360 && m.duration_ms == 2500 && m.codec == 3);

    Bytes mp3{'I', 'D', '3', 4, 0, 0, 0, 0, 0, 20};
    mp3.resize(30);
    mp3.insert(mp3.end(), {0xFF, 0xFB, 0x90, 0});  // MPEG 1 layer III, 128 kbit/s
    const MediaInfo s = media_info(".mp3", mp3, 30 + 32000);
    CHECK(s.duration_ms == 2000 && s.codec == 12);

    // cut short at every length, or filled with rubbish: no throw, no loop
    for (const auto& [ext, file] : {std::pair<std::string, Bytes>{".jpg", j}, {".png", png}, {".mp4", movie},
                                    {".mp3", mp3}}) {
        for (std::size_t n = 0; n < file.size(); n += file.size() > 200 ? 7 : 1)
            media_info(ext, ByteSpan(file.data(), n), n);
        for (const std::uint8_t fill : std::initializer_list<std::uint8_t>{0x00, 0xFF, 0x01})
            media_info(ext, Bytes(4096, fill), 4096);
    }
    Bytes loop = box("moov", Bytes(8, 0));  // a box of size zero inside a box
    CHECK(media_info(".mp4", loop, loop.size()).duration_ms == 0);
}

}  // namespace

void register_usb_folder_tests(std::map<std::string, std::function<void()>>& tests) {
    tests["folder_host_connects"] = folder_host_connects;
    tests["folder_host_lists"] = folder_host_lists;
    tests["folder_host_sends_object"] = folder_host_sends_object;
    tests["folder_host_receives_object"] = folder_host_receives_object;
    tests["folder_host_mixed_lists"] = folder_host_mixed_lists;
    tests["folder_host_flat"] = folder_host_flat;
    tests["folder_host_cannot_write"] = folder_host_cannot_write;
    tests["folder_host_unknown_event"] = folder_host_unknown_event;
    tests["folder_host_paths"] = folder_host_paths;
    tests["folder_host_repeatable"] = folder_host_repeatable;
    tests["folder_host_parsers"] = folder_host_parsers;
}
