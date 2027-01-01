// vitaemu-fw: inspect and unpack PS Vita firmware.
#ifdef _MSC_VER
#include <windows.h>

#include <crtdbg.h>
#include <cstdlib>
#endif
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include "boot/install.h"
#include "common/held_file.h"
#include "common/io.h"
#include "common/numbers.h"
#include "common/processor.h"
#include "console/backup.h"
#include "console/console.h"
#include "console/registry.h"
#include "firmware/installer.h"
#include "firmware/keys.h"
#include "firmware/keys_page.h"
#include "firmware/motion_update.h"
#include "firmware/pup.h"
#include "firmware/sce.h"
#include "firmware/syscon_update.h"
#include "storage/exfat_volume.h"
#include "storage/fat16_volume.h"

namespace vitaemu {
namespace {

void usage(std::FILE* to) {
    std::fputs(
        "usage:\n"
        "  vitaemu-fw info    <PSP2UPDAT.PUP>\n"
        "  vitaemu-fw unpack  <PSP2UPDAT.PUP> <out-dir> [--keys <dir>]\n"
        "  vitaemu-fw slb2    <slb2-image>    <out-dir> [--keys <dir>]\n"
        "  vitaemu-fw syscon  <PSP2UPDAT.PUP> [--keys <dir>]\n"
        "  vitaemu-fw console new <console-dir> [--seed <text>] [--release | --retail | --retail-tv] [--dip <n>]...\n"
        "  vitaemu-fw console import <console-dir> <backup-dir> [--release] [--dip <n>]...\n"
        "  vitaemu-fw console card <console-dir> on|off\n"
        "  vitaemu-fw console mode <console-dir> development|release\n"
        "  vitaemu-fw console motion <console-dir> <PSP2UPDAT.PUP> [--keys <dir>]\n"
        "  vitaemu-fw install <PSP2UPDAT.PUP> --console <dir> (--image <file> | --overlay <file>) [--keys <dir>]\n"
        "                     [--system-data <PUP>] [--preinst <PUP>]\n"
        "  vitaemu-fw patch   <PSP2UPDAT.PUP> --console <dir> (--image <file> | --overlay <file>) [--keys <dir>]\n"
        "  vitaemu-fw stage0  --console <dir> (--image <file> | --pup <PUP> --overlay <file>)\n"
        "                     [--loader second_loader|secure_kernel] [--out <file>] [--keys <dir>]\n"
        "  vitaemu-fw put     <file> <path> (--image <file> | --console <dir> --pup <PUP> --overlay <file>)\n"
        "                     [--keys <dir>]\n"
        "  vitaemu-fw wired   on|off (--image <file> | --console <dir> --pup <PUP> --overlay <file>)\n"
        "                     [--keys <dir>]\n"
        "\n"
        "syscon       lists the syscon firmware the update has for each board and checks it\n"
        "             against its own checksum. It writes nothing.\n"
        "console new  creates an emulated console: its own keys, idstorage and syscon storage.\n"
        "             --seed makes the result reproducible; use it for tests only.\n"
        "             It is a development kit in development mode. --release makes one in\n"
        "             release mode, whose loaders print next to nothing and which starts none of\n"
        "             the kit's debug modules.\n"
        "             --retail makes one from a shop, a PCH-1004, for Sony's update for those and\n"
        "             vitaemu run --retail-handheld. --retail-tv makes a PS TV, a VTE-1016, for\n"
        "             vitaemu run --retail-tv.\n"
        "             --dip <n> turns DIP switch n (128-255) on, and may be given several times.\n"
        "             The kit's communication processor writes 0-95 itself as the console is\n"
        "             switched on, and 96-127 are drawn by second_loader.\n"
        "console import  creates one with the ConsoleID, OpenPSID and QA token of your own\n"
        "             development kit, from a folder with a psp2etoi backup (output.cfg, nvs.bin).\n"
        "             Its keys are made here all the same. Keep the new folder to yourself.\n"
        "console card gives a console its memory card, or takes it away: 992 MiB of the eMMC,\n"
        "             which install lays out and formats either way.\n"
        "console mode puts a console into development mode or release mode afterwards. It counts\n"
        "             from the next time the console is switched on, and the console must not be\n"
        "             running. Its storage is not touched.\n"
        "console motion gives a console that was installed before VitaEMU had it the motion\n"
        "             sensor chip of an update. Its storage is not touched.\n"
        "install      puts an update on a console. --image writes a complete eMMC image.\n"
        "             --overlay writes only a file for later changes; the storage itself is\n"
        "             rebuilt from the PUP on each run, and the file starts with the few files the\n"
        "             updater adds to vs0 afterwards.\n"
        "             An update for shop consoles has no fonts (sa0) and no pd0. --system-data and\n"
        "             --preinst take them from Sony's separate packages. With --image only.\n"
        "patch        adds those files, as the update lists them, to a console installed\n"
        "             before install did. Nothing else is touched; the console must not be running.\n"
        "stage0       reads the loader from that storage and checks it as the console's boot\n"
        "             ROM would; --out saves the loader's code.\n"
        "put          copies a file onto the memory card (console card on): <path> is where it\n"
        "             goes, as video/holiday.mp4, music/song.mp3 or picture/beach.jpg. The\n"
        "             console must not be running. Videos lists only what Content Manager brought,\n"
        "             so a video copied this way does not appear in it.\n"
        "wired        saves the connection over a USB network adapter among the console's own, or\n"
        "             deletes it, for a console whose Settings do not offer it: one from a shop. It\n"
        "             has to have been started once, and must not be running.\n"
        "\n"
        "--keys names a directory holding the sceutils key files (keys_external.py and so on)\n"
        "and, for syscon, install and stage0, keys_page.txt: the wikitext of\n"
        "https://www.psdevwiki.com/vita/edit/Keys. Without --keys, VITAEMU_KEYS is used.\n",
        to);
}

int print_report(const UnpackReport& report) {
    for (const auto& l : report.log)
        std::printf("%s\n", l.c_str());
    if (report.failures.empty()) {
        std::printf("done, no failures\n");
        return 0;
    }
    std::printf("%zu failure(s):\n", report.failures.size());
    for (const auto& f : report.failures)
        std::printf("  - %s\n", f.c_str());
    return 1;
}

std::string key_dir(const std::string& option) {
    std::string dir = option;
    if (dir.empty()) {
        if (const char* env = std::getenv("VITAEMU_KEYS"))
            dir = env;
    }
    if (dir.empty())
        throw std::runtime_error("no key directory: pass --keys <dir> or set VITAEMU_KEYS");
    return dir;
}

KeyStore load_keys(const std::string& option) {
    const std::string dir = key_dir(option);
    std::vector<std::string> warnings;
    KeyStore keys = KeyStore::load_sceutils_dir(dir, &warnings);
    for (const auto& w : warnings)
        std::fprintf(stderr, "warning: %s\n", w.c_str());
    std::printf("keys: %zu container keys, %zu loader keys from %s\n", keys.size(), keys.loader_keys().size(),
                dir.c_str());
    return keys;
}

KeysPage load_keys_page(const std::string& option) {
    return KeysPage::load(std::filesystem::path(key_dir(option)) / "keys_page.txt");
}

using Options = std::map<std::string, std::string>;

const std::string& need(const Options& options, const char* name) {
    const auto it = options.find(name);
    if (it == options.end())
        throw std::runtime_error(std::string("missing --") + name);
    return it->second;
}

PupImages unpack_for_install(const std::string& pup_path, const std::string& keys_option,
                             ConsoleModel model = ConsoleModel::Handheld) {
    PupImages pup = unpack_pup_to_memory(pup_path, load_keys(keys_option), model);
    for (const auto& l : pup.report.log)
        std::printf("  %s\n", l.c_str());
    if (!pup.report.failures.empty()) {
        for (const auto& f : pup.report.failures)
            std::fprintf(stderr, "  - %s\n", f.c_str());
        throw std::runtime_error("the update could not be unpacked completely");
    }
    return pup;
}

ConsoleModel model_of(const Console& console) {
    return console.television() ? ConsoleModel::Television : ConsoleModel::Handheld;
}

// The syscon firmware in an update, a line for each board. Status 0 when there is some and
// every package whose board has a known key is good.
int syscon(const std::string& pup_path, const std::string& keys_option) {
    const KeysPage page = load_keys_page(keys_option);
    const PupImages pup = unpack_for_install(pup_path, keys_option);
    int status = 0;
    if (pup.syscon_updates.empty()) {
        std::fprintf(stderr, "error: this update has no syscon firmware\n");
        status = 1;
    }
    const auto not_good = [&](const std::exception& e) {
        std::printf("not good\n");
        std::fprintf(stderr, "error: %s\n", e.what());
        status = 1;
    };
    for (const Bytes& package : pup.syscon_updates) {
        try {
            const SysconUpdateHeader h = syscon_update_header(package);
            std::printf("board 0x%08X  version 0x%08X  ", h.hardware_info, h.version);
            if (!KeysPage::knows_syscon_board(h.hardware_info)) {
                std::printf("not checked: no update key is known for this board\n");
                continue;
            }
            const SysconUpdate update = decrypt_syscon_update(package, page.syscon_update_key(h.hardware_info));
            (void)syscon_flash_image(update);  // checks the reset vector, and the board and version inside
            std::printf("%zu blocks  checksum good\n", update.blocks.size());
        } catch (const KeyError& e) {
            not_good(e);
            std::fprintf(stderr, "look at the board's \"Ernie Update AES128CBC Key\" section in keys_page.txt\n");
        } catch (const std::exception& e) {
            not_good(e);
        }
    }
    return status;
}

struct Base {
    std::shared_ptr<BlockDevice> device;
    Bytes fingerprint;
};

Base build_base(const PupImages& pup, const Console& console, const LoaderKeys& keys) {
    auto device = std::make_shared<MemoryBlockDevice>(required_sectors(pup));
    const InstallResult result = write_firmware(pup, console, keys, *device);
    for (const auto& l : result.log)
        std::printf("%s\n", l.c_str());
    return Base{device, base_fingerprint(result, console)};
}

void print_lines(const std::vector<std::string>& lines) {
    for (const auto& l : lines)
        std::printf("%s\n", l.c_str());
}

// An option given a value it cannot take: exit status 2, as for any misuse.
struct UsageError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// With `backup_dir`, the identity comes from the backup in it.
int console_new(const std::string& dir, const Options& options, bool release, const std::string& shop,
                const std::vector<std::string>& dips, const std::string& backup_dir = "") {
    // The switches first: a console is not made, nor its keys generated, for a bad one.
    std::vector<unsigned> switches;
    for (const std::string& text : dips) {
        const auto n = read_number<std::uint8_t>(text);
        if (!n || text.size() > 3)
            throw UsageError("--dip takes a switch number, 128 to 255; \"" + text + "\" is not one");
        if (*n < 96) {
            throw UsageError(
                "--dip takes 128 to 255: the kit's communication processor writes switches 0-95 itself, the time "
                "and what it is; for a console in release mode there is --release");
        }
        try {
            Console::check_dip_switch_can_be_set(*n);
        } catch (const std::invalid_argument& e) {
            throw UsageError(std::string("--dip: ") + e.what());
        }
        switches.push_back(*n);
    }
    std::error_code ec;
    if (std::filesystem::exists(dir, ec) && !std::filesystem::is_empty(dir, ec))
        throw std::runtime_error(dir + " exists and is not empty; a console is never overwritten");
    std::optional<ConsoleBackup> backup;
    if (!backup_dir.empty())
        backup = read_psp2etoi_backup(backup_dir);
    const auto seed = options.find("seed");
    Random random = seed == options.end() ? Random::from_host() : Random::from_seed(bytes_in(seed->second));
    if (seed != options.end())
        std::printf("note: a seeded console is reproducible by anyone who knows the seed\n");
    std::printf("generating keys...\n");
    Console console = backup ? Console::create_from(random, *backup) : Console::create(random);
    if (shop == "--retail") {
        console.make_handheld();
    } else if (shop == "--retail-tv") {
        console.make_television();
    }
    if (release)
        console.set_development_mode(false);
    for (unsigned n : switches)
        console.set_dip_switch(n, true);
    console.save(dir);
    std::printf("console created in %s\n", dir.c_str());
    if (!switches.empty()) {
        std::printf("DIP switches on:");
        for (unsigned n = 0; n < 256; n++) {
            if (console.dip_switch(n))
                std::printf(" %u", n);
        }
        std::printf("\n");
        // docs/boot/kbl-param.md: with 203 the loader sets none of the switches of development mode itself
        if (!release && console.dip_switch(203) && !console.dip_switch(210)) {
            std::printf(
                "note: with 203, development mode needs 210 as well, or the 3.65 kernel stops and starts again and "
                "again\n");
        }
    }
    if (backup) {
        std::printf("taken from the backup: ConsoleID, OpenPSID%s\n",
                    backup->qa ? ", QA token, its signature and its record in the sealed storage"
                               : "; the kit has no QA token");
        std::printf("left out: versions, settings, serial number and activation. The keys are generated\n");
        std::printf(
            "this folder has your kit's identity in it: do not pass it on. It gets --network internet only with "
            "--network-imported\n");
        return 0;
    }
    std::printf("it is generated, not a real console: see console.json and docs/STANDINS.md\n");
    return 0;
}

int console_card(const std::string& dir, const std::string& what) {
    if (what != "on" && what != "off")
        throw UsageError("console card takes on or off; \"" + what + "\" is neither");
    Console console = Console::load(dir);
    console.set_memory_card(what == "on");
    console.save_state(dir);
    std::printf("the memory card of %s is %s\n", dir.c_str(), what.c_str());
    return 0;
}

int console_mode(const std::string& dir, const std::string& what) {
    if (what != "development" && what != "release")
        throw UsageError("console mode takes development or release; \"" + what + "\" is neither");
    const HeldFile ours(std::filesystem::path(dir) / "keyring.bin");  // a run would write its own switches over these
    Console console = Console::load(dir);
    if (console.from_shop())
        throw UsageError("console mode is for development kits: a console from a shop has no other mode");
    console.set_development_mode(what == "development");
    console.save_state(dir);
    std::printf("%s is in %s mode from the next time it is switched on\n", dir.c_str(), what.c_str());
    std::printf("note: one that sleeps in a file (vitaemu run --resume) wakes as it was: delete that file first\n");
    return 0;
}

int console_motion(const std::string& dir, const std::string& pup_path, const std::string& keys_option) {
    Console console = Console::load(dir);
    const std::optional<Bytes> package =
        find_motion_package(read_file(pup_path), load_keys(keys_option), kMotionBoardType);
    if (!package)
        throw std::runtime_error("this update has no program for the motion sensor chip");
    give_motion_chip(console, *package);
    console.save_motion(dir);
    std::printf("%s has its motion sensor chip\n", dir.c_str());
    return 0;
}

int install(const std::string& pup_path, const Options& options, const std::string& keys_option) {
    const bool to_image = options.contains("image");
    const bool to_overlay = options.contains("overlay");
    if (to_image == to_overlay)
        throw std::runtime_error("give exactly one of --image <file> and --overlay <file>");
    const std::string& dir = need(options, "console");
    Console console = Console::load(dir);
    const KeysPage page = load_keys_page(keys_option);
    const LoaderKeys keys = loader_keys_from(page);
    if ((options.contains("system-data") || options.contains("preinst")) && !to_image) {
        throw std::runtime_error(
            "--system-data and --preinst go with --image: an overlay is rebuilt from one update alone");
    }
    PupImages pup = unpack_for_install(pup_path, keys_option, model_of(console));
    for (const char* extra : {"system-data", "preinst"}) {
        if (const auto it = options.find(extra); it != options.end())
            add_system_data(pup, unpack_for_install(it->second, keys_option));
    }
    std::printf("firmware 0x%08X\n", pup.version);

    // The console in memory takes the new firmware; its directory is updated only once
    // the storage has been built without error, and an existing image or overlay is
    // replaced only after that.
    if (to_image) {
        const std::string& file = options.at("image");
        const InstallResult result = install_console_image(console, dir, pup, keys, smi_keys_from(page), file);
        for (const auto& l : result.log)
            std::printf("%s\n", l.c_str());
        std::printf("image: %s (%llu MiB)\n", file.c_str(), static_cast<unsigned long long>(result.layout.size / 2048));
    } else {
        const std::string& file = options.at("overlay");
        const ConsoleSeeds seeds = console_seeds_for(pup, console, keys);  // refuses an unknown loader build here
        adopt_firmware(console, pup, smi_keys_from(page), seeds, keys);
        const Base base = build_base(pup, console, keys);
        // A new file beside the old: changes made over an older installation do not carry over.
        const std::string fresh = file + ".tmp";
        std::error_code ec;
        std::filesystem::remove(fresh, ec);
        try {
            {
                OverlayBlockDevice overlay(base.device, fresh, base.fingerprint);
                print_lines(apply_vs0_patches(pup, overlay));
            }
            console.save_state(dir);
            std::filesystem::rename(fresh, file);
        } catch (...) {
            std::filesystem::remove(fresh, ec);
            throw;
        }
        std::printf(
            "overlay: %s. The storage is rebuilt from the PUP on each run;\n"
            "only changes are kept in this file.\n",
            file.c_str());
    }
    if (!pup.skipped.empty()) {
        std::printf("not installed (firmware for other devices):");
        for (const auto& s : pup.skipped)
            std::printf(" %s", s.c_str());
        std::printf("\n");
    }
    std::printf("installed for console %s\n", dir.c_str());
    return 0;
}

int patch(const std::string& pup_path, const Options& options, const std::string& keys_option) {
    if (options.count("image") == options.count("overlay"))
        throw std::runtime_error("give exactly one of --image <file> and --overlay <file>");
    const Console console = Console::load(need(options, "console"));
    const PupImages pup = unpack_for_install(pup_path, keys_option, model_of(console));
    if (console.installed_version() != pup.version)
        throw std::runtime_error("this console does not have that firmware installed; run install first");
    std::shared_ptr<BlockDevice> dev;
    if (options.contains("image")) {
        dev = FileBlockDevice::open(options.at("image"), true);
    } else {
        dev = open_overlay(pup, console, loader_keys_from(load_keys_page(keys_option)), options.at("overlay"));
    }
    const std::vector<std::string> lines = apply_vs0_patches(pup, *dev);
    if (lines.empty())
        std::printf("this update adds nothing to vs0\n");
    print_lines(lines);
    return 0;
}

// A console's storage, for reading or for changes.
std::shared_ptr<BlockDevice> open_storage(const Options& options, const std::string& keys_option, bool writable) {
    if (options.contains("image") && !options.contains("pup"))
        return FileBlockDevice::open(options.at("image"), writable);
    if (options.contains("pup") && options.contains("overlay") && !options.contains("image")) {
        const Console console = Console::load(need(options, "console"));
        const PupImages pup = unpack_for_install(options.at("pup"), keys_option, model_of(console));
        return open_overlay(pup, console, loader_keys_from(load_keys_page(keys_option)), options.at("overlay"));
    }
    throw std::runtime_error("give --image <file>, or --pup <PUP> with --overlay <file>");
}

int put_file(const std::string& file, const std::string& path, const Options& options, const std::string& keys_option) {
    const Bytes data = read_file(file);
    const std::shared_ptr<BlockDevice> dev = open_storage(options, keys_option, true);
    const MasterBlock layout = MasterBlock::parse(dev->read_bytes(0, kSectorSize));
    const Partition* card = layout.find(PartCode::Ux0, false);
    if (!card)
        card = layout.find(PartCode::Ux0, true);
    if (!card)
        throw std::runtime_error("this storage has no memory card; run install again");
    const std::time_t now = std::time(nullptr);
    const std::tm t = *std::localtime(&now);
    ExFatVolume volume(*dev, card->offset);
    volume.add_file(path, data, exfat_time(t.tm_year + 1900, t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec));
    std::printf("%s: %zu bytes on the memory card, %llu MiB left\n", path.c_str(), data.size(),
                static_cast<unsigned long long>(volume.free_bytes() >> 20));
    return 0;
}

int wired(const std::string& what, const Options& options, const std::string& keys_option) {
    static constexpr const char* kIndex = "registry/system.ireg";
    static constexpr const char* kData = "registry/system.dreg";
    if (what != "on" && what != "off")
        throw UsageError("wired takes on or off; \"" + what + "\" is neither");
    const std::shared_ptr<BlockDevice> dev = open_storage(options, keys_option, true);
    const Partition* settings = nullptr;
    const MasterBlock layout = MasterBlock::parse(dev->read_bytes(0, kSectorSize));
    for (const bool active : {false, true}) {
        if (!settings)
            settings = layout.find(PartCode::Vd0, active);
    }
    if (!settings)
        throw std::runtime_error("this storage has no vd0, where the settings are");
    Fat16Volume volume(*dev, settings->offset, settings->size);
    const std::optional<Bytes> index = volume.read_file(kIndex);
    std::optional<Bytes> data = volume.read_file(kData);
    if (!index || !data)
        throw std::runtime_error("this console has no settings yet: start it once, with --keep-writes");
    Registry registry(*index, std::move(*data));
    if (what == "on" ? save_wired_connection(registry) : forget_wired_connection(registry)) {
        const std::time_t now = std::time(nullptr);
        const std::tm t = *std::localtime(&now);
        volume.write_file(kData, registry.data(), 0750,
                          exfat_time(t.tm_year + 1900, t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec));
    }
    std::printf("the connection over a USB network adapter is %s\n",
                what == "on" ? "saved" : "not among the saved ones");
    return 0;
}

int stage0(const Options& options, const std::string& keys_option) {
    const Console console = Console::load(need(options, "console"));
    const LoaderKeys keys = loader_keys_from(load_keys_page(keys_option));
    LoaderName which = LoaderName::SecondLoader;
    std::string name = "second_loader";
    if (const auto it = options.find("loader"); it != options.end()) {
        name = it->second;
        if (name == "secure_kernel") {
            which = LoaderName::SecureKernel;
        } else if (name != "second_loader") {
            throw std::runtime_error("--loader is second_loader or secure_kernel");
        }
    }

    const std::shared_ptr<BlockDevice> dev = open_storage(options, keys_option, false);
    const LoadedLoader loader = run_stage0(*dev, console, keys, which);
    std::printf("%s: all first-loader checks passed\n", name.c_str());
    std::printf("  code: %zu bytes\n", loader.body.size());
    std::printf("  key revision %u, signature key revision %u\n", loader.key_revision, loader.signature_revision);
    std::printf("  slots 0x208-0x20D: the key file's %s set\n", loader.slot208_set == 0 ? "\"Type 2\"" : "\"Type 3\"");
    std::printf("  HMAC key: %d bytes of slot 0x20; RSA values %s\n", loader.hmac_key_bytes,
                loader.rsa_byte_order.c_str());
    if (const auto it = options.find("out"); it != options.end()) {
        write_file(it->second, loader.body);
        std::printf("  written to %s\n", it->second.c_str());
    }
    return 0;
}

int program(int argc, char** argv) {
#ifdef _MSC_VER
    // A failure ends with a message and an exit status, never a dialog box.
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX |
                 SEM_NOOPENFILEERRORBOX);  // nor the system's own fault box
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    _set_error_mode(_OUT_TO_STDERR);
    for (int kind : {_CRT_WARN, _CRT_ERROR, _CRT_ASSERT}) {
        (void)kind;  // these do nothing in a Release build
        _CrtSetReportMode(kind, _CRTDBG_MODE_FILE);
        _CrtSetReportFile(kind, _CRTDBG_FILE_STDERR);
    }
#endif
    std::vector<std::string> positional;
    Options options;
    std::vector<std::string> dips;  // --dip may be given several times
    bool release = false;
    std::string shop;  // --retail or --retail-tv
    for (int i = 1; i < argc; i++) {
        const std::string_view argument = argv[i];
        if (argument == "--help" || argument == "-h") {
            usage(stdout);
            return 0;
        }
        if (argument == "--release") {
            release = true;
        } else if (argument == "--retail" || argument == "--retail-tv") {
            if (!shop.empty() && shop != argument)
                throw UsageError("--retail and --retail-tv are two consoles: give one of them");
            shop = argument;
        } else if (argument.starts_with("--") && argument != "--") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "error: %s needs a value\n", argv[i]);
                return 2;
            }
            if (argument == "--dip") {
                dips.emplace_back(argv[i + 1]);
            } else {
                options[std::string(argument.substr(2))] = argv[i + 1];
            }
            i++;
        } else {
            positional.emplace_back(argv[i]);
        }
    }
    const std::string keys_dir = options.contains("keys") ? options["keys"] : "";
    if (positional.empty()) {
        usage(stderr);
        return 2;
    }

    const std::string& command = positional[0];
    if ((!dips.empty() || release) &&
        !(command == "console" && ((positional.size() == 3 && positional[1] == "new") ||
                                   (positional.size() == 4 && positional[1] == "import")))) {
        throw UsageError(
            "--dip and --release go with console new and console import: they are set when a console is made");
    }
    if (!shop.empty() && (release || !(command == "console" && positional.size() == 3 && positional[1] == "new"))) {
        throw UsageError(shop +
                         " goes with console new, and without --release: a console from a shop has no other mode");
    }
    if (command == "info" && positional.size() == 2) {
        const Bytes file = read_file(positional[1]);
        const Pup pup = parse_pup(file);
        std::printf("PUP format %u, firmware 0x%08X, build %u, %zu entries\n", pup.format_version, pup.firmware_version,
                    pup.build, pup.entries.size());
        for (std::size_t i = 0; i < pup.entries.size(); i++) {
            const PupEntry& e = pup.entries[i];
            std::printf("  [%2zu] type 0x%04llx  %10llu bytes  %s\n", i, static_cast<unsigned long long>(e.type),
                        static_cast<unsigned long long>(e.size), e.name.c_str());
        }
        return 0;
    }
    if (command == "unpack" && positional.size() == 3)
        return print_report(unpack_pup(positional[1], positional[2], load_keys(keys_dir)));
    if (command == "slb2" && positional.size() == 3)
        return print_report(unpack_slb2(positional[1], positional[2], load_keys(keys_dir)));
    if (command == "syscon" && positional.size() == 2)
        return syscon(positional[1], keys_dir);
    if (command == "console" && positional.size() == 3 && positional[1] == "new")
        return console_new(positional[2], options, release, shop, dips);
    if (command == "console" && positional.size() == 4 && positional[1] == "import")
        return console_new(positional[2], options, release, "", dips, positional[3]);
    if (command == "console" && positional.size() == 4 && positional[1] == "card")
        return console_card(positional[2], positional[3]);
    if (command == "console" && positional.size() == 4 && positional[1] == "mode")
        return console_mode(positional[2], positional[3]);
    if (command == "console" && positional.size() == 4 && positional[1] == "motion")
        return console_motion(positional[2], positional[3], keys_dir);
    if (command == "install" && positional.size() == 2)
        return install(positional[1], options, keys_dir);
    if (command == "patch" && positional.size() == 2)
        return patch(positional[1], options, keys_dir);
    if (command == "put" && positional.size() == 3)
        return put_file(positional[1], positional[2], options, keys_dir);
    if (command == "wired" && positional.size() == 2)
        return wired(positional[1], options, keys_dir);
    if (command == "stage0" && positional.size() == 1)
        return stage0(options, keys_dir);
    usage(stderr);
    return 2;
}

}  // namespace
}  // namespace vitaemu

int main(int argc, char** argv) {
    vitaemu::check_processor();
    try {
        return vitaemu::program(argc, argv);
    } catch (const vitaemu::UsageError& e) {
        std::fprintf(stderr, "error: %s\n", e.what());
        return 2;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "error: %s\n", e.what());
        return 1;
    }
}
