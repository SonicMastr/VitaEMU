# Interpreters and translators

The console has several kinds of processor. A program for one of them can be interpreted, which takes
each instruction apart whenever it runs, or translated once into the PC's own machine code and run as that.
Translated is what happens if nothing is said; `--interpreter` has processors interpreted.
The interpreter is the reference: whatever is translated has to do the same, to the last register.

| Processor | Where | Translated | `--interpreter` |
|---|---|---|---|
| Cortex-A9, four cores | the applications' processor | always, by QEMU's translator | |
| Toshiba MeP, eleven cores | the security processor; Venezia (sound, pictures, films); the VIP (H.264) | yes | `mep` |
| 78K0R | the system controller | yes | `syscon` |
| the mixers' processor | the audio mixers | yes | `mixers` |
| Cortex-M3 | the motion sensor chip | yes | `motion` |
| Allegrex | the PSP's processor, with its FPU and vector unit | yes | `psp` |
| USSE, for the microkernel | the GPU's own control program | yes | `gpu` |
| USSE, for shader programs | the GPU's shader cores | yes, with AVX2, AVX-512 or on ARM64 | `gpu` |
| PDS | what fetches for the GPU's shaders | no, but [one run does for all vertices](hardware/gpu.md#programs) of a draw | `gpu`: a run for each |

`--interpreter all` is for every one that has the choice. Translated code needs a PC with 64-bit
Windows, or a Mac with Apple silicon; elsewhere everything but the ARM is interpreted.

## The same, to the last register

A run of the console gives the same memory in the end with and without a translator
(`--measure` prints a hash of it). That is checked in three ways:

- Tests run programs made at random on two cores, one translated and one interpreted an instruction at a
  time, in turns of random length, and compare every register and all memory after each turn.
- One goes through every row of the instruction table, another through every operation of the vector unit
  in each of its slots, on numbers at which something overflows. Both also make sure that translated code
  is what ran.
- The reference start and a film with sound, on the real firmware, end with the same hash both ways.

For the system controller a fourth: a conversation with it on the real firmware, driven an instruction at a time,
is given once more to boards that run as far as they can in one go, interpreted and translated.

## How a MeP program is translated

`src/cpu/mep/mep_translator.cpp`, with the core's instructions in `mep_native.cpp` and the vector unit's
in `mep_vector.cpp`; `src/cpu/jit` writes the machine code and holds the memory for it.

**A block** is up to 32 instructions, from where the program is up to an instruction that always goes elsewhere.
Conditional branches lead out of the middle of one. The general registers it uses are kept in the PC's, and
are back in their place wherever somebody could look at them.

**Is it still the same program?** The way into a block compares the program's bytes with those it
was made from, and `$rpe` with what it was then, for a repeat block may end inside. If they
differ, the next translation of the same place is tried, and in the end a new one is made. So nothing
has to be told when memory is written. A block that writes into its own instructions is left after that instruction.

**From block to block** the jump is filled in when it is first taken. Returns and other jumps
to an address in a register look the block up in a table.

**The end of a turn.** The way in also counts: a block for which not enough instructions are left is not entered, and
the interpreter does the rest one by one. So a turn is exactly as long as before.

**Memory.** Plain memory is read and written in place: a core has the last four ranges at hand. For everything
else, such as a device's registers, the block calls the interpreter's function for that one
instruction, with every register and the program counter in its place. It goes on after that if nothing has
happened that the processor would have to look at first: an interrupt, sleep, a timer, a stop, a shorter turn.

**The vector unit.** Both slots of a bundle and the core's instruction see the registers as they
were before it. So both slots are worked out first, in SSE registers, then the core's instruction is done,
which may still turn out to be one for the interpreter, and only then the results are stored. It needs
SSE4.1. A few operations that hardly occur are left to the interpreter's functions: counts of leading
bits, shifts with an amount for each element, limits for a whole register.

A place is translated when it is reached for the ninth time. Venezia's eight cores share their translations.
When the 32 MB for them are full, or a place has had twelve different programs, all are thrown away.

## How the system controller's program is translated

`src/cpu/rl78/k0r_translator.cpp`. Much is as for the MeP: blocks of up to 32 instructions, jumps that are filled in,
a table for returns, and the interpreter for what is left of a turn. What is different:

**Long runs.** The controller's clock is slow (8 MHz), and its board used to look at everything between two instructions.
Now a run goes on until something may happen that the program does not do itself: until an
event of the board is due, or up to the end of the first instruction that reaches a register of the chip. The board's clock is moved
to the beginning of that instruction before the access (`K0rCpu::set_clock`). That helps the interpreter as well.

**Registers in memory.** The general registers are in RAM, in four banks, and stay there. Only PSW and the counts are in
the PC's registers. A block is made for one bank.

**Flags** are the PC's own, which are at the same bits. They are only taken over if somebody may look at them
before they are changed again.

**The program** is in flash, which only the flash library writes. After each of its calls the pages that
something was made from are compared with what they were, and if one is different, all is thrown away.

**Left to the interpreter** are accesses to the chip's registers, HALT, STOP and BRK, changes of the bank and priority bits in
PSW one by one, and everything that would stop the run.

## How the mixers' program is translated

`src/hw/soc/mixer_translator.cpp`. Blocks and jumps are as for the others. What is different:

**A product that is late.** What the multiplier gives is in its accumulator only after the next instruction. Inside a block
the translator knows when that is, and the value waits in a register of the PC. Between two blocks it matters where it goes: so
a place can have three translations, for a product on its way to one accumulator, to the other, or none.

**Registers.** Both accumulators, the multiplier's own one, both factors and the flags stay in the PC's registers. The other registers
and both memories stay where they are.

**Filters**, one sum of products after the other, are a function of the emulator, which the interpreter has too. It goes through a ring in
pieces from end to end, and no longer asks for every word whether the ring ends there.

**The program** changes only when the driver loads another one and starts the mixer again. Then everything is forgotten.

**Left to the interpreter** are the words of a command, and what brings the processor into trouble. One that never
waits is stopped after a million instructions, after the same one both ways.

A second of sound with one input takes about 0.06 s of a thread of the PC, and 0.29 s interpreted. The console itself is no faster for it, because
each mixer has a thread of its own.

## How the motion chip's program is translated

`src/cpu/cortexm/cortex_m3_translator.cpp`. Blocks, jumps and the table for returns are as for the others. What is different:

**Where things are.** Registers and flags stay in memory, where the interpreter has them. Only the counts of clocks and instructions
are in the PC's registers. A flag is not written if the block changes it again before anything can look at it.

**IT blocks**, which make up to four instructions depend on a condition, are taken apart when they are translated, and never cut in two.

**Runs** go on until the chip's timer (SysTick) runs out or the turn is over. Interrupts come from the chip's peripherals,
and those are only reached through the interpreter, so none can arrive in the middle.

**Memory.** RAM is read and written in place, flash is read in place.

**The program** is in flash, which only an update of the chip writes. If a page changes that something was made from, all is thrown away.
Code in RAM is interpreted.

**Left to the interpreter** are accesses to the chip's peripherals and system registers, CPS, WFI, WFE and BKPT, returns from exceptions, and
everything that would stop the run.

The chip is slow (16 MHz), so little is won: 45 s of the console with the motion sensors in use took 40.7 s, and 42.5 s with this chip interpreted.

## How the PSP's program is translated

`src/cpu/allegrex/allegrex_translator.cpp`, and `allegrex_vectors.cpp` for the vector unit. Blocks, jumps and the table for
returns are as for the others. What is different:

**The delay slot**, the instruction behind a branch that runs before the branch takes effect, belongs to the branch: it is written twice,
once for each way. A block never ends between the two, and the interpreter finishes a pair it has begun. A "likely" branch leaves its delay slot
out when it is not taken; it is translated even if nobody has seen that instruction yet.

**What the program is** is what the interpreter has decoded, not what is in memory. The processor has an instruction cache and
does not notice a change until it is told; programs that rely on that go the same way. Each block begins with a look at the count of changes of its page.

**Memory** is read and written in place through a table with a pointer for each page of 4 KiB. If the bus is mapped another way, the table is made anew before the
next instruction. Devices, odd addresses and what a user's program may not reach are left to the interpreter's function.

**Vectors.** A prefix changes the operands of the next vector instruction. Where a block has seen the prefix, it knows whether there is one, and otherwise looks once.
Sums and products are done four at a time with SSE; which NaN comes out, and which zero, follows the interpreter.

**Left to the interpreter's functions** are exceptions, the system's registers, `halt` and `sc`, the vector unit's sines, powers and logarithms of two,
sorting, random numbers and unaligned loads, and most conversions between packed formats. A test names every one of them, so none falls back unnoticed.

A loop of whole-number instructions runs at 2,380 million a second, and 115 million interpreted; one of vector instructions and loads at 257 million, and 30 million interpreted.
The PSP's clock is at most 333 MHz. The turning cube of the test bench, most of which is the drawing, takes 3.7 s for 20 s, and 5.5 s interpreted. With `--psp-times` ([psp.md](hardware/psp.md#with---psp-times)) the core is always interpreted.

## How the GPU's control program is translated

`src/hw/gpu/event_translator.cpp`. The microkernel's tasks work with whole numbers for one instance, so they are translated like
any processor's program, and not like a shader's. What is different:

**Turns are short.** The program works ahead by at most 256 instructions, or up to a write that others see at once. Such a write, the end of a task
and a lock that is taken are always the interpreter's, since the task may not go on after them.

**What the program is** is what is in the GPU's memory, which the ARM, the program itself and a change of the page tables can all change without a word. A count
goes up whenever that may have happened, and a block that finds another count than the last time compares the words that it was made from.

**Memory and registers** are reached through the same functions as before, with the time that the instruction has. Whatever one of them throws goes through translated code.

**Left to the interpreter** are also what repeats for several registers, the start of a task, an odd address, and whatever is not known, which it says.

It is a small program: on the home screen it runs about 650,000 instructions a second. Ten seconds of that took the main thread 17.2 s, and 17.8 s with this program
interpreted, on a PC that was busy with other things.

## How a shader is translated

`src/hw/gpu/usse_translator.cpp`. A shader does the same for many pixels or vertices, up to 64 lanes at a time. Interpreted, one instruction after
the other goes over all lanes, eight at a time with AVX2 (on ARM64 four and four with NEON), and leaves what it gives in memory. Translated, the whole program goes over eight lanes before the next
eight, and what one instruction hands to the next stays in the PC's registers.

**One description for both.** What an instruction does is written once (`usse_kernels.inc`, `chip_eights.inc`, `lane_eights.inc`), with the
compiler's functions for AVX2, which `eight_neon.h` has for ARM64. The interpreter includes these files as they are. The translator includes them a second time (`usse_recorder.cpp`) with functions of the same names that
compute nothing and note down which instruction it would have been. So the chip's own rounding, of which there is much, is there only once.

**From the notes to machine code** (`eight_code.cpp`): what follows from constants is worked out, the same value is made only once, and what is written over
before anybody reads it is left out. Then values get the PC's registers, 16 of them on x86-64; where there are too few, the one that is needed again last goes to memory. Cases that hardly ever
occur, such as an infinity, are written behind the program and jumped to.

**With AVX-512** (a build of its own, `-DVITAEMU_AVX512=ON`; [README](../README.md#for-processors-with-avx-512)) the notes stay those of eight lanes, and each
instruction does the same for two eights. There are 31 registers then (and one between two instructions). What comes of comparing stays one bit for each lane, in a register for
masks, until somebody asks for the words (`eight_x64.h`), and two of AND, OR and XOR of which only the second one's outcome is wanted become one
instruction. So a program takes about 4 % more instructions than with AVX2 and half as many rounds.

**When.** A program is translated once it has run a hundred times, by whichever thread draws with it then. It makes no difference to the picture when that is.
A program whose uniforms are worked into it (`UsseMachine::settle`) counts as one of its own.

**Pieces.** Where a program branches, and at instructions that there is no such description for, one stretch of code ends and another one begins; what
is in between is done as before. In a program that branches, every stretch exists twice: for all lanes, and for those that take part. Where some lanes only leave
out an instruction, or a pixel is not drawn, there is no branch: the program stays in one piece.

**Left to the interpreter's functions** are textures, memory, slopes (they need the lanes beside these eight), registers that an index register names, and tests of 10-bit
fixed point. The functions for textures read eight pixels at once (`texture_eights.cpp`, [gpu.md](hardware/gpu.md)); a level is found for 16 lanes at once.

Random programs run both ways, with branches, loops and predicates, and give the same in every register. So do all the shader and picture tests if every
program is translated at once. A start of 31 seconds took all threads together 90 to 103 s of processor time, and 118 to 121 s with the shaders and the microkernel interpreted, on
a PC that was busy with other things.
