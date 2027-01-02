# The GPU

A PowerVR SGX543MP4+: four shader cores and what cuts a picture into tiles, at `0xE8400000`
(size `0x20000`), interrupt 52. A program of Sony's, the **microkernel**, runs on the cores and
takes commands from the driver. The driver loads it from the firmware, and VitaEMU runs it
([below](#the-microkernel)). What it sets to work is `Renderer`, which does the drawing on the host
(`STANDINS.md`, 106), and the 2D engine.

Sources: runs of the 3.65 firmware, and how its driver and graphics library build their
commands. What is not listed here is not known, and stops the run.

## Registers

Banks of `0x4000` bytes: every core at once, what they share, then each core's own.

| Offset | |
|---|---|
| `0x12C`, `0x130`, `0x134` | events, interrupts on, clear. `0x4000`: the microkernel has done something |
| `0x110`, `0x114`, `0x118` | the same for a second set: on, clear, events |
| `0x144` | a timer |
| `0xA0C + 4n` | sixteen places where programs are; bits 25:0 are the address over 64 |
| `0xA68` | the program of the events |
| `0xC78`, `0xC84`, `0xC38 + 4n` | which page directory the microkernel uses, and the directories |
| `0x8AC0`, `0x8AC8` | writing 1 starts the microkernel; tells it of a command |

The rest keep what the driver writes. The microkernel uses many more: see `gpu_units.cpp`.

## Memory

A directory of 1,024 entries, 4 MiB each: bit 0 valid, bits 3:1 the size of its pages (4 KiB to
4 MiB in steps of four), and where the table of pages is. An entry of that table: bit 0 valid,
and the page.

What asks for a page that is not there waits for good (`docs/STANDINS.md`, 401). The output names the address, and two
registers of the memory unit tell the driver of it: `0xC04` of a core, or `0x4C04` for what the cores share, has a bit
for the unit that asked (1 textures, 3 the control stream or the indices, 4 copies, 5 the picture, 9 depths and the
counts of what is visible, 10 the shaders' memory and what the PDS loads, 12 shaders, 13 programs of the PDS), bit 16 for
a page that is missing, and bit 18 if the directory already has nothing there. `0xC08` beside it has the page's address,
which address space it was (bits 3:0) and what of the unit asked (bits 8:4).

Only the part that asked stands still: the geometry, the picture or the copy. The microkernel goes on. From one tick of
its timer to the next it compares counters of all three, and tells the driver of one that is busy and does not change.
The driver then saves all registers, a thousand and more that nothing else is known of: from a fault on those read as 0
instead of ending the run. What follows is the firmware's own doing. A dev kit in development mode shows a screen that
says that the GPU has crashed, writes a core dump, which takes it half a minute, and switches itself off; a console in
release mode starts anew after three seconds. That was tried with a fault made up in the picture of the home screen.

If the microkernel itself asks for such a page, all of the GPU stands still. The driver counts how many tasks there were
and finds that none comes any more. So it is after a kernel crash, which wipes the page tables while the GPU draws. With
`--gpu-model` nothing tells the parts apart, and each fault is one of this kind.

## The microkernel

It is not a program that goes round and round. Something happens, a task starts, does what there is to
do and ends; what has to stay is in registers that all tasks share, and in memory.

- **Events.** Two words have a bit for each thing that can happen: the timer, the end of a geometry, a
  picture or a copy, the driver writing `0x8AC8`. A small PDS program (`0x8A68`) computes with the two
  words, branches, and starts the task at one of several places. What happens while a task runs is
  told to the next one. The driver's writes are counted, and each starts a task of its own: the microkernel takes
  one command from its queue for each, and never looks whether there is another. That the chip counts them
  follows from this program; it was not measured (`docs/STANDINS.md`, 400).
- **`EventCore`** is the processor: 32-bit whole numbers, one lane. A task has 128 temporary and 128
  primary registers, four predicates, two index registers and a link for calls. It reads and writes
  memory and the GPU's own registers, takes locks and starts further tasks, also on the other pipe. An
  instruction that is not known stops the run. The tasks of one pipe run one after another, those of the two pipes
  beside each other. That follows from the program, which changes what its tasks share without a lock: two at a time
  would both find the same picture ready and start it twice. On a kit nothing spoke against it, but it cannot be seen
  from outside (`docs/STANDINS.md`, 420).
- **`GpuUnits`** is what lies behind the registers. A request to load, store or forget something is
  answered with a bit in a status register, 100 clocks later. The unit for [geometry memory](#geometry-memory) is apart. Geometry (`0x200`), a picture (`0x428`) and
  the words of a copy (`0x4180`) go to the renderer and the 2D engine with what the registers
  say, and an event tells when the time for them is over. Counters that the microkernel compares
  with what they were 1 ms ago, to see whether a part hangs, go on while the part works.
- **Its time.** An instruction takes 4 clocks, for a pipe takes turns between four tasks and this one is alone:
  assumed, not measured. A tick of its timer is 60 instructions, a scene of the home screen about 3,000. What
  happens meanwhile waits until the task has ended. It works ahead by up to 256 instructions, but what others see
  at once waits for its time: the bits for the driver, the start of a geometry or a picture, the stop of the
  shader cores. So the driver may find a word in memory 9 microseconds early, no more.
- **Beside a picture** it is slower, for its tasks have only the first pipe of the first core, and there the pixels' tasks
  have their turn whenever it waits for memory. A dev kit showed both: a long pixel program that ran on that pipe
  alone held up the geometry of a scene without any shape as much as on all sixteen (9.1 ms instead of 0.7), and on the
  other pipes not at all. Each of its waits then takes 100 clocks more, and 75 for each
  instruction that a pixel's program goes through between two textures that it asks for, for the part of the picture's time
  that the programs take. The geometry of such a scene has some 225 waits, a copy 120.
- **Who works.** Two bits for each task of a core (`0xAA4`, `0xAA8`, `0xB80`, `0xB84`) say that it is at rest or
  runs: one runs for geometry that is being made, one for a picture, and the microkernel's own is seen in the
  first core only. The counters of a core's tasks have a bit for "all have ended". Before the microkernel
  changes the geometry memory of the one side while the other works it stops what feeds the shader cores
  (`0xA74`: bit 0 for geometry, bits 0 to 2 for all), waits until nothing changes any more and all are at rest,
  and lets them go on afterwards. Here the part then stands still for as long. The status of the clocks
  (`0x8008`, `0x8010`, `0x4008`, `0x4024`) reads as all on while anything works, and as off otherwise: the driver
  waits for that before it takes the power away. The first of them goes with the picture alone, for the
  microkernel waits for it itself.
- **Memory** is seen through one of the page directories, by a number for each unit in `0xC78`. The pages
  are remembered until a write to `0xC34`, as on the chip. A page can be a device's: that is how the microkernel
  leaves marks in the [performance monitor](interconnect.md#the-performance-monitor-0xe50d0000-size-0x2000).

Checked with the 3.65 firmware for development kits: the start, the home screen, sleep, a film, and the Browser,
Photos with the camera, Content Manager, Music, Settings, Trophies and Videos. The last picture of the film and of the
applications is the same to the bit as before the microkernel's instructions took any time. Only the balls of the
home screen, which sway all the time, are a moment apart. With the consumer firmware for kits: the
start, up to the choice of a language in the first setup. The driver's copies were tried with a fill, a
copy and a halving that were put into the shell's own ring, since nothing in the firmware copies.

On the home screen it costs about 4 % of the time that the machine's thread needs, and the count of the
geometry memory about 3 %. Its own instructions are contained in the fixed parts of the
[formulas](#what-takes-how-long), which were measured from outside. So what it took before a part began,
and what it will take from the end of the part to the bit for the driver, is taken off that part's time. What it waited
for the pixels' tasks is not.

Tests: `gpu_events_*` for the processor and `gpu_units_*` for the units, with programs of our own.

**The model.** `--gpu-model` answers the driver as the microkernel would, without running it (`Sgx`,
`GpuQueues`). It knows neither priorities nor contexts that are held in the middle of a scene, and is only
there for a program that the microkernel stops at here. The next section is what it goes by; the
layout of the commands is the driver's.

## Commands

The word at `+0x10` of the event program is the address of the control block. In it: at `+4`
where the microkernel leaves its state for the driver, at `+8` a ring of 256 commands (written,
read), at `+0xB4` the commands, 32 bytes each. The first word is where the microkernel's code
for it is:

| Command | |
|---|---|
| `0x08A` | power: off, idle, on |
| `0x0A1` | hold a context, or let it go on |
| `0x0F6` | one more piece of geometry in a render context's ring |
| `0x0C1` | one more copy in a transfer context's ring |
| `0x113` | forget a context or a render target |
| `0x130` | look at the rings again |
| `0x151` | what the microkernel was built for |

A command in a ring waits until the counters it names have the values it names. When it is done
they are counted up, its status words are written, and the driver gets an interrupt. The last
piece of geometry of a scene is followed by the picture. All that takes time: see "What takes how
long". Power, hold and forget wait until nothing is being done (assumed by the model).

The copies, fills and halvings of `0x0C1` are done by `transfer.cpp`: see Transfers.

## Transfers

The words that libgxm's three calls make, for the 2D engine (PTLA). At most 25, and an end that the
driver puts after them: `0x80000000`. A colour key comes first: `2`, the value, the mask. Then:

| | |
|---|---|
| copy, halving | source, address, position (top byte `0x10`), size; destination, address; control, position, size |
| fill | source, address; destination, address (the same surface); control, colour, position, size |

A surface word: top byte `0x40` for the source, `0x50` for the destination; bits 23:22 the
layout (0 linear, 1 tiled, 2 swizzled), bits 20:16 the format, bits 15:0 the stride in bytes,
signed. A position and a size are x, or the width, in bits 25:13 and y, or the height, in bits
12:0. The control word is `0x60000000`, plus `0x10` fill, `0x20` a colour key, `0x100` with it
to pass what matches (else it is rejected), `0x80` halve.

Row y of a linear surface is at address + y * stride. Colours go through 8 bits: fewer are widened
by repeating them, more are cut to the top ones. A colour that the source lacks is 0; its alpha is
full if it has red, green and blue, else 0. Two bits of alpha beside ten of colour stay two bits.
Halving takes the mean of two pixels across and then of two of those, both cut down. A key is
matched against the source widened so, in the bits that the mask has and in no others; with Y, Cb
and Cr against the pair of pixels as the destination has it; with 10 bits on both sides against the
pixel as it is. Y, Cb and Cr change only their order. The colour of a fill is red, green, blue and
alpha from the lowest byte, or Cr, Cb, Y and alpha, or, for 10 bits, the pixel itself.

A copy goes from the top row down and reads ahead of what it writes. Onto rows of its own that are
further down it therefore keeps what was there only if they are close: measured, all is right with
up to 384 pixels between a pixel and its copy, nothing with 512 or more (1,024 in rows of 128), and
between the two it differs from run to run. Here it reads ahead the rows that hold 480 pixels.

The sizes, places, layouts and formats that the library refuses stop the run, and so do swizzled
Y, Cb and Cr. Tested by the `gpu_transfer_*` tests in `tests/tests_gpu_transfer.cpp`.

## What is checked, and what has no effect

Of the words that the driver gives with a command, those that are always the same are looked at,
and anything else stops: the flags (`0x17C00477` may be set) and the control word (`0xEFBC`) of a
geometry command; how many sources, statuses, patches and transfer words it has (8, 32 and 4,
12, 26); what the tiler is set up with (primitives `0x04000000`, control bits `0x02C80000` at
most, `0xA2` for the near clip, the two sample words, nothing redirected); and of the details of a
picture the pixel back end, the bias of the scene (`0xE9`), the two
measures of a triangle that stands on edge, and the tiler's samples, which must be the
picture's.

Of the state: words 9 and 13 are 0, but a block of 13 alone names the tiles that the end of a scene covers, for the tiler; a region has tiles and a mode only; the cull word has the
side, the least *w* and what the depth is made from only; a vertex has no other values than those named below; bit 10 of the
depth word is 0. A picture starts at its corner.

Read, and without any effect on a picture here: the frame and scene numbers; how many vertex partitions and how large the split of primitives; the layout
of the tiler's tile memory; the large-target bit; how the hidden surfaces are split between the
cores (`ISPRender`); the size of the tile's program and its data; the filter words of the pixel
back end (for making a picture smaller; the library leaves them 0, and with others a picture that is made smaller stops); bit 9 of the depth word, which the
library always sets; the back face's three words while drawing is one-sided; the width in bits
31:28 of the depth word for triangles that are filled.

What libgxm lets a program ask for and VitaEMU cannot do, so that the run stops with a message:

| | Why |
|---|---|
| Sums of products of `fixed` numbers (`19`) | how they are rounded |
| Dither on `S5S5U6`, the mean of 32-bit floats | the library refuses both |
| A cube map that does not clamp; Y, Cb and Cr in three planes with copies of less than 16 pixels a line | what is outside; the library lets these through unchecked or has them only for programs of older SDKs |
| Transfers of swizzled Y, Cb and Cr with two channels a pixel | how the pairs lie: on a dev kit every second block of 16 pixels stays as it was, and one of the three orders gives pixels of a place further; that was one picture of 16 x 16 |
| A fourth coordinate or alpha, a fog, or the place in a texture that the pixel program wants and the vertex program does not give | what is there instead; the library only warns. Of the first three values it is known: 0 |
| Clip planes of which one is left out, such as plane 1 without plane 0 | see "Clip planes" |

`STANDINS.md`, 391, says what programs on a dev kit would settle it.

## Geometry

A stream of words, by the top four bits of each:

| | |
|---|---|
| `0`-`3` | goes on at that address over 4 |
| `4`, `6` | runs a small program (PDS) that loads state, or constants for the vertices; with bit 18 of the second word [a fence](#the-fence) |
| `8`-`B` | draws: 22 bits of count, bits 29:26 the shape (0 triangles, 1 lines, 2 points, 3 a strip, 4 a fan, 5 triangles with marked edges), the indices, and the PDS program that loads a vertex |
| `C` | ends |

The fourth word of a draw, if it is not 0, is how many indices there are: they are gone through
again and again until the count is reached, and each time makes a copy of the shape. The PDS
program that loads a vertex goes by the vertex's number, or, with bit 17 of `67800070`, by the
copy's. That instruction multiplies 16 bits of the number by the stride. For numbers of 32 bits
three more follow: `67810030` (the upper half), `F7301030` (moved up by 16) and `47606070` (added).

Bit 0 of the indices' address is no part of it: the library sets it for a draw that was worked out before
(`sceGxmDrawPrecomputed`), and leaves it 0 for any other. Whether the chip does something else by it is not
known. Test: `gpu_picture_precomputed_draw`.

A vertex program can also ask for the two numbers themselves (the semantics `INDEX` and `INSTANCE`). They are
not in memory: `07800006` moves the vertex's to a register, `07840006` the copy's. Bits 9:8 and 5:4, which are
alike, and 17:12 say which word of the data has the register's number, in its bits 15:8. The library
repeats the last of them twice, which changes nothing.

Triangles with marked edges take four indices each: three corners, and which sides are there (`0x100` from the
first corner to the second, `0x200` from there to the third, `0x400` back). It only matters where the sides
are drawn as lines, or the corners as points.

### The fence

A program can put a fence between draws, after which later vertices read what earlier ones have written to memory. The
library makes a command of the stream for it whose PDS program starts the same small program on all 16 pipes, and the
stream waits. Each pipe takes a lock and counts itself in a register of the first core (`0x8B7C`). The last one has two
caches written back (`0x808` and `0x810`), waits for the bits that tell that it is done (26 of `0x12C`, 7 of `0x118`),
and clears them and the count. Then each gives the lock back, writes a byte of its own to memory, waits until that is
there and lets the stream go on (`0x4390`).

`src/hw/gpu/fence.cpp` runs that program, with the processor that has the microkernel, 16 times beside each other. The
renderer draws the vertices of one command before it looks at the next, and memory always has what was written to it, so
all that is left to do is to look at textures again, and the time that it takes. What is assumed is in `docs/STANDINS.md`, 403.

### State

The rectangle of tiles has its mode in the top two bits: 0 it does not count, 1 nothing is drawn, 2 nothing
outside of it, 3 nothing inside.

A block of state is a word that says which words follow: depth and stencil (0-5), the programs of
the pixels (6), the rectangle of tiles (7), the viewport (8), what a vertex has (10, 14), the
least *w* (11), culling (12), and which texture coordinates are kept as 16-bit floats between the
vertices and the pixels (15, a bit each: read from what the firmware's programs do, not proven).

**What a vertex has** (word 10), in the order in which its program gives it: its place, four values; colour 0
(bit 11) and colour 1 (bit 10), four each; the fog (bit 9), two registers of which only the first is
used; texture coordinates 0 to 9, two to four each, as word 14 says, three bits for each; a point's size (bit 8); and for each
of the eight planes that shapes are cut at (bits 7:0, the first one lowest) its distance to that. The top eight
bits say how many registers it all takes, bit 12 is always set. The size and the distances are not kept for the pixels.
Seen in small programs of our own that the SDK's compiler translated.

Of the cull word (12): bits 1:0 the side, bit 14 the depth is made from 1 / w, bit 15 there is a least
*w* (word 11), bit 16 no viewport.

Of the depth word: bits 24:22 the test (1 nearer, 2 the same, 4 farther, and their sums), bit 20
the depth stays as it is, bit 21 no colour, bit 8 a stencil test, bits 27:25 the kind of pass,
bits 17:15 the polygon mode, bit 19 the last pixel of a line is filled, bits 31:28 the width of
points and lines less one.

## Programs

**PDS** programs copy: memory to registers for a vertex or for constants, interpolated values
and textures for a pixel, and then they start a USSE program. Their data come first, in two
banks of two words in turns: words 0 and 1 of every four are the first bank's, 2 and 3 the second's.

They run on a processor of their own, `src/hw/gpu/pds.cpp`, which is the same for vertices, pixels, state and the
microkernel's events. An instruction has 32 bits. The top five say what it does:

| | |
|---|---|
| `00` | a move: bits 3:0 say to whom (2 a value for the pixel, 3 a load from memory, 4 a texture, 5 the start of a shader, 6 a register), and four fields of two bits each choose among two words of either bank |
| `05` | the same for a load, whose address is the sum of two of them |
| `08`, `0C` | a sum; a product of 16 bits by 16 |
| `10` | tests for zero, for the predicate |
| `12`, `15` | a branch; the end |
| `19`, `1A`, `1E` | and; exclusive or; a shift to the left |

Bits 26:24 are the condition: 7 always, 0 the predicate, 3 the last vertex of those that go on together. What computes
leaves its result in the banks, behind the data. In the place of two words of a bank there can be one of two numbers: that
of the vertex and of its copy, or the two words of what has happened. Any other instruction, a bit that nothing is known
of, or a word that was never written stops the run.

A program runs for each vertex. All that the library's programs work out of the two numbers are sums and products, so
that one run with both left open gives the addresses of all vertices as a sum: a constant, and so many times each half of
each number. That is what happens if nothing is said. A program that branches by the number, or tests it, runs for each
vertex, and with `--interpreter gpu` every program does. Both give the same.

What a pixel is given is one word each: bits 15:12 the value (0-9 texture coordinates, 10 and 11
the colours, 12 the fog, 13 the pixel's place on the screen, 15 none), bits 23:22 how many channels less one,
bits 29:28 and 20 the format (coordinates: 0 32-bit floats; colours: 0 bytes, bit 20 32-bit
floats; both: bit 29 16-bit floats), bits 3:0 the coordinates at which a texture is read (15
none). Bits 25 and 11 say that no more values, or textures, follow. Bit 16 asks for the value, and bit
4 for the texture's place, inside the shape (see "Samples"); bit 30 gives the place in a point. The PDS
instruction says how many registers the value and the texture take, and the next one the format of
what a texture gives. How the values come about is in "Values between the corners".

A program has one phase or more. Each begins with a head, `FA44` in its upper half, and names the place of the next
one; the last one's kind is `0700`. The others (`0000`, `0100`, `0800`, each with `2000` or without) say how it
runs beside other pixels, which is of no effect here. Bit 19 says that a phase has no instructions of its own: the
library makes such heads where a program is blended for each sample, or leaves the colour as it is.

A picture is written as four bytes a pixel, or, with bit 24 of the first word that the end of a
tile gives, as four 16-bit floats, eight bytes a pixel: then a pixel program has two output
registers. Bits 21:20 are the order of the channels, as for textures (format 0x1B; 0x0B is one
16-bit float).

**USSE** instructions are 64 bits, by the top five:

| | |
|---|---|
| `00`, `03` | multiply and add; `03` also dot products, with the internal registers |
| `01`, `02` | multiply, add, least, greatest, slopes, dot product: 32-bit and 16-bit floats |
| `04`, `05` | two operations at once, on three and on four channels: one writes any register, the other an internal one |
| `06` | reciprocal, reciprocal root, logarithm and power of 2, of one value |
| `07` | move; or choose one of two by a test of a third, for each channel |
| `09` | test a value, a sum, a difference or a product, and keep the answer in one of four predicates |
| `0F` | the same kept as a mask for each channel: a byte each, all ones, or the number 1 |
| `08` | convert between formats |
| `0A`-`0D` | and, or, xor, shifts |
| `10`-`12` | blend four bytes with four; `11` with factors of a third |
| `13` | multiply and add four bytes |
| `14`, `15`, `1A` | multiply and add whole numbers: of 16 bits, two of 16 bits, of 32 bits |
| `1C` | read a texture: smaller or larger by the pixel's neighbours, by a level, or by slopes that the program gives |
| `1D`, `1E` | read up to 16 words of memory; write a word, a half or a byte |
| `1F` | phases, waits, branches, steps of repeats, the end |

Of the blends, bit 14 of the lower word of `10` has the alphas' difference the other way round than the colours'.
Where `12` has the saturated factor for all four channels, that of the alpha is 1. All of the library's blends of four
bytes, with every factor on either side, give what a dev kit gives.

Two index registers, which the microkernel has as well, hold a number for each lane, of which the lower 16 bits count.
Whatever works on whole registers can set them (target bank 2 with bit 51, a bit for each in the number). A register
that lies so many past the one an instruction names: bank 0 or 3 with the bit of an operand, the lower or the higher
of the two, or bank 3 of a target, the lower one; two bits of the number are then the bank, the others the place. The
number counts pairs of registers in an instruction for floats, single ones in any other; a conversion counts pairs on
the side where floats or 10-bit fixed point are. What lies past register 127 stops the run if a pixel that is drawn
asks for it. In the model other instructions, which take no time, fetch such a register before and put it back after.

A constant above 63 is no number but tells something: 80, in bit 0, whether the triangle is seen from behind (it runs
against the clock on the screen; points and lines never are), 81 the pipe, 109 the core. 87 and 88 are a pixel's x and
y in its tile, and 107 names the tile, x in the lowest byte and y in the next, both in steps of 16 pixels. The chip's
tiles are 32 x 32 samples, so that with four samples a pixel the place in one goes up to 15, and with two only y does.
A program that runs once for all pixels may ask for the tile too: it then runs for each tile
(`gpu_picture_tile_and_pixel`). 84 has a bit for each sample of a pixel that the program runs for, see "Samples".

A test of floats can keep the value that it tested in a register as well (bit 20), and then also takes the lesser or
the greater of two. `1C` with bits 38:37 set gives, for a shadow that is worked out in the program, the four pixels
that would be mixed there, a register each, and then how much each counts as four 16-bit floats, in the opposite order.

A register is 32 bits: a float, two halves or four bytes. Bit 18 of the high word ends a program
in groups `03`, `06`-`08`, `0A`-`0D`, `10`-`15` and `1A`. Blending is done by the pixel program
itself, which finds the colour that is there in its first output register.

Most instructions can be made to count only where a predicate is true, or is not. Those of the microkernel that read
and write registers (`FE`) have two bits for it, 10:9 of the upper word: the first, the second, and 3 for "not the
first". It is how the microkernel drops the pages it remembers, all of them (`0xC34` = 8) or the tables' (4), by one
of two such writes in a row. A branch says how many instructions on, or back, from itself. Vertices and pixels run 64
at once: when they part at a branch, those furthest behind go on first until they meet again. A move that repeats goes
on two registers each time, or by the steps that an instruction before it gives (`FA10`; `FA14` the same). A dot
product that repeats writes the next channel each time, of the next four registers, the next internal register or both
(bits 48:47). `FB10`, and `FB14` the same, has registers further on than their numbers until the next one: bits 47:36
for the target, 35:24, 23:12 and 11:0 for the three operands. A compiler needs it where a choice between whole numbers
has only six bits for a register. It counts for those choices, for multiply and add of 32 bits, and for tests, shifts
and the like, whose two operands take the last two; and for moves, multiplications and additions of 32-bit floats,
where it counts in pairs of registers. Of a test that keeps a mask it counts for the second operand alone. It does not
count for numbers and constants. How that is known: a value is written under one number and read under another, and
the pictures of a program with all of these are right only so. The rest stops the run (`gpu_usse_further_on`). `FD10`
and `FD14` with nothing in their low word end the rule that a register of four bytes from 64 on is one of 10-bit fixed
point: a program with bytes in more than 64 registers begins with it, or has it before them. A compiler puts `FD10`
with `100` after such a place. No program that was seen has bytes in a high register behind that, so what it says of
them is not known, and such a one stops the run (`gpu_usse_high_registers_of_bytes`). A test for nothing but the sign
of a number shifted to the left is one for a bit of it (`gpu_usse_bit_at_sign`). The orders of channels that `00` can
name are the same for floats of 16 and of 32 bits; all four channels count when it writes an internal register
(`gpu_usse_orders_of_four`). An address for a load is one word short of the first word, unless the instruction says
that it is not. So is one for `1E`: an offset that is a number counts what is written, words, halves or bytes, one in
a register counts bytes. Where a load takes several words, only the low half of that register is the offset. Above it
Sony's compiler has a 1 (all five programs with an index into a table of constants that were seen, of 116), which
would be 64 KB as a part of the offset: KOF XII's fighters are drawn so. A load has a third operand that is no part of
the address. All 11,239 loads in 2,631 programs of Sony's compiler have a 0 there; a program written without it leaves
register 0 there, with a number of its own in it, and runs on a Vita. With bit 6 of the upper word, which none of them
has, the third is taken to be a limit, and the run stops (`gpu_usse_memory`).

What a program writes (`gpu_picture_vertices_write`, `gpu_picture_pixels_write`):

- Vertices write in their order, and one reads what those before it wrote, if they are more than 64 apart. A program
  that writes and reads the same place in one run finds what it wrote itself.
- The chip shades an opaque pixel only when nothing opaque lies over it any more. So what an opaque pixel's program
  writes waits here until the tile is done, and is dropped if another opaque pixel covers all of its samples. Where
  something is drawn that needs the colour below it, if only in one pixel, all that is in sight in the 32 x 32 tile by
  then is written first, as on a dev kit. If that shape is hidden itself, nothing is.
- Tiles write line by line, one after the other, so that it is the same every time. On the chip they do not.
- A pixel that is taken away by its program, or fails a test that comes after it, writes nothing.

Every instruction in the shader programs of the 3.65 firmware's modules is known (163 different ones), and
in the SDK's 251 sample programs. The same was looked at in 910 small programs that were written to have the SDK's
compiler use all that it can: eight of them stop, for a sum of products of `fixed` numbers.

## Textures

Four words: filters and what is outside, layout, format and size, address, palette and the order
of the channels. Layouts: swizzled (x and y bits in turns, y first), linear, tiles of 32 x 32,
linear with a length of its own, and cube maps. A swizzled texture of any size is placed as in the
powers of 2 that hold it. Formats: all of the library's but ETC1, which it refuses at its level.
A 1 that the order of the channels puts in is the largest number of the format: all ones, or
`0x7FFFFFFF` for signed integers.

The top bit of the fourth word says that whole numbers are read as 0 to 1 (signed: -1 to 1, the
least one too); without it they are read as they are. 2-10-10-10 is always 0 to 1. Bits 28:27 of
the first word turn channels from sRGB (8-bit kinds only): 1 red, or red, green and blue; 3 red
and green of two channels. Alpha stays. 32-bit integers and floats come as their bits and cannot
be mixed; X8U24 with its first order gives the 24 bits of depth as an integer, else 0 to 1.

PVRT and PVRT II (`texture_blocks.cpp`): a block's colours are first widened to 5 bits, their alpha
to 4. The mean of the four blocks around a pixel is taken from those, with 4 shares each way (8
across at 2 bits a pixel), and only then made 8 bits; then the pick mixes the two in eighths, cut
off. At 2 bits a pixel the picks between are the rounded mean of the eighths around. PVRT II's
second bit, taken from the upper left of the four blocks around a pixel, turns the mixing off; the
pixel then has its own block's colours, or (with the first bit) one of a palette of the four
blocks'.

Y, Cb and Cr are turned into red, green and blue with one of the two conversions of the scene: in
three planes (bit 0 of the order puts Cr first, bit 1 chooses), in two planes (bit 0 clear: Cr in
the first byte of each pair) or two pixels in four bytes (orders 0 to 3, bit 2 chooses). A
conversion is six words of the render details, two numbers to a word: what Y, Cb and Cr each add
to red, green and blue (12 bits, 512 is 1), then what is added to each (13 bits, 2 is one step of
255). The words are at 52 and 56, their last two at 60 and 62, and 61 and 63. Planes are spaced as
for powers of 2 unless the texture was made with a count of no copies (15). A smaller copy is a
whole picture of its own, its planes behind each other, and starts behind the one before; its Cb and
Cr are half as wide and high as its Y, rounded up.

A texture can have smaller copies of itself: bits 20:17 of the first word are how many more (15: made with none at
all). It is a limit: with more than the picture has sizes the last is that of a single pixel. The library refuses
that, but a program with streams of its own gives 14 for all of its textures, and a dev kit then reads the single pixel
at every level past it (`gpu_texture_copies`). Swizzled, they follow the picture
without a gap, each half as wide and high as the one before (the pictures in the firmware's own files prove the
order); linear and tiled ones are spaced as for the powers of 2 that hold the picture. Bit 9 mixes the two nearest
ones; without it the nearest one is read. Bits 26:21 are added to the level, in eighths, 31 being nothing. A least
level is in bits 27:26 of the fourth word and, its high half, bits 1:0 of the address.

The level: one for every square of 2 x 2 pixels, from its first line and its first column. How far
two places are from each other is worked out with few bits: both are cut to 13 below their first
one, the smaller then to 14 below the first one of the larger. A way, in pixels of the texture, is
as long as its longer part and half the other one, that cut to 10 bits below the first one of the
longer; the longer of the two ways counts. The logarithm is a straight line from each power of 2 to
the next, which is how a 32-bit float has it, in steps of 1/64, cut down. The bias is added after
that. The nearest copy of such a level is the closest one, that of a level which a program names is
the one below.

Which of the two filters: that for smaller pictures from level 0 on where two copies are mixed, or
where the texture was made with no count of copies; else from level -1/2 on, where the next copy
would begin if there were one.

### How pixels are mixed

Measured on a dev kit (see "What was measured").

- A place is cut to 1/64 of a pixel on each way; so is what lies between two copies. The two pairs
  across are mixed first, then those two, then the copies.
- Bytes, and what is made of fewer bits or of blocks: at each step (a (64 - n) + b n + 32) / 64, cut
  off. The channel is divided by its largest value at the very end, and that quotient has 16 bits
  after the point, the rest cut off. Whole numbers of 16 bits do the same with 16 bits.
- 16-bit floats, the packed small floats and 2-10-10-10: both in units of the last bit of the
  larger one, cut off, then the sum as a 16-bit float again, a half rounded away from 0. As soon as
  two copies are mixed, what is below the least number with all its bits is 0.
- 32-bit values are not mixed at all: the pixel is read, whatever the filter.
- With gamma all four channels are 16-bit floats before they are mixed.
- A colour that the format lacks is 0, and the 1 of a swizzle is what 1 is stored as: 1 for a
  32-bit integer.

A cube map has its faces one behind the other: +x, -x, +y, -y, +z, -z, laid out as in Direct3D.
Its level is from where the first pixel's direction and those beside and below it meet the face
that the first one points at, even if the others point at another face. A place in a face is the
quotient, cut to 16 bits after the point, plus 1, halved. Where a program gives the slopes, they are
taken as ways in the face as they are: the program has done the division.
With a count of copies each face has room for all of them down to 1 x 1, rounded up to 2 KiB for
large ones. A border (modes 4 to 7) lies before the pixels: the corners of 13 sizes, then the four
edges (below, left, right, above) of every size from 1 up. Mode 5 goes all the way into it, mode 7
half, 4 and 6 leave it out.

## Reading a texture from a program

A fetch for every pixel (PDS): bits 9:8 of the iterator's word say how the coordinates are
taken, 1 as they are, 2 the first two divided by the fourth, 3 as a direction into a cube map.
The instruction that fetches has in bits 5:4 what is given (0 the texel as stored, 2 16-bit
floats, 3 32-bit ones) and in bit 6 that the program asked for fewer than four channels (see below). The
registers it takes can be more than it fills.
Iterator `F800` with a texture has no coordinates: it is the pixel of the same place, for what the
target held before, and gives as many values as that has, two 32-bit floats for example.

What a query gives of a texture with one or two channels, if it asks for fewer than four, or if the
order of the channels is the first one: of one channel that one as a 32-bit float (the fourth from
order 6 on), or with 16-bit floats that and the fourth; of two channels both, the second being the
fourth in orders 2 and 3. Of any other texture it gives all four, whatever is asked for. X8U24 gives
its depth, or two values as 16-bit floats.

Instruction `1C`: bits 43:42 the coordinates (one, two, or a direction), 41:40 the level (by the
neighbouring pixels, the same with a bias added, given, or by slopes: of a cube map three values
across at the operand and three down four registers on), 47:46 what is given, as above, and bit
51 that fewer than four channels were asked for. Projection is the program's own division.

As stored is a texel's channels in the order the swizzle gives them, each at its width, the first
in the lowest bits: bytes, 16-bit whole numbers and floats, 32-bit values with every bit. What
is taken apart into bytes (4 to 6 bit channels, blocks, palettes) is given as those bytes.

## Fixed point, local memory, byte tests

10-bit fixed point (lowp) is signed, 1.0 is 255, and counts for no more than 510 with either sign.
The four channels lie one behind the other in 40 bits, from bit 0 of a register up to bit 7 of the
next. The instructions for four bytes (`07`, `09`, `0F`, `10`, `11` and `13`) take it by the
register's number: 64 and up is the register 64 lower, and the next. A product is divided by 255 and
rounded to the nearest, sums after that are held at 510.

`1D` and `1E` with bit 10 of the upper word work on the memory that is each instance's own: a
base, and a register with the offset in its low half and the size of one instance's part in the
high half. Or both are one number: the word in its low four bits, and the size in pairs of words
above them. It is kept in the machine for one run; reading what was not written stops, and so does
a place outside of the part, which on a kit is another pixel's.

A test of bytes (unit 2, operation 8) compares one byte with another, without a sign.

## Colour surfaces

The first word that the end of a tile gives: enabled (bit 16), the format (bits 31:28 and
24:23), the swizzle (21:20) and the layout (27:26: linear, tiled, swizzled). Then the address,
the stride in pairs of pixels less one, the least x and y with the logarithms of the size in
tiles of 16 above them, and the greatest x and y. Nothing outside the least and greatest is
written.

A pixel is the first bytes of its output registers: of 8, 16 or 32 bits a channel, one to four
channels, in the order of the swizzle. Or it is packed from them (`colours.cpp`): from four bytes,
or from 16-bit floats for the formats that need more than eight bits.

- Bytes to fewer bits are cut off, and so are floats that become whole numbers; what is not
  a number is 0. The small floats of `F11F11F10` and the shared exponent of `SE5M9M9M9` are made from
  16-bit floats.
- Gamma (sRGB) is put on red, green and blue; of one channel on that, of two on the first or on
  both. The registers then hold 16-bit floats.
- Dither, for channels of 2 to 6 bits: a square of 4 x 4 steps, mirrored in its own way for each
  channel, is added before the bits are cut off. `U2U10U10U10` stays as it is, its alpha too.
  `U8U3U3U2` has red in the lowest bits then, and blue without it.
- The two signed channels of `S5S5U6` lose their sign when they are made from 16-bit floats: -1 to 0 and 0 to 1
  both become 0 to 15. That what lies beyond -1 and 1 is held there is an assumption.

A tiled surface is tiles of 32 x 32 along its stride; a swizzled one takes the bits of x and y in
turns and must be written whole. The downscale stops.

The last word that the end of a tile gives says what memory gets of several samples: their mean,
or every one of them, as if the picture had so many more pixels. The mean of whole numbers is their
sum, cut off downwards. 16-bit floats are added one by one, or in pairs where a pixel is one
register, and what is below the least number with all its bits counts as 0; what is not a number
becomes `0x7E00`. 32-bit floats have no mean.

A state that leaves out the viewport gives positions on the screen: not divided by w, not cut at
any plane, and no side of a triangle is culled. The w given is what the values are multiplied by.

## Drawing

Corners are transformed as the geometry comes. When the scene is complete, up to 24 host
threads draw tiles of 32 x 32 pixels, each from the background program to the last triangle, and
write them to memory. The tiles do not share anything, so the picture does not depend on the
threads. A program runs for up to 64 pixels at once, see "How a program runs". A tile that was
drawn before from the same things is not drawn again, see "What is not done again".

Drawn so: colour as below, one, two or four samples a pixel.

A shape is cut where its w falls below the least one (word 11 of the state), and where a vertex's z,
before the viewport, leaves the range from -w to w. Of a point its corner decides: it is there as a
whole or not at all. A corner is placed with 1 / w as a 32-bit float (see below); the products with
that and with the viewport are not rounded in between. Places are then rounded to 1/16 of a pixel. Front
faces are those that run **with** the clock on the screen; cull mode 1 leaves those out, 2 the others.
A sample right on a left or an upper side belongs to the triangle, one right on another side does not.

**Clip planes.** A vertex program can give the distances to eight planes of its own (`CLP0` to `CLP7`). What has a
distance below 0 to one of them is cut off, in the same way as at the near and the far plane. The instruction that works a distance out is a dot product with bit 54 set and the plane's number in bits 36:34,
and writes it where the vertex has it; the compiler's programs have the two always agree, and only the place counts here.
Without the viewport nothing is cut, on a dev kit as well. All eight planes cut there in the same way, as long as the
program gives them from plane 0 on without leaving one out. The chip reads the distance to plane 5 from the sixth place behind
the other values, but the compiler has a program write those that it gives one behind the other. So with plane 5 alone it
reads what nobody has written there. What that is cannot be known, and the run stops.

**The depth** of a corner is z / w times the viewport's third scale, plus its offset. With W buffering 1 / w takes the place of
z / w; the shape is cut by z as before. The depth is not held below 1, in memory neither: with a w of 0.25 it may be 2.5. A
pixel's program can ask for the depth and for 1 / w at its place, as the third and the
fourth value of its place on the screen (`WPOS`). It is given the depth as it is given any value between the corners, so its last
bits are others than those of the depth in memory. A dev kit has all of that so: the place and 1 / w to the bit, the depth but for
its last bits (`gpu_picture_place_of_a_pixel`).

A triangle that is cut may have four corners or more. The chip draws what is left as a fan of
triangles round one corner, each with its own values, for the new corners are rounded to 1/16 of a
pixel as well. It cuts at all planes first; which one comes before which is of no effect. The middle of the fan is
the corner that comes last when what is left is gone round from the triangle's first corner on, over the second and the
third, or from what is left of the first (`cut` in `src/hw/gpu/renderer.cpp`). So if the side from the first to the third
was cut at one plane, the middle is the new corner on it (`gpu_picture_fan_of_a_cut_shape`).

The order of the three is that of y by size, before the division by w, to the last bit. Of two alike the one above
0 comes first, and of two that have the same y the one with the lesser x by size. In which order they
were drawn is of no effect. (With x alike as well but for its sign, the one above 0 is first here;
that was not measured.)

A new corner is worked out from the two of the triangle's own that its side runs between, also if the
side was cut at the other plane before, and is rounded once.

A program on a dev kit drew 1,024 cut triangles: 704 with corners of the same y but for its sign, 128
where they are nearly the same, and 192 with a w near 0 or below it. All of them have the kit's pixels
here, none more and none less, and for every one of them the values are nearer to the kit's with this
fan than with any other. The same goes for eight that a second program had cut by up to four of a vertex program's own planes.

The 1 / w of a corner is a table's, but not the one the shaders have: 128 parabolas over the way from
1 to 2 (`one_over_w` in `src/hw/gpu/planes.cpp`). With `t` the 16 bits below the first 7, less 2^15:

- `start * 4 + slope * t / 2^13 + square * t^2 / 2^28`, in sixteenths of the last of 24 bits, plus 8
  of them, cut.
- Both products are made in lines, two bits of `t` or of the square's coefficient a line, and each line
  is rounded on its own: to a sixteenth, and to a quarter of one. A line below 0 has its bits turned
  round without one being added. The lowest bit of the square's coefficient is a line of its own.
- `t` goes into its square without its two lowest bits, and the first 12 bits are kept of that.

A power of two gives an exact one. In one of six places the nearest 32-bit float would be another one.

The depth is even over the screen. The depth bias is added at each corner: so many units of the
last bit that a 32-bit float of that corner's depth has; then the slope factor times the sum of the
two slopes, whichever way they go. What is below 0 is 0.

### Values between the corners

A corner has each of its two colours as four bytes: what the program gives is held from 0 to 1 and rounded to 1/255 there,
not at the pixels, and once more at a new corner where the shape was cut. The other values stay 32-bit floats. A colour from
2.5 to -0.7 is a ramp from 1 to 0 on a dev kit, over the whole way (`gpu_picture_colours_of_corners`). Texture coordinates or a colour that a
pixel program asks for and the vertices do not have are 0.

Each value, times 1 / w at its corner, changes evenly over the screen, and so does 1 / w. For each
tile of 32 x 32 pixels the chip has three numbers of both: the value at the tile's upper left corner,
and the steps to the next pixel across and down (`src/hw/gpu/planes.cpp`, `TilePlane`).

- All three are products with the reciprocal of the triangle's area, which is a table's: 64
  parabolas, cut to 21 bits. It is exact if the area is a power of two.
- The start is rounded to 24 bits before that product and after it. The steps are rounded to 16
  bits, and no bit of them lies more than 25 below the start's first one.
- At a pixel's middle the sum of the three is cut, not rounded, to a number with 16 bits. So a value
  that is 0.5 at all corners is `3EFFFF00` in most triangles, and white is often a step below 1.
- The value over the one of 1 / w is what the program is given: again a table for the reciprocal, with
  three pieces for each 16th, and a product whose lowest columns are left out
  (`find_divisors` and `divide` in `src/hw/gpu/lanes.cpp`). Without the viewport the fourth coordinate
  is taken as 1 / w, and the places are not divided by it.
- Where there is no number the program is given `7FFFFF00`.

The depth goes another way: its start in a tile and its steps are the exact ones, rounded to 24 bits,
and the sum at a pixel is cut to 24.

`gpu_picture_to_the_bit` holds whole triangles from a dev kit, and `gpu_lanes` the parts.

### Lines

A line list (shape 1) needs the polygon mode *Line* (1) in the depth word: libgxm's debug checks
ask for exactly that. Two indices are a line, one that is left over is dropped. A line is cut at
the near plane like a triangle. Across the longer of its two ways (x if both are alike) it has as
many pixels as it is wide (1 to 16), with the same values.

Along that way each pixel has a diamond round its middle, half a pixel to each corner. A line
begins at the pixel in whose diamond its first end lies, or at the next one that it reaches, and
ends before the pixel in whose diamond the second end lies. With bit 19 of the depth word that one
is filled as well. In fact the ends are moved, back or on by half a pixel, along the line, and
rounded to 1/16 again; the line then has the samples between them, the one right at the lower end
too, that at the upper end not. So with several samples a pixel the ends are cut sample by sample.
The values are those of the ends as given, the depth is even between the moved ones.

Lines and points are always seen from the front: no side is culled, and with two-sided drawing the
words of the front count. A depth bias works as for a triangle.

### Points

A point list (shape 2) has polygon mode 2, 3 or 4: what tells the place in the point goes up, is
always 0, or goes down. A program gets that place instead of the first texture coordinates: bit 30
of an iterator's word for the value, bit 10 for a texture. A point is a square round its corner, as
wide as its vertex says; one narrower than a pixel is a pixel wide, one wider than 511 is 511 wide. A
vertex program that gives no size stops. In a point at a triangle's corner the place is always 0.

### Triangles as their sides or corners

Polygon mode 5 draws a triangle's sides as lines, mode 6 its corners as points, in the way that the
triangle goes round, if it is not culled. The width of either is in bits 31:28 of the depth word,
less one. The values are those that the triangle has at that place, not those of the ends, and the pixels' program
is told the triangle's side. A
triangle whose corners are three on one line is drawn so too where nothing is culled, which is without the viewport. With
the viewport it is not, whatever the cull mode. One with two corners in the same place is never drawn. Where a triangle's edges are marked, only the sides that are there are drawn. For its
corners as points `0x100` is the first one, `0x200` the second and `0x400` the third. All of that is as on a dev kit, to the bit
(`gpu_picture_marked_edges`).

### Samples

Word 142 of a command is `0xC0000000` for four samples a pixel. Word 165 has the places of the samples in sixteenths
of a pixel, four bits across and four down for each: `0x88` for one in the middle (a program may choose another place,
and the values of a pixel are then those of that place: `gpu_picture_sample_place`), `0xCC44` for two, at (4, 4) and
(12, 12), and `0xEAA26E26` for four. `0x40000000` in word 142 is two samples. Word 8 of the picture's details goes with
it: 2 for four samples, 1 for two and 0 for one. Bit 22 of the instruction that ends the
program for the end of a tile gives memory the mean of the samples. Each sample has its own depth, stencil and colour.
A pixel is shaded once, at its middle, as long as the colours that are there already are the same in all its samples,
and else once for each, with the same values.

The same bit with one sample a pixel makes the picture half as large each way: memory gets the mean of every 2 x 2
pixels, rounded like that of four samples (`gpu_picture_half_as_large`). A dev kit gives a quarter for one white pixel, at each of the
four places. The background gives each pixel what such a surface has at half its place, so each pixel of it is that of
four, there as well.

The mean of 16-bit floats is made in full only where it is needed. With four samples a pixel that one shape gave all of
them goes to memory as it is, so that very small numbers, -0 and the bits of what is not a number stay. The chip does two pixels at a
time, 8 apart in the tile, and if either is not of one shape alone, both go through the sums. There very small numbers and -0
become 0, and what is not a number `7E00`; so does a sum beyond the largest number, though a quarter of it would fit.
With two samples every pixel goes through the sum. In 20 pictures with such values all 20,480 pixels are a dev kit's
(`gpu_picture_mean_of_one_shape`).

A program that asks for its samples (constant 84) can see how the chip decides that: it does not compare the
colours, but goes by whether one shape gave the pixel all of its samples. If so the program runs once and has a bit for each
sample that its triangle covers: 15 inside, less at an edge. Where two shapes meet in a pixel it runs once for each
sample and has that one's bit alone, even if both gave the same colour. A dev kit has it so in all
pixels of a picture that was drawn over two triangles, with two and with four samples (`gpu_picture_which_samples`).
All other programs give the same either way, and for them the colours are compared.

Where memory gets every sample, the background has to be taken from there for each sample by itself. Its program runs once
for each. It is given its place in the picture from 0 to 1 (`0240000F`, a form that only the background has: the
object for it names three corners and their coordinates), adds how far that sample lies from the middle, which
it finds by the sample's number in a list of constants, and reads the surface there as a texture. The library makes such
a program for every scene of that kind. The numbers are 1, 2, 4 and 8 in the order of the four samples. Two samples are 1
and 2, as a dev kit has it; the library refuses to keep both of them.

A value, or a texture's place, that is asked for inside the shape (bits 16 and 4 of an iterator's
word) is taken at the first covered sample in the order 1, 2, 3, 0, and at the middle if all four
are covered. A sample that the depth test hides is not covered, if the test comes before the
program. A pixel that is there only for its neighbours' slopes takes sample 1. The order of two
samples was not measured.

Tested by the `gpu_*` tests in `tests/tests_gpu.cpp`, `tests/tests_gpu_draw.cpp` and
`tests/tests_gpu_textures.cpp`, and by `tests/tests_usse.cpp`.

## Geometry memory

The tiler leaves transformed shapes in memory, sorted by where they are in the picture, and the picture
is drawn from there. A program gives the library this memory once for all of its scenes, 16 MiB if it does
not ask for less. It is handed out in pages of 4 KiB, whose numbers count from `0x20000000`.

- A table that the driver makes has a word for each page: the next page of its list and, in the upper
  half, the one before it. The free ones are one list, of which the chip knows the first, the last and
  the one before the last.
- `PageLists` (`src/hw/gpu/page_lists.h`) is the unit that hands them out. The microkernel gives it a list for
  what is made (`0x684`) and one for what is drawn (`0x680`), which are one and the same (bit 1 of
  `0x664` clear) as long as both belong to one program. It reads back how the list is now and how many are
  taken (`0x700`-`0x730`), when another program's turn comes.
- Pages are taken from the front as shapes need them, and go back to the end of the list when the picture
  is done, if `0x63C` says so. Which pages belong to a scene the unit knows for two scenes at a time
  (`0x630`); others are stored and fetched (`0x694`).
- **How much a shape takes** (`GeometrySize`): a picture has 4 x 4 parts, or 2 x 2 with fewer
  than 307,200 pixels, or as many as a program divides it into for itself (`MACROTILE_SYNC`). Each has pages of its
  own, for each of the four cores. Shapes come in blocks of up to 16 different corners. A corner takes 12 bytes and its
  values: 4 for each texture coordinate (2 if it is a 16-bit float), for a colour and for the fog. A shape takes 2, a
  block 12, and 20 for each part of the picture that it is in. In pages of another kind each tile that
  a block is in takes 8, or 12 if not all of the block's shapes are in it. Shapes outside of the picture take nothing;
  those that are not seen because of the side they show, or because they lie between the pixels' centres, take as much as others.
  This was found from how many triangles of 14 kinds a dev kit drew before it had to draw in parts, and gives
  what they take to 2 % (one of them, over 5 x 5 tiles, to 4 %). What the chip writes there is not known, and nobody reads
  it: the pages stay as they are, only the lists change.

When as many are taken as `0x624` allows, or none is free, the tiler stops at that shape. It looks once
more when it would have got there, for a picture may have given some back meanwhile, and then tells
the microkernel (event `0x200`). That may

- allow more: it keeps back 256 pages at first, and 32 for a shape that needs more than there is;
- wait for the picture that is being drawn, whose pages it gets back;
- or have what there is drawn: it ends what was begun (`0x69C`, answered by event `0x20`), kicks a picture with
  the upper bit of `0x4800` set, and lets the tiler go on, now with empty lists.

Such a part of a picture has the shapes that came before the tiler stopped, if need be the first ones
of a draw. The colours go to memory, and the background of the next part has them from there: the library's
always reads them. The chip keeps the depth by itself if the program gave a place for it: of the parts of 32 x 32 samples
with something in them, or of all of them if `0x414` has bit 8 (which the microkernel sets if the depth was in memory
from the start, and the library for a scene that it divides itself). The next part loads the depth where one was
kept. So the picture is what it would have been, but that of several samples a pixel only their mean stays from one
part to the next (unless all of them go to memory), and that colours are rounded to what the surface holds. That is so on the chip too.

Seen with the microkernel of 3.65 on the home screen, with shapes that were made to take 16 times the memory: 2,000
pictures in parts in 30 s, and at the end the same screen but for the edges.

Tests: `gpu_units_page_lists`, `gpu_units_geometry_memory`, `gpu_units_scenes_apart`, `gpu_units_out_of_memory`,
`gpu_units_picture_in_parts`, `gpu_units_samples_in_parts`, `gpu_units_depth_of_parts`.

## Pass types, depth in memory and the other states of a primitive

- Depth replace names three registers: that of the depth and, twice, the one where the state of depth and stencil
  comes to the program, just behind its own values. The state is taken from the draw. Its predicate is the
  discard of such a program, which has no other: the pixels where it is false are not drawn.
- Discard and depth replace: the pixel program runs first, then depth and stencil are tested
  for the pixels that it did not kill, with its depth where it gave one.
- Mask update: the covered samples take bit 25 of the stencil word as their mask, without any
  test. A sample without a mask is not drawn.
- Depth, stencil and mask are loaded before a tile and stored after it, as the control word
  says (`src/hw/gpu/surface.cpp`): bit 1 load, bit 2 store, bits 3-10 the stride in 32 sample
  tiles less one, bit 12 and 16 tiled, bits 13-15 and 17-19 the planes (stencil, depth, mask),
  bit 20 enabled, bits 21-23 and 24-26 the depth's type (float, 24 bit, 16 bit).
- Beside a depth of 24 bits, bit 0 of the stencil's address says that the stencil has a plane of its own there, a byte
  a sample. libgxm sets it for `S8D24` with stencil data. VitaMips draws from such a plane and into it, and its sample
  67 passes on a console; it does not where only the depth's word has the stencil. The upper eight bits of that word
  get the stencil with the bit and without it, as on a dev kit; with the bit they are not read (`gpu_picture_stencil_apart`).
- A row may be shorter than the picture. What is past its end then lies where the next row begins, and the
  tile that comes later has the last word (assumed: `STANDINS.md`, 417; `gpu_picture_short_depth_rows`). In tiles it
  stops the run. On a dev kit `sceGxmBeginScene` refuses such a surface (`805B0003`), so no program was found that shows
  what the chip does.
- Depth of 16 and 24 bits is cut off, not rounded; the largest number stands for 1.
- Only those parts of 32 x 32 samples are stored in which there is some shape, if only at its edge
  and whether or not it has a pixel there. The others stay as they are in memory, unless bit 8 of the
  word for `0x414` has every tile gone through.
- Bit 0 of the control word says that the picture has no colour, as for a shadow map. The microkernel sets it; no
  effect of it is known.
- Two-sided drawing takes the back words for faces that run against the clock.
- Visibility counts the samples that pass. Each core has a table of its own for what it saw, and a program
  adds them up.

## The four cores

Nothing that a core draws depends on which one it is, so the host's threads share the work as it suits them. Two
things can tell the cores apart, and for those it is settled who does what:

- The counts of visible samples: a table for each core (`0x4C0` of its registers).
- Programs that ask for the number of their core, or of the pipe in it, by a constant. The compiler does so where
  a program needs memory of its own. The four quarters of a tile, of 16 x 16 samples each, have one of the core's four
  pipes: from left to right, then from top to bottom. What a program computes once for all
  pixels or vertices, every pipe computes for itself. So such a program is run for each quarter by itself, with the
  numbers and constants of that pipe (`Shading::pipes`).

The chip gives the next tile, and the next 1,024 shapes, to a core that is free. Here they are given in turns,
tiles of 32 x 32 samples line by line, so that it is the same every time. A dev kit gives them in just that order as long
as the tiles are alike: each of eight small pictures of 4, 8 and 16 tiles, and the quarters to the pipes as above. The
pipes of a core take turns with vertices after 64 of them.

The word at `0x20` names the design of the chip, not the core. The microkernel hands it to the driver, which
does not look at it. It is 0 here, for its value is not known.

Tests: `gpu_usse_which_core`, `gpu_picture_where`, `gpu_picture_mask_and_visibility`.

## What is no unit of its own

The chip has units that sort shapes into tiles, find out what is hidden, and keep parts of memory at hand. Here they are
not built one by one, for nothing in the machine can tell:

- **Tiling.** The lists of what is in each tile lie in the geometry memory. Only the chip reads them, so they are not
  written; `Renderer` has its own. What can be noticed is there: how many pages are taken, that they run out, which
  registers say how far it has got, and the time.
- **What is hidden.** The chip finds the nearest opaque shape of each pixel first and runs a program only for that one.
  Here the tests of a tile's shapes are done in their order, and then the programs run, only for the pixels that nothing
  covers later (`Tile::shade_waiting`). A program that takes pixels away or says how deep they are has to run before the
  tests, with all that lies below it. The colours, the depth and the counts of visible samples are the same; that hidden
  pixels cost nothing is in the formula for the time. One thing differs: in a picture with a program that reads memory or
  writes to it, or asks for its samples, each shape is drawn over the last and a hidden pixel's program does run. If it
  reads memory that is not there, that is a fault, on the chip not.
- **Caches** of memory, tables, code, textures and constants. The microkernel and the driver have them emptied by registers, which
  answer as if it had been done. What is in memory counts at once, as if they were always empty. Only a program
  that changes something and forgets to say so would see old data on a console.
- **The scheduler of the shader cores**, with its partitions and priorities. Programs share nothing but memory that they only read, so
  their order is of no effect; the time is in the formula. The microkernel's own tasks run one at a time in the order
  of their events ("The microkernel").

## Which thread does what

For the console a scene takes the time that the chip would need ("What takes how long"), however
long the host does. Its geometry is read when that part begins, its picture is in memory from the
moment that part begins, and both are told when they end. On the host it is drawn while the console
goes on (`src/hw/gpu/renderer.cpp`), and nobody can tell:

- The thread that runs the console reads the commands and looks up what the pixels need. While it still reads,
  up to 8 threads, itself among them once it is through, number the vertices of the draws so far, run the vertex
  programs in groups of 64, and measure the shapes; what depends on the draws before is done in their order
  (`Renderer::Line`). A draw whose program writes memory is done alone. The threads that draw pictures give way
  between two tiles meanwhile: without that the others came 1 to 2 ms late to scenes that take 2 or 3 in all.
- Another thread shares a picture out among up to 24 workers: first its shapes, in portions of at least 256 that each
  worker makes triangles of and sorts by tile (`Renderer::Portion`), then the tiles, each of which goes through the
  portions in their order. A third one
  does that with up to 4 workers for pictures of up to four tiles, so that they need not wait for a large
  one: the home screen makes shapes from what a picture of 64 x 64 holds. Each takes its pictures in the order
  in which they were asked for, but a picture waits for every earlier one that writes what it reads
  or writes, that reads what it writes, or that has a texture which it changes
  (`gpu_picture_apart_small`).
- The window copies what is shown on a thread of its own, some time later. It has a turn among the pictures
  (`Renderer::turn`): those before it are drawn first, and those after it that go to the same pages wait until the copy
  is done. Without that it now and then had the beginning of the next picture (`gpu_picture_turn`).
- The pages that a picture is drawn to are closed until it is drawn (`src/core/ram_gate.h`):
  whoever touches one, emulated processor or device, waits. Where the host's pages are larger (16 KiB
  on a Mac with Apple silicon) that goes for the ones beside it as well. The GPU itself, when it reads for the next
  commands, looks up what may change: neither other pages nor what lies in the first or the last page of a
  surface but outside of it hold it up. The home screen has vertices right before a surface of 64 x 64 that
  is only drawn after the whole picture.
- A texture with closed pages, because it is still being drawn, is left to the drawing thread,
  which finds it finished when its turn comes. Of its open pages that thread gets a copy. Once it has them, which
  is before it begins to draw, those pages are open again, and whoever needs the same texture for vertices goes on.
- What fails there is thrown when the frame after the next begins, always the same one.

## How a program runs

A program runs for up to 64 vertices or pixels (lanes) at once.

- The pixels of a triangle in a tile are taken together, from all its lines, for they do not lie
  over each other. They come in eights of a line, only those of which something is covered.
  Where a program needs the neighbours of a pixel, for slopes and for the levels of textures,
  they come in pieces of 8 x 2 instead: 16 lanes, the upper line, then the lower one.
  The slopes of such a group are those of each square of 2 x 2: across from its upper line, down
  from its left column, the same for all four.
  A vertex has no neighbours. Its slopes are those of four vertices that follow each other, as if
  they were such a square, and the level of a texture is 0.
- With AVX2 the common instructions go eight lanes at a time (`usse_eights.cpp`), two 16-bit
  floats of one register at once. Where the operands are is looked up when the program is read.
  A program that runs often is translated into machine code of the same instructions
  ([translators.md](../translators.md#how-a-shader-is-translated)).
  Textures are read in the same way (`texture_eights.cpp`), and so are the values between the
  corners, the depth test and the samples' mean (`lanes.cpp`). For most textures, bytes that end or
  begin again at the edges, all that the texture alone decides is found once for the whole group.
  Mixed 16-bit floats and the levels of 16 lanes are done at once on x86-64 only.
  The build for AVX-512 does translated programs, the values between the corners, the depth test
  and the blending of colours for 16 lanes at once (`lane_sixteens.inc`).
- What follows from constants alone is worked out once for each draw (`UsseMachine::settle`). A
  program that gives one colour does not run at all.
- Sums, products and functions of 32-bit floats are the chip's own, see below. Of 16-bit floats `log2`
  and `exp2` are series of ours, sums and products in one order: the C library's differ in the last
  place from processor to processor.
- 32-bit floats smaller than a normal number are 0, given or taken; a move hands them on. A result
  that is not a number is always `0x7FFFFFFF`. The smaller and the larger of two know -0 from 0; if
  one is not a number they are the other.
- A number that is made whole is rounded to the nearest, the even one of two; what is not a number is
  0. The compiler makes `(int)` for an index of such a step, so that 7.6 is 8 there.
- Shifts by more bits than there are leave nothing, or the sign. Whole numbers of 16 bits are
  worked on by halves, each by itself.
- Which core and which pipe a program runs in it can ask for by a constant, see "The four cores".
- A result of 16 bits is worked out in full and rounded to the nearest, to the even one of two. What
  is 65,536 or more is the largest number, `0x7BFF`; an infinity stays one, and what only rounds up to
  65,536 becomes one. What is not a number is `0x7FFF` with its sign; a move leaves it as it is.
- Not so for what a texture or the corners give: there what is too large is infinite, and what is not
  a number is `0x7FFF` without a sign.

### What a shader makes of 32-bit floats

The chip's sums, products and functions are not the nearest floats that a PC gives. They follow
simple rules, which `src/hw/gpu/chip_floats.h` has for one number and for eight at a time; with them
some 38 million results of a dev kit are the same to the bit.

- **Sum.** Both mantissas get one bit more, the smaller number is moved to the larger one's exponent and
  what falls off is lost. The rest is added exactly and cut to 24 bits, not rounded.
- **Product.** The rows of the multiplier are not added in full: each row, one for each bit of the first
  factor's low 18, is rounded to a multiple of 2^18 by itself. Their sum is rounded as if the product
  of the mantissas were below 2; if it is above, the one bit too many is cut. So `a * b` and `b * a`
  can differ.
- **Multiply and add** is such a product and then such a sum.
- **Dot product.** Two to four products with four bits more each, moved to the largest one's exponent,
  added exactly and cut once.
- **Reciprocal, reciprocal root, `log2`, `exp2`.** Parabolas from tables: 128 pieces of 1 to 2 for the
  reciprocal, 64 each of 1 to 2 and of 2 to 4 for the root, 64 for the other two. The square is that of
  the place in the piece without its two lowest bits. All coefficients are whole numbers, and each
  result is rounded once. The reciprocal of a power of two is exact, so is the root of a power of four,
  but `log2(4)` is `0x40000001`.
- `log2` of numbers below 1, and `exp2` of numbers below 0, are made by turning all bits round, without
  adding one: so they are a step off where a whole number would be exact, but for `exp2` of a negative
  power of two.
- A division, a square root, a sine are programs of the compiler's, made of these.

`gpu_shader_floats` holds hashes of what the dev kit gave.

## Streams that Sony's library does not make

A program can write the GPU's streams itself. One that does, and runs on a Vita, has these, which the library never sends
(`gpu_picture_own_streams`, `gpu_picture_flat_corner`, `gpu_picture_place_of_a_pixel`):

- Bits 15:12 of the bias word, and bits 19:16 of word 7 of the picture's part, number the pass of a draw and the first
  pass. The picture is taken to be the same without them.
- Bits 18:17 of the cull word name the corner of a triangle whose colours all of it has, 0 for none. In a strip it is
  counted as the strip has them; nobody measured that. An iterator may ask for the same corner's colour (its bits 27:26:
  0 to 2, 3 for what lies between them); for another one the run stops.
- Bit 19 of the cull word has the sides drawn too that cutting made. It means nothing where no sides are drawn; where
  they are, the run stops.
- The low 24 bits of word 2 of a primitive are added to each index, of which 24 bits count.
- Bit 24 of an iterator asks for a value over w, which it is without it.
- The place of a pixel for one register, asked for last and with only textures before it, comes with all of its values.
- A background of one colour can be given an iterator that its program does not look at.
- The two pairs of a texture's words may lie the other way round: bit 11 of the instruction that reads it.
- `FA442700` ends a program's phases as `FA440700` does.

## What takes how long

Five programs of our own on the dev kit had the GPU draw some 240 different scenes and do 50 transfers, then such things
beside each other, and took the time until each was reported done: the geometry of a scene, its picture, and the
transfer. The GPU went at 111 and 222 MHz, for some transfers at 166 as well; what its cores share 111, bus 222, ARM 333.
Another program of our own did that with 22 scenes on a Vita of the shops, at 111, 166 and 222 MHz and ARM 444. What
waits for memory took as long at each clock. The formulas of `gpu_time.cpp` were fitted to the kit: what the tests have
of it is within 15 %, and 39 of the 54 times of pictures within 5. In clocks of the GPU, and in nanoseconds for what does
not go with it:

| | |
|---|---|
| Geometry, whatever is drawn | 20,500 and 83,000 ns, and 11.6 and 134 ns for each tile that the picture would have with its sides rounded up to powers of two, less 14,000 ns. With samples 0.78 of that for each, of the picture in samples |
| Each tile that a shape touches after its first | 12 |
| A draw | the largest of 102, 6.7 a shape, and 3.8 a shape + the vertices x the program's instructions / 4.1 (at least 7.3). 75 more if its state is not that of the draw before |
| Vertices and shapes that are in the picture | at least 0.52 ns for each byte that a vertex keeps (12 for its place, and its values) and 6.3 ns a shape |
| A picture, whatever is drawn | 26,600 and 106,000 ns, and 28 for each tile and sample. 0.105 for each pixel with colours of 64 bits |

To that comes what takes longest of these four, for they go on at the same time:

| | |
|---|---|
| The pixels' programs | for each pixel 1/15.6 of the instructions that it goes through, 1.2 more for each texture where the program works out where it reads, 1.5 if it decides which pixels stay or how deep they are, 0.2 if what is behind shows; at least 1.55, and 1.9 for each texture. Or 0.16 for each word of memory that the program reads itself, if that is more. 0.089 for a pixel of the background in tiles that a shape touches, and 0.06 for each pixel of such tiles once anything is seen through |
| With them, textures in the GPU's own memory | 0.26 ns for each byte that the picture has not read before: the root of the sum of both squares |
| Which shapes are seen | 0.0141 for each pixel of each shape, for samples 0.67 of that for each; 2.3 and 5.1 ns a shape, and 3.5 and 5.5 ns more if its draw has pixels |
| Depth in the GPU's own memory | for each byte that goes there 0.052 and 0.09 ns, for each that comes from there 0.23 ns |
| Main memory | 0.65 ns for each byte that comes from there or goes there, be it colour, depth or texture |

A transfer takes 9,700, and for each pixel the most of: 0.0625 a byte to fill, 0.03 + 0.063 a byte to copy, 0.5 for each one
read to halve; 0.405 ns for each byte that goes to the GPU's own memory; 0.65 ns for each that comes from main
memory or goes there.

- The four cores share the vertices in portions of 1,024 shapes, across draws; the busiest one counts.
  A draw of fewer than 32 shapes does not count for a portion.
- A vertex that is among the last twelve that were fetched is not fetched again.
- What opaque shapes cover is worked out once, in whatever order they come: together they never count
  for more than the picture has pixels.
- A program that branches takes what each pixel or vertex goes through. That is known when it has run: a picture with
  such a program is drawn at once and not beside the console, as those whose programs reach for memory are anyway. With
  the whole program counted, a picture that sorts what shows through by pixel took four times what it takes on a Vita.
  On a Vita of the shops the same long program took a third longer behind a branch that all pixels take: there each of
  its instructions counts 1.3 times.
- What a program writes to memory goes there by lines of 32 bytes: each line that is not among the last 768 of its tile
  takes 1.9 and 51 ns, each byte 0.66 ns. The cores hardly wait for that, so nearly the slower of the two counts (the
  fourth root of the sum of both fourth powers).
- The four cores get the tiles in turns, one after another in columns of eight, also those where nothing is drawn, and
  hold up to eight each. The busiest one counts. It showed with a program that gives its core as the colour: tiles below
  each other were one core's, and four of them took four times as long as one. This is looked at only for a picture that
  is timed after it was drawn, with a program that branches or uses memory; the others count as evenly shared.
- The memory of a Vita of the shops is slower: there a byte of a texture takes 0.39 ns and a shape 42 instead of 5.1. So it
  goes by the console that is emulated (`Sgx::have_retail_memory`). It may as well be that the program that ran there had
  something in main memory; only the same program on both could tell.

**Beside each other.** Geometry, pixels and transfers go on at the same time (`gpu_parts.cpp`), and hold each other up:

- The pixels' tasks fill the shader cores. Another task, one of the microkernel or one with vertices, has its turn when
  one of theirs waits for a texture or ends. So the longer their programs go on without that, the slower geometry gets, as
  many clocks at 111 MHz as at 222: each vertex waits a third of what a [wait of the microkernel](#the-microkernel)
  takes. Beside a picture with a program of 66 instructions an empty scene's geometry took 9.9 ms at 111 MHz, beside one
  that asks for a texture every eight 2.4, and alone 0.7. Both of what had been seen before was right: that geometry
  stands still beside a picture (on the kit, whose pictures had long programs), and that it goes on (a game with 13
  scenes a picture, on a Vita at 222 MHz).
- A transfer waits for memory beside a picture: it takes as much longer as the part of the picture's time for which its
  textures and its colours, at 0.4 ns a pixel, keep the GPU's own memory busy.
- `--gpu-model` has no microkernel that could wait. There only the vertices do.

That is a rule for many cases and exact for none. Of the 18 numbers in `gpu_time_beside_a_picture` ten are within
16 %, and the farthest a third off. Programs that work with 16-bit floats hold up vertices less than it says. A picture whose
output is what takes the time, one colour everywhere or a gradient at 222 MHz, held up all geometry until it was done;
here it goes on. Pictures took up to 11 % longer beside a transfer of a whole screen; here they do not.

Not exact either: three thousand draws that each change their state take 22 % longer here than on the kit at 111 MHz, and
46 % at 222; on the shop's Vita a thousand with constants of their own took a third to a half longer than was reckoned here
then. How much of a texture is read is not looked at, only its size and the pixels: one that is seen eight times as
large took a sixth less on the chip at 111 MHz, and a third less at 222. What programs write was measured on a Vita of
the shops alone: of 41 such pictures 35 are within a quarter at 222 MHz and 38 at 111; one whose program writes to
several places far apart at once takes up to 1.8 times as long here. Which pixels a shape covers
is estimated from its corners where no program branches, for the console must not wait for the host's drawing. Those
that the rectangle of tiles keeps out do not count. Blended pixels that lie behind something opaque do, though the chip
runs nothing for them: in a fight of a game that sorts by depth they were 1 to 8 % of a scene's time. The clock is
the register `0x3010` of the [pervasive block](pervasive.md). The home screen's own library lowers
it to 41 MHz between a finished picture and the next refresh.

Tested by `gpu_time_of_bare_scenes`, `gpu_time_of_vertices`, `gpu_time_of_sheets`, `gpu_time_of_small_shapes`,
`gpu_time_in_main_memory`, `gpu_time_of_transfers` and `gpu_time_beside_a_picture` (against numbers from the kit),
`gpu_time_at_every_clock`, `gpu_time_of_writes`, `gpu_time_of_programs_that_branch` and `gpu_time_busiest_core` (from
the shop's Vita), `gpu_time_of_branches`, `gpu_time_vertices_fetched`,
`gpu_parts_together`, `gpu_time_of_pictures`, `gpu_transfer_time` and `gpu_time_kick`; that the microkernel waits beside a
picture by `gpu_units_beside_a_picture`, and that its share is not counted twice by `gpu_units_not_twice`.

## What was measured

In December 2026 and on the first of January 2027 programs of our own ran on a dev kit with modified firmware and wrote down
what its GPU gives: textures, transfers, the arithmetic of the shaders,
triangles, lines and points at odd places, two and four samples, depth with a bias, and the formats
of colour surfaces; then every blend, clip planes, W buffering, marked edges, colours at the corners, constants that tell a
program where it runs, and how many shapes fit in the geometry memory; last, all eight clip planes, what programs of hidden
pixels write, the stencil in memory, and means of numbers at the edges. The same was then done here and compared. What this
file says of mixing, rounding, lines, points, facing, samples, bias and special values is what that showed. What still
differs:

- Values between the corners are the same at 98 of 100 pixels, or at 90 where w changes; the others are
  mostly a step of their 16 bits off. Where a texture is read, no texel was another one.
- A depth of 32 bits is off, mostly by a step, at 20 of 100 pixels, and with the viewport at 29. One of
  16 bits is off at about 1 of 1,000.
- The 1 / w of a corner: 109 of 643,000 are a step off, all of them where what the square of `t` loses
  is just below a whole step.
- Of a triangle that is cut at the near or the far plane, the values are the same at 90 to 94 of 100
  pixels, as wherever w changes. In nine that reach far out of the picture 7 to 87 of 100 are off, by
  0.0003 at most for values from 0 to 2. Two of those lack two or three pixels at an edge, and two have
  one too many.
- Shapes that are cut at a program's own planes have the kit's pixels, none more and none less. The values are the same at 77 to
  99 of 100 pixels, and never more than 0.00013 off for values from 0 to 3.
- The place of a line's moved end is one sixteenth of a pixel off for a few slanted lines: 2 or 3
  pixels of 1,090.
- The level of a texture is a step of 1/64 off at 12 of 14,644 pixels of cube maps.
- A 16-bit float that is not a number keeps its bits when a program moves it on the chip (`7C01`);
  here it becomes `7E01`.

### What is not done again

Most programs draw the same picture sixty times a second, or nearly the same.

- `KeptTiles` (`kept_tiles.h`) has for each place on the screen up to eight tiles that were drawn
  there, each with all that its colours follow from: what the picture's tiles share (samples, the
  start of depth, stencil and mask), the tile's colours after the background, and for each triangle
  its places, planes and values and the numbers of its program and textures. All of it is compared,
  not only a hash. A tile is kept when it comes for the second time. Past 128 MiB in all, everything
  is forgotten before the next picture (`gpu_kept_tiles_limit`). Left out are tiles that leave more
  than colours (depth or stencil in memory, counts of what is visible) and programs that read
  memory.
- A texture gets a new number whenever its memory has changed (it is compared for every picture,
  as before), a program when its words or its uniforms have. `ProgramCache` (`programs.h`) finds a
  program by its words, for drivers copy the same one to another place for each picture.
- The usual background is what the target held before. It is read from the surface itself, tile
  by tile, and not made into a texture first. If its program only hands it on, it does not run.

`gpu_picture_again` changes one thing at a time about a picture that is kept and compares with a
renderer that has never drawn before.

The plain way gives the same bits, and stays for everything else and for processors without
AVX2. `gpu_usse_eights_agree` compares both for some 18,000 made-up instructions of all formats,
`gpu_usse_translated` and its like translated programs with interpreted ones, `gpu_usse_settled` programs before and after `settle`, `gpu_picture_same_every_way` whole
pictures with 1 and 16 threads, with and without AVX2.

What it takes, as processor cycles for a scene (millions, scenes recorded with 2f66450 and replayed
on one thread, the least of three runs in turns on a busy computer, December 2026; the middle of
the three is up to 10 % more). "First" is the plain way that there was before AVX2, from other
recordings:

| | first | before | now | of it the console's thread, before | now |
|---|---|---|---|---|---|
| Home screen | 156 | 34.6 | 26.4 | 3.7 | 1.8 |
| A Live Area | 55 | 25.7 | 19.5 | 3.6 | 1.6 |
| Settings | 63 | 29.3 | 5.8 | 5.5 | 1.1 |
| Browser | 59 | 30.1 | 5.9 | 5.3 | 1.2 |
| Camera | - | 21.1 | 6.0 | 5.5 | 1.0 |

With many threads all of them together need more, some 10 million for a scene with 24: each has
to fill its own caches.

On the home screen nearly all of the cost is in two pictures of the eight of a frame, one with
some 11,000 small triangles and one with 4,000 and four samples a pixel, which move. Reading
textures between their pixels and sums of 16-bit floats are the largest parts there, the rest is
spread thin. In the others it is mostly waiting for memory: the old and the new pixels of each tile.
Pixels that are drawn over later are up to half of all, but nearly all of those are the cheap
copy of a background: to find and skip them does not pay.
