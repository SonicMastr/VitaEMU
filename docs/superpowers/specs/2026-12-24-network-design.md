# A network for the console: a USB Ethernet adapter on the kit's connector

Date: 2026-12-24. Status: accepted with its proposed defaults (PSN refused, home network closed, wired only); section 15 has what was decided or found since.

Marks: **[code]** seen in VitaEMU. **[sum]** psp2's reconstruction does this; facts only, no text taken. **[wiki]** the copies in
`Research/wiki`. **[spec]** public standard (USB 2.0, EHCI, the IP family), from general knowledge, not re-read for this text.
**[sdk]** one line of the user's local SDK notes. **[guess]** ours to confirm.

Short names in psp2: `DR/` is `sys/internal/driver/src/`, `KE/` is `sys/internal/kernel/src/`, `ER/` is `NGP/ernie/app/`.

## Intent

The console's own Settings and Browser shall find a network. The firmware runs unmodified, on hardware it knows. Off by default.

Main decisions:
1. The device is an **SMSC LAN9500 USB Ethernet adapter in the multi connector**. This is how a PDEL-1000 gets a wired network.
2. The adapter is a chip model with registers. The EHCI controller of USB port 2 learns to walk its lists.
3. The syscon's own firmware finds the adapter by the connector's pins. We only change the pins.
4. Behind the adapter is our own router in user mode: DHCP, DNS relay, ICMP, UDP, TCP, over plain Winsock. No driver, no admin rights.
5. Two networks: `test` (nothing leaves the program, repeatable) and `internet` (real traffic, not repeatable, can be recorded).
6. PSN is out. The router refuses PSN's names unless the owner decides otherwise.

## 1. The three ways compared

| | A. Through the communication processor | B. The Wi-Fi chip | C. USB Ethernet adapter |
|---|---|---|---|
| Does the firmware use it for IP? | **No.** Debug protocols only | Yes, on every console | Yes, two drivers |
| Driver | `dbgsdio`, `deci4p_*` | `wlanbt`, `robin` | `usb_ether_smsc`, `usb_ether_rtl` |
| Firmware to upload | - | yes, from `wlanbt_robin_img_ax` | SMSC none, Realtek patches |
| Honest model possible? | nothing to model | only by imitating the chip's firmware | yes, registers and two pipes |
| Size without tests | - | 5,000 to 8,000 lines, uncertain [guess] | about 3,300 lines, half of them the router |
| The user sees | no change | Wi-Fi list, a made-up access point | a wired connection |
| Verdict | not a way | not now | **recommended** |

### A. The communication processor (CP)

- What drives it: `dbgsdio` and the `deci4p_*` modules. They are the debugger, the console text, the file server, the control link [sum].
- Exactly five places register a network interface with the kernel's IP stack `SceNetPs`: 3G (`bbmc`), Bluetooth (`bt`), Wi-Fi (`robin/wlan`),
  `usb_ether_rtl` and `usb_ether_smsc` [sum]. **None of the CP's drivers does.** So the CP gives the console no IP network.
- `net_ps_dev` in the kit's list looks like a network driver. It is not: it is `net_ps` with packet capture switched on [sum].
- What our model answers today: the CP's "network plug" is `--kit-port <n>`, a TCP port of this PC for `vitaemu-kit`. It carries DECI4P
  packets. Without it the CP says its connection is down [code, STANDINS 191]. That plug belongs to the CP, not to the console.
- The CP's boot loader has a driver for an SMSC LAN9118 wired chip [sum]. It serves the CP itself. We saw no bridge of IP frames to the
  console, but the CP's programs were not read to the end, so this half is **likely**, not proven. The console's half is proven.

So "the wired network of a PDEL-1000" is way C:

- "DevKit USB Ethernet adaptor" for the PCH-1000's multi connector: it pulls pins 11 and 12 to ground [wiki `udc.wiki`].
- The connector's reading with both pins at ground means "host mode enabled" [wiki `scesyscon.wiki`].
- USB Ethernet exists for development and test kits only. Wired and wireless are used one at a time [sdk].

### B. The Wi-Fi chip

| Fact | |
|---|---|
| "Robin", Marvell 88W878S, family SD8787, on SDIO controller 2 at `0xE0C10000` | [wiki `robin.wiki`] |
| Card identity: vendor `0x02DF`, products `0x911A` and `0x9119`. Wi-Fi and Bluetooth share the chip | [sum] `DR/robin/common/robin.c` |
| Its firmware is in the update: `os0:kd/wlanbt_robin_img_ax.skprx`. The driver has it unpacked by the secure loader and sends it in blocks | [sum] |
| The chip is ready when a scratch register reads `0xFEDC`. Up to 20 tries | [sum] |
| Then commands with id, size, number and result: scan, join, keys, power save, filters, aggregation | [sum] `DR/robin/wlan` |
| Size of the other side: driver 7,772 lines for Wi-Fi alone, Bluetooth about 20,000, the chip's own program about 116,000 | [sum], counted |
| Our SDIO side: the SD controller model knows eMMC commands only. An SDIO question gets no answer | [code] `src/hw/emmc/card.cpp` |

- **B1, answer the commands ourselves.** We would take Sony's upload, throw it away, and pretend to be it. That is not hardware any more. It
  replaces a firmware function, which the rules forbid. It also needs an invented access point, an invented WPA handshake and Bluetooth.
- **B2, run the chip's firmware.** Honest, but it needs an ARMv5 core, the chip's ROM (not in the update, no copy here) and an unknown radio
  and baseband. Not feasible today.

B is the only way for ad hoc play and for a console without a kit's adapter. It stays a later question. Nothing in this design blocks it.

**The owner's decision, 2027-01-01:** B1 is taken in as an option that is off by default (`--wifi`, pull request 40), named as a
stand-in (STANDINS 421), and a model of the chip itself, B2, is wanted beside it.

### C. USB Ethernet: which adapter

| | SMSC LAN9500 | Realtek RTL8152 |
|---|---|---|
| Driver in 3.65, loaded by the kit's start list | yes [sum] `KE/psp2config/vita/config/tool.txt` | yes [sum] |
| USB ids | `0424:9500`, `0424:9E00`, `054C:04C6` (Sony's) | `0BDA:8152`, `054C:08A5` (Sony's) |
| Driver's size | 1,425 lines | 1,942 lines and patches for the chip's processor |
| Firmware upload | none | yes |
| Registers used | about 27, and 6 of the PHY | many more |

SMSC wins: smaller, no upload, a public data sheet (Microchip DS00001875, "LAN950x"). We take the id `0424:9500`, the chip's own.
We do not claim to be Sony's product `054C:04C6`: nobody here has read a real one's descriptors.

Size of the choice: Realtek would cost about 500 lines more [guess] and its uploads would need a stand-in of their own.

## 2. How the firmware will find it

| Step | Who | What | Source |
|---|---|---|---|
| 1 | connector | pin goes to ground: syscon input P2.0 low, converter channel 11 reads 0 | [sum] `ER/multicn.c`, `ER/input.c` |
| 2 | syscon's firmware | two equal readings, then it tells the kernel "connector changed" | [sum] |
| 3 | `SceUsbServ` | asks with command `0x0103`. No bit of `0xFB00` set: port 2 becomes a host | [sum] `DR/usbserv` |
| 4 | `SceUsbServ` | ends the device controller, opens the PHY, sets GPIO 1 pin 3, starts the host, switches the kit's USB power on (`0x089C`) | [sum] |
| 5 | `SceUsbd` | port change, 100 ms, port reset 100 ms, 50 ms. Port enabled: a high-speed device | [sum] `DR/usbd/ehci.c` |
| 6 | `SceUsbd` | device descriptor (8 bytes, then 18), address, configuration (4 bytes, then all) | [sum] `usbd.c` |
| 7 | `SceUsbEtherSmsc` | configuration 1, interface 0, chip's start, MAC address, registers `eth0` | [sum] |
| 8 | same | PHY says "link up": the stack is told. Looks again every 3 s | [sum] |
| 9 | the shell's network service | takes the interface up and asks DHCP | [guess], see section 11 |

- Our board is not a PS TV (`0x10xxxx`), so the driver only registers and waits. It leaves the port to `SceUsbServ` [sum]. It starts because
  the console is a kit [sum].
- Steps 1 to 4 run at the kernel's start and again when the plug moves [sum]. So the plug can move during a run.
- **One connector, one plug.** The PC's cable (`--usb`) and the adapter cannot be in at the same time. This is true of the real kit too.

## 3. Devices

### 3.1 Connector and syscon

`ErnieBoard::set_controls` already moves pins and converter levels [code]. It learns one more thing:

| State | P2.0 | Channel 11 |
|---|---|---|
| nothing | 1 | `0x3FF` (as today) |
| PC's cable | as today | as today |
| Ethernet adapter | 0 | `0x000` |

- `Controls` gets `bool network_adapter`. `VitaMachine::set_controls` passes it on, as it does with `usb_cable`.
- Both plugs in at once is an error of the input file, with a message. The window refuses the second one and says so.
- `--syscon model` has no pins. `--network` together with it is an error at the start.

### 3.2 EHCI: walking the asynchronous list

Today `UsbHostPorts` has an empty port and walks nothing [code]. New: a port with a device, and the lists.

**Port.** `PORTSC` gets connect, connect change, enable, enable change, reset, line state J (`0x800`), owner, suspend, resume. The
driver writes the change bits back, waits, sets reset, waits, clears it, waits, and reads "enabled" [sum]. The model enables the port when
reset ends. The OHCI half stays empty: only a full-speed device would go there [sum].

**Structures** (public, EHCI 1.0 chapter 3 [spec]). What the driver makes of them [sum]:

| Structure | Used for | Model |
|---|---|---|
| Queue head | a halted head with the H bit, static anchors for bulk and control, a tail, one head per open pipe | walk the ring once per visit |
| Queue transfer descriptor | setup, data, status; bulk up to `0x5000` bytes | full: token, 5 pages, alternate next, toggle, error count |
| Periodic list, 256 entries | 511 static halted heads; one dummy iTD and siTD | stage 1: see below |
| iTD, siTD, split transactions, FSTN | cameras, hubs | an **active** one stops the run |

- The driver starts a transfer by writing the queue head in memory. No register is touched [sum]. So the model must look by itself.
- Unlinking uses the doorbell and waits for "async advance" [sum]. The model holds no copy of a queue head between visits, so it can answer
  at the next visit. Today it answers at once. That stays for an empty port.
- Errors: a stall sets halted and the error bit. Bad PID, bad length, page out of range: stop the run.
- The periodic list: the adapter's interrupt endpoint is not opened by this driver [sum]. The model reads the list only when a device has
  an interrupt pipe. An active entry found by a check once at the start of the list stops the run.
- Memory is reached through the ARM bus, as `Udc` does [code].

**When it looks.** While a device is enabled and the list runs:

| Situation | Next look |
|---|---|
| something moved in the last look | after one microframe, 125 us of machine time |
| nothing moved | after 1 ms |
| the router delivers a frame | at the next microframe |

At most 13 x 512 bytes per microframe pass, the limit of high-speed bulk [spec]. With no adapter the cost is zero: no event is armed.
The cost with one plugged in: 1,000 looks a second at rest, each a dozen words of memory. `--kit-port` already wakes as often [code].

### 3.3 The adapter: USB side

| | |
|---|---|
| Device | USB 2.0, high speed, 64 bytes on pipe 0, ids `0424:9500`, one configuration |
| Interface | one, class `0xFF` (the driver demands it [sum]) |
| Endpoint 1 | bulk IN, 512 bytes: received frames |
| Endpoint 2 | bulk OUT, 512 bytes: frames to send |
| Endpoint 3 | interrupt IN, 16 bytes, never read by this driver |
| Standard requests | get descriptor, set address, set configuration, set interface 0. Others: stop |
| Vendor requests | `0xA0` write and `0xA1` read a register: index is the register, 4 bytes [sum]. Others: stop |

String descriptors, power and device release number come from the data sheet [guess until read]. The driver looks at the ids, the class
and the endpoints only [sum].

### 3.4 The adapter: chip side

Every register the driver uses. "Storage" means kept and read back, and written down as a stand-in.

| Offset | Name | Model |
|---|---|---|
| `0x008` | INT_STS | receiver stopped (`0x10000`), write 1 to clear |
| `0x00C`, `0x010` | RX_CFG, TX_CFG | flush bits clear themselves; send on, stop |
| `0x014` | HW_CFG | light reset (8) clears itself; several frames in one transfer (`0x20`); empty answer (`0x1000`); 2 bytes in front of a frame (`0x400`) |
| `0x020` | PM_CTRL | PHY reset (`0x10`) clears itself. Sleep modes: stop |
| `0x024`, `0x028`, `0x02C` | LEDs, GPIO, flow control | storage |
| `0x030`, `0x034` | E2P_CMD, E2P_DATA | our EEPROM: a signature byte (`0xA5` [guess]), then the MAC address in bytes 1 to 6 [sum]; "loaded" bit; busy is always over |
| `0x038`, `0x06C` | burst limit, bulk-in delay | the limit is honoured; the delay is a stand-in |
| `0x068` | interrupt endpoint | storage |
| `0x100` | MAC_CR | receive, send, promiscuous, all multicast, perfect or hash filter |
| `0x104`, `0x108` | own address | used by the filter |
| `0x10C`, `0x110` | hash | used by the filter |
| `0x114`, `0x118` | MII | the PHY's registers 0, 1, 4, 5, `0x1D`, `0x1E`; others stop |
| `0x120` | VLAN | storage; a tagged frame is dropped by the router |
| `0x130` | checksum unit, written `0x10001` | receive half modelled, see below |
| all others | | stop the run |

**MAC address.** On a kit the driver reads it from the adapter's EEPROM, not from the console (IdStorage `0x119` is the PS TV's) [sum]. So it
is ours to choose: a locally administered address, made from the console's own random numbers when the console is created. It must not
look like a real maker's.

**Frames to the chip.** 8 bytes in front: word 0 = length, `0x2000` first, `0x1000` last; word 1 = length. The next one begins at a
multiple of 4 [sum]. A frame cut into pieces stops the run: this driver sends whole ones.

**Frames from the chip.** A status word (length in bits 16 to 29, error `0x8000`, broadcast `0x2000`, multicast `0x400`), 2 empty bytes, the
frame. The driver takes `length - 6` bytes as the frame and finds the next one at `(start + length + 9)` rounded down to 4 [sum].

The arithmetic tells what the length holds. Let F be the frame without its check sequence:

| Assumed length | Driver takes | Next one at | Chip has used | Fits? |
|---|---|---|---|---|
| F + 4 (check sequence) | F - 2: two bytes lost | right | 4 + 2 + F + 4 | no |
| **F + 6 (check sequence and a 2-byte checksum)** | **F** | **right for every F** | 4 + 2 + F + 6 | **yes** |

So the receive checksum unit, which the driver switches on, adds 2 bytes that count. This follows from the driver [sum]. The data sheet should say
the same. **Check it before stage 1.** The value of these 2 bytes is never read [sum]; we compute it as the data sheet says.

Frames shorter than 60 bytes from the router are filled with zeros, as a wire demands [spec].

A receive transfer ends with a short packet, when the burst limit is reached or the queue is empty. With an empty queue the chip answers
"not now", so the transfer stays open. That the bit `0x1000` means this is a [guess]. The driver has one receive buffer of
`0x4A00` bytes at high speed and rests 0.5 ms after each [sum]. The chip's queue is 20 KB [guess]. A full one drops frames and counts them.

## 4. Behind the adapter: the frame link

```
class NetLink {                       // src/hw/usb/net_link.h, no Winsock in it
    void send(ByteSpan frame);        // from the console
    std::function<void(ByteSpan)> on_frame;   // to the console
    void attached(Scheduler&); void detached();
};
```

The adapter knows only this. Three things implement it: the router, the replay file, and a test's own. The owner outlives a machine, as
`CpNetwork` does [code]: after sleep or restart the console is a new `VitaMachine`, but the router stays.

## 5. The router

One small network. Everything on it is ours:

| Address | Who |
|---|---|
| `10.86.0.0/24` | the network. Private range, rarely used at home. A PC's network with the same numbers is hidden from the console |
| `10.86.0.1` | gateway, DHCP and DNS server. Fixed locally administered MAC |
| `10.86.0.2` | the console, given by DHCP |

| Part | What it does |
|---|---|
| Ethernet, ARP | answers for the gateway. Other addresses: no answer |
| IPv4 | checks header and checksum. Joins fragments of UDP up to 64 KB, few at a time |
| DHCP | discover, request, renew, release, inform. One address, lease 24 h, MTU 1500 |
| ICMP | gateway: answered at once. Outside: `IcmpSendEcho2`, which needs no admin rights. "Port unreachable" for refused UDP |
| DNS | takes the question to the PC's own DNS server as a plain UDP packet and brings the answer back. One place looks at the name: the filter |
| UDP | one Winsock socket for each console port. Gone after 60 s of machine time without traffic |
| TCP | ended here and opened again as a Winsock connection |
| Everything else (IPv6, IGMP, unknown types) | dropped, counted, named once in the log |

**"Stops on the unknown" ends at the wire.** A chip that meets an unknown register is our gap and stops the run. A router that drops a packet is
what routers do. The log says what was dropped, so nothing is silent.

### 5.1 TCP

- States: SYN received (connecting outside), open, half closed on either side, closing, reset. The console gets its SYN-ACK only when the outside is
  connected. Refused outside: reset inside. No answer outside: no answer inside.
- The inner link loses almost nothing. But the driver can drop a frame when the stack has no buffer [sum]. So: one retransmission timer (1 s of
  machine time, doubled up to 8 s), go back to the last acknowledged byte. No congestion control.
- The window we offer is the room in the way out (64 KB). When the PC's socket is full, the window closes. No unbounded buffer.
- Options: MSS 1460 only. No scaling, no SACK, no time stamps.
- Limits: 256 TCP and 128 UDP entries. A full table refuses and logs.
- Resets and unread data on both sides pass through faithfully. This is where such code usually breaks: most tests go here.

### 5.2 What may be reached

| Target | Default | Why |
|---|---|---|
| Internet | yes | the purpose |
| The PC itself (`127.0.0.0/8`, its own addresses) | **no** | services there trust local programs |
| The home network (private ranges, link-local, multicast) | **no**, `--network-lan` allows it | the console runs foreign code; a router's settings page is one click away |
| PSN names | **no** | section 5.3 |
| Connections from outside to the console | never | no listener is opened |

The test is made on the address, after DNS, at the moment of connecting. So a name that points inward does not get in.

### 5.3 PSN

A console with a network will talk to Sony by itself: update check, activation of the kit, the shop [guess for each]. Ours has made-up identity
numbers. Three choices: let it pass, refuse it, or answer for it. **Answering is forbidden** by the project's rules.

Proposal: refuse. DNS questions for Sony's PlayStation domains get the answer "refused", a normal answer of a router with a filter. No address, no page and
no success is ever made up. The firmware then shows its own error. The list is short, in one file, printed at the start. Connections by
bare address are not caught; the log shows them.

Who should still never sign in: the filter helps, but the real rule is that VitaEMU never holds or makes an account.

## 6. Time and repeatability

Runs are repeatable today. The rule: **whatever comes from the PC enters at a fixed moment of the machine's clock, or is recorded.**

| Mode | What comes from outside | Repeatable? |
|---|---|---|
| no `--network` (default) | nothing | yes, unchanged to the bit |
| `--network test` | nothing. DHCP, ARP, gateway ping, and a small built-in host | **yes** |
| `--network internet` | sockets, looked at once in each 1 ms of machine time | no, as with `--kit-port` [code] |
| `--network replay <file>` | the recorded frames, at their recorded machine time | **yes**, while the console does the same |

- Answers of the router itself come a fixed 200 us of machine time after the question. Never in the same instant.
- The test host at `10.86.0.80` knows its name (`test.vitaemu`), answers DNS for it alone, UDP echo, and one plain HTTP page. Pages are ours.
- Recording (`--network-record <file>`): time, direction, bytes. Replay compares every frame the console sends. The first difference
  stops the run and names the frame. The random numbers and `--cp-time` must be the same, as for all repeatable runs.
- A recording may hold private data (names looked up, pages, cookies). The program says so. None goes into the repository.
- **The console is slower than the world**: about 1.5 times on the home screen, more at starting programs [code, README]. Far servers do not wait.
  Machine-time timers inside, real time outside. Mostly harmless at this factor. A Debug build will lose connections.
- All sockets are non-blocking on the machine's one thread. No call may wait. That is why DNS goes as packets and not through `getaddrinfo`.
- The clock must be right for secure pages. The console's clock follows the PC's at the start [code].

## 7. Sleep, restart, unplugging

| Event | Effect |
|---|---|
| Console sleeps | the kernel suspends the host and switches the kit's USB power off [sum]. The adapter loses its state. The router closes its connections |
| Wakes | new adapter in the same connector. The driver starts it again and asks DHCP; it gets the same address |
| Restart, power off | the same |
| Pulled during a run | port disconnect: active transfers end with an error, the driver removes `eth0` [sum] |

There is no save state in VitaEMU, so nothing to store.

## 8. Options and keys

```
--network test | internet | replay <file>     off without it
--network-record <file>                       with internet or test
--network-lan                                 the home network may be reached
```

- With `--network` the adapter is **in** from the start, if `--usb` is not given too. With both, it is out until asked for.
- Window: `N` plugs the adapter in and out (free today [code]). Input file: `network in`, `network out`.
- `--trace net`: one line for each frame: kind, addresses, length. Never the content.

## 9. Size and stages

| Part | New files | Lines |
|---|---|---|
| EHCI port states | in `src/hw/usb/host_ports.cpp` | 120 |
| EHCI lists | `src/hw/usb/ehci_lists.{h,cpp}` | 380 |
| Device interface, pipe 0 | `src/hw/usb/usb_device.{h,cpp}` | 150 |
| LAN9500 | `src/hw/usb/lan9500.{h,cpp}` | 480 |
| Connector, controls, options, window | in existing files | 170 |
| Frame link, test host | `src/hw/usb/net_link.h`, `src/host/net/test_host.{h,cpp}` | 180 |
| Ethernet, ARP, IPv4, DHCP, ICMP | `src/host/net/router.{h,cpp}`, `packets.{h,cpp}` | 450 |
| UDP, DNS, filter | `src/host/net/router_udp.cpp`, `name_filter.{h,cpp}` | 330 |
| TCP | `src/host/net/router_tcp.{h,cpp}` | 600 |
| Outgoing sockets | `src/host/net/outside.{h,cpp}` | 300 |
| Record, replay | `src/host/net/net_record.{h,cpp}` | 170 |
| **Together** | | **about 3,330**, and about 1,500 of tests |

`src/host/net/net_socket` stays as it is: loopback only, on purpose [code]. `outside` is a separate class, so that the kit's port can never
reach out by mistake.

| Stage | What | Needs | Lines | Proof at its end |
|---|---|---|---|---|
| 0 | Data sheet read: the open facts of section 3 closed. **One run**: pins of the adapter set, nothing else | - | 30 | `usbserv` starts the host on port 2; the run then stops at the empty port's reset |
| 1a | EHCI port and lists, device interface | 0 | 650 | unit tests with a toy device |
| 1b | LAN9500 with a frame link | 0 | 500 | unit tests through its registers and pipes |
| 1c | Router without sockets: ARP, DHCP, ICMP, test host | - | 600 | unit tests with frames |
| 2 | Together: options, plug, sleep | 1a, 1b, 1c | 200 | **gate**: the firmware gets an address by DHCP. Settings show it |
| 3a | UDP, DNS, filter, outgoing sockets | 1c | 600 | tests over loopback sockets |
| 3b | TCP | 1c | 600 | tests with a hostile peer |
| 3c | Record, replay | 1c | 170 | a run repeated to the bit |
| 4 | Browser on real pages, documents, STANDINS | 2, 3a, 3b | - | a plain page and a secure page, or the firmware's own reason why not |

1a, 1b and 1c can be built side by side: `usb_device.h` and `net_link.h` are written first, in stage 0. So can 3a, 3b and 3c. **If the gate at stage 2 fails, about
1,300 lines of the 3,300 are not yet written.** 1a also pays for itself without a network: any later USB device needs it.

## 10. Tests

Without firmware (run by everybody):

| Test | Checks |
|---|---|
| `ehci_port` | connect, reset, enable, disconnect: bits and interrupts in order; an empty port behaves as before |
| `ehci_async` | ring with halted anchors; short packet and alternate next; page crossing at every offset; toggle; stall; doorbell |
| `ehci_unknown` | active iTD, siTD, split, bad PID each stop with their name |
| `usb_enumerate` | the steps of section 2, line 6, from hand-made lists |
| `lan9500_start` | the driver's order of register writes as a table of numbers; resets end; the MAC address from the EEPROM |
| `lan9500_frames` | lengths 14 to 1514 both ways; several in one transfer; the stride of section 3.4 for all four remainders; burst limit |
| `lan9500_filter` | own, broadcast, multicast, hash, promiscuous |
| `router_dhcp`, `router_arp`, `router_icmp` | good and broken packets |
| `router_tcp` | lost, doubled and out-of-order segments, zero window, half close, reset in every state, numbers going past 2^32 |
| `router_limits` | PC, home network and link-local refused; also through a name that points there; full tables |
| `name_filter` | names, upper and lower case, a name that only ends alike |
| `net_replay` | the same frames at the same picosecond; a changed frame stops |
| Random bytes into every parser of the router | no crash, no read past the end (sanitizer build) |

With the user's firmware (marked as today's firmware tests, skipped without it):

1. Off by default: memory hash after n seconds equal to the build before the change. **For every stage.**
2. `--network test`: `eth0` gets `10.86.0.2`. Two runs have the same hash.
3. Input file: open Settings, network; picture compared by eye once, then by hash.
4. Plug out and in; sleep and wake; address again.
5. By hand only: `internet`, the Browser, a plain page and a secure page.

## 11. Risks

| Risk | Weight | What helps |
|---|---|---|
| **The shell may not use a wired link by itself on our kit.** Its network service is not in the reconstruction. Settings may want a wired connection made by hand, or a kit setting first | **biggest** | the kernel half favours wired as much as Wi-Fi: both get the same automatic policy [sum]. The library knows "wired" as a device and "cable out" as an error [sum]. The gate at stage 2 asks exactly this, before TCP is written |
| Wi-Fi is missing. The shell may treat "no Wi-Fi chip" as "no network" and hide the page | middle | seen at stage 2. A true fault of our console then, to be looked at as such |
| LAN9500 facts taken from the driver alone | middle | data sheet in stage 0. Every open point is in section 13 |
| The Browser of 2017 meets today's web: old TLS, old certificates | sure | not ours to patch. Plain pages and old servers work. The user is told in the README |
| Kernel's USB host code meets parts of EHCI not foreseen | middle | the run stops and names it |
| Switching port 2 from device to host makes `udcd` use registers of `Udc` in a new order | small | stage 0's run shows it |
| Our TCP has errors | middle | tests of section 10; limits; one thread |
| Foreign code in the console reaches the home network | small | refused by default |

## 12. Rows for STANDINS

Master ends at 205, the motion branch at 217. Numbers from 218 on, or the next free ones.

| # | What is assumed | What is unknown | Where | What would settle it |
|---|---|---|---|---|
| 218 | (Only with `--network`) The adapter in the multi connector puts syscon input P2.0 to 0 and converter channel 11 to 0. No bounce, no in-between values | The real adapter's levels and timing | `ernie_board.cpp` | A reading of a kit with its adapter |
| 219 | The adapter is an SMSC LAN9500 `0424:9500`. Strings, release number and power are the data sheet's defaults | Which chip and ids Sony's kit adapter has | `lan9500.cpp` | Descriptors of a real one |
| 220 | Registers for LEDs, GPIO, flow control, bulk-in delay, interrupt endpoint and VLAN are storage. MII, EEPROM, resets and flushes end at once | Their effects and times | `lan9500.cpp` | Data sheet; a real one |
| 221 | The received length counts the check sequence and a 2-byte checksum. An empty queue answers "not now". The chip's queue holds 20 KB | Taken from the driver's arithmetic | `lan9500.cpp` | Data sheet |
| 222 | The EHCI looks at its list every 125 us while something moves, else every 1 ms, and passes at most 13 packets a microframe | The controller's real pace and prefetch | `ehci_lists.cpp` | Synopsys' manual; a measurement |
| 223 | Queue heads and transfer descriptors only. An active iTD, siTD, split or FSTN stops the run | Isochronous devices, hubs, slow devices | `ehci_lists.cpp` | A model of such a device |
| 224 | The router: one /24, its answers after 200 us, no IPv6, one lease, TCP without options but MSS | A real network's behaviour | `src/host/net/router*` | Not hardware: a choice |
| 225 | The router refuses PSN's names, the PC and the home network | - | `name_filter.cpp`, `outside.cpp` | The owner's choice |
| 226 | `--network internet` carries on by the PC's network and clock: such runs are not repeatable | - | `outside.cpp` | `--network replay` |

To change: 104 (the connector is no longer always empty), 109 and 200 (port 2 can hold an adapter; the frame number is still not written). 79 stays:
no Wi-Fi chip.

## 13. Open questions

| Question | Who answers it |
|---|---|
| Does Settings on this kit offer a wired connection, and does it connect by itself? | stage 2's run |
| Is a kit setting needed ("PS TV emulation" changes which address ad hoc uses [sdk])? | the same run |
| LAN9500: received length, bit `0x1000`, size of the queue, checksum's layout, EEPROM layout behind byte 6, strings | data sheet, stage 0 |
| Which pin does the kit's USB power switch move in the syscon, and does our board model take it? | stage 0's run |
| Does the kernel write PORTSC in ways we do not know yet (suspend, wake bits)? | stage 1a's stops |
| Does the console ask for an address at 1.5 times slower without giving up? DHCP is in machine time, so it should not matter | stage 2 |
| Which names does the firmware ask for by itself after it is connected? | `--trace net` at stage 3a, before anything is let out |

**For the owner to decide:**
1. PSN names: refuse by default (proposed), let them pass, or no `internet` mode at all until this is settled?
2. The home network: closed unless `--network-lan` (proposed), or open?
3. Is the target "wired on a kit" enough? Wi-Fi in Settings would stay without a network for good, or until B2 becomes possible.

## 14. Proven, likely, guessed

| | |
|---|---|
| **Proven** (both the kernel's sources and the wiki, or our code) | A kit's adapter in the multi connector switches port 2 to host. The drivers for two adapters are in the 3.65 list and loaded. Five modules register network interfaces; none is the CP's. What our CP, USB and syscon models answer today |
| **Proven by the reconstruction alone** | The registers, frame formats and order of the SMSC driver. How the EHCI driver uses its lists. The Wi-Fi chip's upload and commands |
| **Likely** | The received length with 2 bytes of checksum (arithmetic fits exactly one reading). No IP bridge in the CP. The kernel treats wired and Wi-Fi alike for automatic connection |
| **Guessed** | That Settings and the Browser take the wired link without more. The empty-answer bit. The queue's size. Which Sony names are asked for. All line counts for things not yet written |

Not read: the CP's own programs beyond file names and its boot loader's network driver; the shell (not in the reconstruction); the LAN950x data sheet
(it is public, but was not fetched, because nothing was to be downloaded, and two web copies refused).

## 15. Decided and found since

- The device at a port is a `UsbLink` (`src/hw/usb/usb_link.h`), the interface that the PC's end of the cable already uses. No `usb_device.h`.
  A device that answered "not now" says so through `on_change` when that ends, so the controller need not ask it again before.
- Register facts are from the driver and from the public register list of the Linux driver for this chip (names, offsets, bits; no code
  taken). They settle: the received length counts the check sequence (4) and, with the receive checksum on, 2 bytes behind it;
  frames begin at multiples of 4 counted with the 2 empty bytes; the EEPROM holds the MAC address from byte 1; `0x1000` is named "bulk-in
  empty response"; `BURST_CAP` counts packets of 512 bytes and `BULK_IN_DLY` ticks of 16.667 ns; `PM_CTRL` bit 7 is "device ready".
- Still ours: what bit `0x1000` does (set: "not now", clear: an empty packet), the EEPROM's first byte (`0xA5`), the queue's 20 KB, and that the
  2 checksum bytes are the one's complement sum of everything behind the Ethernet header, not inverted.
- The gate of stage 2 is passed: the saved profile of the kit's adapter gets an address. Settings' own "Connect" stays grey,
  because it asks the Wi-Fi driver first; the Browser starts the connection, and later the console does by itself.
- No ping to the outside. A recording is given as `--network <file>`; there is no word `replay`.
- The router looks at its parts every millisecond all the while the cable is in, not only when something is open, so that a
  replay has the same events.
- The names the firmware asks for by itself, both of PlayStation Network: a STUN server and an authentication server.
