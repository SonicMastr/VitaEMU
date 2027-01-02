# Consoles from a shop, with 3.74

Sony's update for shop consoles (3.74, build 571880) starts on an emulated PCH-1004, goes through its first setup
to the home screen, switches off, and starts again as it was left. So does an emulated PS TV ([below](#a-ps-tv)). This page says how, what was
needed for it, and what does not work. It was written on macOS ARM64; what was tried on Windows is [at the end](#on-windows).

## Build

For Windows see the [README](../README.md#build). On a Mac with Apple Silicon, with CMake, Ninja, Git and the Xcode command line tools, from the repository's root:

```sh
tools/mac-build.sh
ctest --test-dir build-mac-arm64 -j6
```

Once there is a console, a faster `vitaemu` can be made with what a run of it shows, which takes some minutes:

```sh
tools/mac-fast-build.sh --console <dir>/console --image <dir>/emmc.img --retail-handheld --window --seconds 90
```

It opens a window. What is done there meanwhile, an application for instance, is what the program gets faster at. The console stays as
it was.

## Three packages

Sony has a shop console's software in three packages, all named in the
[update list](http://feu01.psp2.update.playstation.net/update/psp2/list/eu/psp2-updatelist.xml). The MD5 of each is in its URL.

| Package | Holds | In `../vitaemu-build`, or where `VITAEMU_DATA` says |
|---|---|---|
| the update | the loaders, os0, vs0, the syscon's firmware | `PSVUPDAT.PUP` |
| `systemdata` | sa0: the fonts and dictionaries | `sony/systemdata/PSP2UPDAT.PUP` |
| `preinst` | pd0: what a factory puts on it | `sony/preinst/PSP2UPDAT.PUP` |

Without sa0 the shell shows an error without any text.

## Run

```sh
VITAEMU_KEYS=<key directory> tools/run-retail.sh
```

The first time it makes the console and installs all three, then it opens the window. What the console saves is kept. By hand, and on Windows:

```sh
vitaemu-fw console new <dir>/console --retail
vitaemu-fw console card <dir>/console on
vitaemu-fw install PSVUPDAT.PUP --console <dir>/console --image <dir>/emmc.img --system-data <systemdata PUP> --preinst <preinst PUP>
vitaemu run --console <dir>/console --image <dir>/emmc.img --retail-handheld --window --keep-writes
```

The keys are those of the README, by their places on the keyboard, and the mouse is a finger. A second finger comes with Option,
not Ctrl; Shift is the pad on the back. Cmd and Q, or closing the window, ends the run. To switch the console off, hold `P` until it asks. The
lock screen goes dark when nobody touches it for some seconds, and the console then sleeps: `P` brings it back. A first setup that is
broken off begins again at the next start. Controllers that macOS knows work beside the keys;
this has not been tried with a real one.

**A keyboard.** `--wifi --bluetooth-keyboard`: once, Settings, Devices, Bluetooth Devices, and a touch on `VitaEMU Keyboard`; the number that the console
may show need not be typed. From then on Ctrl and K (Cmd and K on a Mac) gives it the PC's keys, and back to the console's; the title says so. The first key after a start
makes the link and may be lost. With `--input`: `9400 type info.cern.ch`, `9500 key enter`.

## Sleep

A short press on `P` darkens the panel, and 15 s later on the machine's clock the console sleeps with only its memory powered. `P` wakes it.
Tried with 3.74: a wake from the dark panel, two whole sleeps in one run with the home screen used after each, and one that was kept with
`--resume <file>` and woken by the next run. `run-retail.sh --resume <file>` does the last; treat that file like the keys.

## What is different from a kit

* **Identity.** `console new --retail` gives product code `0x0105` (Europe) and the product type of a PCH-1004. With a kit's code the
  retail firmware says that the kit is expired, and SKBL forces development mode where no communication processor has set the switches: the kernel
  then panics after `SceKernelModulemgr`.
* **System controller.** The update has no firmware for the kit's board `0x00416000`, but one for the first handhelds' `0x00406000`. It
  runs on the same emulated chip. Seen in that firmware:

  | | Kit | Handheld |
  |---|---|---|
  | Charger on I2C | `0xA4`, registers from `0xA0` | `0xA8`, the same registers from 0 |
  | Battery gauge | `0xA4` | `0xAA` (it tries `0x16` if nobody answers) |
  | NVS journal | 4 data blocks, changes from block 8, own records at `0xF40` | 3 data blocks, changes from block 6, own records at `0xB60` |
  | Watchdog, `WDTE` | off | on, 4.4 s, fed with `0xAC` ([ernie.md](hardware/ernie.md#the-board)) |
  | Off, waiting for the button | `HALT` between ticks | `STOP`, its timers standing still |

* **Memory.** `--retail-handheld` is `--retail-memory` without the kit's debug links. The second memory controller stays in its reset
  (pervasive `0x1164`), which the kernel looks at before it uses it, as it does when it switches off.

`--syscon model` starts it too, but the model has no buttons or touch.

## A network

`--network test|internet` with `--retail-network` puts a kit's USB network adapter into the connector and has the console use it. 3.74 has the
drivers for both adapters and starts them, but on a shop console they leave at once: SMSC's unless the board's number has bit
`0x80`, Realtek's if the console is no PS TV. The option takes that one jump out of each, in memory and before they start; the
storage stays as it is. The kernel then has its interface, `eth0`.

An address is asked for only with a saved connection, and Settings offers none for the adapter here. The tool saves it. The console has to have
been started once before and must not be running, nor sleep in a file of `--resume`, which is to be deleted first:

```sh
vitaemu-fw wired on --image <dir>/emmc.img
vitaemu run --console <dir>/console --image <dir>/emmc.img --retail-handheld --window --keep-writes --network internet --retail-network
```

From then on the console connects by itself as it starts, and shows the sign of a wired network at the top. `wired off` deletes the connection.
What it writes is in [network.md](hardware/network.md#a-saved-connection). Seen with 3.74 and both adapters: an address, and in the Browser
the test host's page and `http://info.cern.ch/`; with SMSC's also a second start. "Internet Connection Test" in Settings stays grey, as on a kit.

**Wi-Fi.** `--network test|internet --wifi`, without `--retail-network`, needs no saved connection: Settings, Network, Wi-Fi Settings shows the
access point `VitaEMU`, and a touch joins it. It joins again by itself as it starts and wakes, and after Wi-Fi was off
as soon as an application wants the network. `--wifi-password <text>` gives the access point a password (WPA2): make one up, for other programs of the PC see it. A PS TV has it under Settings, Network, Internet Connection Settings. "Internet Connection Test" gets an address there and then fails (`NW-9741-1`), for the names of PlayStation Network are refused. [What the chip does and does not](hardware/network.md#wi-fi).

## A PS TV

```sh
vitaemu-fw console new <dir>/console --retail-tv
vitaemu run --console <dir>/console --image <dir>/emmc.img --retail-tv --pretend-hdcp --window --keep-writes
```

The card and the installation are as above. The keys' page needs the heading `Ernie Update AES128CBC Key 0x70/0x72 (PSTV)`. The same update
has all that a PS TV needs: its syscon's firmware, additions of its own for vs0, and `os0:psp2config_dolce.skprx`, its own list of what the
kernel starts. **It starts, its first setup can be gone through and is kept, and it comes to its home screen**, with
[a DualShock 3](hardware/usb.md#a-ps-tvs-controller) that is always in its USB socket and has the keys, the PC's own controller and `--input`. The
power button puts it to sleep and wakes it, with controller and network. The console asks the monitor for HDCP, which there is none of here, and without it keeps the picture off:
`--pretend-hdcp` makes the answer up ([hdmi.md](hardware/hdmi.md#the-monitor)).

* **Network.** `--network test|internet` is all it takes: with Realtek's adapter, the default here, the console asks for an address by itself, with
  no saved connection and its drivers as they are. Seen: the address, the sign of a wired network, and the test host's page in the Browser.
  `internet` was not tried. SMSC's adapter does nothing: that driver leaves on a PS TV too.
* **Identity.** The kernel takes a console for a PS TV by bit 9 of the product sub code (`STANDINS.md`, 409), the kernel's loader by the syscon's
  board. If only the second is right, the kernel gets a PS TV's 32 MiB for itself (a handheld has 36) and starts a handheld's modules in it: there is
  no room for them, and it restarts for ever.
* **System controller.** [Its button](hardware/ernie.md#the-board) and [its thermometer](hardware/board-power.md). It has no touch panels, and its NVS
  journal is laid out like a handheld's.

## Its applications

`tools/try-apps.py tv|handheld --console <dir> --image <file> --out <new dir>` opens each application of the home screen in a run of its own, writes
nothing to the console, and puts all pictures on one sheet; a person says whether they are right. With 3.74 and the test network all 16 of a PS TV and
all 18 of a handheld come to their first screen (2026-12-28). PS Store and the calendar say there that they find no server (`NW-9741-1`), as that network
knows none; Friends, Messages and Party ask for an account. What comes after the first screen was
tried on the PS TV for four: the Browser showed `http://info.cern.ch/` (`--network internet`), and Music, Photos and Videos played an MP3, a
JPEG and an H.264 film.

Those files were copied with `vitaemu-fw put` (`music/`, `picture/`, `video/`), and the applications list them only after the database was
rebuilt in Safe Mode. The README says that Videos does not list such a file even then; on this PS TV with 3.74 it did.

**Safe Mode.** Switch the console off, then hold the power button for about 7 s (PS TV; it shows in 480p and the controller works), or start
with power, R and PS held for 9 s (handheld). With `--input`, for the latter: `0 press power`, `0 press ps`, `0 press r`, and their `release` at 9000.
Option 2 rebuilds the database, and needs `--keep-writes`. Options 3 and 4 erase.

## On Windows

Tried on Windows 11, x86-64 (2026-12-28), with both consoles as they are made above: the three packages install in 9 s, the first setup can be gone
through and is kept, and `tools/try-apps.py` brings all 16 applications of the PS TV and all 18 of the handheld to their first screen. Sleep and wake,
also with `--resume` from one run to the next, the handheld's switching off, and the address on the test network of both work as well. On a Ryzen 9 7950X
a second at the home screen takes 0.8 to 1.1 s. Not tried: a real game controller.

`tools/run-retail.sh` is for a Mac; on Windows give the commands above by hand, in `build\Release`.

## What does not work

* **Speed.** Measured on an M1 Pro with a fast build, a window, and another program using a core: a second takes 0.7 on the
  home screen and 0.5 to 0.97 in the welcome application, its animations included. Two seconds take longer: one while the console
  starts (1.15), and the one in which that application is loaded (1.3). The ordinary build takes about a tenth more.
* The motion sensors: the retail update has no firmware for their chip.
* What the README names for kits: Wi-Fi without `--wifi`, PlayStation Network, Sony's memory cards, games.
* One test fails on macOS, `drfp_stays_inside`: it makes a file whose name the file system does not take.
