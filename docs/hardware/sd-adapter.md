# An SD card on a passive adapter in the memory card slot

Can an ordinary SD card work in the memory card slot through wires alone, without a chip? This is a model
to try that in: `vitaemu run --sd-adapter <file>`. It is for experiments with drivers. To simply use an SD
card, there is `--sd-card` ([msif.md](msif.md)), which is no picture of any hardware.

**What the model says**

- With the firmware's own driver: no. It sends its first packet nine times, nobody answers, and it takes the
  supply away. The card sees no command, whether its wires go straight across or as below.
- With a driver written for it: yes. In the test `adapter_driver` a driver that has only the controller's
  registers starts the card, finds out its size, and reads and writes sectors.
- That rests on things about the controller that are assumed here and were never measured. They are listed at
  the end. No such adapter was built, and nothing of this was tried on a console.

Sources: the SD Physical Layer Simplified Specification for the card; for the bus Sony's patents [US 7,277,973](https://patents.google.com/patent/US7277973B2/en) and
[US 7,360,001](https://patents.google.com/patent/US7360001B2/en) and [dmitry.gr on Memory Stick](https://dmitry.gr/?r=05.Projects&proj=31.%20Memory%20Stick); [msif.md](msif.md) for the controller.

## Why wires across do not work

| Slot | Direction | SD card | Direction |
|---|---|---|---|
| SCLK | to the card | CLK | to the card |
| BS (bus state) | to the card only; changes three times a packet | CMD | both ways |
| DATA0-DATA3 | both ways, by packets | DAT0-DAT3 | both ways |

The slot has no line for commands. BS cannot do it: it cannot carry 48 bits, and it cannot be read. So the
commands have to go over a data line, and a driver has to know that. Then there is the controller's question: it
takes data only after the other side said "ready", which is DATA0 changing with every clock. An SD card has no
such signal.

## The adapter

`CMD=DATA1 DAT0=DATA0 DATA0~CMD`, which `--sd-wiring` can replace:

```
slot                                      SD card
SCLK  ----------------------------------- CLK
DATA1 ----[resistor]---------------+----- CMD     pulled up
DATA0 --+-[resistor]---------------|----- DAT0    pulled up
        |                          |
        +-----[resistor]--|>|------+              the diode: CMD, when low, pulls DATA0 low
BS, DATA2, DATA3: not connected           DAT1, DAT2, DAT3: pulled up
INS to ground: "a card is in"             supply and ground
```

The resistors in the wires are there because the controller drives its lines while the card still answers. In the
model whoever drives a line of the slot wins over the card, the card over the diode, and the diode over what
pulls up. It knows levels only: no volts, no edges, and no values for the resistors.

## How a driver can use it

- **Commands** go out in packets to the card on four lines: each half byte is one clock, and its bit 1 is what CMD
  sees. 48 clocks of ones come first, as the packet's own beginning and end look like the start of a command.
- **An answer waits.** The clock runs only during packets, so what the card has not said yet comes with the next one.
- **"Ready" comes from the card itself.** The answer to command 17 (read a sector) ends in eight bits that are 0 and 1 in turn
  if the command before it was one the card does not have. A driver sends such a command (5) and then 17. The diode
  shows that answer on DATA0, the controller takes its end for "ready", and records what follows. With an address
  behind the end of the card the answer has no such bits, which gives the card's size in 31 questions.
- **Sectors** go in packets on one line. A packet has up to 2,047 bytes, 16,376 clocks, and a sector takes 4,114 with
  its start, checksum and end, on DATA0. On four lines a packet would be 4,094 clocks long: too short.
- **Writing** needs no "ready": the data are on the lines before the controller asks. Whether the card took them is
  on DATA0 between packets, where the card is busy for as long as it writes.
- **The card's address** (RCA) cannot be read, as the answer to command 3 has nothing in it that looks like "ready". The
  driver tries them all: select it, and ask for a sector. One try takes some 35 us, all of them 2 to 3 seconds, and
  up to three times that if the card is slow to answer. Cards may well use the same few each time.
- **The checksum** of what comes is as good as always wrong for a Memory Stick, and the driver has to pass over that. An SD sector has
  its own.

One sector at a time gives 0.9 MB a second with 12 MHz and 1.3 with 24, for a card that needs 200 us to find a sector,
without the time that the driver itself takes.

## The model

| Part | What it does |
|---|---|
| `SdCard` (`src/hw/board/sd_card.h`) | the card at its contacts, clock by clock: SD mode, one data line, high capacity, version 2. Commands 0, 2, 3, 7-10, 12, 13, 16-18, 24, 25, 55 and 6, 23, 41, 42 after 55, with their checksums and states. Others are illegal, as on a card. SPI mode, a bus of four lines, and commands 13, 22 and 51 after 55 stop the run |
| `SlotAdapter` (`src/hw/board/slot_adapter.h`) | the wiring |
| `pass` (`src/hw/soc/msif_lines.h`) | one packet of the controller's as its lines show it |

The file has all of the card's sectors: whole 512 KB, 2 TB at most. `--keep-writes` keeps what is written. The run says
what the card saw whenever the slot loses its supply, and at the end; `--trace emmc` shows every packet.

`--sd-wiring` takes words with spaces or commas between them. `CMD=DATA1` is a wire from a contact of the card (`CMD`,
`DAT0`-`DAT3`) to a line of the slot (`BS`, `DATA0`-`DATA3`), `GND` or `VCC`. `DATA0~CMD` is the diode. What has no wire is pulled up.

A packet, in clocks:

| | on four lines | on one |
|---|---|---|
| its kind | 2 before BS changes, 1 for the turn, low, 2 for the code, low, and low (to the card) or free (from it) | low, 8 for the code |
| data to the card | 2 a byte, 4 for the checksum, low, free, 2 for the turn | 8 a byte, 16 for the checksum, 1 for the turn |
| "ready"? | up to 4n + 3, with n from bits 0-2 of `0x3C` | the same |
| after data to the card | 2 | 1 |
| data from it | 2 before "ready" and 2 after it, 2 a byte, 4 for the checksum | 1 before and 1 after, 8 a byte, 16 for the checksum |

## What nobody has checked

Each of these can be looked at with a logic analyser on the slot of a console, or some of it by a program that uses the
controller's registers.

| Assumed | If it is otherwise |
|---|---|
| Five changes of DATA0 in a row are "ready" (the patent: more than 4 clocks) | The driver works with up to 7. With 8 it does not |
| The clock rests between packets | It still works if the next packet comes within 20 clocks (1.7 us at 12 MHz) |
| The controller waits 4n + 2 clocks for "ready" | Other pauses in the driver |
| Status bits 7, 6, 5 and 0 show DATA0 to DATA3 between packets, as they do when a stick calls | Writing works, but the driver does not see whether it did, other than by reading |
| A packet may have 2,047 bytes; the firmware's have 512 at most | No packet is long enough for a sector |
| Data after a wrong checksum stay in the FIFO | Reading does not work |
| The card takes commands at 12 MHz from the start, the slowest clock there is. The standard says 400 kHz at most until it is ready | Not every card may start |
| The slot has 3.3 V and lets the adapter pull its lines up | More than wires is needed |
