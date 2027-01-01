# The PSP side

The PSP that sits in the Vita's SoC: an Allegrex, its memories, the Graphics Engine, KIRK and an LCD controller whose picture the ARM collects. Wanted parts and sources are in `docs/superpowers/specs/2026-12-23-allegrex-design.md`; this file is what the code has become. Code: `src/cpu/allegrex`, `src/hw/psp`.

| Where | What |
|---|---|
| `Kermit` | the whole side: both buses, the core's turns, the 32 lines to and from the ARM, reset and hold |
| `PspSysreg`, `PspInterrupts`, `PspTimers`, `PspSystemTime` | the system block |
| `PspLcdc`, `PspLineTimer`, `LcdDma` | the picture's way out |
| `Ge`, `Kirk` | graphics, crypto |
| `PspBench` | runs our own programs, without a kernel (`vitaemu-psp`) |
| `PspBoot` | runs Sony's boot ROM, boot loader and kernel from the user's files, and plays the ARM as far as they need one |

The console has the side too, in reset, as the firmware leaves it until a PSP title starts.

## Sony's kernel on the bench

It needs the firmware's `compat_sm.elf`, `pcbc.elf` and `pcff.elf` and the KIRK keys of the PSP, which `KeyStore` reads by name from the user's key files (`keys_psp.py` beside the others). Without them the boot ROM's first command, KIRK 1, stops the run and names the key.

With 3.65 the handshake is through and the kernel's modules have started when, at 158 ms of the machine's time, the first call goes to the ARM: pipe 0, mode 9, command `0x41C`. No service is behind it, so the kernel sleeps from there on. The test `psp_kernel_drivers` answers each call with 0, which is no service either, but leads on through the drivers: 35 calls, the last at 414 ms. All 42 modules are in memory then. `sceInit` has nothing to start, because the ARM names no title, and ends in a loop at 325 ms.

What the kernel taught, against the first version and the design:

- `mfic` and `mtic` are the lowest bit of Status. There is no second switch. They work in user mode too, without CU0: `usersystemlib.prx` turns interrupts off with them in user memory.
- `cache` works in user mode: `memset` and `memcpy` of `usersystemlib.prx` use `0x18`, and a game that loads code uses `0x04`. That all the other commands do is inferred.
- `jr` and `jalr` ignore the two lowest bits of the address. The interrupt manager keeps flags there.
- `0xBC100000` + 0x00 has the causes of an NMI, and ones written to +0x04 clear them.
- The system time at `0xBC600000` asks with interrupt **19**: of 15 to 19, the kernel enables only that one for it.
- `0xBE740000` is a peripheral timer that counts the LCD controller's lines (clock select 7 in `0xBC100060`, bits 4 to 6) and keeps the count at each vertical sync: the one of the line in which the sync ends, after the front porch (`0x20` of the controller, 2 lines) and the sync itself (`0x24`, 2); the back porch is `0x28`, 10 lines. `display.prx` takes the line in the blank to be `count - kept - 1 + 4`, so that the interrupt comes on its line 0, and it changes the picture's address only two lines or more before its line 10. With the count kept elsewhere it may never do so, and then its blank buffer stays: a line of zeros with a stride of 0.
- KIRK 1's layout is right: header and data of the boot loader pass both checks.

## KIRK's commands

| Command | What | In the kernel of 3.65 | Keys |
|---|---|---|---|
| 1 | opens a block that brings its own keys | boot ROM, boot loader, `memlmd`, `mesg_led` | `KIRK1_KEY`; signed: `KIRK1_PUBLIC`, `KIRK1_CURVE_*` |
| 2 | opens such a block and writes it again, bound to this console | `mesg_led` | `KIRK2_KEY`, **which the user's files do not have**; this console's |
| 3 | opens what 2 wrote | `mesg_led` | this console's; signed: `KIRK3_PUBLIC`, `KIRK1_CURVE_*` |
| 4, 7 | AES-128-CBC with a key of the engine's | `openpsid`, `mesg_led`, `amctrl`, `memlmd` | `KIRK7_KEY_xx` |
| 5, 8 | the same with a key of this console's | `openpsid` (5), `amctrl`, `memlmd` (8) | this console's |
| 6, 9 | the same with a part of the user's | nobody | **a stop: the input is not known** |
| 10 | checks the header of a block for 1, 2 or 3 | nobody | as the block's; signed: `KIRK2_PUBLIC` for 2 |
| 11 | SHA-1 | all of them | - |
| 12, 13 | a key pair; a number times a point | `openpsid` | `KIRK_CURVE_*` |
| 14, 15 | random numbers; makes them ready | `openpsid`, `mesg_led`, `amctrl`; `memlmd` | - |
| 16 | signs a hash with a private number that is wrapped for this console | `openpsid` | this console's, `KIRK_CURVE_*` |
| 17 | checks such a signature | `openpsid`, `mesg_led`, `memlmd` | `KIRK_CURVE_*` |
| 18 | checks a certificate from the id storage | `openpsid` | this console's |

The third column comes from the loaded modules themselves: every call of `memlmd`'s four functions, with its number. `openpsid` has `chkreg`, `memab` and `ddrdb` in it.

A block is a header of 0x90 bytes, a gap and the data. At 0x00 are the wrapped keys, then CMACs at 0x20 and 0x30 or signatures at 0x10 and 0x38; the first covers 0x60 to 0x8F, the second 0x60 to the end. 0x60 is the mode (1, 2, 3), 0x64 bit 0 says "signed", 0x70 the size, 0x74 the gap. Command 2 answers with the same, mode 3. `mesg_led` keeps only the first 0x40 bytes and the data, and builds a header with mode 3 for command 3 itself; so the codes have to be made over that mode.

An error leaves the output alone. Results: 2 mode, 3 header, 4 data, 5 signature or certificate, 0xD no such command, 0xE key code, 0xF size, 0x10 no data.

**What is not made.** A signed block for command 2 stops the run: the answer would need a private key of Sony's. The certificate is 0xB8 bytes: an id, a public point, Sony's signature over both (0x38), Sony's point, the wrapped private number (0x88), and a code (0xA8). Command 18 checks only the code, with a key of the console (as the Vita's own service does, STANDINS 306), so on a console of ours it says who sealed the certificate, not whether Sony signed it. We make none, and 18 answers 5. Then:

- `sceChkreg`'s console code and flags, `sceOpenPSID` and the calls that authenticate two consoles to each other (`memab`) return an error.
- At start only the disc driver (`np9660`) asks, through `npdrm`: it wants the console's id, gets the error and has no disc image. Titles from the store need that id.
- Command 16 has nothing to sign with, as the private number would come from the certificate.

## Registers added for it

| Address | What |
|---|---|
| `0xBC600000` | the time; +4 what it is compared with; +8, +0xC divide and multiply 48 MHz; +0x10 a mode, 0. The interrupt stays until +4 is written |
| `0xBC10003C` | two "timer event" signals, kept |
| `0xBC100048` | a semaphore between this processor, which writes 1, and the Media Engine, 2: the first has it until a 0 is written. The kernel takes it around video conversion, whose next step is a call to the ARM |
| `0xBC100068` | the PLL: bits 0 to 3 a setting, bit 7 starts a change. See below |
| `0xBC100090`, `0xBC100094` | the chip's serial number, 64 bits: made up for each console, like the key of KIRK 5 and 8 (`docs/STANDINS.md`, 298). The kernel's licence and PSID modules read it |
| `0xBC100098` | fuses with voltage corrections: 0 |
| `0xBD000034`, `0xBD000040`, `0xBD000044` | the memory controller's part of a change of the PLL, below |
| `0xBE740000` | mode; +4 count; +8 count at the last sync; +0xC limit; +0x10, +0x14 compared with; +0x20 busy, 0; +0x24 go. Any use but the display driver's stops the run |

### A change of the clock

A game asks `scePower` for a clock (`scePowerSetClockFrequency`: PLL, core, bus). The power driver looks up the PLL's setting in a table, and if it is not the present one it tells the other drivers, waits for the display, and has `lowio` change it by code that runs in the SRAM, as the memory cannot be used meanwhile: the wait states at `0xBD000030`, `+34` and `+44`, the setting with bit 7 at `0xBC100068`, and then a delay at `0xBD000040`, with looks for bit 8 there to come and go. The looks end after 350 without it, and nobody checks. Then the dividers.

| Setting | 0 | 1 | 2 | 3 | 4 | 5 |
|---|---|---|---|---|---|---|
| MHz (with bit 3: half) | 37 | 148 | 190.3 | 222 | 266.4 | 333 |
| of 333 | 1/9 | 4/9 | 4/7 | 2/3 | 4/5 | 1 |

The kernel takes what it reads there for the truth: with 0 after a reset it believed in 37 MHz, so a wish for 222 MHz always meant a change of the PLL, and that stopped the run at `0xBD000044`, which was not there. The setting after a reset is 5, as the core does run at 333 MHz (`docs/STANDINS.md`, 336 to 338). The test `psp_kernel_clocks` has the kernel of 3.65 change the clock six times: what it says afterwards is the clock the core runs at.

### Not modelled, and a stop

All 143 modules of `pcff` were searched for device addresses; 142 could be read (the one at offset `0x53ee00` is packed in another way). What this machine does not have, and what uses it:

| Address | Who | When |
|---|---|---|
| `0xBE780000`, timer 2 of the peripheral timers | the display driver | never. Its export `0xE97E9718` sets up a second vertical blank between two (clock select 4 in bits 8 to 10 of `0xBC100060`, mode `0x8A4`, the time in +0x10, interrupt 50, which +0x18 reports and +0x1C takes back). No module imports that number, and the function wants a flag that the module clears at its start and never sets. What clock 4 is and what the mode's bits say is not known |
| `0xBE700000`, timer 0 | `lowio` | for the interlaced pictures of a television, in the display modes with the scaler, which are a stop themselves |
| `0xBCC00000` | the Media Engine's own start code | never: this chip has no Media Engine; the ARM decodes |
| `0xBC400000`, the profiler | the thread manager | at a change to or from a thread that has an area for its profile |
| `0xBE340000`, `0xBE540000` | the infrared driver | when a program loads it; the Vita has no such port |
| `0xBC100044`, `+80`, `+B0`, `+E8`, `+100`, `0xBC000050` | `lowio`, for exports no module imports, and for the television's modes | never here |

## Time

Without a switch every instruction takes one clock, copies are over at once, and the graphics engine takes 1 clock a command, 10 a vertex and half a clock a pixel at 166 MHz. A program then runs faster than on a PSP: the three below 1.3, 3.3 and 26 times.

### With `--psp-times`

`vitaemu` and `vitaemu-psp` have it; `--accurate` includes it. The core is interpreted then. The numbers are not ours and not from a Vita: others measured them on a PSP at 222 MHz with the bus at 111 MHz, and published them ([PPSSPP's pages on the PSP's hardware](https://www.ppsspp.org/docs/psp-hardware/cpu/pipeline/), and for the vector unit [pspdev's vfpu-docs](https://pspdev.github.io/vfpu-docs/)). That the PSP inside a Vita is as fast at the same clock is an assumption.

**The core** (`AllegrexClock`). An instruction starts when what it needs is there and its unit is free:

- A result is there after 1 clock from the integer unit, 3 from memory, 4 from a multiplication, 34 from a division (18 if the number divided is below 65536), 5 from the FPU, 31 and 29 from its division and root, 5 from most of the vector unit, 7 from its sums and functions, 8 from a comparison. Some users take it earlier: a store its data, `mflo` a product.
- Divisions and roots keep the FPU busy to the end. In the vector unit a function takes a clock for each element, a product of matrices one for each of its elements, a division 14 for each.
- A branch that is taken takes 2 clocks more, a jump 1.
- After a store the next takes 3 clocks, or 7 after one of the vector unit.
- Both caches have 16 KiB in lines of 64 bytes and two ways, and the line used longest ago goes. A line takes 55 clocks from memory, 16 more if it is in another KiB than the last, 40 from the video RAM, 33 from the scratchpad, and 48 more if a changed line has to go first. Around the cache a load takes 40, 34 and 13; four stores can wait for memory while the program goes on.
- `cache` takes 6 to 64 clocks, by what it does and finds.

The tests `allegrex_clock_*` repeat what was measured there. Of 65 short sequences 58 are within half a clock of the measured time and 5 within one. Sixteen loads and stores that copy 64 bytes take 64 clocks, not 62, and eight stores around the cache 43, not 46. Three whole programs:

| | Measured, clocks | Here |
|---|---|---|
| CRC-32 of 4 KiB | 315,370 | 327,331 |
| Product of two vectors of 4096 | 94,864 | 93,763 |
| Going through a list of 4096 | 328,806 | 319,560 |

These say less than the sequences: how the compiler wrote the loops and how the list lay in memory is not published, so the loops are ours, and we took it that the program had just written its data. Without that the second would take 81,484, as nothing changed would have to leave the cache.

Where the two sources differ, on functions of vectors, the second is taken: a clock for each element instead of one for all.

**The caches** (`AllegrexCaches`) hold what is in them, not only its time. So a program sees through them what a PSP's would, and one that relies on more than a PSP does goes wrong here too: a list that was not written back is not what the graphics engine reads, and new code is not run before the old is dropped from the instruction cache. Without the switch memory is always up to date.

- A changed line goes to memory when it has to make room or `cache` says so, all 64 bytes of it. A store to a line that is not there brings it first. Bit 30 of an address goes around, and so do the hardware's registers (`0x1C000000` to `0x1FBFFFFF`) at any address.
- The instruction cache reads memory, not the data cache. Nobody else (graphics engine, copies, the ARM) sees either.
- `cache` by address: `0x08` drops, `0x19` drops, `0x1A` writes back, `0x1B` does both; `0x0A`, `0x1E` bring a line, `0x18` claims one with the bytes that lie there; `0x0B`, `0x1F`, `0x1C` the same and hold it, so that no other takes its place. By place: `0x04` and `0x14` drop the line used longest ago, `0x14` after writing it back; `0x06` and `0x16` let go; `0x00` and `0x10` put the tags of the two ways in TagLo and TagHi, `0x01` and `0x11` take them from there. A tag is the address from bit 13 on in bits 0 to 18, with bit 19 for a line that is there and bit 20 for a changed one.

What a program sees is from [PPSSPP's page on the caches](https://www.ppsspp.org/docs/psp-hardware/cpu/caches/), the tags from what the kernel does with them ([uofw](https://github.com/uofw/uofw), `src/kd/sysmem/start.S`). Assumed: a user's and a kernel's address of the same place are the same line; `0x03` and `0x13`, which the kernel gives beside `0x01` and `0x11`, let lines go, and `0x02` and `0x12` do nothing; TagLo is the first way; with both ways held the older one goes; both caches are empty after a reset. Any other command stops the run. Tests: `allegrex_caches_*`.

**The graphics engine** runs at the bus's clock and waits for its textures (`GeTextureClock`). Its cache has 8 KiB in lines of 16 bytes by 8 rows, 16 sets of four, and only the command TFLUSH empties it. A line takes 29 clocks from the video RAM and 218 from memory. Those two are worked out from two sprites that were timed, and the lines that the cache brings for them, so only the first two rows here test anything:

| A sprite over the whole screen | Measured | Here |
|---|---|---|
| filled | 0.61 ms | 0.59 ms |
| blended | 0.62 ms | 0.59 ms |
| with a texture of 256 by 256 in the video RAM | 6 ms | 6.0 ms |
| the same in memory | 41 ms | 41 ms |

A swizzled line is one piece of memory, and takes 53 clocks from there: a guess, as nobody has published a time. Commands, vertices and block copies are as without the switch, for the same reason.

**Copies** (DMACplus and the two general controllers) are over after the time that large ones take on a PSP: 126 MB a second within memory, 222 to the video RAM, 308 from there, 240 within it.

Not modelled: that the core, the graphics engine, copies and the ARM slow each other down (up to four times, as measured), the entry of an exception, and lines of a texture that outlive it, whose old picture a PSP would draw.

## Exactly

### With `--psp-exact`

`vitaemu` and `vitaemu-psp` have it; `--accurate` includes it. It is for the graphics engine and for the core's vector unit. Without it both calculate in the PC's floats, and a picture may be off by a little: the lowest bits of a colour, a pixel at the rim of a texel. With it numbers, rounding and order are a PSP's, as far as others measured and published them: [PPSSPP's pages on the PSP's graphics](https://www.ppsspp.org/docs/psp-hardware/gpu/) and its software renderer (`GPU/Software`, "Copyright (c) 2012- PPSSPP Project", GPL 2.0 or later), from which the tables of the reciprocals, roots and slopes and some test values are; [uofw](https://github.com/uofw/uofw) says how the driver sets the order of depth buffers. The code is ours. What was compared with a Vita is below; that the PSP inside it calculates like a PSP in the rest is an assumption.

Code: `ge_exact` (numbers), `ge_exact_vertex`, `ge_exact_draw`; the rest is where the other way is. Tests: `ge_exact_*`, `psp_mirrors`, `psp_bench_exact`. A picture takes the PC up to two and a half times as long to draw.

| | With `--psp-exact` | Without |
|---|---|---|
| Numbers | floats with 15 bits after the point, cut off, never rounded; sums without spare bits; reciprocals and roots from tables of straight pieces | floats of the PC |
| What goes across a triangle | whole numbers and slopes in 1/2^14 for each sixteenth of a pixel, from the leftmost corner, or the rightmost if the longest side is on the right | exact for the middle of each pixel |
| Texture coordinates | three numbers with a common exponent and 15 bits, divided at each pixel; not above 0, it is the last texel | floats |
| Sprites | the first column is `(x + 6) >> 4`, the first row `(y + 7) >> 4`; the slope is a product with the reciprocal of the area, so that a sprite of 16 by 272 that shows its texture 1:1 is a little blurred, and one of 64 by 64 is not | as triangles, without the blur |
| Lines | a pixel for each diamond round its middle that the line leaves; smooth edges from its distance | a pixel for each step; smooth edges stop the run |
| Very tall triangles (over 2730 rows) | the first of four pixels at the longest side goes by the last | as others |
| Light | 8 bits after each step, `((2a + 1)(2b + 1)) >> 10`; powers from an approximation; a normal of nothing is (1, 1, 1) or (-1, -1, -1), whichever the last command said | floats |
| Near plane | cut with the engine's numbers, colours in 256 steps | cut in floats |
| Pixels | alpha is tested before the fog and the colour after it; dither goes on before a colour is held to 255, and when clearing too; doubled factors go past 255 | as far as a program sees, the same; dither not when clearing |
| Curves | in steps of 1/256, with 16 bits; normals from the same steps | exact weights |
| Copies onto themselves | through four blocks of 16 bytes that wait to be written, which repeats a few bytes where the places are close | as if through a buffer |
| Depth buffer | stored in its order: bits 9 and 10, or 6 and one from 12 to 15, are the other way round, and with a picture of 32 bits bits 5 and up go round by one first; two mirrors of the video RAM undo it, for the engine, the core and copies | stored row by row; all mirrors are alike to the core, and stop the engine |
| Region 1 | taken off where a pixel goes, in steps of four across | only a border |
| What a vertex leaves out | is what the last one said, in another list too | nothing, or a normal to the front |
| Compressed textures | 5 bits are only moved up; the formats with alpha have the mode of three colours too | 5 bits fill 8 |
| A third CALL inside two | passed over | stops the run |

Both ways: textures larger than 512 (what is past it is not there), a palette for each level, and colours and fog that go straight across a triangle, not in perspective. Until 2026-12-27 they went in perspective.

What a game showed (Metal Gear Solid: Peace Walker, 2026-12-31): with `CULL` 1 the triangles that go clockwise on the screen are seen, with 0 the others; and `MINZ` and `MAXZ` are not looked at in through mode, where games draw rain, glow and fades with a depth of 0 or -1.

**Measured on a Vita (2026-12-31)**, with a program on its MIPS that sends lists and keeps the pictures, and the same in both ways here:

- The five texture functions with and without the texture's alpha and doubling, 5-bit textures and frame buffers, and blending with fixed colours, by the source's alpha and with all six equations: 48 pictures, each with 256 lights or colours by 256 texels or colours that are there; and fog, 8 pictures with every amount by every colour. The published formulas give all of them bit for bit (`ge_as_on_a_vita`). Until then the way without `--psp-exact` had formulas of its own, up to 3 of 255 off; as the PlayStation's emulator draws the last picture again with a little fog in 5 bits, colours went a step darker with each picture until spots were left.
- Copies whose rows are 8 to 2,040 pixels apart, from and to main memory and video RAM: 80 cases, all as the register says (`ge_copies_wide_rows`). Until then `--psp-exact` took more than 1,024 as 0, as was published for a PSP; the Vita's PlayStation emulator copies its picture to rows of 1,280, of which only one was left.

Not compared: light, the vertex numbers, triangles' edges and slopes, where fog begins, dither, filters and the choice of level.

**Ours, as nobody has published it:** the reciprocal of 0 (2^127); the fog along a line, and lines cut at the near plane (floats); where a sprite with two kinds of fog changes (its middle); which way the corners go of a sprite with a texture matrix; whether a vertex that is only read for the bounding box changes what the next ones leave out; smooth edges on anything but lines (drawn as others); lights of a kind that has no name (a stop); the points and lines of a curve's third kind.

### The vector unit

`vfpu_exact` has the arithmetic, `vfpu_tables.inc` the tables; the instructions are where they were. Rules, tables and measured values are from PPSSPP's issues [16946](https://github.com/hrydgard/ppsspp/issues/16946) and [21070](https://github.com/hrydgard/ppsspp/issues/21070) and its `Core/MIPS/MIPSVFPUUtils.cpp`; danzel, fp64 and unknownbrackets measured and worked them out. Tests: `vfpu_exact_*` with 164 results of a PSP, and `allegrex_translated_exact`. The translator leaves these instructions to the interpreter's functions.

`vtfm` and `vmmul` take the columns of the first matrix as its field names it: element i of `vtfm` is column i times the vector, element (column j, row i) of `vmmul` is column i of the first times column j of the second. So `vtfm4.q C110, E000, C100` is the matrix `M000` times a vector, and an assembler that writes the product as `vmmul.q M200, M000, M100` sets the transpose's bit in the field (`0xF004A088`; with `E000` it is clear). A game that turns its camera's matrix round with `vtfm3.t C130, E100, C200` (`0xF108A407`) has its world in the picture only so.

| | With `--psp-exact` | Without |
|---|---|---|
| `vmul`, `vdiv` | to the nearest; denormals are nothing on both sides | to the nearest, denormals as in the PC |
| `vdot`, `vtfm4`, `vmmul` | each product keeps two bits more, the lowest set if something was cut off; all are moved to the largest one's exponent and cut; the sum loses the two bits and is then rounded. `(1 + 2^-23) x 1.5` alone is one unit less than with `vmul` | one rounding at the end |
| `vrcp`, `vsqrt`, `vrsq`, `vexp2`, `vlog2`, `vsin`, `vcos`, `vasin` | 128 pieces of a parabola each; the lowest two bits of most results are 0. A sine is in steps of 2^-28, a logarithm has fewer bits the larger it is, and `vasin` is wrong by up to 2 % near 1, as on a PSP | rounded once |
| An angle's size | only five bits of the exponent count, so very large ones come round again | the true remainder |
| `vnrcp`, `vnsin`, `vrexp2` | a minus in the operand's prefix changes nothing | it does |
| `vrndi`, `vrndf1`, `vrndf2` | the PSP's generator, the last element drawn first, its state in the control registers | ours |
| A new NaN | `0x7F800001`, for products with their sign | `0x7FC00000` |

**Taken over from these, not measured:** `vadd`, `vsub` and `vocp` and the butterflies are to the nearest without denormals; `vscl`, `vmscl` and `vcrs` are as `vmul`; `vhdp`, `vfad`, `vavg` (by 1/n), `vdet`, `vcrsp`, `vqmul` and the smaller transforms are as `vdot`; `vrndf2` is as `vrndf1`, and pairs and triples of random numbers go as four do; that `vnrcp` and `vnsin` have the sign built in as `vrexp2` has; the random state after a reset, which is that of a new thread. The FPU is as it was: every result to the nearest.

## What polling costs

A loop of four instructions that reads a register, in host cycles an instruction (a loop over memory: 28 to 43): most registers 54 to 58, the time and the timers 63 to 67, the display's line and the line timer 65. Until 2026-12-24 a timer's control word with its interrupt on cost 369, because each look made a new event and ended the core's turn, and the line 126, because of a map. A turn that is not cut up is rounded less often: such a loop now runs 33,633,011 instructions in 101 ms instead of 33,633,041 (exact: 33,633,000). Nothing else counts differently.

## The ARM's end in the console

`compat.skprx` (3.65) touches three pages itself and asks the secure world for the rest:

| Address | What the driver does there |
|---|---|
| `0xE5070000` | the lines: writes ones to let line n through and to raise it, and reads both back |
| `0xE5071000` | the LCD DMA: sets it up at a start, and stops it before the console sleeps |
| `0xE8100000` | the shared SRAM: three mailboxes for calls, their returns, fifteen for its own interrupts, the controls |
| monitor call `0x11D` | a bank's word at `0xE8300120` + 4n |
| monitor call `0x11E` | power on, start and stop: pervasive's words (`pervasive.md`) with the ports stopped at `0xE8301200` and `0xE8301204` |
| `compat_sm`, on the security processor | the boot program into the SRAM, with its access word at `0xE8000004` |

ARM interrupts 68 to 70 are calls, 71 to 73 say that a return was taken, 74 asks for the display's line, which the driver reads from the panel's DSI (`0xE505004C`); 65 and 78 are the debugger's. Sound has no path of its own: it goes as calls, and the ARM's application plays it.

On the way down the driver stops the PSP's ports and empties the banks while the core still runs. A core whose port is stopped waits, so it never meets the empty banks; no picture is taken meanwhile either.

The unmodified driver loads and starts in every run of the console and enables its seven interrupts. The rest needs a PSP title with its licence: the application (`NPXS10028`) waits for one before its first call of the driver, `compat_sm` asks which kind of console it is on, and the driver wants the account's activation and the title's licence. None of that is made up here, so no run of the firmware lets the PSP's core go. `vita_machine_psp_driver` does what the driver does, register by register and twice over, with programs of our own on both sides.
