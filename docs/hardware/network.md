# The network: a USB adapter and the router behind it

A development kit gets a wired network through its multi connector: a USB Ethernet adapter there makes USB port 2 a host.
The 3.65 update for kits has drivers for two adapters, SMSC's LAN9500 and Realtek's RTL8152; VitaEMU
has both. `--network-adapter realtek` takes the second, and SMSC's is the default except for a PS TV.
The Wi-Fi chip is not there unless `--wifi` puts [a made-up one](#wi-fi) in: the real one runs firmware that the kernel sends it on top of a ROM nobody has published. It is [begun](radio.md). The design with
the ways that were compared is `docs/superpowers/specs/2026-12-24-network-design.md`.

```
kernel's driver - EHCI lists - adapter - NetLink - router - the test host
                                                          - sockets of this PC (--network internet)
                                         or a recording (--network <file>)
```

| Part | Where |
|---|---|
| The connector: P2.0 of the syscon at 0, converter channel 11 at 0 | `src/hw/syscon/ernie_board.cpp` |
| USB host controllers and their lists | `src/hw/usb/host_ports.*`, `ehci_lists.*`; [usb.md](usb.md) |
| What the two adapters have in common | `src/hw/usb/net_adapter.*` |
| SMSC's, and Realtek's | `src/hw/usb/lan9500.*`, `rtl8152.*` |
| What a cable's end is to the adapter | `src/hw/usb/net_link.h` |
| The router: ARP, DHCP, ICMP, fragments, the gateway's name service | `src/host/net/router.*`, `packets.*` |
| TCP; UDP and names to the outside | `router_tcp.*`, `router_udp.*` |
| Which names are refused | `name_filter.cpp` |
| Sockets, and which addresses are refused | `outside.*` |
| Recording and playing back | `net_record.*` |
| One plug at a time in the connector | `src/machine/plugs.*` |

## What the firmware does

- The kernel finds the adapter as soon as its USB server starts, resets the port, gives it an address and starts its driver.
  It reads the hardware address from the adapter's EEPROM. VitaEMU puts one there that belongs to nobody (locally
  administered), made from the console's own secrets, so each console keeps its own.
- An address is asked for only when a connection profile is started. The kit's Settings have one for the adapter, "USB Ethernet",
  behind the entry for saving an access point by hand; a console in release mode (`console new --release`) does not show it until `vitaemu-fw console mode` changes that. "Connect" in Settings and the connection test stay grey: before they look
  at any profile they ask the Wi-Fi driver for its state, and it has no chip. An application that wants the network starts
  the saved profile all the same: the Browser does. From then on the console connects by itself as it starts.
- It then asks for two names of PlayStation Network. They are refused, and it goes on without.
- A sleep takes the power from the port. Waking up it finds the adapter again and asks for a new lease.
  The same with the adapter behind the hub, and when it was out and in again during the sleep.
- An adapter that is pulled out and put back while the console is awake gets no address by itself. The kernel starts it, and
  the next application that wants the network, such as the Browser, has it ask.

## A saved connection

Settings keeps connections in vd0's registry, whose format is the PSP's but for the check sum. `src/console/registry.cpp` reads it, and
`vitaemu-fw wired on` saves the adapter's connection there, for a console whose Settings do not offer it.

| `system.ireg` | |
|---|---|
| `0x08`, 20 bytes | SHA-1 of the file, with zeros here |
| from `0xBC` | 1024 records of 60 bytes, one for each category: an address left over from the firmware's memory (4, another one on each console), its parent's record (2), its own (2; `0xFFFF` in a record that is not used, and the first digit as a character in a category whose name is a number), 2 bytes, keys (2), blocks (2), its name (28), and from byte 44 its blocks (2 each) |

`system.dreg` has blocks of 512 bytes in lines of 32. The first line of a category is its header. Its check sum, 4 bytes at 14, is made of the SHA-1 of all
its blocks, with zeros in the sum's place: each byte is the exclusive or of five of the hash's that follow each other. A key's line
has its kind (1 category, 2 number, 3 text, 4 bytes), its name (27), and the number, or the size (2), the lines and the first line of a text.

Connections are `/CONFIG/NET/01` to `30`. In `COMMON`, `conf_flag` 1 says that there is one, and `device` 1 that it is Ethernet's; with
0, 2 or 3 the console asks for no address. `/CONFIG/NET/ETH` is another one, probably PS TV's:
a PS TV asks for an address over Realtek's adapter with no connection saved.

## SMSC's adapter: LAN9500

Registers go over vendor requests (`0xA0` writes, `0xA1` reads, 4 bytes, the register in the index). Frames go over bulk
pipes 1 (to the console) and 2. Register names, offsets and bits are from the public register list of this chip; the
driver decides which matter. An unknown register, request or bit stops the run.

| | In front | Behind |
|---|---|---|
| Frame to the chip | 8 bytes: length with first and last piece marked, length again | the next begins at a multiple of 4 |
| Frame from the chip | status word with the length, 2 empty bytes | check sequence (4), and with the receive checksum on 2 more; the length counts both |

With `--usb-hub` a USB 1.1 hub is between the console and the adapter, which then runs at full speed, 12 Mbit/s, over the OHCI controller
([usb.md](usb.md)).

Resets, the PHY and the EEPROM answer at once. With `--device-times` the link comes up only once the two ends have agreed on it, 84 ms
after the cable goes in and 1.3 s after the chip begins anew, as IEEE 802.3 (clause 28) has it. Received frames wait in a queue of 20 KB; what does not fit is lost, as on the
real chip.

## Realtek's adapter: RTL8152

The registers, their order and the frame headers are what the driver uses (`usb_ether_rtl.skprx` of 3.65). Names are the usual public ones;
the descriptors are a real adapter's as published on the web. An unknown register, bit or request stops the run.

One vendor request (5) reads and writes both register spaces. The address is in its value, and the index says the rest:

| Index | |
|---|---|
| Bit 8 | 1: the network side's registers (PLA); 0: the USB side's |
| Bits 3:0 | the bytes written in the first word |
| Bits 7:4 | the bytes written in the last word. With one word these are 0 or the same as bits 3:0 |

| Register | What the model does with it |
|---|---|
| PLA `C000` | the hardware address |
| `C010`, `CD00` | which frames are let in: all, its own, multicast by a table of 64 bits (each half with its bytes turned round), broadcast |
| `C016` | the longest frame received |
| `DE00` | the PHY: register number and data; bit 31 is 1 as long as a write lasts and 0 as long as a read does |
| `E612` | the revision |
| `E813` | reset, receive, send |
| `E858` bit 19 | a gate: received frames stay in the chip |
| `E84F` bit 7 | the chip has the frames for itself while the console sleeps |
| USB `D40C` | how full a transfer to the console gets before it ends |
| `F800` to `FC37` in both | memory for a patch, and where it takes hold |
| the others | storage: thresholds, wake-up, low power |

| | In front | Behind |
|---|---|---|
| Frame to the chip | 8 bytes: length with first and last piece marked, then options, always 0 | the next begins at a multiple of 4 |
| Frame from the chip | 24 bytes: length with the check sequence, bit 18 broadcast, bit 20 multicast; five more words, 0 here | check sequence (4); the next begins at a multiple of 8 |

The driver knows two revisions. For the older one it loads a patch into the network side's processor; the model is the
later one, which gets none. The USB side has a patch for some kits, whatever the revision is; the consoles tried here did not
load it. The model would keep it and say in the log (`--trace net`) that it is loaded, no more: it has no such processor, so
nothing would show whether the patch does its work.

The driver hashes the first address of a multicast list again for every other one, so the console hears only that group. This is the
firmware's own mistake, and the adapter does as it is told.

## The router

`10.86.0.0/24`: the gateway is `.1`, the console gets `.2`, and the test host `test.vitaemu` is `.80`. That one answers ping, UDP on
port 7 and a page on port 80. Every answer comes 200 us of the machine's time after its question. A router drops what it
cannot use; each kind of dropped thing is named once in the log, so nothing is silent.

TCP connections end in the router and are opened again outside, so the console sees its own quick network and the
far end sees the PC. The console's SYN is answered when the outside is connected, refused when that is refused, and not
at all when nobody answers there. When the far end resets, the console first gets what had come before.

**What cannot be reached** with `--network internet`:

| | |
|---|---|
| This PC, by any of its addresses | always refused |
| Link-local, multicast and reserved addresses | always refused |
| Private addresses: the home network | refused without `--network-lan` |
| Names of PlayStation Network and Sony's console services | the question is answered "refused". Nothing here signs in, answers in PSN's place or imitates it |

Addresses are looked at when a connection opens, after the name is known, so a name that points inside does not help.
Nobody outside can open a connection to the console.

## Repeatability

| Mode | The same run again? |
|---|---|
| no `--network` | yes, and as if this page did not exist |
| `test` | yes |
| `internet` | no: the PC's network and its clock decide |
| a recording | yes, to the last instruction |

The router looks at its sockets and timers once a millisecond of the machine's time, always, as long as the adapter is
in. A replay has the same ticks and sets each answer at the moment at which it was set then, so the processors' turns are the same
too. It compares every frame the console sends, bytes and moment, and the first difference stops the run. The console,
its storage, the input and `--cp-time` have to be the same as well.

A recording made with `internet` holds whatever passed: names, pages, passwords on pages without encryption.
Do not give it away.

## What was seen

With unmodified 3.65 firmware: an address by DHCP; the test host's page and `http://example.com/` in the Browser; both runs
again from their recordings with the same memory at the end; the adapter out and in; sleep and wake.
With Realtek's adapter: an address, the test host's page, that run again from its recording, out and in with the page loaded anew, sleep and wake.
The saved "USB Ethernet" profile serves both adapters.

Realtek's adapter behind a USB 1.1 hub is found and gets an address, but no page loads: the firmware's own drivers cannot use it there. The
adapter's driver asks for 16 KB at a time at any speed. For the OHCI controller the USB driver makes two transfers of 8 KB of that; a short frame
ends the first, which gives no interrupt, and the request is over only when the next frame ends the second. So each frame comes one frame late.
SMSC's driver asks for 0x1EC0 bytes at that speed, which is one transfer. The transfers were read from the memory of a running console
(`kernel_finds_realtek_hub`), and `vitaemu` refuses `--usb-hub` with `--network-adapter realtek`.

Assumptions are rows 218 to 227 and 274 to 279 of [STANDINS](../STANDINS.md).

## Wi-Fi

`--wifi` puts the chip on the third SD controller (`0xE0C10000`, interrupt 222) and the network of `--network` behind an access point. It is
a Marvell 88W878S, of the family that Linux's `mwifiex` calls SD8787; registers and messages are as there. Seen with 3.74's `SceSdif` and
`SceWlanBt`, on a handheld and as far as the orders on a PS TV:

* **Finding it.** The kernel first sends `CMD3`. A card that answers is taken for one that it knows from before, and it is asked no more; so the
  chip is silent until `CMD5`. Then the kernel reads the descriptions of the functions and wants vendor `0x02DF` with products `0x9119`
  (Wi-Fi, function 1) and `0x911A` (Bluetooth, function 2).
* **Its program.** The kernel waits for 9 in `0x30`, reads how much the chip wants from `0x40`, and writes that to the port, whose address is in
  `0x78`-`0x7A`: a header of 16 bytes (kind, address, size), then the size, 397,660 bytes in all. After kind 4 both functions have to show
  `0xFEDC` in `0x60`.
* **Registers.** The kernel reads the 40 bytes from 0 with the bit for one fixed address, and wants them one after the other all the same.
  Reading `0x03` ends the interrupt.
* **Orders.** Port 0 has orders and answers, ports 1 to 15 frames, in turn. The answer has the order's id with `0x8000`, its number, and 0 for
  success. At the start: `4D`, `03`, `A9`, `D9`, `E4`, `83`, `DF`, `8A`, `75`, `E0`. A search is `06`; to join, `E4`, `06`, `F7`, `12`, `D6`,
  `28` and `A4`, whose answer has to have 30 bytes, though the question has 32, or the console leaves again (`NW-3172-3`).
* **Frames.** They go up as they are: 24 bytes before them, kind 2, and no header of 802.2, which Linux would take off. Several can be sent at once
  (bit `0x1000` of the port's address), each from the beginning of a block of 256 bytes.

Seen: the network in Settings of a handheld and a PS TV, joined by a touch, an address, and in the Browser the test host's page and
`http://info.cern.ch/`. Not there: other consoles (ad hoc) and WEP, which the chip refuses, more than one access point, and Bluetooth devices
other than a keyboard. An order or a command that the chip does not know stops the run with its number.

* **A password.** With `--wifi-password` the search's answer has the bit for privacy and the element of WPA2 (RSN, CCMP, a common key). The kernel makes the
  key itself (PBKDF2) and gives it to the chip with order `C4` (elements 0, the name, and `0x0144`, 32 bytes) before `12`; the rest is the chip's
  work. If it is right the kernel is told with event `0x2B`; if not, the access point sends the console away, event `0x08` with reason 15, and
  Settings say that the WPA password may be wrong (`NW-3158-7`). `--trace` never shows the key.
* **Sleep.** The syscon takes the chip's supply and holds its reset ([pins](ernie.md)), before the console sleeps and for half a second as it wakes, so the
  program is sent again. Before that the kernel sends `93` and `E5`, and after the answer to `E5` it waits up to 20 s for the event `0x0B`, which it
  confirms with `E4`. Awake again, the console joins by itself: seen in Settings and with the Browser.
* **Bluetooth.** Commands and events are those of the standard, after 4 bytes. The length of what function 2 has to say is in `0x62` of its registers, shifted
  by what `0x63` has (4 here: a name has 261 bytes); with 0 there the kernel never reads it, and after waking applications stay at their first picture. The maker's own
  commands `FC5B`, `FC23` and `FC5A` want two answers: the standard one, or no other command is sent, and the maker's event (`FF`, packet type `0xFE`), or the kernel does not go on.
  Airplane mode waits for them. Without a keyboard, Settings, Devices, Bluetooth Devices searches and finds nobody.
* **A keyboard.** `--bluetooth-keyboard` puts one there (`src/hw/board/bluetooth_keyboard.*`). Seen on a handheld: it is found, paired by a touch, stays paired, and
  calls the console with the first key after a start; an address typed on it in the Browser, whose page came. The kernel pairs the old way, with a
  number (`0411`, `040C`, `040D`), asks SDP for the description, and wants the two channels of HID. After the link it sends the maker's `FC2B`, whose
  answer has to name the link again, or it waits for good; `FC1E` and `FC24` are taken as settings. A letter is a report of 8 bytes with number 1.
  Which letter a key is, is Settings' matter (External Keyboard).
* **Off and on.** After Wi-Fi is switched off and on in Settings, or airplane mode, the console does not join by itself: 190 s were waited after the former, 40 s after the latter. It does as
  soon as an application wants the network, the Browser for one; it joins unasked only as it starts and as it wakes. That is the
  firmware's way.
* **A PS TV** with the chip asks its controller for report `0xEF` too, for its Bluetooth is there then ([usb.md](usb.md)).
