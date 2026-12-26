# The VIP

The decoder of H.264 video: two Toshiba MeP cores, **PU0** and **PU1**, and the units they drive.
The ARM's kernel loads a firmware for them, and VitaEMU runs that firmware (`src/hw/vip/`). Everything
here was seen in what the firmware of 3.65 and the ARM's driver do; there is no description of the
hardware.

There are two firmwares, each half of one image. The first is the one below. The second, **fw2**, is what
the player of Videos uses: see "The second firmware".

PU0 takes the stream apart: start codes, parameter sets, slice headers. PU1 decodes: it gives the
picture units one macroblock at a time and moves what they made to memory. VitaEMU has the units as
one H.264 decoder of its own (`src/hw/venezia/`, shared with Venezia's).

## Byte order

The cores count bytes from the other end on a bus of 64 bits. An access of `size` bytes at `a` is a
little-endian one at `a ^ (8 - size)`, in memory and in registers. A word that a core writes at `...0`
is at `...4` for the ARM. Bytes that the ARM wrote in a row are turned round when a core reads them, so
PU0 has 0x1600-0x19FF of its bank 1 a second time, 0x400 higher, with each 8 bytes reversed.

## From the ARM

| Address | What |
|---|---|
| pervasive `+0x1034`, `+0x2034` | reset (bit 0 let go starts both cores) and clock gate |
| `+0x3030` | the clock's level: 0 none, 1-6 for 41, 55, 83, 111, 166, 222 MHz |
| `+0x6050`, `+0x6054` | what each core says; ones stay until the ARM writes them at `+0x60D0`, `+0x60D4`, or here. Interrupts 56 and 57 |
| `+0x6150`, `+0x6154` | what the ARM says to each core: its interrupt 1 |
| `+0x8000 + 0x1000n` | eight locks: who reads 0 has it, writing 0 gives it back. The word 4 higher is the same lock: the first firmware is given that one, which a core has at the lower address, and the second the first |
| `+0x10100` | where the image is |
| `+0x10110`, `+0x10114` | where the work memory's two spaces begin: space 1, space 0 |
| `+0x10118`-`+0x10120`, `+0x10200`-`+0x10210`, `+0x180` | controls, a window, two ranges, access to the registers: storage |
| `+0x10248`-`+0x10268` | what was refused: nothing |
| `+0x10F60`, `+0x10F64` | where the memory of the pictures begins for the IFTUs: space 1, space 0 |

Everything else goes through shared memory, which the cores poll.

## From the cores

| Address | What |
|---|---|
| `0x00000000`, `0x00800000` | the image, all of it at both |
| `0x00200000` | bank 0, 16 KB: code, and the vectors (`0x00200030 + 4n`, one for each interrupt) |
| `0x00600000` | bank 1, 64 KB: PU0's stream buffers; the RAM of PU1's units |
| `0x20000000` and up | memory as the ARM has it, the video memory (`0x20000000`) too; the mailbox and the locks |

`$id` is the core's number at bit 16. Fw1's cores never sleep: with nothing to do they count down in a
loop, which is done in one step here.

**Work memory** is addressed by columns: bits 19-28 are the column of 8 bytes, bits 3-18 the line of
8 KB, bits 29-31 the space. So `linear = (a >> 16 & 0x1FF8) | (a << 10 & 0x1FFFE000) | (a & 7)`.

**A picture** has 4 columns of 8 bytes and 12 lines for each macroblock: columns 0 and 2 are the left
and right half of the even lines, 1 and 3 of the odd ones, and the lines are Y, CbCr, Y. It begins 8
columns in and 2 lines down (`+0x400010`); the firmware repeats the edges around it. For the IFTUs, whose
format this is `0x80140000`, the address has the line's low twelve bits at 3-14, the column at 15-24 and
the line's high four at 25-28.

## Registers on the control bus

Both cores: interrupts 0000-0007, the DMA 1000-1006 (a second request can wait behind the first; forms
with columns, fills and lists), a timer 4000-4007, some words that are only kept.

The timer counts clocks down from `0xFFFFFFFF` at 4004. 4007 is a number of ticks, and writing 1 to 4005 asks for
interrupt 4 once so many have gone by; writing 0 takes that back.

| PU0 | What |
|---|---|
| 9000-9011 | the scanner: finds `00 00 01` in the 8 KB from `0x00202000`, or with bit 16 of a place set in the 1 KB from `0x00601600`; copies; stops at the byte after a code if it is the one asked for (9007), but for the bits left out (9008). The zeros at the end of a range count for the next one. After a find it begins anew: the first firmware goes back and has it scan the same zeros again. Mode `0x34` keeps them: the second firmware goes on from there |
| 7001-7021 | the bitstream unit: bits, Exp-Golomb codes, parameter sets and slice headers to words at bank 1 + 0x800, slice data through a buffer of two halves to memory. Interrupts 5, 6, 7, 9, 10 |

| PU1 | What |
|---|---|
| 5000 | prediction |
| 6000-601A, 601D | the slots where macroblocks wait for the DMA; the second firmware clears the last, and nothing uses it |
| 6200 | a divider |
| 7000 | slice, and one macroblock at each command |
| 7100, 7200, 7300 | transform, a count of macroblocks done, motion |
| 7400 | deblocking |
| 7500 | channels: the addresses of what goes to memory for a macroblock |
| 7600, 7700 | reference lists, weights |

## Time

An instruction takes **28/16 clocks** (`Vip::kClocksOf16`), whatever it is, at the frequency of the level that the
ARM chose; the kernel gives the VIP 222 MHz when a film begins. What the units do costs nothing of its own. Tested by
`vip_timer_clocks` and `vita_machine_vip`.

This is from a dev kit, where a program of our own had the system's decoder show the same films over and over,
as fast as it could. Such a program gets the first firmware, whose instructions for the same films were counted
on a bench, where its own periods (below) do not hold it up. "Fitted" is 28/16 clocks at 222 MHz for each instruction and 1.26 ms
for each picture:

| Film | Instructions a picture | On the kit | Fitted |
|---|---|---|---|
| 640x480, I and P pictures of 12.7 KB | 563,000 | 5.74 ms | 5.72 ms |
| 640x368, I | 447,000 | 4.74 ms | 4.80 ms |
| 640x368, P | 441,000 | 4.82 ms | 4.76 ms |
| 320x240, P | 158,000 | 2.56 ms | 2.51 ms |
| 160x112, P | 54,000 | 1.75 ms | 1.69 ms |
| 128x96, P | 47,000 | 1.70 ms | 1.63 ms |
| 128x96, P, noise of 5.8 KB | 70,000 | 1.68 ms | 1.82 ms |
| 640x368, every other picture B | 432,000 | 5.75 ms | 4.69 ms |

- Only the product is measured. How much of it is the cores' and how much is waiting for the units is not known.
- B pictures take about 2 ms more than their instructions explain, 500 clocks a macroblock. This must be the units'
  work: these pictures have no more instructions than P pictures. It is not modelled.
- Where the 1.26 ms come from is not known. More picture buffers do not change them. They are not modelled
  either, so small pictures are done too soon here.
- The first firmware works in periods of 0x200000 ticks of its timer. Films whose pictures are shown in the order
  they come get two pictures a period, and on the kit those take 4.74 ms each at any size up to 640x368: the
  timer counts at 222 MHz.
- The second firmware, the one of Videos, has not been timed.

## The second firmware

It drives the same units, but is built another way:

- The ARM gives each core commands in a block of shared memory and rings its mailbox. A core with nothing
  to do sleeps. A core that waits for data asks the timer for an interrupt and halts with interrupts off:
  a request ends the halt all the same. The mailbox interrupts by level: it asks until the core has written
  back what it read.
- Its programs are listed near the start of the image, by addresses from 0, and it copies their code and
  data from there, by itself or by DMA. That is why the whole image has to be seen at 0.
- A run is of one picture. The two fields of a frame take two.
- PU0's DMA writes the stream to `0x1A00`-`0x1DFF` of bank 1, the turned view: this reverses each 8 bytes on
  the way in, as the first firmware does when it copies out.
- The scanner works in bank 1, on the 1 KB that view shows.
- Its programs read words that lie across two with `ssarb` and `fsft`, in the big-endian form.

## How the units are made here

- The decoder decodes from the slice's data as PU1 gives it, and reports one macroblock at a time.
- References are read from memory as a slice begins; they may have been written by anybody.
- Each finished macroblock is put in its slot, from where the firmware moves it to memory. What the
  firmware moves there from elsewhere goes back into the decoder's picture: it hides errors this way.
- The lines of a picture lie in memory by fields, so fields and macroblock pairs differ only in how a slot
  is laid out and in its views: a field's macroblock has 24 rows in one column of a field, a pair has 48,
  its two macroblocks one after the other.
- What PU0 and PU1 hand each other for the arithmetic code, the weights and the motion is our own
  form: both ends of it are ours. For the variable length codes it is the slice's data as it was, with one to eight bits in front that keep
  its place within a byte: macroblocks of plain samples start at whole bytes.

`docs/STANDINS.md`, 131-145 and 187. Tested by `vip_*` (`vip_second_firmware`: the real one, on a made-up stream), `mep_swapped_lanes`, `mep_own_vectors`,
`picture_from_the_vip`, `vita_machine_vip`. On a bench with the real firmware, 150 pictures of 5 streams
(Baseline, Main with CABAC and B pictures, High) and 60 of a 720p film are equal to those of
Windows' decoder to the bit. The second firmware, driven by its commands on such a bench, gives the same 300
pictures of a film as the first (High, CAVLC, B pictures).
It also gives Windows' pictures for 236 random streams of frames, fields and macroblock pairs, alone and mixed, with
several slices, weights and scaling lists; the first firmware does so for 87 of them. Of 1,308 runs with slices cut,
left out or changed, none stopped or hung.
