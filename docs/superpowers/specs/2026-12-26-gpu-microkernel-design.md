# The GPU's own control program runs

## Why

The GPU of the Vita is run by a program of its own, the microkernel, on its shader cores. So far
VitaEMU does not run it: `Sgx::command` and `GpuQueues` answer the driver as it would
(`docs/STANDINS.md`, 103). That is the last program below userspace that a model stands in for,
and the rule of this project is that such programs run. With it come the things that the model
leaves out: priorities, a scene that is held in the middle, geometry memory that runs out and a
picture drawn in parts, the lock-up watch, and the driver's own power-down.

## Goal

The microkernel that the driver loads from the firmware runs, unchanged, from its first
instruction. What VitaEMU provides is what the hardware provides: a processor for its
instructions, the events that start it, and the units behind its registers.

Not goals: the shaders of programs stay with `UsseMachine`, which does 64 lanes at a time; the
renderer stays as it is; nothing from the microkernel itself is in this repository.

## Ways to do it

- **Run it on a small processor of its own (chosen).** It uses about 60 forms of instructions,
  all of whole numbers and for one lane, but also what no shader does: registers of the GPU, calls,
  locks, starting further tasks. A few thousand instructions for each command: the time to interpret
  them does not matter.
- Extend `UsseMachine`. It is built for speed over many lanes, without calls, and what is slow
  about it would be the preparation of each program.
- Make the model more complete. Every behaviour would have to be found out and written again, and
  it would still be a stand-in.

## Parts

**`EventCore`** (`src/hw/gpu/event_core.*`): the tasks of the events. A task has temporary and
primary registers, two index registers, four predicates and a link; the secondary registers are
shared by all tasks and stay from one to the next. Tasks take turns: one that waits for another
must not stop it. It knows the instruction forms that it was tested with and stops the run at any
other.

- It sees memory through the page directory that a register chooses, as `GpuMemory` does.
- Registers go through two functions, so that a test can give its own.
- One register holds the address of a routine that a task can go through between two of its
  phases, when nothing else runs: the microkernel uses it to change registers of the memory unit.
- An instruction that starts a task gives the address of a PDS program and one word for it.

**`read_event_program`** (in `event_core`): the PDS programs that start such tasks. Unlike those
of shaders they decide: they look at two words of pending events, compute with them, branch, and
start one of several entry points. An interpreter for those few instructions.

**`GpuUnits`** (`src/hw/gpu/gpu_units.*`): the registers that the microkernel reads and writes, by
what is behind them:

| | |
|---|---|
| Events | the pending ones, for the driver's interrupt and for the loader's two words; the timer |
| Requests that are answered by a bit | flushes, the state of the tiler and of the geometry memory loaded and stored. Done at once |
| Geometry | the registers of the tiler and the start; `Renderer::geometry`, `GpuParts` |
| Pictures | the registers of the pixel side and the start; `Renderer::scene`, `GpuParts` |
| Copies | the words for the 2D engine; `transfer` |
| Geometry memory | the lists of free pages, and how many are used |

A register that nothing is known of stops the run, as everywhere.

**`Sgx`** gives the driver's registers to `GpuUnits`, and either the model or the microkernel answers. For
as long as both exist the option `--gpu-model` chooses the model.

## Time

What was measured on the kit (`gpu_time.cpp`) is from the call of the library to the end, with the
microkernel's share in the fixed part of each formula. So its instructions take no time of their
own, and the sums stay as measured.

## Steps

1. `EventCore` and the events' PDS programs, with tests of programs written for them.
2. The start and the commands without drawing. Checked against what the model tells the driver,
   which was checked against the driver's code.
3. Copies, geometry, pictures. The pictures must be the same to the byte as with the model.
4. Every firmware test with it. Then the microkernel is what runs, and the model goes once nothing
   needs it.
5. Geometry memory that runs out, a scene that is held: with programs of our own that ask for it,
   and if the kit is free, with the same programs there.

## What may go wrong

- A bit of a register that waits for something that never comes: the task spins. A task that has
  executed 10 million instructions stops the run, and says where.
- The microkernel relies on order between tasks. They take turns in a fixed order, so a run
  repeats itself exactly.
- Snapshots (`--resume`) must hold the tasks, the registers and the units.
