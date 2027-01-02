# The ARM side's private peripherals: SCU, interrupt controller, level 2 cache controller

The Cortex-A9 MPCore has a block of memory-mapped registers of its own (the snoop
control unit, the interrupt controller, timers), and the Vita puts a PL310 level 2
cache controller beside it. The boot loader uses `0x1A000000` as a constant for the
block; it never asks the core where it is.

This page covers what `src/hw/arm` models: what the two kernel boot loaders touch, and
for the interrupt controller the rest of what taking an interrupt needs. The evidence for the snoop control unit is
the psp2 reconstruction of SKBL's reset code ("the source says"), and for the level 2
cache controller a trace of the 3.65 loader; nothing here was read from a console. An offset that is not listed does not exist in the model: touching it stops
the run. All accesses are 32 bits.

`VitaMachine` maps these devices into the ARM's address space; the classes are also
tested on their own (`scu_registers`, `pl310_registers` in `tests/tests_hw.cpp`).

## Snoop control unit (`Scu`, `0x1A000000`, size `0x100`)

Core 0 programs it once, after its first-level cache invalidate and before it wakes
the other cores:

| Offset | Name | What SKBL does | Model |
|---|---|---|---|
| `+0x00` | control | writes 0 (off); at the end reads, ORs in `0x61`, writes | storage |
| `+0x04` | configuration | | `0x5503`: four cores, each with first caches of 32 KB; bits 7:4 are the cores that take part in coherency, bit 6 of each one's auxiliary control register. Read-only |
| `+0x08` | CPU power status | | storage of two bits for each core, at 1:0, 9:8, 17:16 and 25:24: on, about to sleep or about to be off. No core loses its power by it (`docs/STANDINS.md`, 56) |
| `+0x0C` | invalidate all in secure state | writes `0xFFFFFFFF` | takes the write, reads 0 |
| `+0x30` | diagnostic control | reads, ORs in 1, writes (an erratum workaround) | storage |
| `+0x50` | access control | reads, ORs in `0xF`, writes: every core may write the SCU | storage, `0xF` after a reset |
| `+0x54` | Non-secure access control | reads, ORs in `0xFFF`, writes | storage |

Storage means the word reads back what was last written and starts at 0; nothing
happens in the emulator when it changes. All of them can be reached by the word and by the byte.

The names are the Cortex-A9 MPCore technical reference manual's, except `+0x30`: that
word is not in the manual's register list and is known from ARM's workaround for
erratum 764369, which is what the loader's write of bit 0 is. By the manual, control
bit 0 enables the unit and bits 5 and 6 (the rest of `0x61`) let the unit and the
interrupt controller's clocks stop while idle; address filtering is bit 1, which the
loader leaves clear. Also by the manual, `+0x0C` is write-only and the access control
word is `0xF` after reset. The loader cannot see either: it never reads `+0x0C`, and it only ORs
`0xF` into `+0x50`. The offsets themselves are from the loader's source.

The firmware was not seen to use `+0x04` and `+0x08`; Linux does. They are as the manual has them (`scu_cores`,
`vita_machine_coherent_cores`). The filtering registers at `+0x40` and `+0x44` stop the run: whether the console's unit
has the second port they are for, and what they start with, is not known.

## Interrupt controller (`Gic`, `0x1A000100` and `0x1A001000`)

The architecture's first version (GICv1) with the security extensions, as an A9 MPCore
has it: 256 interrupts, a CPU interface for each of the four cores, five bits of
priority. The type register reads `0xFC67`. The rules are the architecture's; the
constants marked below are the A9's, by its manual (r4p1), and none was read from
a console (`docs/STANDINS.md`, 73).

CPU interface, `0x1A000100`. Each core reaches its own:

| Offset | Name | Secure view | Non-secure view |
|---|---|---|---|
| `+0x00` | ICCICR | bit 0 secure enable, 1 non-secure enable, 2 the secure world may take non-secure interrupts, 3 secure ones are FIQs, 4 one binary point for both | bit 0 is the secure view's bit 1 |
| `+0x04` | ICCPMR, priority mask | bits 7:3 | shifted (below); 0 and not writable while the secure world has it under `0x80` |
| `+0x08` | ICCBPR, binary point | at least 2 | its own register, at least 3 |
| `+0x0C` | ICCIAR, read: take the most urgent interrupt | 1022 for a non-secure one, unless bit 2 of ICCICR is set | 1023 for a secure one |
| `+0x10` | ICCEOIR, write: end it | | ignored for a secure one |
| `+0x14` | ICCRPR, running priority | `0xFF` with nothing running | shifted; 0 while a secure interrupt runs |
| `+0x18` | ICCHPIR, what ICCIAR would take, whatever the mask | | |
| `+0x1C` | ICCABPR, the non-secure binary point | | reads 0, not writable |
| `+0xFC` | ICCIIDR, what it is: `0x3901243B` | | the same |

Distributor, `0x1A001000`. Interrupts 0-31 have their settings once for each core:

| Offset | Name | |
|---|---|---|
| `+0x000` | ICDDCR | bit 0 forwards secure interrupts, bit 1 non-secure ones; the non-secure view has only the second, as its bit 0 |
| `+0x004` | ICDICTR | the type register |
| `+0x008` | ICDIIDR | whose it is: `0x0102043B` |
| `+0x080`-`+0x09C` | ICDISR, 1 = non-secure | secure view only |
| `+0x100`-`+0x11C`, `+0x180`-`+0x19C` | ICDISER, ICDICER: enable, disable | 0-15 are always enabled; 16-26 do not exist |
| `+0x200`-`+0x21C`, `+0x280`-`+0x29C` | ICDISPR, ICDICPR: make wait, wait no longer | below |
| `+0x300`-`+0x31C` | ICDABR, which a core has taken and not ended | read-only |
| `+0x380`-`+0x39C` | nothing in this version of the architecture; the next one clears active interrupts here | reads 0, a write does nothing: Linux does not ask which version it has before it writes |
| `+0x400`-`+0x4FF` | ICDIPR, priorities | a byte each; bytes and words |
| `+0x800`-`+0x8FF` | ICDIPTR, target cores | a byte each; for 0-31 the asking core, read-only |
| `+0xD04`-`+0xD1C` | ICSPISR, how high the inputs of 32-255 are | read-only |
| `+0xF00` | ICDSGIR, write: interrupt other cores | bit 15 matters to the secure world only |
| `+0xFD0`-`+0xFFC` | the identification words | `04 00 00 00 90 B3 1B 00 0D F0 05 B1`, a byte each |

A setting of a secure interrupt reads 0 in the non-secure view and cannot be changed
there. A priority `p` of a non-secure interrupt reads `p << 1` there, and `v` written
there is `0x80 | v >> 1`: SKBL writes its non-secure priorities in that form itself.

Shared interrupts (32-255) are inputs that count while they are high, or, if the upper of an
interrupt's two bits at `+0xC00` is set, from a rising edge until a core takes them
(`docs/STANDINS.md`, 100). Of those private to a core (16-31) three have a device behind them, 27 the global timer, 29 the core's own and 30 its watchdog: edges, pending until the core takes them (`gic_private_edge`). A
line is taken once by whichever of its targets comes first, and is pending again if it
is still high when that core ends it. An interrupt lets a more urgent one in, as far
as the binary point tells their priorities apart.

The set-pending registers (`+0x200`) and the clear-pending ones (`+0x280`) read what is waiting, enabled and targeted
or not: in the non-secure view, its own interrupts only. `SceSDfMgr` reads them. A write to the set-pending registers
makes an interrupt wait until a core takes it, however its input is; one without a target cannot be made to, and what a
core sends is not made this way. A write to the clear-pending registers drops that and the edges that
were remembered: a line that is high still counts, and what a core sent stays. `SceSDfMgr` writes them after it has
looked for the kit's CP by itself, on every wake from a sleep.

Ending an interrupt when none is running does nothing. After a sleep the kernel ends the one each core was in when it
went, and the reset has forgotten it (`gic_end_after_reset`; `docs/STANDINS.md`, 199).

Not there, so a stop: the status of a core's own inputs (`+0xD00`; what the two from outside are at is not known),
halfword accesses, and anything else. Ending an
interrupt that is not the last one the core took, and target filter 3, stop the run
too: the architecture does not say what they do.

What uses it so far. On the 3.65 loaders: every core runs the secure set-up (disable
all, groups, SGI priorities, mask `0xF8`, binary points 2 and 3, ICCICR 9), core 0
enables 33 (the bus error module), 135 and 200 (the Cmep's mailbox word), and no
interrupt is taken up to progress code `0xA9`. After it the kernel's loader enables 201
(the Cmep's second word) and takes it for every answer of the module decrypter.
`vitaemu run --trace irq` shows what happens here.

## Global timer (`GlobalTimer`, `0x1A000200`, size `0x100`)

A 64-bit counter all cores share, and a comparator for each. A development kit's DTrace driver writes the counter to 0, switches it on and takes its time
from it, at 333 ticks every 2000 ns; nothing in the firmware uses the comparators. The cores' reset clears it (the driver keeps
the count over a sleep and writes it again). By the MPCore manual's chapter 4:

| Offset | | For each core its own |
|---|---|---|
| `+0x00`, `+0x04` | counter, written only while it is off | |
| `+0x08` | control: bit 0 counts, bits 15:8 the prescaler | bit 1 compares, 2 asks for interrupt 27, 3 goes on by the step |
| `+0x0C` | | status, cleared by writing 1 |
| `+0x10`, `+0x14` | | comparator |
| `+0x18` | | step |

A comparator matches when the counter has reached or passed it, so a status that is cleared without a new value comes back at once
(`docs/STANDINS.md`, 317). Tested by `global_timer_counts`, `global_timer_comparators`.

## Each core's own timer and watchdog (`PrivateTimers`, `0x1A000600`, size `0x100`)

Two counters of 32 bits that go down, for each core at the same addresses. Nothing in the firmware was seen to use them.
By chapter 4 of the MPCore manual (r4p1):

| Offset | |
|---|---|
| `+0x00` | what it is loaded with. A write sets the counter too |
| `+0x04` | counter |
| `+0x08` | control: bit 0 counts, 1 goes round, 2 asks for interrupt 29, bits 15:8 the prescaler |
| `+0x0C` | bit 0: it has been at 0. Cleared by writing 1 |
| `+0x20` to `+0x2C` | the same for the watchdog, with interrupt 30, and bit 3 of its control: it guards |
| `+0x30` | bit 0: the last reset was the watchdog's. Cleared by writing 1; the cores' reset leaves it |
| `+0x34` | `0x12345678` and then `0x87654321`, with no other write between: it guards no longer |

One that goes round takes a tick more than it is loaded with. They count what the global timer counts, 333 ticks in
2000 ns. While the watchdog guards, only a write to its load register feeds it, writing 0 to bit 3 does nothing, and at 0 it
asks for a reset; what the console then does is not known, so the run stops ("arm watchdog"). The rest of what is assumed is in
`docs/STANDINS.md`, 398. Tested by `private_timer_counts`, `private_timer_rounds`, `private_watchdog` and `vita_machine_private_timers`.

## Level 2 cache controller (`Pl310`, `0x1A002000`, size `0x1000`)

| Offset | Name | What SKBL does | Model |
|---|---|---|---|
| `+0x000` | cache ID | reads it before each set-up | reads `0x410000C7`, a value of the model's (`docs/STANDINS.md`, 56); a write stops the run |
| `+0x100` | control | every core writes 0 at reset; bit 0 set once the cache is set up | storage; with `--arm-caches` bit 0 is the cache's switch |
| `+0x104` | auxiliary control | `0x60090001`; bit 20 added on a console with default DIP switches | storage |
| `+0x108`, `+0x10C` | tag and data RAM latency | 0 and `0x131` | storage |
| `+0x200` | event counter control | `ScePamgr`: bit 0 counts, 1 and 2 clear a counter | the two counters stand still (`docs/STANDINS.md`, 320); with `--arm-caches` they count |
| `+0x204`, `+0x208` | what counters 1 and 0 count, bits 5:2, and when they ask for an interrupt, bits 1:0: 1 each time, 2 at their end | `ScePamgr` | storage |
| `+0x20C`, `+0x210` | the counters | read by `ScePamgr` | what was written while they were off |
| `+0x214`, `+0x218`, `+0x21C`, `+0x220` | interrupts: mask, those that pass it, all, clear | not in the boot code | bit 0 is the counters'; bits 8:1, errors, do not happen. Letting the counters' through stops: which of the console's interrupts it is, is not known |
| `+0xF60` | prefetch control | `0x21000000` | storage |
| `+0xF80` | power control | 2 | storage |
| `+0x730` | cache sync | writes 0, then reads until bit 0 is 0 | no effect; reads 0 |
| `+0x770` | invalidate a line by physical address | 1152 lines, after `0x87` | no effect; reads 0 |
| `+0x77C` | invalidate by way | writes `0xFFFF`, then reads until it is 0 | no effect; reads 0 |
| `+0x7B0` | clean a line by physical address | what the Cmep has to see, line by line | no effect; reads 0 |
| `+0x7B8` | clean a line by its set (bits 16:5) and way (31:28) | not in the boot code | no effect; reads 0 |
| `+0x7BC` | clean by way | not in the boot code | no effect; reads 0 |
| `+0x7F0`, `+0x7F8` | clean and invalidate a line, by physical address and by set and way | not in the boot code | no effect; reads 0 |
| `+0x7FC` | clean and invalidate by way | writes `0xFFFF`, then reads until it is 0 | no effect; reads 0 |
| `+0x900`, `+0x904` | lockdown: the ways that nothing new goes to, for data and for code | not in the boot code | storage of 16 bits; with `--arm-caches` nothing new goes there |
| `+0x908`-`+0x93C` | the same for requests of one core each, if the controller was built for it | not in the boot code | whether the console's was is not known: 0 can be written, which Linux does, all else stops |

The names are the PL310 technical reference manual's. The model has no level 2 cache:
every core and device sees memory directly, so there is nothing to clean or invalidate,
and an operation is over when it is asked for. With `--arm-caches` there is one that decides how long the cores wait
([cortex-a9.md](cortex-a9.md#the-caches)): invalidating makes it forget what it has, and cleaning a line that there is something to write back.
If every way is locked, what a core wants goes past it. Tested by `pl310_registers`, `pl310_lockdown`,
`pl310_interrupts`, `arm_caches_controller` and `arm_caches_locked_ways`.

What still stops the run depends on how the console's controller was built, and no register read so far says it: the
cache type (`+0x004`: whether cores and lines can be locked apart, whether the data is in banks), lockdown by line
(`+0x950`, `+0x954`), address filtering (`+0xC00`, `+0xC04`) and the debug control (`+0xF40`, where one bit is a pin).
