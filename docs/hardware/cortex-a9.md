# The ARM cores: Cortex-A9

What `src/cpu/arm` (`ArmCore`) gives a guest, where each fact came from, and what is
still a guess. The console has four of these cores, each an `ArmCore` of its own.

## Sources

- **Unicorn** at the commit `third_party/unicorn/README.md` names: the translator and
  ARM model of QEMU 5.0.1 (`qemu/target/arm`). The processor is its `cortex-a9` model,
  changed only by the patches in `third_party/unicorn/`.
- **The ARM architecture reference manual (ARMv7-A)** and **the Cortex-A9 technical
  reference manual**, for what the registers below are on hardware.
- `tests/tests_arm.cpp`: every statement here that says "tested" is a test there, run
  on hand-assembled code.

No Vita has been asked for any of the values on this page. Where the model and a real
console may differ, the difference is a row in `docs/STANDINS.md`.

## The model

ARMv7-A with the Security Extensions (TrustZone), the Multiprocessing Extensions,
Thumb-2, ThumbEE, VFPv3 with 32 double registers, half-precision, and NEON. No
Virtualization Extensions, no LPAE (short page-table descriptors only).

State after a cold reset (`ArmCore::reset`, and after construction), tested by
`arm_reset_state`:

| | |
|---|---|
| pc | 0 |
| CPSR | Supervisor mode, ARM state, I and F set |
| World | secure (SCR = 0) |
| SCTLR (secure) | `0x00C50078`: MMU, caches, branch prediction, high vectors, access flag all off; the set bits are ones the A9 always reads as 1, whatever is written (patch 0005, both worlds' copies; `arm_sctlr_fixed_bits`) |
| VBAR, MVBAR, TTBR0/1, TTBCR, DACR | 0 |
| CPACR, FPEXC | 0: VFP and NEON instructions are undefined until the guest enables them |

The four cores are in one Unicorn instance and share the code that is translated (patch 0028); everything else is
each core's own. `reset` is a cold reset of one core. RAM mappings, the interrupt lines' levels and the instruction
count survive it. A core that starts runs only code that is translated from what the memory holds then.

## What is proven to work

Each on this Unicorn in system mode, by the test named:

| Feature | Test |
|---|---|
| Undefined instruction and `svc` enter the guest's vectors at VBAR, in the right mode, with the right return address | `arm_exceptions_to_guest` |
| A load the bus does not answer is a stop, not a data abort | `arm_exceptions_to_guest`, `arm_unmapped_stops` |
| `smc` enters Monitor mode at MVBAR + 8; the monitor sets SCR.NS and returns to the non-secure world; SCR is then undefined; TTBR0 is banked per world | `arm_trustzone` |
| IRQ and FIQ as levels, masked by I and F, taken before the next instruction, taken again while held; FIQ to Monitor mode with SCR.FIQ | `arm_lines_and_sleep` |
| A line raised by a device during the core's own run is taken before the instruction after the write | `arm_lines_and_sleep` |
| `wfi` sleeps and a line wakes it, with exact instruction counts on both sides | `arm_lines_and_sleep`, `arm_runs_counted` |
| `wfe`, `sev` and the event register, in every encoding, conditional ones too | `arm_wfe_event_register`, `arm_sev_reported`, `arm_wfe_encodings`, `arm_events_in_it_block`, `arm_wfe_interrupts` |
| Thumb-2 reached by `blx`: `movw`/`movt`, `ldrd`/`strd`, IT blocks, `cbz` | `arm_thumb2_vfp_neon` |
| VFP and NEON after CPACR and FPEXC.EN; undefined before | `arm_thumb2_vfp_neon` |
| The MMU with short descriptors: sections and small pages, TTBCR.N = 2, AFE, domains as clients; translation fault to the guest with DFSR and DFAR; ATS1CPR and PAR; a device reached through a virtual address | `arm_mmu_short_descriptors` |
| A 64 KiB page is one page from end to end, also when SCTLR was written without its fixed bits | `arm_mmu_large_page` |
| `ldrex`/`strex`/`clrex` | `arm_ldrex_strex` |
| Code changed behind the core's back is run after ICIALLU, ICIALLUIS or ICIMVAU, through either address of RAM mapped twice, and in the middle of a run | `arm_code_dropped_on_invalidate`, `arm_code_dropped_through_alias`, `arm_code_dropped_in_own_block` |
| What is invalidated for every core is reported | `arm_shared_maintenance_reported` |
| A prefetch abort from the guest's own page tables goes to the guest, with IFSR and IFAR | `arm_exception_storm_ends` |
| A guest with no usable exception handler ends by its instruction count, by a fetch fault, or by the exception-loop stop below, never a hang | `arm_exception_storm_ends` |

What failed before the patch `0004-sysregs-and-trace.patch`, and so is the patch's
content: ACTLR and JOSCR did not keep what was written, PLEUAR was undefined, the
level 1 caches were 16 KiB, a system register could not be read from outside without
risking an assertion, and nothing told the host that an exception had been taken.
Everything else in the table worked as Unicorn stood after patches 0001 to 0003.

## ID values

| Register | Value | From |
|---|---|---|
| MIDR (`c0, 0, c0, 0`) | `0x410FC090`: ARM, Cortex-A9, r0p0 | QEMU's model. A console's revision is not known (stand-in 50) |
| MPIDR (`c0, 0, c0, 5`) | `0x80000000` + the core's number, 0 to 3: multiprocessing extensions, not a uniprocessor, cluster 0 | The architecture's layout; the core number is `ArmCore`'s `index` (patch 0005, `arm_core_number`). Cluster 0 is assumed (stand-in 64) |
| CCSIDR, level 1 data (CSSELR = 0) | `0xE01FE019`: 4 ways, 256 sets, 32-byte lines = 32 KiB | Set by the patch; the milestone plan's value. QEMU's model has 16 KiB (stand-in 50) |
| CCSIDR, level 1 instruction (CSSELR = 1) | `0x201FE019`: the same geometry | Assumed equal to the data cache (stand-in 50) |
| CLIDR | `0x09000003`: level 1 only, separate caches | QEMU's model. The level 2 cache is a separate device (PL310), not seen here |
| CTR | `0x80038003` | QEMU's model |
| PMCR (`c9, 0, c12, 0`) read-only part | `0x41093000`: implementer ARM, ID code 9, 6 event counters | The Cortex-A9 manual; the kernel saves six counters with every thread |
| Other ID registers (ID_PFR, ID_MMFR, ID_ISAR, MVFR, FPSID) | as in Unicorn's `cortex_a9_initfn` | QEMU's model |

The SCU base (CBAR, `p15, 4, c15, c0, 0`) is QEMU's, zero; nothing has read it.

## Implementation-defined and auxiliary registers

Those a boot loader for this processor writes. "Storage" means the value written is
the value read back and nothing else happens. Tested by `arm_impdef_registers`.

| Register | Coordinates (`cp, opc1, crn, crm, opc2`) | Model | Banked |
|---|---|---|---|
| ACTLR, auxiliary control | `p15, 0, c1, c0, 1` | Storage, all 32 bits (patch 0004; QEMU has a constant 0). SMP, FW and the prefetch bits have no effect | no |
| Diagnostic | `p15, 0, c15, c0, 1` | Storage (QEMU). The errata workarounds it selects do not exist here | no |
| Power control | `p15, 0, c15, c0, 0` | Storage (QEMU) | no |
| Preload engine: PLEIDR, PLEASR, PLEFSR, PLEUAR, PLEPCR | `p15, 0, c11, c0, 0` / `2` / `4`, `c1, 0` / `1` | One engine, not running, 16 free places; the last two are storage (PLEPCR 30 bits). Patches 0004, 0005, 0019 | no |
| Preload engine: FIFO flush, pause, resume, kill | `p15, 0, c11, c2, 1`, `c3, 0` to `2` | Accepted, nothing to do. Write-only. Giving it a transfer (a 64-bit write to `c11`) stops the run (stand-in 65) | no |
| TEECR | `p14, 6, c0, c0, 0` | Bit 0 kept (QEMU) | no |
| TEEHBR | `p14, 6, c1, c0, 0` | Storage (QEMU) | no |
| JOSCR, Jazelle OS control | `p14, 7, c1, c0, 0` | Storage (patch 0004; QEMU has a constant 0). JMCR and the parameters register (`c2`, `c3`) are storage too, JIDR stays 0: Jazelle is not implemented, and `bxj` is `bx` (stand-in 316) | no |
| Performance monitor | `p15, 0, c9, c12` to `c14` | A model of its own, below | no |
| NSACR | `p15, 0, c1, c1, 2` | Storage (QEMU); its cp10/cp11 bits gate the non-secure CPACR | no |
| CSSELR | `p15, 2, c0, c0, 0` | Low 4 bits kept (QEMU); selects what CCSIDR reads | yes |

Branch-predictor and data cache maintenance (`arm_cache_ops_accepted`) is accepted and
does nothing, because the model has neither. Instruction cache and TLB maintenance is
real, because the translator keeps both translated code and address translations; see
"Maintenance" below.

### Coordinates QEMU would accept through a wildcard

QEMU defines some registers with wildcards that take in far more coordinates than a
processor has anything at. For this model they are: all of `p15 c3`, all of
`p15, 0, c7`, `p15 c10` with crm 0, 1, 4 or 8, `p15, 0, c0, c0` and `p15, 0, c0, c3..c7`.
In system mode an access through one of them is accepted only at the coordinates in
this table, which are the ones the processor defines. Tested by
`arm_unmodelled_sysreg_stops`, `arm_cache_ops_accepted` and `arm_mmu_short_descriptors`.

| Coordinates | What it is | What it does here |
|---|---|---|
| `p15, 0, c3, c0, 0` | DACR | The register (banked) |
| `p15, 0, c10, c0, 0` | TLB lockdown register | Storage (patch 0004 replaces QEMU's, which ignored a write and left a read's destination register unchanged). Nothing is locked down |
| `p15, 0, c7, c1, 0` | ICIALLUIS | Drops translated code, on every core |
| `p15, 0, c7, c5, 0` and `1` | ICIALLU, ICIMVAU | Drops translated code: all of it on this core; one line on every core |
| `p15, 0, c7, c1, 6`, `p15, 0, c7, c5, 6` and `7` | BPIALLIS, BPIALL, BPIMVA | Nothing |
| `p15, 0, c7, c5, 4` | ISB | Nothing |
| `p15, 0, c7, c6, 1` and `2` | DCIMVAC, DCISW | Nothing |
| `p15, 0, c7, c8, 0..7` | ATS1CPR, ATS1CPW, ATS1CUR, ATS1CUW, ATS12NSOPR/PW/UR/UW | The translation, result in PAR (`p15, 0, c7, c4, 0`) |
| `p15, 0, c7, c10, 1` and `2` | DCCMVAC, DCCSW | Nothing |
| `p15, 0, c7, c10, 4` and `5` | DSB, DMB | Nothing |
| `p15, 0, c7, c11, 1` | DCCMVAU | Nothing |
| `p15, 0, c7, c14, 1` and `2` | DCCIMVAC, DCCISW | Nothing |
| `p15, 0, c7, c0, 4` | The wait-for-interrupt of processors before ARMv7 | Nothing: QEMU defines it exactly, as a no-op, so it is not one of the wildcard's and does not stop |
| `p15, 0, c7, c13, 1` | Prefetch by address on processors before ARMv7 | Nothing, for the same reason |
| `p15, 0, c0, c0, <opc2 with no register of its own>` | The architecture returns MIDR there | Reads as MIDR |
| `p15, 0, c0, c3..c7, <any opc2>` | Reserved ID space, which the architecture defines to read as zero | Reads as zero |

"Nothing" is right for the data cache, branch predictor and barrier operations: every
core and device sees one memory with no caches in front of it, and the cores run in
turns on one host thread (stand-in 51).

**Every other coordinate in those ranges stops the run**: `Diagnostics` kind
`unmodelled system register`, with the core, read or write, the coordinates and the pc
of the instruction; `run` returns `Fault`, pc stays on the instruction, which is not
counted, and the access is not done. This is so for a read and for a write, in any
mode: the wildcard's own access rights are not consulted. `ArmCore::sysreg` refuses
the same coordinates.

The whole of `p15, 0, c11` is defined, so that what is not in the table above is a stop and not an
undefined instruction; so is a 64-bit write there, which would give the preload engine work.
Non-secure code reaches the engine only with NSACR.PLE, user mode only with PLEUAR; the
activity status is for all (`arm_preload_engine_idle`).

Still accepted with no effect, at their exact coordinates, because QEMU's Cortex-A9
defines them one by one (stand-in 51): the TLB lockdown operations
`p15, 5, c15, c4, 2` and `4` (write-only, ignored), `p15, 5, c15, c5..c7, 2` (read as
zero, writes ignored), and NEON busy `p15, 0, c15, c1, 0` (reads zero).

A coordinate where the model has nothing at all is an undefined instruction for the
guest, as on hardware, and the trace says so (`exception: undefined instruction at
<pc>`). Every register that the code of the 3.65 kernel modules names is there; the list,
made by reading all of `os0`'s modules, is the table of `arm_kernel_registers_are_there`.

## How long things take

Once the guest has chosen its clock, an instruction takes **two clocks**, whatever it is, and a read of a device
**0.2 us** besides, in which the core stands still (`ArmCore::set_cost`, `ArmCore::clocks`; `kArmClocks` and `kDeviceRead` in
`src/machine/vita_machine.cpp`). The processor's private devices (`0x1A000000` on) answer at once, and nobody waits for a write.
There are no caches to miss. Tested by `arm_clocks` and `vita_machine_arm_clock`.

The two numbers are from a dev kit, where two programs of our own read the performance monitor through `libperf`. One core
went at 444 MHz; each row is the thread's own clocks, without what it slept:

| Work | Clocks an instruction |
|---|---|
| Empty loop; additions that wait for each other | 0.5; 0.8 |
| `snprintf`, packing and unpacking, `qsort`, `malloc` | 0.85 to 1.3 |
| Copying 256 bytes at a time; 4 MiB; filling 4 MiB | 1.2; 8.7; 4.4 |
| Following pointers through 16 KiB, 1 MiB, 4 MiB | 1.0, 7.1, 27 |
| All sorts of user code by turns | 1.2 |
| Semaphore, mutex, event flag, memory block, thread | 1.9, 1.9, 1.9, 1.5, 2.3 |
| A system call that finds nothing to do | 3.1 (627 clocks) |
| Loading eleven modules, unloading them | 2.9, 1.8 |
| Asking for a file's state; reading a folder | 6.1 to 6.8; 16 to 21, mostly standing still; why was not looked at |

So user code takes about 1.2 and the kernel 1.5 to 3. During a start and while an application opens, nearly three quarters of the
instructions here are the kernel's, and at rest on the home screen a little more than a third. Two is the mean for a start; it is too much for
a program that only computes, and too little for one that misses the caches a lot.

A system call that reads a timer three times takes 887 clocks where one that reads nothing takes 627: 87 clocks a read,
0.2 us. The user's own time functions, which read the same registers once or three times, differ by 80 clocks a read.

## Performance monitor

`ArmMonitor` (`src/cpu/arm/arm_monitor.cpp`): the cycle counter and six event counters, by the
architecture manual's chapter on them and the Cortex-A9 manual's list of events. The kernel switches the
counters with its threads, `libperf` reads them from user mode, and `ScePamgr` and the debugger's
modules set them for a PC's profiler.

**A cycle is a clock as the core counts them** (above; `docs/STANDINS.md`, 60); a core asleep counts none. So the cycle
counter fits the timers, but does not say how long a Vita takes for one piece of code or another.

| Events | |
|---|---|
| `0x04`, `0x06`, `0x07`, `0x72` | loads and stores, by instruction |
| `0x09`, `0x0A`, `0x0B`, `0x93` | exceptions, returns from them, writes of CONTEXTIDR, IRQ and FIQ |
| `0x0C`, `0x0D`, `0x12` | what changes the pc, immediate branches, branches; one not taken counts as a branch only |
| `0x11`, `0x68` | cycles, instructions |
| `0x90`, `0x91`, `0x92` | `isb`, `dsb`, `dmb` |
| `0x00` | software, through PMSWINC |
| misses, stalls, wrong predictions, Java, the preload engine | stay at 0: there is none of it (`docs/STANDINS.md`, 314) |

A counter that is to run on any other event (`strex` that failed or not, a class of instruction, an
external line) stops the run, and so does asking for the overflow interrupt: no module does by itself.
What the code itself does is counted by the translated code, and only from the first time a counter asks for it, so a run that does not
use them is not slowed. Tested by `arm_performance_monitor`, `arm_performance_events`, `arm_performance_refusals`.

## Breakpoints and watchpoints

The six breakpoints and four watchpoints of `p14` work while DBGDSCR.MDBGen is set: a hit is a prefetch or a data
abort with fault status 2, and DBGDSCR.MOE says which kind it was. A breakpoint matches an address, or any other address
(so a debugger steps), alone or together with the context of another breakpoint; by privilege, and by the half of the word an instruction of Thumb is in. A watchpoint
comes before the access, with DFAR, DFSR.WnR and DBGWFAR. The kernel sets them only when a debugger on a PC asks.
Tested by `arm_debug_events`. A breakpoint on a context alone, vector catch and a word for an external
debugger stop the run (`arm_debug_refusals`). There is no debugger on the chip's own port, so what tells of one reads as
"nobody", and the identification registers have the Cortex-A9 manual's values (`docs/STANDINS.md`, 315). The same registers
as memory (the debug port's pages), where the kernel would set breakpoint 0 of another core, are not there: a stop.

## Reading registers from outside

`ArmCore::sysreg(cp, opc1, crn, crm, opc2, secure_bank)` reads any 32-bit system
register without the guest's access checks, for tests and the debugger. For a banked
register `secure_bank` picks the world's copy. Coordinates with no register, a
write-only operation, a register the model ignores, or one that would stop a guest as
unmodelled give `std::logic_error`, never a zero. `ArmCore::secure()` is "SCR.NS clear, or Monitor mode".

## Maintenance

A core keeps the code it has translated until something drops it: its own write to the
address it ran the code at, or the guest's instruction cache maintenance.

| Operation | `p15, 0,` | On this core | Told to the others |
|---|---|---|---|
| ICIALLU | `c7, c5, 0` | all code dropped | no |
| ICIALLUIS | `c7, c1, 0` | all code dropped | yes |
| ICIMVAU | `c7, c5, 1` | the line's code dropped | yes, the line |
| TLBIALLIS, TLBIMVAIS, TLBIASIDIS, TLBIMVAAIS | `c8, c3, 0`..`3` | translations dropped (one page's, or all) | yes: they drop all of theirs |
| The TLB operations for one core | `c8, c5`..`c7` | translations dropped | no |

The line of ICIMVAU is a physical address, found with the guest's page tables when the
instruction runs. If there is no translation, all code goes and the guest takes no
exception (hardware may give one). A line is dropped at every address `map_ram` gave the
same memory, and dropping it drops every translated block that touches it (stand-in 63).

`ArmCore::on_shared_maintenance` is told what the other cores must drop, before this
core runs its next instruction, and `ArmCore::apply` drops it on them.
`ArmCore::set_fresh` is the check for what this misses: every run then starts with
nothing kept.

## Sleep

A conditional instruction whose condition fails is counted like any other.

`wfi` ends the run with `StopReason::Sleep`; the `wfi` is counted. `ArmCore::halted()`
is then true, and every later `run` returns `{0, Sleep}` until one finds IRQ or FIQ
high, masked or not (the architecture's wake rule). That run takes the interrupt first
if it is unmasked, or goes on after the `wfi` if it is masked.

The lines are levels looked at when the core is run. A line raised and lowered again
between two runs is never seen and wakes nothing; `halted()` stays true until a run
has actually found a line high. Both are pinned by `arm_lines_and_sleep`.

`wfe` looks at the event register first. If it is set, the `wfe` clears it and the core
goes on. If not, the run ends with `Sleep` in the same way, until a run finds the
register set by `signal_event()`, or a line high that CPSR.I or CPSR.F does not mask. A
masked line does not end a `wfe`, and an event does not end a `wfi`.

`sev` sets the core's own event register, calls `ArmCore::on_sev` and ends the run, so
that whoever runs the cores can call `signal_event()` on the others before any of them
goes on. The register is one bit: two events before a `wfe` are one. `reset` clears it
(the architecture leaves its value after a reset open). Nothing else sets it here
(stand-in 52): the architecture also lists an exception return, a debug event and
sources of the implementation's own.

## What a waking console relies on

- **What has been fetched is still executed.** The resume code switches the MMU on at address 0, and its tables map nothing
  there: the instructions up to the branch away are in the core already. Up to 36 bytes from the write of SCTLR are read where they
  were before, until an exception or an `isb` (`arm_mmu_on_unmapped`; `docs/STANDINS.md`, 197).
- **A global section stays in the TLB.** It then writes the kernel's TTBR0 and goes on using the scratchpad, which only
  its own table maps, until it invalidates the TLB. The last eight sections are kept, and looked at only where the tables map
  nothing (`arm_section_outlives_its_table`; 198).

## Exception loops

If the guest turns the MMU on with its vectors unmapped, the fetch of the abort vector
aborts again, for ever, and no instruction runs in between: the instruction limit of a
run never comes. `ArmCore` counts exceptions taken since the last instruction began,
and the sixteenth stops the run through `Diagnostics` with kind `exception loop`, the
core number and the last exception. Hardware would spin in the same place. A loop
that does run an instruction each time round (an undefined instruction at its own
vector) is ordinary execution and ends by the instruction limit.

## Trace

`ArmCore::on_trace` is told, as text beginning `core N:`, when the core takes an
exception (`exception: undefined instruction at <pc>`, `svc`, `smc`, `prefetch abort`
and `data abort` with the address, `IRQ`, `FIQ`), changes world (`non-secure world,
from <pc>`), falls asleep (`sleep: wfi at <pc>`) and wakes. An exception thrown by the
receiver comes out of `run`.

## VFP interrupt registers (`0xE3320000`, a page for each core)

A block beside the cores, not part of them: the number of the page is the number of the
core. The kernel's exception manager writes 1 to `+0x100` of each page, which has the core's
last 32 branches kept from `+0x200` on, four words each; bits 8 to 12 of `+0x100` name the last one.
When a program crashes it reads both for its report. Nothing is kept here: they read as empty. `0x87` in `+0x000` comes after the core modules, on the way to threads; by
psp2 it says which floating-point exceptions raise an interrupt. The wiki has only the
block's name. Both take any value and do nothing: no floating-point exception is trapped here. A read of `+0x000` stops the
run (`docs/STANDINS.md`, 80). Tested by `vita_machine_set_up_blocks`.

## The kernel's crash screen

A development kit without the switches for a debugger shows a screen of its own when the kernel crashes. It reads every register
above, freezes its log, draws into the compatibility RAM and asks the syscon for the buttons by itself, with interrupts off. This was seen
with a core sent to an address where nothing is, twelve seconds after the start (a trial program, not an option of `vitaemu`).

The first page is the log; R turns to the registers of the crash, L back, select opens a menu. Its "start" writes the dump: the
secure side encrypts the kernel's memory with DMA controller 5 to the top of the DRAM and has the syscon restart the console with that
memory kept. The next start finds the record there, `crashdump.elf` makes a core file of it (86 seconds of the guest's time, nearly all of
it one busy core) and says that it is done, and the shell comes up. No stop on the way. The file itself was not looked into.

Two things outside the processor were needed for it: a DMA chain start of 0 (`dmac.md`), and the motion chip, which this restart
leaves in its loader for a moment (`motion.md`).

## Not modelled

- **A bus fault as an abort.** An access that nothing answers stops the run. On the chip it is an imprecise abort, or
  interrupt 32 with the address in the bus error registers, and the kernel then crashes. Here such an access is nearly always a device that the emulator
  lacks, and telling the kernel would hide that (`docs/STANDINS.md`, 321). SCR.EA has no effect for the same reason.
- **ACTLR's bits, the diagnostic register's bits**: stored, no effect.
- **The private timers and the watchdog** of the private memory region: a stop. No run has touched them.
- **A fetch that reaches a device or unmapped memory through the MMU**: it stops the
  run as any fetch outside RAM does, but whether the report names the virtual or the
  physical address has not been looked at.
