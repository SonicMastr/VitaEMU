# Debugging a program on the console

`vitaemu run --gdb <port>` lets GDB have the console: the programs that run on it under Sony's own firmware, their
threads, and what they do between one instruction and the next. A retail console offers none of that. Nothing is
installed on it, and nothing in its memory is changed: stops are not instructions put into the program, but places
that the translator of the ARM cores asks about, and the console neither sees them nor loses time by them. While GDB
holds it, no time passes for it.

    vitaemu run --console console --image emmc.img --keys keys --retail-handheld --sd-card ux0 --window --gdb 3333
    arm-vita-eabi-gdb program.elf -ex "target remote :3333"

Take the ELF as the linker made it, with its symbols, not the `.velf` or the `eboot.bin`. GDB is told where the
console has put the program. The port is open on 127.0.0.1 alone, for one GDB at a time, and does not listen to
what is not GDB, as a page in a browser. If it cannot be opened, take another number: Windows keeps some for itself
(`netsh interface ipv4 show excludedportrange tcp`). GDB may come and go, and the console goes on when it has left.
`detach` leaves it running, and `kill` too.

## What works

- `info threads` has all threads of the program, by their names, with their state and priority, also the ones that
  sleep: `thread 4`, `bt`, `info registers`.
- `break`, `tbreak`, `hbreak`, in ARM and Thumb code, without a limit to their number. The modules in the memory
  that programs share are the same for all; a stop there holds the console only for the program that is debugged.
- `watch`, `rwatch`, `awatch`: at full speed, but for what lies in the same page. The console is held once the
  instruction is done.
- `step`, `next`, `stepi`, `finish`: the other threads go on meanwhile only when a call into the kernel is stepped over.
- `print`, `x`, `set var`, `set $r0 = ...`, and `call f(1)` in a thread that is in the program's own code.
- Ctrl-C holds the console wherever it is.
- **Crashes** hold it before the kernel hears of them, with the registers as they were. Without GDB, the run says
  what happened, with the place, the registers and what may be the callers.

## monitor

| Command | What it does |
|---|---|
| `monitor programs` | What runs. The one with `*` is debugged: at first, the one that was started last |
| `monitor program <text>` | Another one, by its number or a part of its path |
| `monitor wait <text>` | Holds the console as such a program starts. Then `continue` |
| `monitor modules` | Where the program's modules are |
| `monitor where [calls]` | What each thread is doing, without symbols; with `calls` also what on its stack looks like a return address |
| `monitor profile on [<us>]` | Notes at each 100 us of the console's clock, or as many as given, what each core is doing |
| `monitor profile off [<file>]` | What the threads took of a core, and the places seen most; all of them into the file |
| `monitor crashes on\|off` | Whether crashes hold the console. `off` is for programs that catch their own faults, as emulators with a recompiler do: they are only counted |
| `monitor caches on` | From now on the cores wait for their caches as with `--arm-caches`, which cannot be taken back. A run gets to the place in question fast that way, and is timed from there; give the caches a second to fill |
| `monitor cores` | What the four cores are at |

The profile is by the console's clock and costs the console nothing, so it shows the program as it is without a
profiler. How right the times are depends on `--arm-caches`: see [the README](../README.md) and
[cortex-a9.md](hardware/cortex-a9.md#how-long-things-take). `--measure` says for each core how many instructions ran in
each second and how much of it was busy, and with `--arm-caches` what the caches missed and what the core waited for.

A program that works here and not on a console may have forgotten to clean or to drop a cache. `--cache-check` names the
instructions ([cortex-a9.md](hardware/cortex-a9.md#stale-data)).

## How it knows the programs

It reads the kernel's memory and asks the firmware nothing. The layouts are those of 3.65, found by looking at a
console's memory with a program of known threads and modules in it. On another firmware what does not look like them is
taken for nothing: the four cores are then the threads, 1 to 4.

- `TTBR0` has the kernel's gigabyte, `TTBR1` the process above it. `CONTEXTIDR` has the thread's number in the kernel in
  its upper 24 bits, and `TPIDRPRW` is where the kernel keeps the thread.
- A thread: `+0x08` its number in the kernel, `+0x30` the end of its kernel stack, `+0x38` the process, `+0x44` where its
  registers were saved as it went into the kernel, 0x60 below that end, or 0 while it runs, `+0x90` the ring of the
  process's threads, `+0x98` its number for the program, `+0x9C` its state (1 running, 2 ready, 8 waiting, 16 at
  rest), `+0xB8` its priority, `+0xD4` and `+0xD8` its stack, `+0xE0` where it began.
- What is saved: `r0` to `r11`, `r12` at `+0x30`, `sp`, `lr`, `pc` and `cpsr` from `+0x50`.
- A thread that an interrupt took off its core has its registers where `+0x0C` of the thread says: `r0` to `r12` from
  `+0x04`, `sp` and `lr` at `+0x38`, `pc` and `cpsr` at `+0xC0`.
- The table of the kernel's objects has 0x20 bytes for each: the object, less 0x28 for a thread, its number at `+0x10`
  and its name at `+0x1C`.
- A module: `+0x18` its number, `+0x1C` the process, `+0x24` its name, `+0x70` its path, `+0x74` how many segments, and
  from `+0x78` 0x14 bytes for each: size in the file, in memory, flags, address and block. `+0xBC` where it starts.

## What it does not do

- Floating-point registers are there for a thread on a core, not for another one.
- Programs of the secure world, and the code of the other processors.
