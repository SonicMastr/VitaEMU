# The console's radio chip, as it is: Marvell 88W878S running its own program

Date: 2027-01-01. Status: asked for by the owner ("an actual model of the Marvell 88W878S-BKB2 chip"). Stage 1 is built with this
text, and stage 2 with a copy of the chip's ROM (section 3).

Marks: **[file]** seen in the console's own files. **[sum]** psp2's reconstruction does this; facts only, no text taken. **[spec]** a
public standard. **[linux]** names that Linux's driver for the family (`mwifiex`, SD8787) uses. **[guess]** ours to confirm.

## Intent

Today `--wifi` puts in a chip that is made up: what the kernel sends it as its program is thrown away, and `WifiChip` answers in that
program's place (STANDINS 421). This design is about the chip itself: a processor that runs what the kernel sends, with the parts around
it that the program works. What an access point, a headset or a game's other console then sees comes from Sony's program, not from us.

Both stay: a switch chooses, as for every chip that has a program and a model here. Both are off by default.

## 1. What is on the chip

| Part | |
|---|---|
| Processor | Marvell's own ("Feroceon"), architecture ARMv5TE, little-endian, mostly Thumb code; vectors at 0 [file] |
| Memory for code | `0x00000000`, 1 MB of space, the program takes 340 KB and its variables and stacks the rest [file] |
| ROM | `0x03F00000`, 288 KB: the operating system (ThreadX), buffers, much of Bluetooth, tables [sum] |
| Memory for data | `0x04000000`, 64 KB; the ROM's hooks are in its last 1 KB [sum] |
| Memory for packets | `0xC0000000`, 256 KB, also for the radio's own transfers [sum] |
| Registers | `0x80000000` to `0x90020000`, about 212 of them used [sum] |
| Two 8051 | small controllers for the radio's timing; the processor loads their programs [sum] |

The program is in the firmware as `os0:kd/wlanbt_robin_img_ax`: 390 blocks, each a header of 16 bytes (kind, address, size, checksum)
and its data with a checksum behind. The checksum is a CRC-32 (`0x04C11DB7`, highest bit first, from 0, not turned round). All blocks of
3.65's file were checked with it: none is wrong [file].

## 2. How it is built here

| Piece | Where | |
|---|---|---|
| Processor | `src/cpu/armv5` | an interpreter of our own, like the other small processors. It repeats exactly and its state can be written down |
| The card | `src/hw/board/radio_card` | what the SD controller sees: commands, identity, interrupt. Both chips, the real and the made-up, are this card |
| The chip's side of it | `src/hw/radio/sdio_functions` | ports, lengths, buffers, and who did what |
| The rest of stage 1 | `src/hw/radio` | interrupt controller, timers, ROM patches, copy engines |
| The chip | `src/hw/radio/radio_chip` | all of it on a clock of its own; whoever looks at it catches it up first |

A register that is not modelled stops the run and says which, as everywhere in this project. So the program itself says what is missing
next, and nothing is answered by guess.

Why not Unicorn for the processor: one chip more in it would share the translator of the four big cores. That has to be exact about where
it stops, and this one runs for a few instructions at a time. Speed comes later with a translator of its own, as the rule for every
processor here asks; the interpreter stays as the one to compare with.

### Stage 1: the computer

Processor, memories, ROM from a file, card, interrupt controller, timers, ROM patches, copy engines. Tested with programs of our
own, made for the tests. It is complete in itself: a program of ours can be loaded by the kernel's protocol, run, take a packet from the
kernel's side and answer it.

Done on 2027-01-01. Without the ROM a loader of ours took the kernel's 390 blocks, all with the right checksum, and the program started and
stopped at its first register (`0x8000200C`). Since the ROM is there it does that itself, and the loader is gone.

### Stage 2: its program starts

With the ROM: from the loader to "I am ready" (`0xFEDC` in the scratch register) and the answer to the kernel's first question, what
the chip is. Needs the clock and power registers, the radio's serial bus, the two 8051 with their programs, and calibration data.

Begun on 2027-01-01, without the ROM: clocks and power, the slow clock, the serial bus with the radios and the analog part as lists of
registers, the baseband, the pins, and the MAC without an air. The program got as far as its first call of the ROM. With the ROM, since the
same day: the chip begins in it, takes the program, gives the two 8051 theirs, and answers the kernel's first questions.

### Stage 3: an air for Wi-Fi

The radio's queues in packet memory, its clock, beacons. Behind it an access point like the one `--network` has now, but at the level of
802.11 frames: search, join, keys (WPA2), data. The encryption is the chip's own engine, with the keys its program gives it.

Done on 2027-01-02: the console finds the network, joins it, without a password or with one, and uses it (`docs/hardware/radio.md`, "What was seen").

### Stage 4: Bluetooth

The link controller at `0x90010000`, and a keyboard or controller on the other side of the air, as far as the program needs one.

## 3. The ROM

The program calls 541 places in the ROM and the ROM calls 401 in the program [sum]. Nothing runs without it: the operating system is in
there. It is not in the update. The owner said yes to copying it, and on 2027-01-01 a kernel program of ours read it from a development kit by
the first way below; the copy stays with the owner.

- It can be read from a real console. The program itself has an order for that (`0x0086`, read or write a word of the chip's memory), and
  the kernel's driver has a function for it. Nothing in user mode reaches that function.
- So it takes a small kernel program on a console or kit, which asks for 73,728 words. That changes nothing on the console. If it went
  wrong, the console would have to be started anew.
- The file stays with its owner, like keys and firmware: `--wifi-rom <file>`. It is never in this repository, nor is any listing of it.
- A ROM written by us would be made up again, only deeper down, and about as much work as all else here. Not planned.

## 4. Switches

| | |
|---|---|
| nothing | no chip; the kernel finds none, as until now |
| `--wifi` | the made-up chip |
| `--wifi --wifi-rom <file>` | the chip itself, with this ROM. It takes its program from the kernel |

## 5. Left open, each with what would settle it

| | |
|---|---|
| How fast the processor runs. The timers' 8 MHz follow from the program, which divides by 8 and counts microseconds | the time a real chip takes to start |
| What an instruction costs | a program of ours on the chip, by the order `0x0086`; not before somebody asks for it |
| When the bits in the card's status register go | the same |
| What the two 8051 do in detail | their programs, which are in the file |
| The one-time programmable memory (address, calibration) | not read from a real console: values of our own, as for the other boards |
