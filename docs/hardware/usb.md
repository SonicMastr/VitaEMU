# USB device controller (port 2)

Toshiba's UDC2 with a DMA bridge in front of it, one 4 KB page at `0xE40D0000`. Model: `src/hw/usb/udc.{h,cpp}`,
host's side `src/hw/usb/usb_link.h`. Interrupts: controller 155, endpoint DMA 156 (PHY 170 and VBUS 171 are
Pervasive's). The unit's reset is Pervasive `0x1098` bit 1.

Marks: **[D]** read in the 3.65 driver's code (`udcd.skprx`, disassembled), **[T]** Toshiba's public UDC2
(TMPA900, as IAR's example names it), **[P]** reconstruction only, **[G]** a guess.

## Registers

The driver uses 32-bit accesses, and 1 or 4 bytes on the FIFO [D].

| Offset | Meaning | Mark |
|---|---|---|
| `0x004` | bit n: endpoint n's DMA has something to report | D |
| `0x010` | bit n: endpoint n's DMA may interrupt (written `0xFFFFFFFE`: an enable, 1 = on) | D, sense G |
| `0x014` | DMA interrupt on (1) | D |
| `0x024` | events: 0-7 those of `0x220`; 16 bus reset, 17 reset over, 18 suspend or resume, 19-21 unknown. Write 1 to clear, bits 0-7 too (the handler does when the cable is already out) | D |
| `0x028` | mask of 19-21 (written `0x380000`) | D, sense G |
| `0x02C`, `0x030` | written 0 before the PHY is ready | D |
| `0x034` | written 2 (suspended) or 4 (resumed) | D |
| `0x038` | read only. Bit 1 suspended: ends the FIFO loops and the DMA abort wait. Bit 2: the FIFO flush after an abort is left out. Bit 0: unknown | D |
| `0x200` | address 0-6; 8 default, 9 addressed, 10 configured (the driver writes them); 12-13 speed, 2 = high | D, T |
| `0x204` | frame number | T |
| `0x208` | test mode | D, T |
| `0x20C` | command: endpoint << 4, then the command | D, T |
| `0x210`-`0x21C` | SETUP packet, four 16-bit words | D, T |
| `0x220` | 0 setup, 1 status NAK, 2 status, 3 zero-length, 4 SOF, 5 EP0, 6 endpoint, 7 NAK. Bits 8-15 mask them; 0-7 write 1 to clear | D, T |
| `0x224`, `0x228` | endpoint interrupts and their mask; the driver masks bit 6 of `0x220` and writes `0xFF` to `0x228` | D, T |
| `0x230`+16n, n 0-7 | packet size. Bits 12 and 15 are waited on to read 0 after commands `D` and `E` | D |
| `0x234`+16n | status: 2-3 type (1 iso, 2 bulk, 3 interrupt), 7 IN, 8 disabled, 9-11 state (0 ready, 3 stalled, 7 invalid), 12-13 data toggle, 14-15 FIFO side. The driver writes type, direction and side | D, T |
| `0x238`+16n | bytes in the FIFO | D, T |
| `0x23C` | endpoint 0's FIFO, 16 bits wide | D |
| `0x400`, `0x410` | written for endpoint 0 (packet size, configuration); nothing comes of it | D |
| `0x500`+`0x100`(n-1), n 1-7: `+00` | packet size | D |
| `+04` | busy (bit 0): an abort gives up while it is set | D |
| `+08` | control: 1 start, 2 abort (reads back 2), then 0 | D |
| `+0C` | interrupts, write 1 to clear | D |
| `+10` | configuration: `0x10000` | D |
| `+18` | physical address of the descriptor | D |
| `+28` | bytes moved (the driver takes it for OUT; for IN it takes the request's size) | D |

GPIO 0's pin 5 tells of the cable too [D]. The driver has it interrupt while it is low (mode 1, the third of the port's masks), takes low for a
cable that is in, and its handler neither masks it nor does anything once the console is connected. So it cannot stay low: here it is from when
the cable comes in until command `A` ([STANDINS](../STANDINS.md), 405). Low all the time, it kept two cores busy with some 85,000 interrupts a second.

## Commands

| | Command | The driver waits for [D] |
|---|---|---|
| 1 | setup done (endpoint 0) | - |
| 2 | toggle to DATA0 | toggle 0 |
| 3 | endpoint reset | state ready, not disabled |
| 4 | stall | state 3 |
| 5 | invalid | state 7 |
| 7 | disable | bit 8 set |
| 8 | enable | bit 8 clear |
| 9 | all invalid | endpoints 1-7 in state 7 |
| `A` | ready: pull-up on | - |
| `B` | setup received | - |
| `C` | end of packet (endpoint 0): send what the FIFO holds | - |
| `D` | clear FIFO | data size 0, bit 12 of the packet size 0 |
| `E` | send an empty packet | bit 15 of the packet size 0 |

The names of 5, 7, 8, `D` and `E` in the reconstruction are wrong; these are Toshiba's [T]. A command is done at once.

## Endpoint 0

Data goes through the FIFO, without DMA [D]. A SETUP raises bit 0. The driver reads it, gives command `B`, and either
queues the answer or stalls. An IN packet leaves when the FIFO holds the packet size, or at command `C`; bit 5 says
the host took it. A packet from the host is left in the FIFO and also raises bit 5; the driver reads until the data
size is 0.

The status stage is answered only after command 1. The driver gives it at once for clear feature, set feature, set
address, set configuration and set interface. For every other request it waits for the status NAK (bit 1), which the
first attempt of the host's status packet raises. Bit 2 says the status stage is done; the driver acts on set
configuration there.

## DMA

Descriptor, 16 bytes: control, buffer, size, next (`0xFFFFFFFF`: last). One OUT descriptor; IN one, or two when the
size is a multiple of the packet size and an empty packet is wanted (the second has size 0) [D].

| Control | Meaning |
|---|---|
| `0x2C` | IN, last |
| `0x20` | IN, the next one follows |
| `0x0D`, `0x0C` | OUT (bulk and interrupt, control) |
| `0x3C`, `0x30`, `0x1D` | isochronous: not modelled, stops |

Interrupt bits: 0 done, 2 and 3 short or empty, 4 cancelled, 6 stopped, 8 error, 18 endpoint reset [D]. The model
raises 0, and 2 with it when a short or empty packet ended an OUT transfer.

Bit 18 of an OUT control word, written back by the controller, makes the driver complete the endpoint's **next**
request with 0 bytes and no DMA (only if this one received something) [D]. So the model sets it only where an empty
packet ended a transfer that had data **[G]**. Set for a short packet with data in it, every MTP command would be
followed by an empty transfer.

## The order the driver keeps [D]

1. Cable in (Pervasive): unit reset and gates, `0x02C`, `0x030`, PHY ready, then `0x010`, `0x014`, `0x028`, the mask in
   `0x220` (ZLP, SOF, endpoint and NAK masked, SOF cleared), endpoint 0's packet size 64, command `A`.
   Endpoint 0 has been opened before, at the driver's start.
2. Bus reset: event 16; then 17, and the speed is read from `0x200`.
3. No SOF: it is masked from the start. The handler unmasks it only after a resume, takes one and masks it again.
   (The design expected a first SOF here; the 3.65 code does not.)
4. SETUP packets. Set configuration 0 ends in command 9.
5. An endpoint is opened by writing its status, packet size and DMA packet size, then command 7, command 3, and the
   DMA configuration. It is stalled by aborting its DMA, command `D`, command 4.

## The other end

`src/host/usb/usb_host.*` is a PC's port: it waits for the pull-up, resets the bus, gives the address and reads the descriptors. A `UsbDriver`
then has the device: `mtp_driver.*` for `--usb <folder>` and `--usb qcma`, `usbip_server.*` for `--usb usbip`, which hands the console to a USB/IP
client on the PC ([how](../usb/virtual-usb.md)). Tested by `usb_host_*`, `mtp_pipe_*` and `usbip_*`.

## What the model leaves out

The bus is never suspended (event 18, `0x038` reads 0). NAK, zero-length and endpoint interrupts are never raised: the
driver masks all three. A bus reset puts address 0 and endpoints 1-7 in state invalid [T]. With the cable out the
controller shows no event, no interrupt and no speed, and keeps what was written to it. An unknown register, command,
status bit, DMA value or descriptor stops the run.

# USB host controllers (ports 0 to 2)

| Port | Address | EHCI interrupt | OHCI interrupt | Reset |
|---|---|---|---|---|
| 0 | `0xE40E0000` | 146 | 145 | Pervasive `0x1090` bit 0 |
| 1 | `0xE40B0000` | 148 | 147 | `0x1094` bit 0 |
| 2 | `0xE4020000` | 150 | 149 | `0x1098` bit 0 |

Each is 4 KB: an EHCI controller at 0 with its operational registers at `0x10`, and its OHCI companion at `0x200`, both as their
public specifications say. `0x94` of the EHCI part is Synopsys' word for the packet buffer's thresholds. Model:
`src/hw/usb/host_ports.{h,cpp}`.

Without an adapter a cold boot leaves all three alone. After every sleep the USB server resumes port 0, with nothing on it: it starts the EHCI
part, gives it the port, starts the OHCI part and waits for the beginning of a frame. With an empty port the model
counts frames, its resets are over at once, the doorbell of the asynchronous list rings, and to a request for the port OHCI says
that nobody is there. The reset of an empty EHCI port and an unknown register stop the run.
Tested by `usb_ports_ehci`, `usb_ports_ohci`, `usb_ports_unknown` and `vita_machine_usb_hosts`.

## A device at the port

One high speed device can be at each port (`UsbLink`, as for the PC's end of the device controller's cable). Port 2 gets the
network's adapter ([network.md](network.md)). The port shows it once it has power, and enables as its reset ends.

While the port is enabled and a list is switched on, the controller looks at the lists by itself (`src/hw/usb/ehci_lists.*`): after a microframe
(125 us) if something moved the last time, else after 1 ms, or sooner when the device has news. The kernel's driver
writes no register for a new transfer, so there is no other sign of one. A look serves the queue heads of the ring in turn,
one packet each, up to 13 packets of 512 bytes; with `--device-times` as many as the 7500 bytes of a microframe hold, with 55 around each one's data. The periodic list is walked once a frame. Nothing of a queue head is kept
between two looks: only its overlay in memory counts, as the specification has it, so the doorbell can be answered at once. Rung while the
list does not run, it waits until the list does; the driver does that after a sleep.

A device that is pulled out leaves its transfers to fail for 100 ms, three tries each. Not modelled, and named in the stop: isochronous and split
transactions, suspend and resume, and a wrong packet identifier or length.

Lists that lead where the controller reaches no memory do not end the run: it halts with a host system error (USBSTS bit 4), as EHCI has it, until
software starts it again (`docs/STANDINS.md`, 402). A kernel crash needs that. The kernel then wipes the DRAM and has the syscon restart
the console, and does not stop the controller before; its frame list is all zeros then, each a descriptor at address 0.
Tested by `ehci_*`, `network_plug`, `kernel_finds_adapter` and `kernel_finds_realtek`.

## Low and full speed: the companion

EHCI serves high speed only. A low speed device shows itself by the port's line state (K), a full speed one by the port that is not enabled after
its reset; the driver tells the first without a reset. In both cases it writes the port's owner bit, and the device is at the OHCI companion's port. It stays there until it is pulled out;
then the port is EHCI's again. A device that is able to run at high speed goes on at full speed there (`UsbLink::fall_back`).

OHCI's port resets for 10 ms by itself and is then enabled. The lists (`src/hw/usb/ohci_lists.*`) are walked once a frame, at its beginning: the done queue
is handed over if its time has come, then the periodic chain of this frame with one packet for each endpoint, then the control and bulk
lists in the ratio of HcControl until nothing moves or the frame is full. A packet takes its bytes and 13 more of the frame's 1500, eight times as
many at low speed. Frames are events of the machine only while a device is there, a list is filled or software waits for them; without a slow
device nothing is different from before.

An isochronous endpoint has one packet for each frame, from a TD that knows its first frame. One whose frames are over goes to the done queue with a data
overrun, and the next has its turn. What became of a packet is written over its offset, and nothing halts the endpoint. Tested by `ohci_isochronous`.

Named in the stop: suspend and resume of the port or the bus with a device there, an impossible packet size, a bad packet
identifier, and a list that leads outside memory or has no end.
Tested by `ohci_*`.

## A hub

`src/hw/usb/usb_hub.*` is a USB 1.1 hub with four ports (`--usb-hub`). It is a full speed device, so all behind it is the companion's. The kernel's USB driver
has a hub driver inside: it switches the ports on, waits on the hub's interrupt endpoint, and resets and addresses what is behind. The adapter's driver knows full
speed too: it takes smaller buffers and packets of 64 bytes. So one run with `--network test --usb-hub` uses control, bulk and interrupt transfers of the OHCI
controller with drivers as they are. Seen with unmodified 3.65 firmware: an address by DHCP and the test host's page in the Browser. Tested by `usb_hub_*`, `network_hub`, `lan9500_full_speed` and `kernel_finds_hub`.

## A PS TV's controller

`src/hw/usb/dualshock3.*` is a DualShock 3 on a cable, `054C:0268`: full speed, so the companion's, with an interrupt endpoint each way. A PS TV's
USB socket is port 0, which gets its power only once the shell runs (13.2 s); port 2 has the network, from 1.5 s on. The firmware's own `ds3`
(3.74) takes it. It reads the feature reports `0x01`, `0xF2`, `0xF8` and `0xF7`, and with the Wi-Fi and Bluetooth chip (`--wifi`) also writes its address to `0xF5` and reads two pages of `0xEF`, sets the lamps and motors (report `0x01`), writes `42 09` and then
`42 0C` to `0xF4`, after which the controller sends its reports, and lights the lamp of player 1. Without that chip the address is not written. The PS button is not needed first, whatever the screen says.

| Report `0x01` | |
|---|---|
| 2 to 4 | the buttons: select, L3, R3, start, up, right, down, left; L2, R2, L1, R1, triangle, circle, cross, square; PS |
| 6 to 9 | the sticks |
| 14 to 25 | how hard: up, right, down, left, L2, R2, L1, R1, triangle, circle, cross, square. Here all or nothing |
| 29 to 31 | on a cable, the battery is full |
| 41 to 48 | three accelerations and one turn: at rest |

It sends one when something changes and otherwise every 8 frames; what is made up is in `docs/STANDINS.md`, 411. Tested by `dualshock3_*`.

## Which devices the firmware can use

Read from the import tables of the 3.65 modules and the lists of modules that the kernel loads:

| Module | What it is |
|---|---|
| `usbd` | the host driver, with the driver for hubs |
| `usb_ether_smsc`, `usb_ether_rtl` | host: the kit's network adapters, port 2 |
| `bbmc` | host: the 3G modem, port 1 |
| `usbserv` | the server that gives the ports their roles |
| `umass`, `usbaudio`, `ds3` | host: storage, sound, controllers. Only the list for PlayStation TV names them; a kit never loads them |
| `usbstor`, `usbstorvstor`, `usbserial`, `usbmtp` | the other side: the console as a device at a PC |
| `hid` | keyboards and mice over Bluetooth. It does not import the USB host driver at all |

A device of the PC's can be at each of the three ports over USB/IP (`src/host/usb/usbip_device.*`, [how](../usb/virtual-usb.md)). To ask the PC for whole
transfers it has to know how long they are, which the lists tell a `UsbLink` with `expect`. At port 2 the console becomes a host only when its syscon sees
an adapter's plug in the connector, so such a device shows one.

So a kit has no driver for a USB keyboard, mouse or storage stick, and VitaEMU has none of its own to offer. A made-up low speed keyboard at port 2 was tried once: the kernel hands it
over, resets it, gives it an address, reads its descriptors and leaves it there. By its code the shell asks to hear of a device that found no driver; in that run, with the
keyboard in from the start, it showed nothing. An
application of a developer could still use one by itself through the user's side of `usbd`.
