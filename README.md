# VitaEMU

[Consoles from a shop: a handheld and a PS TV with 3.74](docs/retail-handheld.md)

A hardware-level PS Vita emulator: it runs Sony's firmware on emulated chips instead of
reimplementing the operating system. Target firmware is 3.65.

<p align="center">
  <img src="docs/images/home-1.png" width="49%" alt="The home screen, first page: Browser, Trophies, Friends, Messages, Party and Parental Controls">
  <img src="docs/images/home-2.png" width="49%" alt="The home screen, second page: Videos, Music, Photos, Email, Calendar, Content Manager, near and Settings">
</p>

The firmware's own shell, drawn by the emulated GPU. [More pictures](#pictures) are below.

## Status

The firmware boots from the first loader to the home screen, which answers to touch and buttons.
Its own applications start from there: Settings, Browser, Trophies, Videos, Music, Photos with the
cameras, Email, Calendar, Content Manager, near, Friends, Messages, Party, PS4 Link, Parental Controls and the kit's
Package Installer. Those that live on PlayStation Network ask you to sign up, and go no further. No game has been tried yet, and the
firmware refuses homebrew, as on any kit that is not activated.
Sony's consumer firmware for kits ("Which firmware" below) goes through its first setup to its home screen, too, and all
17 applications there were started. PS Store finds no network without `--network`, and near says that it could not be started:
most likely for want of the Wi-Fi chip, which is not there.

An ordinary SD card, as a file, can take the place of Sony's memory card (`--sd-card`, "A memory card" below). It is optional.
There is also a model of such a card on an adapter of wires alone, with a driver for it (`--sd-adapter`, `--sd-driver`).

Content Manager reaches a PC over an emulated USB cable (`--usb`, below): Videos, Music and Photos play
and show what is there. With `--network` the console has a wired network, and its Browser opens web pages.

**What does not work yet**

- **Speed.** On a fast PC with nothing else to do, the home screen and Settings run at the console's speed.
  Starting up takes about as long as on the console: the home screen is there after 19 seconds, though some of them
  are slower than the console's and others faster.
  With `--resume` the console sleeps while the emulator is closed, and is back in 2 to 3 seconds.
  Opening an application can take twice as long as on the console for a second or two, and a film plays at about
  three quarters of its speed. The [faster build](#build) takes about 15 % less time for a start, and 10 % less for a film.
- **Wi-Fi, Bluetooth and PlayStation Network.** The network is a wired one (below), unless `--wifi` puts in
  [a made-up chip](docs/hardware/network.md#wi-fi). The chip itself, which runs the firmware's program for it, joins
  [the same network](docs/hardware/radio.md), with or without a password (`--wifi-rom`); its Bluetooth finds nobody yet.
- **Sony's own memory cards.** Without `--sd-card` the firmware's check of the card in the slot is untouched.
  `--memory-stick` puts an ordinary Memory Stick there: the console finds it and refuses it, exactly as the 3.65
  firmware does, since only a Vita card with its Sony certificate passes. `--memory-card` makes a Vita card of
  it: that one passes the console's challenge, and is then asked for its certificate. The certificate
  has to come from a card of your own, and nothing here reads it off one; without it the console
  turns the card away.
- **Anything in the game card slot.** Firmware 3.65 takes an ordinary SD card there only in manufacturing
  mode, which VitaEMU does not switch on.
- **PSP games.** The PSP side's processor, graphics and crypto engine are there and run test programs
  on a bench of their own (`vitaemu-psp`), and Sony's PSP kernel starts all its modules there, given
  the PSP's KIRK keys. In the console, Sony's driver for the PSP side starts and waits for a title.
  It does not start PSP games yet; those that ask for the console's
  PSP id would not run, since that needs a certificate signed by Sony.
- **The LCD of later handhelds.** The panel is the OLED one; the LCD belongs to boards with another
  system controller, whose firmware is not in the update.

The [design](docs/superpowers/specs/2026-12-21-vitaemu-design.md)
lists the milestones; 1 to 7 are done and 8 is under way. In the order of a boot:

| | What runs | More |
|---|---|---|
| Security processor | Sony's `second_loader`, on a Toshiba MeP core with its keyring, crypto engine, eMMC, memory controller and big-number unit. One value inside it is replaced first ([STANDINS](docs/STANDINS.md), 6) | [second-loader.md](docs/boot/second-loader.md) |
| System controller | its own firmware, on a 78K0R core, or a model of what it answers (`--syscon`) | [ernie.md](docs/hardware/ernie.md) |
| ARM, secure world | the secure kernel boot loader and `secure_kernel`, on four Cortex-A9 cores in step | [secure-kernel.md](docs/boot/secure-kernel.md) |
| ARM, kernel | the kernel's modules, threads and drivers; the boot logo | [kernel-start.md](docs/boot/kernel-start.md) |
| Shell | `SceShell` and the applications it starts, as user processes, drawing with the GPU | [gpu.md](docs/hardware/gpu.md) |

Three parts can run the firmware's own program or let a model answer in its place: the system controller
(`--syscon model`), the GPU's microkernel (`--gpu-model`) and the audio mixers (`--mixer-model`). The program is what runs
if nothing is said. The other processors only run their firmware, and parts whose firmware is not in the update, such as
the touch controllers and the kit's communication processor, are only models.

How a processor's program is run is a choice of its own: the programs of the ARM and MeP cores, of the system controller,
the audio mixers, the motion sensors' chip, the PSP's processor, the GPU's microkernel and the shader programs are translated into the PC's machine code
([translators.md](docs/translators.md)); `--interpreter all` has everything but the ARM interpreted.

The GPU's microkernel, a program of the firmware's that runs on the GPU itself and takes the driver's
commands, runs too ([gpu.md](docs/hardware/gpu.md#the-microkernel)). The GPU's shader programs are run for
what they are, in software, and what it draws was compared bit by bit with a dev kit's ([gpu.md](docs/hardware/gpu.md#what-was-measured)). How long that
takes the console follows a formula fitted to the same kit
([gpu.md](docs/hardware/gpu.md#what-takes-how-long)). Venezia, the media
processor, runs its own firmware on eight MeP cores with their vector unit
([venezia.md](docs/hardware/venezia.md)): JPEG pictures, MP3, AAC, ATRAC9, CELP
and SILK sound, MPEG-4 and H.264 decoding, H.264 encoding, the synthesizer NGS and the echo canceller work
on it, and the tests check them with that firmware. The sound of MP3, AAC, ATRAC9 and CELP, the pictures of JPEG and MPEG-4 and the streams of the
H.264 encoder are a dev kit's byte for byte, as is the converter that turns them into colours for the screen ([display.md](docs/hardware/display.md#what-the-converter-does)). The time that
sound and JPEG calls take is within about 13 % of that kit's ([venezia.md](docs/hardware/venezia.md#time)). An H.264 recording with CABAC that gets larger than its
level allows stops the run. The VIP, the second video chip, runs its own firmware
too and decodes H.264 pictures exactly ([vip.md](docs/hardware/vip.md)), interlaced ones too. How fast its cores
are is fitted to the same kit ([vip.md](docs/hardware/vip.md#time)); pictures predicted from both sides and very small
ones are still done sooner than there.
A development kit's communication processor is a model ([debug-sdio.md](docs/hardware/debug-sdio.md)); its network plug is
a port of this PC, where `vitaemu-kit` shows what the kernel and programs print.
A kit can also do as a PlayStation TV ([below](#an-emulated-console)), with a controller, a LAN cable and a monitor.
Sound goes the way it does in the console, through its two mixers to the codec, so the volume keys and mute work.
The mixers run the firmware's program ([audio.md](docs/hardware/audio.md#the-mixers)). The codec's own sound processor is left out. Headphones can be plugged in and take the sound over; a headset's microphone is heard too.
The cameras see a test card, or a made-up room round the console (`--scene room`), where Panoramic Camera takes and saves a full
round. Films they take are recorded and played back, with the sound of a file you choose (`--microphone`).
The battery can empty and charge (`--battery`), and the kit's HDMI socket shows its picture on a monitor (`--hdmi`), live in the window or in a file, at 720p, 1080i or 480p.
When the kernel crashes, its own crash screen comes up, and its memory dump and restart work.
The motion sensor chip runs its own firmware on a Cortex-M3 core ([motion.md](docs/hardware/motion.md)) and feels how you
hold the console, which the mouse, `T` and `G` decide.

A device or a register the emulator does not know stops the run and is named; nothing is
passed over in silence.

This repository holds no Sony code, firmware or keys. You supply an update package (PUP): one of the
two for development kits, or that for consoles from a shop ("Which firmware" below). You also supply
a directory of key files (below). An emulated console is generated, not a copy of a
real one; [docs/STANDINS.md](docs/STANDINS.md) lists every place that matters.

## Quick start

[Build](#build) it, put your [key files](#key-files) in a directory, then in PowerShell, from
`build\Release`:

```powershell
$env:VITAEMU_KEYS = "D:\vita\keys"
.\vitaemu-fw console new D:\vita\console1
.\vitaemu-fw console card D:\vita\console1 on
.\vitaemu-fw install PSP2UPDAT.PUP --console D:\vita\console1 --image D:\vita\emmc.img
.\vitaemu run --console D:\vita\console1 --image D:\vita\emmc.img --window
```

The home screen comes by itself, with the PC's time on its clock. Click a bubble to open it. Use the Release build: a Debug one is many times slower. Add `--keep-writes` to keep what the
console saves. Restarting, and switching off and on again, work as on a console. So does sleep: press `P`, and about
15 seconds later the console sleeps with its memory kept; `P` again wakes it.

Every start takes a while. To do it only once, add `--keep-writes --resume D:\vita\sleeping`: closing the window then puts
the console to sleep, which takes a few seconds more, and the next start wakes it where it was.

**Which firmware.** Three updates work; `vitaemu-fw info` shows a file's build number.

| Update | Build | What you get |
|---|---|---|
| 3.65 for kits ("TOOL") | 570280 | the home screen at once, with the kit's own tools |
| 3.65, the consumer firmware for kits ("CEX for TOOL") | 570052 | what a console in a shop has: the first setup, where you peel the foil off the screen, then the lock screen, PS Store's bubble and the rest. Without an account, answer "No, I don't", or set it later. `--keep-writes` keeps the setup, so that it is needed only once |
| 3.74 for consoles from a shop | 571880 | a handheld or a PS TV: the first setup, then the home screen. It needs a console made for it and two more of Sony's packages ([how](docs/retail-handheld.md)) |

The free place on the first page of the consumer firmware for kits is Welcome Park's: a factory puts that application on the
console, and no update has it. One of the two further packages for 3.74 does.

A console installed with an earlier version of this tool must be installed again: the
package versions in its sealed storage and the formatted user partitions are new.

## Pictures

What the panel showed, from the emulator's own picture files. The red line at the bottom is the
firmware's own: a development kit has to be activated by Sony, and this one never was. The system's applications open
all the same.

| | |
|---|---|
| ![The live area of Settings](docs/images/live-area.png) An application's live area | ![Settings](docs/images/settings.png) Settings |
| ![Trophies](docs/images/trophies.png) Trophies | ![A film](docs/images/videos-film.png) Videos, playing a film from the PC |
| ![Videos](docs/images/videos.png) Videos | ![Music](docs/images/music.png) Music |
| ![Browser](docs/images/browser.png) Browser | ![Content Manager](docs/images/content-manager.png) Content Manager |
| ![The camera](docs/images/camera.png) Photos, with the camera on the test card | ![A panorama](docs/images/panorama.png) Photos, with a panorama of the made-up room |

## Key files

One directory, named with `--keys` or `VITAEMU_KEYS`, holding:

- the [sceutils](https://github.com/TeamMolecule/sceutils) key files (`keys_external.py`,
  `keys_internal.py`, `keys_proto.py` or `keys.py`), for unpacking;
- `keys_page.txt`, for `install` and `stage0`: open
  https://www.psdevwiki.com/vita/edit/Keys, select everything in the edit box, and save
  it as plain text. It must be the wikitext, not the rendered page.
  [docs/boot/key-material.md](docs/boot/key-material.md) lists what is read from it.
- if you have them, the PSP's KIRK keys as `keys_psp.py`, in the same form as the sceutils files
  (`KIRK1_KEY = binascii.a2b_hex('...')`). Only the test bench of the PSP side wants them, and a
  stop names the one it misses.

Keep this directory, and every console directory, outside the repository.

## Build

Windows, Visual Studio 2022 (use its bundled CMake, or a developer shell):

```powershell
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release
```

The first configure downloads mbedTLS, miniz and Unicorn, and patches Unicorn
([third_party/unicorn](third_party/unicorn)); it needs `git`. The first build compiles
Unicorn, which takes a few minutes.

Once a console starts, you can make a faster `vitaemu`. The script builds one that records what it does, starts your console
with it for a while, and builds again with the record. Name the console and its storage as for `vitaemu run`; the console
stays as it was.

```powershell
tools\fast-build.ps1 --console D:\vita\console1 --image D:\vita\emmc.img
```

The result is `build-fast\Release\vitaemu.exe`. Run the script again after a change of the source.

### For processors with AVX-512

The usual build is for any 64-bit PC, and has nothing of AVX-512. For processors that have it (F, CD, BW, DQ and VL: AMD from
Zen 4, Intel's Xeons and some of its Core processors) there is a build of its own, in a directory of its own:

```powershell
cmake -S . -B build-avx512 -G "Visual Studio 17 2022" -A x64 -DVITAEMU_AVX512=ON
cmake --build build-avx512 --config Release
```

Its GPU works on sixteen pixels at a time where the usual one works on eight, and everything else is compiled for these
processors too. It computes exactly the same. On any other processor its programs say so and end. `tools\fast-build.ps1 -Avx512`
makes the faster `vitaemu` of it, in `build-avx512-fast`. Elsewhere than on Windows it is the same option.

How much it gives depends on the processor: a Zen 4 does each of these instructions in two halves, so that there its shaders are
hardly faster (1 to 3 %), and a console that waits for its ARM cores gains less than that.

### On a Mac

```sh
tools/mac-build.sh
```

It needs the command line tools of a recent Xcode (the code uses `std::format` and `std::atomic_ref`), CMake, Ninja and Git, and
says at the end where the programs are. They are for the Mac's own processor. `VITAEMU_ARCH=x86_64 tools/mac-build.sh` makes ones for Intel's, which Apple silicon runs with Rosetta 2, several times
more slowly.

As on Windows there can be a faster `vitaemu` once a console starts:

```sh
tools/mac-fast-build.sh --console ~/vita/console1 --image ~/vita/emmc.img
```

The result is `build-mac-arm64-fast/vitaemu`. A shop console's firmware (3.74) runs as well: [how](docs/retail-handheld.md).
This build is a contributor's, and changes are only tried on Windows before they go in: tell us if one breaks it.

## vitaemu-fw

```
vitaemu-fw info    <PSP2UPDAT.PUP>
vitaemu-fw unpack  <PSP2UPDAT.PUP> <out-dir> [--keys <dir>]
vitaemu-fw slb2    <slb2-image>    <out-dir> [--keys <dir>]
vitaemu-fw syscon  <PSP2UPDAT.PUP> [--keys <dir>]
vitaemu-fw console new <console-dir> [--seed <text>] [--release] [--dip <n>]...
vitaemu-fw console import <console-dir> <backup-dir> [--release] [--dip <n>]...
vitaemu-fw console card <console-dir> on|off
vitaemu-fw console mode <console-dir> development|release
vitaemu-fw console motion <console-dir> <PSP2UPDAT.PUP> [--keys <dir>]
vitaemu-fw install <PSP2UPDAT.PUP> --console <dir> (--image <file> | --overlay <file>) [--keys <dir>]
vitaemu-fw patch   <PSP2UPDAT.PUP> --console <dir> (--image <file> | --overlay <file>) [--keys <dir>]
vitaemu-fw put     <file> <path> (--image <file> | --console <dir> --pup <PUP> --overlay <file>)
vitaemu-fw wired   on|off (--image <file> | --console <dir> --pup <PUP> --overlay <file>)
vitaemu-fw stage0  --console <dir> (--image <file> | --pup <PUP> --overlay <file>)
                   [--loader second_loader|secure_kernel] [--out <file>] [--keys <dir>]
```

`syscon` lists the firmware an update has for the system controller of each board and checks
it against its own checksum. It writes nothing. `install` puts the one for the console's board
into the console's directory, and `vitaemu run` runs it.

## vitaemu

```
vitaemu run --console <dir> (--image <file> | --pup <PUP> --overlay <file>)
            [--keys <dir>] [--trace <channels>] [--max-instructions <n>]
            [--until <code>] [--arm-slice <n>] [--two-threads <second>|key] [--arm-fresh]
            [--syscon firmware|model] [--window] [--picture <file>] [--sound <file>]
            [--microphone <file>]
            [--seconds <n>] [--input <file>] [--keep-writes [--resume <file>]] [--measure] [--cp-time <seconds>]
            [--gpu-model] [--mixer-model] [--arm-caches] [--cache-check] [--arm-waits <file>] [--arm-watch] [--bus-errors] [--device-times] [--media-times]
            [--psp-times] [--psp-exact] [--accurate] [--retail-memory | --retail-handheld | --retail-tv]
            [--interpreter <processors>]
            [--kit-port <n>] [--gdb <port>] [--usb usbip[:<port>]|qcma|<folder>]
            [--usb-device <0|1|2>:<bus id>[@<port>][,...]]
            [--network test|internet|<recording> [--wifi [--wifi-password <text>] [--bluetooth-keyboard]]
             [--network-lan] [--network-imported] [--network-record <file>]
             [--network-adapter smsc|realtek] [--usb-hub] [--retail-network]] [--wifi --wifi-rom <file>]
            [--battery <percent>] [--hdmi [<file>]] [--pretend-hdcp] [--scene room]
            [--sd-card <file or folder> | --memory-stick <file> [--memory-card <file>] |
             --sd-adapter <file> [--sd-driver] [--sd-wiring <wires>]]
```

`run` puts the security processor in the state its boot ROM leaves it in (the loader
checked, decrypted and in memory; the keyring filled and locked) and runs until the
program stops, sleeps for good, or touches hardware the emulator does not have. When
`second_loader` releases the ARM, its four cores start and all processors run on one
clock. The run goes on through the kernel and the shell for as long as you let it. UART text and progress codes are printed as they happen, each with the
processor it came from (`cmep:`, `arm0:` to `arm3:`), then why the run ended and, after a stop,
the last device accesses before it. The last line says how far the run got.

Exit status 0 means ARM core 0 showed progress code `0xA9`, the last one this build is
known to reach, and `second_loader` did not report failure; a stop after that code is
reported as information ("stopped beyond what this build models"). Anything else is 1.

If the emulator itself crashes, it first writes to the console window which part of it failed ("the emulator itself failed: ..."),
which is what a report of the crash needs. The `.pdb` file beside the program turns the addresses into names. A crash that
does not come back can also be the PC's own: Windows notes hardware errors in its System log, under `WHEA-Logger`.

- `--until <code>` ends the run when any processor shows that progress code (`0x82`, or `130`).
  Exit status 0 then means only that the code was shown.
- `--arm-slice <n>` is how many instructions an ARM core runs at a time while no other
  processor is awake (default 256). Beside the security processor a lone core always
  runs 256 at a time, and cores that are awake together 64 each in turn, or 8 just after an event.
  A turn then goes on to the code's next branch, after an event for 8 more at most. The result of a run must not depend on this option.
- `--two-threads <second>` gives core 1, which a game's main thread is on, a thread of the PC's of its own from that second of the console's
  clock on, for a game that keeps the PC busy. With `--window`, `Y` goes over to two threads and back at any time, and `--two-threads key`
  leaves it all to that key. **No two such runs are the same**: use it to play and to try things out, not to measure or to compare. While GDB
  is there (`--gdb`) it is one thread again. Not from the first second: the firmware starts on one thread, whatever is asked for. It does not
  go with `--arm-caches`, `--cache-check`, `--arm-watch`, `--arm-fresh` and `--accurate`, and a build made with MSVC, as the usual one on Windows is, cannot
  do it ([STANDINS.md](docs/STANDINS.md), 422).
- `--arm-fresh` makes the cores forget translated code and address translations before
  every turn. It is a check, and slow: a run that goes differently with it depends on
  something the guest did not invalidate.
- `--syscon firmware` (the default) runs the system controller's own firmware, on an emulated
  78K0R. The console needs `syscon_update.bin`, which `install` puts there; a console installed
  before that is installed again, or run with `--syscon model`, a stand-in that answers at once.
- `--gpu-model` lets a model answer in the place of the GPU's microkernel. It knows less than the program
  does; use it only if a run stops in the program.
- `--mixer-model` lets a model answer in the place of the audio mixers' program. The program needs a thread of
  the PC for each mixer; the model needs next to nothing, but leaves out the limiter and has filters of its own.
- `--arm-caches` has the ARM cores wait for their caches, their memory and wrongly guessed branches as a dev kit's were measured to,
  instead of a flat share for each instruction, and for each other when they write a lot. Programs then take the time they take there, typically to 10 to 20 percent
  ([cortex-a9.md](docs/hardware/cortex-a9.md#the-caches)); the run takes the PC up to two and a half times as long.
- `--cache-check` is `--arm-caches`, and tells of programs that forget to clean or to drop a cache: who would read something else on a console than here, and
  who wrote it, each with its instruction ([cortex-a9.md](docs/hardware/cortex-a9.md#stale-data)). The run takes the PC about six times as long.
- `--arm-waits <file>` with `--arm-caches` notes in that file what each piece of code waited for on the average. Without `--arm-caches` it takes the waits
  from there: programs then take nearly the time that they take with `--arm-caches`, at the speed of any other run.
  [cortex-a9.md](docs/hardware/cortex-a9.md#waits-that-are-learnt).
- `--arm-watch` has each ARM core keep the record of its last 32 branches that the kernel shows in the report of a crash, and raise the interrupt
  for floating-point exceptions that a program can ask for ([cortex-a9.md](docs/hardware/cortex-a9.md#vfp-interrupt-registers-0xe3320000-a-page-for-each-core)).
  A run is a twelfth slower.
- `--bus-errors` has the firmware told when a processor or a DMA controller asks for an address that nothing answers, as the console's buses
  tell it: its kernel then reports a crash ([interconnect.md](docs/hardware/interconnect.md#bus-errors)). Without it the run stops there, which finds what the emulator lacks.
- `--device-times` has what goes over the smaller buses (to the motion sensors' chip, the panel, the serial ports) and the USB cable take the time
  that their clocks say, and so does what the two small controllers (the system controller and that of the motion sensors) wait for: oscillators, the divider,
  the converters, the system controller's flash memory. The storage takes its time for commands and to write, a network adapter to agree with the
  other end on the link, and the security processor waits for its results and for memory. The times are those of the makers' manuals and data sheets, of the
  USB and Ethernet standards, and for the security processor's memory a value between those measured for two others like it.
  Without it that is done at once.
- `--media-times` has the processors for sound, pictures and films wait for memory and for their results, by what fits a dev kit's times: they
  then take as long as there to about 5 % ([venezia.md](docs/hardware/venezia.md#with---media-times), [vip.md](docs/hardware/vip.md#with---media-times)).
  A film takes the PC nearly twice as long.
- `--psp-times` has the PSP's processor, graphics engine and copies, which run with a PSP title, take the time that others have measured on a PSP
  ([psp.md](docs/hardware/psp.md#with---psp-times)). Its processor then has its two caches, with what is in them, so what a program forgets to write
  back is missed as on a PSP. `vitaemu-psp` has it too.
- `--psp-exact` has the PSP's graphics drawn, and its vector unit calculate, with a PSP's own rounding and rules, to the bit where others
  have measured them ([psp.md](docs/hardware/psp.md#with---psp-exact)). Without it both are off in their lowest bits. `vitaemu-psp` has it too.
- `--accurate` is `--arm-caches`, `--arm-watch`, `--device-times`, `--media-times`, `--psp-times` and `--psp-exact` together. A second at the home screen then takes a fast PC about two, a second of a film
  nearly four.
- `--retail-memory` gives the console the 512 MiB of one from a shop, instead of the gigabyte of a development kit, and none of the kit's second
  bank ([ddrc.md](docs/hardware/ddrc.md#a-shop-consoles-memory)). The consumer firmware needs a console made with `--release` for it.
- `--interpreter mep` has the security processor and the processors for sound and films interpreted instead
  of translated into the PC's own code, `--interpreter syscon` the system controller, `--interpreter mixers` those that mix the sound, `--interpreter motion` the motion sensors' chip,
  `--interpreter psp` the PSP's processor, `--interpreter gpu` the GPU's microkernel, the shader programs and what fetches for them. That is slower and otherwise the
  same, to the last bit ([translators.md](docs/translators.md)). `all` is for every processor that has the choice.
- `--window` shows the panel's picture as it changes. Closing the window ends the run. The console
  keeps to the PC's clock; where the PC is too slow for that, it does not hurry afterwards. The title says how many pictures the
  window got in the last second and how fast the console ran, as in "60 FPS / 100% Speed"; a game that draws 30 pictures a second
  has 60 there too, as the panel shows each of them twice. The
  keys are the console's: arrows; `X` `C` `V` `Z` cross, circle, triangle, square; `Q` `E`
  L and R, and for a PS TV `1` `2` `3` `4` L2, L3, R3, R2; Enter start, Backspace select, `H` the PS button, `P` power, `+` `-` volume;
  `W` `A` `S` `D` and `I` `J` `K` `L` the sticks. The mouse is a finger on the front,
  or on the pad on the back with Shift. With Ctrl there is a second finger on the opposite side of the middle: drag to zoom in
  the Browser and in Photos.
  With `--two-threads`, `Y` goes over to two threads and back.
  Hold `P`, `H` and `E` from the start for Safe Mode. `U` plugs the USB cable in and out, `O` headphones: the sound then goes
  to them, at their own volume.
  How the console is held: drag with the right button to tilt it (right lowers the right edge,
  up raises the top one; 0.25 degree a picture point), the wheel turns it (5 degrees a step), `R`
  lays it flat again, `T` stands it upright and back, `G` held shakes it.
  A game controller works beside the keys while the window is in front: those Windows knows as Xbox controllers, and the DUALSHOCK 4
  and the DualSense, whose touch pad is the pad on the back. Both triggers are L and R too; the middle button is the PS button, as
  are both sticks pressed together on an Xbox controller. This was written from the controllers' descriptions and has not been
  tried with a real one. `F11`, or Alt and Enter, fills the screen; again, or Esc, goes back.
  Below the picture, unless it fills the screen, are buttons: POWER, PS, SELECT and START, down for as long as the mouse holds them; `Touch`, or `B`,
  for whether the mouse touches the front or the back (with Shift the other one); and `Screenshot`, or `F`, which keeps the
  console's picture as a PNG file in the user's `Pictures/VitaEMU`.
- `--input <file>` does the same from a file, at the same moments every time. One action a
  line: a time in milliseconds of the machine's clock, then `press`, `release` or `push`
  (a tenth of a second) and a button's name; `touch` or `tap` and a place in the 960 x 544
  picture; `lift`; these three with `finger 2` (to 6) behind for another finger, or with `back` for the pad on the back (four
  fingers, behind lines 54 to 444); `stick left` or `stick right` and two numbers from 0 to 255; `cable in`
  or `cable out`; `hdmi in|out`; `headphones in|out`, or `headset in|out` for those with a microphone; `charger in|out`; `battery` and a percentage; `tilt` and pitch (-90 to 90) and roll,
  or `turn` and yaw (both -180 to 180), in whole degrees, and slowly with a time behind: `turn -40 in 4000`; or `shake`
  and `still`. `#` begins a comment. Example: `12000 push cross`.
- `--usb-device 0:1-4` puts a USB device of this PC into the console's USB port 0, 1 or 2: the one that a USB/IP server gives under that bus id
  ([usbipd-win](https://github.com/dorssel/usbipd-win), or Linux' own). A PS TV's firmware takes a controller this way; `0:controller,0:1-4` keeps the emulated one beside
  the PC's device. The console really uses the device, and can write to it: [docs/usb/virtual-usb.md](docs/usb/virtual-usb.md).
- `--usb usbip` makes the console a USB device of this PC, for any program on it: with the cable in, a USB/IP client attaches it
  (Linux has one; for Windows there is [usbip-win2](https://github.com/vadimgrn/usbip-win2)). How, and what was tried:
  [docs/usb/virtual-usb.md](docs/usb/virtual-usb.md).
- `--usb <folder>` puts a PC at the other end of the USB cable, for Content Manager. It offers what is
  in the folder's `Music`, `Photos` and `Videos`, and writes there what the console sends. `--usb qcma`
  connects the console to [QCMA](https://github.com/codestation/qcma) running on this PC instead, which
  then sees a console on the network; it has to run first. The cable begins unplugged: press `U`, or
  give `cable in` to `--input`.
- `--network test` puts a USB network adapter into the console's connector, with a small network inside the emulator behind it
  that reaches nothing outside. `--network internet` goes on from there to the internet through this PC, but not to this PC itself,
  to PlayStation Network, or, without `--network-lan`, to your home network. Without the option there is no
  network. The adapter is in from the start; `N` takes it out and puts it in again, as do `network out` and `network in`
  in an `--input` file. It shares the connector with the USB cable: with `--usb` too, it begins out. More under "Network" below.
- `--network-record <file>` keeps all that passes over the network in a new file, and `--network <file>` plays it back: the same run
  again, without the network. The file holds what you did there; do not give it away.
- `--network-adapter smsc|realtek` chooses the chip in the network adapter; SMSC is the default, and Realtek for a PS TV, whose drivers take no other. A recording needs the adapter it was made with. `realtek` does not go with `--usb-hub`.
- `--retail-network` is for a shop console with `--network`: its own drivers for the adapter, which would leave there, stay. `vitaemu-fw wired on` saves the connection ([how](docs/retail-handheld.md#a-network)).
- `--usb-hub` puts a USB 1.1 hub between the console and the network adapter, which then runs at full speed instead of high speed.
  USB keyboards, mice and storage sticks are not offered: a kit's firmware has no driver for them.
- `--sound <file>` writes what the machine plays to a WAV file, each sound at its place on the
  machine's own clock. With `--window` it is heard: each sound once it is over, so that it has its
  right speed where the machine is slower than that.
- `--microphone <file>` is what the console's microphone hears, and that of a headset: a WAV file of 16 bits, from the start of the run, and
  silence after it. Without it the console hears silence. The microphone of your PC is never used.
- `--battery <percent>` starts with a battery that is so full, from 1 to 100; without it the charge stays at 80 %. The
  battery then empties, and charges with the USB cable or the charger. The console sleeps by itself at about 11 %,
  and below about 12 % it only switches on with the charger: `0 charger in` in the input.
- `--hdmi` connects a monitor to the kit's HDMI socket. With `--window`, `M` shows its picture in place of the panel's, and the
  panel's again; the mouse is no finger there. `--hdmi <file>` also writes what it shows at the end of the run to a PNG file.
  The firmware switches HDMI on by itself, at 720p, and sends its sound there. As a PlayStation TV it also has 1080i and
  480p, in Settings under Sound & Display. There is no HDCP; `--pretend-hdcp` has the monitor pass for
  one that has it, for firmware that shows nothing without. Nothing is encrypted.
- `--sd-card <file>` puts an ordinary SD card into the memory card slot; see "A memory card" below. With a folder in
  place of the file the card holds what is in that folder, and needs no image
  ([msif.md](docs/hardware/msif.md#an-sd-card-that-is-a-folder)). `sd card out` and `sd card in` in an `--input` file
  move it.
- `--sd-adapter <file>` puts an SD card there on a passive adapter, which is wires, resistors and a diode. The console's own
  driver finds no card. With `--sd-driver` a driver for the adapter takes its place, in memory (3.65), and the console
  formats and uses the card. No such adapter was built: what the model only assumes about the real controller is in
  [docs/hardware/sd-adapter.md](docs/hardware/sd-adapter.md). `--sd-wiring` tries other wires.
- `--scene room` puts a made-up room round the console. Both cameras see it from how the console is held; without it they
  see a test card. A console installed earlier needs `vitaemu-fw console motion` once, for the right calibration of the
  accelerometer: without it a panorama stays at its first picture.
- `--picture <file>` writes what the panel shows at the end of the run to a PNG file.
- `--seconds <n>` ends the run after so many seconds on the machine's own clock.
- `--cp-time` is the time on the clock of the kit's communication processor as the run begins, in seconds since 1970;
  without it, the PC's. Two runs are alike only with the same one.
- `--kit-port <n>` opens the network plug of the kit's communication processor as a TCP port of this PC alone, for
  `vitaemu-kit` (below). It sets the kit's DIP switch 195, so such a run differs from one without it. A console made with
  `--release` says nothing there.
- `--keep-writes` puts what the console writes to its storage into the image or the overlay, and what
  it writes to a card in the slot into the file of `--sd-card`, `--sd-adapter` or `--memory-stick`.
  Without it the writes last as long as the run. The console's clock is kept too, and goes on by
  the PC's time while the emulator is off. A second run with the same console waits for the end of the first.
- `--resume <file>` lets the console sleep between two runs. If it sleeps as the run ends, it is kept in that file (about
  50 MB), and the next run with the same options wakes it. Closing the window puts it to sleep first, unless it started
  less than 24 seconds ago. The file is used once. If the storage has changed since, or the file is damaged, the console
  starts as usual. It needs `--keep-writes`. Treat the file like the console's folder: it holds the console's memory, with
  the secrets in it.
- `--measure` prints, for each second of the machine's clock, how long it took, what each processor
  did and how long the GPU worked, and at the end a hash of the memory. With `--window` it is not held to the PC's clock.
- `--gdb <port>` lets GDB debug the programs on the console, by their threads and with nothing installed on it, and says
  what happened when one crashes. [debugging.md](docs/debugging.md).
- `--max-instructions <n>` is the limit for all processors together. With `--window` or
  `--seconds` there is none unless you give one.
- `--trace` takes any of `mmio`, `uart`, `mailbox`, `emmc`, `syscon`, `event`, `arm`,
  `irq`, `cp`, `net`, separated by commas. `arm` is what a core does: leaving reset, exceptions,
  changes of world, sleep and wake. `irq` is what the interrupt controller does:
  interrupts sent, taken and ended, and the cores' lines. `cp` is each packet between the
  kit and its communication processor: link, protocol, code and size. `net` is each frame on the network: kind,
  addresses and size. Values read from or written to key registers, and the
  data registers of the syscon port, the eMMC and the big-number unit, are shown as
  `<masked>`.

### An emulated console

```powershell
vitaemu-fw console new D:\vita\console1
vitaemu-fw install PSP2UPDAT.PUP --console D:\vita\console1 --image D:\vita\emmc.img
vitaemu-fw stage0 --console D:\vita\console1 --image D:\vita\emmc.img --out second_loader.bin
```

**Your own kit's identity.** `console import D:\vita\console2 D:\vita\backup` makes a console with the ConsoleID, OpenPSID
and, if there is one, the QA token of your own development kit. The backup is a folder with the `output.cfg` and `nvs.bin` that
[psp2etoi](https://github.com/SKGleba/psp2etoi) wrote on the kit. Install the firmware afterwards as above. Only kits with a
PDEL-1000's board are taken. Sony's loader checks the token itself: none is made or changed here, and one that belongs to
another console is refused. The new console's keys are generated, like any other's. It gets `--network internet`
only with `--network-imported` as well, because the real kit has the same identity. PlayStation Network's names are refused for it
as for every console. Do not pass its folder on.

**A memory card.** Photos, Music and others need one. There are two ways to have it; use one of them.

*An SD card in the slot.* The card is a file with all of its sectors. Make an empty one (here 32 GB, which takes
room on the PC only as it fills up), and start with it:

```powershell
$null = New-Item D:\vita\card.img; fsutil sparse setflag D:\vita\card.img; fsutil file seteof D:\vita\card.img 34359738368
.\vitaemu run --console D:\vita\console1 --image D:\vita\emmc.img --window --keep-writes --sd-card D:\vita\card.img
```

The console offers to format it, restarts, and from then on it is the memory card, `ux0:`. It does the same with
an image of a real SD card that no Vita has formatted, and all that was on it is lost, as with any new card. The file
can have up to 2 TB. A folder in place of the file works too, and then needs no formatting: what is in it is on the card,
and with `--keep-writes` what the console writes lands there. Sony's driver for the slot asks each card for a proof that only Sony's cards have. With
`--sd-card`, and only then, the emulator leaves that question out in the running console's memory (firmware 3.65 and
4.00, tried with 3.65); its storage does not change ([STANDINS](docs/STANDINS.md), 375).

*A card inside the console.* A partition of its own eMMC is its memory card, as in the consoles with built-in storage. The
console sees to that by itself: as it first starts with no card in the slot it turns this one on and restarts, and a card that is
put in the slot later takes its place, with another restart. A console that was installed with an older VitaEMU does not:
there `console card D:\vita\console1 on` turns it on, and `off` makes room for a card in the slot.

`vitaemu-fw put holiday.mp4 video/holiday.mp4 --image D:\vita\emmc.img` copies a file onto the card inside the console,
while the console is not running (pictures to `picture/`, music to `music/`). Videos does not list
a file that arrived this way, not even after Safe Mode has rebuilt the database: it shows what Content
Manager brought from a PC.

**Updating the console.** Sony's own updater runs in the console as it does in a real one. With a card inside the console
and the console not running, put the update on it: `vitaemu-fw put PSP2UPDAT.PUP PSP2/UPDATE/PSP2UPDAT.PUP --image D:\vita\emmc.img`.
Start the console with `--window --keep-writes`, and choose Settings, System Update, "Update Using Storage Media". It asks you to
accept Sony's licence agreement, restarts, installs for a minute or two, and restarts again. It takes an update of
the version that is installed as well. Tried with the 3.65 update for kits.

**From a PC.** Make a folder with `Music`, `Photos` and `Videos` in it, start the console with
`--window --usb D:\vita\media`, press `U` on the home screen, and open Content Manager (second page) and its
"Copy Content". Choose the PC and the USB cable, then the direction: copying works both ways, and what the console sends
lands in the same folders. MP3, AAC and WAV sound, MP4 films and JPEG and PNG pictures are offered as they are. Nothing is
converted. Every folder inside shows up in the top list, however deep it lies, and files beside folders in one named
like the kind. To copy a whole folder, open it and use "Select All". Games, saved data and accounts are not handled.
While a PC is connected the console stays awake.

**Network.** This needs a kit in development mode, as `console new` makes them without `--release`: the others do not offer the
adapter. `vitaemu-fw console mode D:\vita\console1 development` puts one of them into it, among them those made before 2026-12-24 with
`--dip 32`; the console must not be running, nor sleep in a file of `--resume`, which is to be deleted first. Start it with `--window --network internet --keep-writes`. Once: open Settings, Network, Wi-Fi Settings, scroll to the
end, "Save Access Point Manually", choose "USB Ethernet", and tick "Wi-Fi" on the page behind. "Connect" there stays grey, because the
console has no Wi-Fi chip; open the Browser instead, and it connects. From then on the console connects by itself as it
starts, and shows the sign of a wired network in the bar at the top. Pages have to be ones a browser of its age can show.
More in [network.md](docs/hardware/network.md). A console from a shop has [its own way](docs/retail-handheld.md#a-network).

`console new` writes a directory (it never overwrites one; on Windows, do not name it
`con`):

| File | Contents |
|---|---|
| `console.json` | format, installed firmware, and which parts are generated or missing |
| `keyring.bin` | the console's own key slots, random |
| `idstorage.bin` | the idstorage partition |
| `nvs.bin` | the syscon's storage |
| `scratchpad.bin` | the syscon's scratchpad |
| `clock.bin` | the time of the syscon's clock, and of the PC when it was kept |
| `cp.bin` | the version of the program that the last update had for the kit's communication processor |
| `syscon_update.bin` | the syscon's firmware as the update has it, encrypted; written by `install` |
| `motion_flash.bin` | the motion sensor chip's flash: its program from the update, not encrypted, and calibration made by VitaEMU; written by `install` |
| `smi_key.der` | the key the console signs its own SMI leaf with |

`--seed` makes the console reproducible, for tests. `--dip <n>` turns DIP switch `n`
(128-255) on and may be given several times. The switches are bits of `scratchpad.bin`, where `second_loader` reads them
([docs/boot/kbl-param.md](docs/boot/kbl-param.md), "DIP switches"). 0-95 are written by the
kit's communication processor as the console is switched on, the PC's time among them; 96-127 are the ASLR seed, which
the loader draws itself.

**The home screen.** A console as made is a development kit in development mode, and reaches the home screen
with the kit's "DevMode" mark: the debug channel to the kit's communication processor is modelled, with no PC at its
other end ([docs/hardware/debug-sdio.md](docs/hardware/debug-sdio.md)). `--release` makes a console in release mode,
which starts none of the kit's debug modules.

**As a PlayStation TV.** `console new --dip 152`, without `--release`, makes a kit that does as a PS TV: its firmware asks for a
LAN cable (`--network`), offers Standby and Power Off, and leaves out what a PS TV cannot do. Such a kit hears wireless
controllers and not its own buttons or touchscreen, so VitaEMU presses for it the way a PC can press a kit's buttons: the keys, a
controller at the PC and `--input` work as ever, but nothing can be touched. On the home screen press the PS button (`H`) first. With `--hdmi`
the window begins with the monitor's picture, where a PS TV shows it. With `--kit-port` it is the PC there that would have to press
([docs/hardware/debug-sdio.md](docs/hardware/debug-sdio.md), "A controller on the PC").

A console installed before VitaEMU had the motion sensor chip has no `motion_flash.bin`.
`vitaemu-fw console motion` gives it one without touching its storage.

Consoles are format 2. One made by an earlier build (format 1) is refused: create a new
one and install again. `install` works only with a `second_loader` build it knows
(those of the two 3.65 updates for kits so far), because part of the console's data is derived from constants in
that loader.

`install` personalises both loaders for that console and lays the update out as an eMMC:
idstorage, two boot partitions, two os0, vs0, sa0, and the user partitions, formatted and
empty (3.5 GiB, of which about 240 MiB take up space). It then does what the updater does after
writing vs0: adds the files of the `vs0_tarpatch` archive for handhelds as the `vs0_chmod` list for
them says. What is left on the storage is what Sony's own updater leaves: the two were compared
([docs/boot/snvs.md](docs/boot/snvs.md), [docs/STANDINS.md](docs/STANDINS.md) 12 and 14). With `--overlay` no image is written: the storage is rebuilt
from the PUP each time and only later changes go to the overlay file, which is tied to
that PUP and console; those additions are the first of them.

A console installed before `install` added them (the Panorama camera app crashes there) gets them
with `vitaemu-fw patch PSP2UPDAT.PUP --console D:\vita\console1 --image D:\vita\emmc.img` (or
`--overlay <file>`), while it is not running. It changes nothing else.

`stage0` does what the boot ROM does: reads the loader from where the master block
says, removes the console's layer, checks the header's HMAC against its RSA signature,
checks the body's HMAC, and decrypts. Each failure names its step. Another console's
storage fails at the signature step.

The image is in the format sceutils' `emmc_extract.py` reads. Checked by hand on the
3.65 TOOL update (2026-12-21): it lists the 13 partitions, and the extracted os0, vs0,
sa0 and idstorage match what was installed.

`unpack` writes the same layout as sceutils:

| Directory | Contents |
|---|---|
| `PUP/` | every entry of the package, as stored |
| `PUP_dec/` | decrypted package segments, and payload images (`os0.bin`, `vs0.bin`, `sa0.bin`, `boot_slb2-00.bin`, ...) |
| `SLB2/` | the files of the boot partition |
| `SLB2_dec/` | `second_loader.bin` and `secure_kernel.bin` (from the `.enc` images), and the segments of `kernel_boot_loader.self` and `prog_rvk.srvk` |

Not done yet: converting SELFs to ELFs, unpacking ARZL data, extracting the FAT images
to files, and installing firmware for the other chips on the board (those packages are
listed as skipped).

## vitaemu-kit

```
vitaemu-kit console --port <n> [--log <file>]
vitaemu-kit run --port <n> --dir <folder> [--write] host0:/eboot.bin [arguments]
```

The PC's end of an emulated development kit: start `vitaemu run ... --kit-port 8550` in one window and `vitaemu-kit console --port 8550` in
another. It shows what the kernel and the programs print, each line with the core or process that wrote it, and stays when the
emulator is started again. The console has to be in development mode, as `console new` makes it. The port takes connections
from this PC only.

`run` gives the kit a folder of the PC as `host0:` and asks it to start a program there. **The kit refuses homebrew**, because it
is not activated, and the tool says so; that check is the firmware's own and stays. Details, and the packets: [docs/kit.md](docs/kit.md).

## Tests

```powershell
ctest --test-dir build -C Release --output-on-failure
```

`TEST(name) { ... }` in a file of `tests` is all that a new test needs; `vitaemu_tests <name>` runs one by hand and
`vitaemu_tests --list` names them all.

Tests on Sony's files compare the tool's output with an existing sceutils extraction and
run the real update through install and stage 0. They run when these are set, and are
skipped otherwise:

- `VITAEMU_KEYS`: the key directory above
- `VITAEMU_FW_365`: a folder holding `PSP2UPDAT.PUP` and its sceutils output (`PUP`, `PUP_dec`, `SLB2`, `SLB2_dec`, `tools_py3`)
- `VITAEMU_FW_365_CEX`: a folder holding the `PSP2UPDAT.PUP` of the consumer firmware for kits
- `VITAEMU_FW_400`: a folder holding a raw `slb2` image with `extracted\slb2`, `decrypted\slb2` and `tools_py3`

## Style

All code here is meant to be idiomatic: C++20 in the C++ files, and the usual ways of Python, CMake and the shells in the
others. `.clang-format` settles the layout and `.clang-tidy` says what is checked (both for version 19 or later; Visual Studio
brings them). Python files are formatted with `black -l 120`.

```powershell
clang-format -i src/path/file.cpp
clang-tidy -p build src/path/file.cpp
```

clang-tidy wants a `compile_commands.json`, which CMake writes for the Ninja generator with
`-DCMAKE_EXPORT_COMPILE_COMMANDS=ON`. A `NOLINT` names its check and says why. `git config blame.ignoreRevsFile
.git-blame-ignore-revs` keeps the commits that only changed the layout out of `git blame`.

## Documents

- [docs/STANDINS.md](docs/STANDINS.md): every assumption, model and generated value, and what would replace it.
- [docs/boot](docs/boot) and [docs/hardware](docs/hardware): what each stage of the boot and each chip does.
- [docs/translators.md](docs/translators.md): which processors are translated for the PC, how, and how that is checked.
- [docs/superpowers](docs/superpowers): the designs and plans, a pair for each stage.
- [Research](Research): notes, and pages of the henkaku wiki, included with its owner's permission.

VitaEMU is not connected with Sony. PlayStation and PS Vita are trademarks of Sony Interactive
Entertainment; the pictures above show its firmware running.

## Licence

VitaEMU is licensed under the GNU General Public License, version 2 only: see
[LICENSE](LICENSE). The reason is the ARM cores: they are run by
[Unicorn](https://github.com/unicorn-engine/unicorn) (QEMU's translator), which is
GPL-2.0 and is linked into the programs. Code ported from other projects and what is
fetched at build time are listed, with their licences, in
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

## Reference material

The PS Vita:

- [HENkaku wiki](https://wiki.henkaku.xyz/vita/Main_Page): the console's hardware, boot chain and kernel.
- [PS Vita Developer wiki](https://www.psdevwiki.com/vita/): boards, chips and keys.
- [psp2](https://github.com/shoui520/psp2): an AI-assisted reconstruction of the firmware's source.
- [sceutils](https://github.com/TeamMolecule/sceutils): unpacks and decrypts firmware.
- [mepulator](https://github.com/ProximaV/mepulator): an emulator of the security processor, and [rl78prox](https://github.com/ProximaV/rl78prox): the syscon's processor for IDA Pro.
- [zeliboba](https://github.com/emu-russia/zeliboba) and [Vita3K](https://github.com/Vita3K/Vita3K): other PS Vita emulators.
- [vita-headers](https://github.com/vitasdk/vita-headers) and the [VitaSDK documentation](https://docs.vitasdk.org/): the system's functions and types.

The PSP inside it:

- [PPSSPP's pages on the PSP's hardware](https://www.ppsspp.org/docs/psp-hardware/) and its [source](https://github.com/hrydgard/ppsspp): how its processor and graphics behave to the clock and to the bit.
- [vfpu-docs](https://pspdev.github.io/vfpu-docs/): its vector unit. [uofw](https://github.com/uofw/uofw): its kernel.

Processors and formats:

- Arm: [Cortex-A9](https://support.arm.com/documentation/100511/latest/), [Cortex-A9 MPCore](https://support.arm.com/documentation/100486/latest/) and [L2C-310 cache controller](https://support.arm.com/documentation/ddi0246/latest/) reference manuals.
- Renesas: [78K0R instruction manual](https://www.renesas.com/en/document/mas/78k0r-microcontrollers-instructions), for the syscon.
- [GNU binutils and GDB](https://sourceware.org/binutils/): descriptions of the MeP and RL78 instruction sets.
- [ITU-T H.264](https://www.itu.int/rec/T-REC-H.264): the video standard.
- [Unicorn](https://github.com/unicorn-engine/unicorn) and [QEMU](https://www.qemu.org/docs/master/): the translator that runs the ARM cores.

What each part of VitaEMU was built from is named in its page under [docs/hardware](docs/hardware) and [docs/boot](docs/boot).
