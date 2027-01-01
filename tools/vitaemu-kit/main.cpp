// The PC's end of an emulated development kit: `vitaemu run --kit-port <n>` is the other.
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <fstream>
#include <map>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "common/numbers.h"
#include "common/processor.h"
#include "host/kit/kit_run.h"
#include "host/kit/kit_text.h"
#include "host/net/net_socket.h"
#include "hw/devkit/deci4p.h"

namespace vitaemu {
namespace {

void usage(std::FILE* out) {
    std::fputs(
        "usage:\n"
        "  vitaemu-kit console --port <n> [--log <file>]\n"
        "  vitaemu-kit run --port <n> --dir <folder> [--write] host0:/eboot.bin [arguments]\n"
        "\n"
        "console shows the text that the kit's kernel and programs write, each line with who\n"
        "wrote it, until Ctrl+C. <n> is the port that vitaemu run was given with --kit-port, on\n"
        "this PC. It waits for the emulator, and starts again when that does. --log writes\n"
        "the lines to a file too.\n"
        "\n"
        "run starts a program out of a folder of this PC, which the kit sees as host0:, shows its\n"
        "text and gives back its result. The program's own folder is its app0:. Ctrl+C ends it.\n"
        "The kit may change the folder only with --write.\n",
        out);
}

std::atomic<bool> stopped{false};

void on_interrupt(int /*unused*/) { stopped = true; }

using Clock = std::chrono::steady_clock;

void rest(int milliseconds) { std::this_thread::sleep_for(std::chrono::milliseconds(milliseconds)); }

// A connection, and what is still to be sent on it.
class Kit {
public:
    // Waits for the emulator. Not open: Ctrl+C came first.
    explicit Kit(std::uint16_t port) {
        for (bool told = false; !stopped; told = true) {
            stream_ = NetStream::connect_loopback(port);
            while (!stopped && stream_.state() == NetStream::State::Connecting)
                rest(10);
            if (stream_.state() == NetStream::State::Open) {
                std::fprintf(stderr, "connected\n");
                return;
            }
            if (!told)
                std::fprintf(stderr, "waiting for vitaemu run --kit-port %u\n", port);
            for (int i = 0; i < 50 && !stopped; i++)
                rest(10);
        }
    }
    bool open() { return stream_.state() == NetStream::State::Open || !in_.empty(); }
    void send(const Bytes& packet) { out_.insert(out_.end(), packet.begin(), packet.end()); }
    // Moves what there is to move; true if anything came.
    bool look() {
        if (!out_.empty())
            out_.erase(out_.begin(), out_.begin() + static_cast<std::ptrdiff_t>(stream_.send(out_)));
        const bool came = stream_.receive(in_, 1 << 20) != 0;
        if (!came && stream_.state() != NetStream::State::Open)
            in_.clear();  // half a packet will not become a whole one
        return came;
    }
    std::optional<Bytes> packet() { return deci4p::take_packet(in_); }

private:
    NetStream stream_;
    Bytes in_, out_;
};

int console(std::uint16_t port, const std::string& log_file) {
    std::ofstream log;
    if (!log_file.empty()) {
        log.open(log_file, std::ios::binary);
        if (!log)
            throw std::runtime_error("cannot write " + log_file);
    }
    KitText text([&](const std::string& line) {
        std::printf("%s\n", line.c_str());
        std::fflush(stdout);
        if (log.is_open())
            log << line << '\n' << std::flush;
    });
    while (!stopped) {
        Kit kit(port);
        Clock::time_point last = Clock::now();
        while (!stopped && kit.open()) {
            const bool came = kit.look();
            while (const std::optional<Bytes> packet = kit.packet()) {
                text.packet(*packet);
                if (const std::optional<Bytes> start = start_text(*packet))
                    kit.send(*start);
            }
            if (came) {
                last = Clock::now();
                continue;
            }
            if (Clock::now() - last > std::chrono::milliseconds(300))
                text.flush();  // a line that waits for an answer
            rest(5);
        }
        text.flush();
        if (!stopped)
            std::fprintf(stderr, "the connection has ended\n");
    }
    return 0;
}

int run(std::uint16_t port, const std::string& folder, bool may_write, const std::vector<std::string>& words) {
    KitRun program(
        KitFiles(folder, may_write), words[0], {words.begin() + 1, words.end()},
        [](const std::string& line) {
            std::printf("%s\n", line.c_str());
            std::fflush(stdout);
        },
        [&](const std::string& note) { std::fprintf(stderr, "%s: %s\n", words[0].c_str(), note.c_str()); });
    Kit kit(port);
    std::optional<Clock::time_point> again;
    std::optional<Clock::time_point> given_up;
    Clock::time_point last = Clock::now();
    while (kit.open() && !program.result()) {
        const bool came = kit.look();
        while (const std::optional<Bytes> packet = kit.packet()) {
            for (const Bytes& answer : program.packet(*packet))
                kit.send(answer);
        }
        const Clock::time_point now = Clock::now();
        if (program.wants_again())
            again = now + std::chrono::seconds(1);
        if (again && now >= *again) {
            again.reset();
            kit.send(program.start());
        }
        // Ctrl+C ends the program, and a few seconds later this one in any case.
        if (stopped && !given_up) {
            const std::optional<Bytes> kill = program.kill();
            if (kill)
                kit.send(*kill);
            given_up = now + std::chrono::seconds(kill ? 5 : 0);
        }
        if (given_up && now >= *given_up)
            break;
        if (came) {
            last = now;
            continue;
        }
        if (now - last > std::chrono::milliseconds(300))
            program.flush();
        rest(2);
    }
    program.flush();
    if (!program.result() && !stopped)
        std::fprintf(stderr, "the connection has ended\n");
    return program.result().value_or(1);
}

int program(int argc, char** argv) {
    std::string command;
    std::map<std::string, std::string> options;
    std::vector<std::string> words;  // the program and its arguments: all that follows it
    for (int i = 1; i < argc; i++) {
        const std::string word = argv[i];
        if (!words.empty() || (command == "run" && word[0] != '-')) {
            words.push_back(word);
        } else if (word == "--help" || word == "-h") {
            usage(stdout);
            return 0;
        } else if (word == "--write") {
            options[word] = "yes";
        } else if (word == "--port" || word == "--log" || word == "--dir") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "error: %s needs a value\n", argv[i]);
                return 2;
            }
            options[word] = argv[++i];
        } else if (command.empty() && word[0] != '-') {
            command = word;
        } else {
            std::fprintf(stderr, "error: %s is not known here\n", argv[i]);
            return 2;
        }
    }
    const std::uint16_t port = read_number<std::uint16_t>(options["--port"]).value_or(0);
    const bool runs = command == "run" && !words.empty() && options.contains("--dir") && !options.contains("--log");
    const bool shows = command == "console" && !options.contains("--dir") && !options.contains("--write");
    if (!(runs || shows) || port == 0) {
        usage(stderr);
        return 2;
    }
    if (runs && !words[0].starts_with("host0:")) {
        std::fprintf(stderr, "error: the program is a file of --dir, as host0:/eboot.bin\n");
        return 2;
    }
    std::signal(SIGINT, on_interrupt);
    return runs ? run(port, options["--dir"], options.contains("--write"), words) : console(port, options["--log"]);
}

}  // namespace
}  // namespace vitaemu

int main(int argc, char** argv) {
    vitaemu::check_processor();
    try {
        return vitaemu::program(argc, argv);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "error: %s\n", e.what());
        return 1;
    }
}
