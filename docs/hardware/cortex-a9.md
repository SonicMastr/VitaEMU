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

Only for "How long things take" was a Vita asked, a dev kit. Where the model and a real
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
| No vectors of the VFP's: while FPSCR has a length every calculation of the VFP is undefined, and FPEXC.DEX says that this was why. Loads, stores, moves from and to the core's registers and NEON go on ([Cortex-A9 FPU manual](https://documentation-service.arm.com/static/5e8e13b4fd977155116a35eb), DDI 0408I, 2.5.3) | `arm_vfp_has_no_vectors` |
| The MMU with short descriptors: sections and small pages, TTBCR.N = 2, AFE, domains as clients; translation fault to the guest with DFSR and DFAR; ATS1CPR and PAR; a device reached through a virtual address | `arm_mmu_short_descriptors` |
| PAR says what the memory is, of sections, small and large pages: how each cache keeps it, whether the cores share it, a device, strongly ordered | `arm_mmu_translation_tells_memory` |
| A 64 KiB page is one page from end to end, also when SCTLR was written without its fixed bits | `arm_mmu_large_page` |
| `ldrex`/`strex`/`clrex` | `arm_ldrex_strex` |
| A misaligned address is a data abort, with nothing done, for the instructions that ask for an aligned one even with SCTLR.A clear: 4 bytes for `ldm`, `stm`, `ldrd`, `strd`, `rfe`, `srs` and the VFP's loads and stores, for NEON's what the instruction names | `arm_aligned_only` |
| So is any other misaligned address in memory that is a device or strongly ordered, which is all of it with the MMU off, and with SCTLR.A set in all memory. NEON's loads and stores that name no alignment ask for that of their elements, 4 bytes for one of 64 bits | `arm_aligned_by_memory` |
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
| MVFR0 | `0x10110222` | The same manual for a unit without vectors, and 32 registers with NEON |
| Other ID registers (ID_PFR, ID_MMFR, ID_ISAR, MVFR1, FPSID) | as in Unicorn's `cortex_a9_initfn` | QEMU's model |

The SCU base (CBAR, `p15, 4, c15, c0, 0`) is QEMU's, zero; nothing has read it.

## Implementation-defined and auxiliary registers

Those a boot loader for this processor writes. "Storage" means the value written is
the value read back and nothing else happens. Tested by `arm_impdef_registers`.

| Register | Coordinates (`cp, opc1, crn, crm, opc2`) | Model | Banked |
|---|---|---|---|
| ACTLR, auxiliary control | `p15, 0, c1, c0, 1` | Storage, all 32 bits (patch 0004; QEMU has a constant 0), without effect. The firmware runs with `0x149`: FW (bit 0, maintenance for the other cores too), write full line of zeros (3), SMP (6) and alloc in one way (8). Both prefetchers (L1, bit 2; the hints for the level 2 cache, bit 1), exclusive caches (7) and parity (9) are off | no |
| Diagnostic | `p15, 0, c15, c0, 1` | Storage (QEMU). The errata workarounds it selects do not exist here | no |
| Power control | `p15, 0, c15, c0, 0` | Storage (QEMU) | no |
| Preload engine: PLEIDR, PLEASR, PLEFSR, PLEUAR, PLEPCR | `p15, 0, c11, c0, 0` / `2` / `4`, `c1, 0` / `1` | One engine with 16 places, whether it works, how many places are free; who may use it, its limits and its pace. "The preload engine", below. Patches 0004, 0005, 0019, 0033 | no |
| Preload engine: FIFO flush, pause, resume, kill, a new channel | `p15, 0, c11, c2, 1`, `c3, 0` to `2`; 64 bits to `p15, 0, c11` | The same. Write-only | no |
| TEECR | `p14, 6, c0, c0, 0` | Bit 0 kept (QEMU) | no |
| TEEHBR | `p14, 6, c1, c0, 0` | Storage (QEMU) | no |
| JOSCR, Jazelle OS control | `p14, 7, c1, c0, 0` | Storage (patch 0004; QEMU has a constant 0). JMCR and the parameters register (`c2`, `c3`) are storage too, JIDR (`c0, c0`) reads the manual's `0xF4100168`, in user mode while JOSCR.CD is clear. No byte code is run: `bxj` is `bx` (stand-in 316) | no |
| Performance monitor | `p15, 0, c9, c12` to `c14` | A model of its own, below | no |
| NSACR | `p15, 0, c1, c1, 2` | Storage (QEMU); its cp10/cp11 bits gate the non-secure CPACR | no |
| CSSELR | `p15, 2, c0, c0, 0` | Low 4 bits kept (QEMU); selects what CCSIDR reads | yes |

Branch-predictor and data cache maintenance (`arm_cache_ops_accepted`) is accepted and
changes nothing that is read: every core and device sees memory directly. With `--arm-caches`
both are there for how long the cores wait ("The caches", below), and `--cache-check` tells of what would be read on a
console ("Stale data"). Instruction cache and TLB maintenance is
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
| `p15, 0, c7, c1, 6`, `p15, 0, c7, c5, 6` and `7` | BPIALLIS, BPIALL, BPIMVA | Nothing; the first two with `--arm-caches` as said there |
| `p15, 0, c7, c5, 4` | ISB | Nothing |
| `p15, 0, c7, c6, 1` and `2` | DCIMVAC, DCISW | Nothing |
| `p15, 0, c7, c8, 0..7` | ATS1CPR, ATS1CPW, ATS1CUR, ATS1CUW, ATS12NSOPR/PW/UR/UW | The translation, result in PAR (`p15, 0, c7, c4, 0`), with what the memory is in bits 1 to 7. The kernel goes by that when it maps a program's buffer for a driver: one that it takes for memory that no cache keeps is neither cleaned nor dropped |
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
undefined instruction.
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

Once the guest has chosen its clock, an instruction takes what `arm_cost` says (`src/cpu/arm/arm_cost.cpp`), and a read of a
device **0.2 us** besides, in which the core stands still (`kDeviceRead` in `src/machine/vita_machine.cpp`). The processor's
private devices (`0x1A000000` on) answer at once, and nobody waits for a write.

**An instruction's cost** is asked once, when the code is translated, so it takes no time as the code runs. The core
takes in two instructions a clock and begins each as soon as its registers are there and the unit that does it is free, two of
them for plain arithmetic and one each for products, memory, floating point and branches. `arm_step` says what an instruction of ARM, Thumb, VFP or
NEON reads and writes and which kind it is; for each of 63 kinds a table has how long the unit is busy and when the result can be used. The cost is what this
instruction and the nine after it take together, along the way that the code is likely to go (back at a conditional branch that
goes back, on at one that goes forward), less what the nine take without it. It is counted in eighths of a clock
(`ArmCore::kParts`). Some of what the table alone does not say, each found with loops of our own:

- What is shifted or extended first has to be there a clock sooner, and so has what an address is made of if a load, a product or a
  shift gives it.
- An instruction that comes in first in its clock goes to one of the two units for plain arithmetic, the second to the other.
- One instruction a clock sets the flags, but for the short ones of Thumb. What a condition guards does not go beside the one before it.
- A load of what was stored just before waits until the store is over, about three clocks; one of the bytes beside it does not.
- Code comes 16 bytes at a time, and two clocks later after a jump, unless a loop of up to 64 bytes goes round.

Tested by `arm_steps`, `arm_costs`, `arm_costs_as_measured`, `arm_clocks` and `vita_machine_arm_clock`.

**There are no caches to miss**, unless `--arm-caches` asks for them ([below](#the-caches)). For what they would, each instruction has a
share: an eighth of a clock in user code, and 1.25 clocks in the kernel. The second one is set so that a start takes two clocks an
instruction in the mean, as the table below says.

The table of kinds is from a dev kit too. A program of our own ran 206 loops there, of one kind of instruction each, and 97 ordinary
routines (sorting, searching, checksums, copying, matrices, sound, text), in ARM and in Thumb, and read the performance
monitor. Three more programs ran 531 loops that put two or three kinds together, to see what waits for what. The loops gave the table and the
rules; the routines are what both were checked with, and a few values were set by them:

| Clocks an instruction | Typically off by |
|---|---|
| Two for all, the routines | a factor of 1.97 |
| As it is here, the routines | 1.12, and none in the mean |
| The 206 loops of one kind | 1.16 |
| The 531 others | 1.19 |

That comparison had the misses that the kit counted added to it. What is still far off are loops of nothing but one odd thing: branches that do nothing but jump to the
next few (up to 9 clocks there, 3 here), calls of an empty function (3.9 and 2), sums of NEON products added up (4 and 1 to 2), writing 64 bytes as
two rows of `vst2` (12 and 5), and conditions: what is skipped takes a clock more or less than here, by what stands around it.

Whole pieces of work, from two more programs. One core went at 444 MHz; each row is the thread's own clocks, without what it slept:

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
instructions here are the kernel's, and at rest on the home screen a little more than a third. With 1.2 and 2.3 for the two a start
has two in the mean; here it is 1.98, and 1.7 at rest on the home screen, 1.9 to 2 in a film. What misses the caches a lot is too fast here.
`--measure` prints the clocks an instruction took, and how busy each core was.

A system call that reads a timer three times takes 887 clocks where one that reads nothing takes 627: 87 clocks a read,
0.2 us. The user's own time functions, which read the same registers once or three times, differ by 80 clocks a read.

## The caches

With `--arm-caches` nobody has a share. A core waits when the console's would (`ArmCaches`, `src/cpu/arm/arm_caches.cpp`): for a line that
its first cache does not have, for the tables of a page that it has not used lately, for room for a store, for a barrier, and after a
branch that it guessed wrongly. Only time is decided there. What is read is what is in the one memory that all see, so a program that
forgets to clean a cache still works here (`docs/STANDINS.md`, 51). `--cache-check` says where: [below](#stale-data).

The numbers are from a dev kit: about 220 loops of our own that read, write, copy and jump
in memory of different sizes and kinds, read with the performance monitor. What the caches take goes with the cores'
clock, what the memory takes does not, as the same loops at 444 and at 333 MHz show. **A dev kit that says 333 MHz may run at 444**:
`scePowerGetArmClockFrequency` gave 333 from the start of each program, and the cycle counter against the clock 443.
A program that asked for 111, 222 or 333 then got 332, one that asked for 444 got 442. Who measures in clocks there has to measure the clock too.

A retail console's memory is as fast. 240 loops that were run on one, at 333 and 444 MHz, gave 200 ns where the dev kit's gave 185 and 60 where they
gave 70. (It was taken for faster here as long as the dev kit's clock was believed.)

| Part | As measured, and as it is here |
|---|---|
| Level 1, data and code | 32 KiB each, 4 ways of 256 lines of 32 bytes; which of the four goes is random. A hit costs nothing more than `arm_work` says |
| Level 2 | 2 MiB, 16 ways, random too. A line is there after 21 clocks more, and the next can come 6.75 clocks after it; a whole line written takes 4.25 |
| Memory | 185 ns more, lines 70 ns apart, 46 ns more far from the last one; the video memory 270 and 66. A line written as a whole takes 71 ns, one that makes room for another 95 |
| Memory that is not kept in a cache | 185 ns and 20 clocks; the video memory 282 and 16 clocks. Four pieces of 8 bytes are on their way at a time, and what one instruction loads beyond 32 bytes comes with them. A line written takes 34 ns, in the video memory 46; between loads from the same memory 90 more, and 150 |
| At a time | four lines on their way to a core. A load does not stop the core until something needs what it loads, but a second one from a line that is still on its way does |
| Stores | four lines wait beside the cache. One of which all 32 bytes were written is not read first |
| Addresses | 32 pages at once, for data and for code; 128 behind them, 7 clocks; the tables, 8 more |
| Branches | a table of 512 for where they go, two for each 16 bytes of code; the last 16 conditional branches choose one of 2048 counters for whether they go; the last 8 calls are remembered for the returns. A wrong guess costs 11 clocks, one whose place was not known 8 |
| Code | is asked for ahead: three lines along a stretch without a jump, else one |
| Four cores | a line that another core has comes from there, as fast as from level 2. Who writes to it takes it from the others. One that has been written to and that others then read stays with its writer, who writes it back when it has to go. The level 2 cache and the memory are one for all: [below](#what-the-other-cores-do) |

An operation on the TLBs takes the entries that it names from them, on the core or on all: of a page, of an address space, or of both.
What the branch predictor has of where branches go is dropped by BPIALL and BPIALLIS, and as all code is invalidated; that the
counters and the remembered calls stay then is an assumption. Cleaning a line in the level 2 cache leaves nothing to write back
later, and takes no time itself, which is too little.

How a branch finds its counter was looked for by trying: the kit counted the wrong guesses of 123 routines, and of 12,000 ways to
mix the branches before into a number one kind stood out (the last 16, folded by 7 bits, with the branch's address).
Its counts are the kit's to a few in a hundred for most.

How far off a program's time still is, in the same way as above:

| Clocks, against the kit | Typically off by |
|---|---|
| Loops over 2 MiB and more | a factor of 1.12 to 1.16 |
| Loops that the level 2 cache holds | 1.16 to 1.2 |
| Memory that is not kept, and the video memory | 1.2, and a tenth too fast in the mean |
| Loops that the first cache holds, patterns of branches, long code | 1.17 to 1.28 |
| A loop with one or two other cores that write beside it | 1.15 |

Between 1 and 4 MiB the kit misses more often than a cache of 2 MiB by itself would. That is not the cache's doing: of lines that fall into one
set, 16 stay and of 17 some go, as they should. Something else on the kit asks for a line every 1.2 us, at any size
of the loop. With as much beside our loops they take as long as there, to a tenth. In the whole machine the other cores do that.

### What the other cores do

The cores take turns here, and what one waits for is found as it runs. So the lines that the cores throw out of the level 2 cache for each other are
right by themselves, and with them most of what loads do to each other. What is left is the time that the cache and the memory are busy
with what others write. Every 20 us of the console's time it is weighed for how much of it each core kept
them so, and in the next 20 us the others wait the longer for it (`ArmCaches::reach`):

| While another core | What becomes slower |
|---|---|
| writes to the memory all the time | a load from there by 220 ns, from the level 2 cache by 30, from memory that is not kept by 110; a line written by 32 ns |
| writes at all, be it to the level 2 cache alone | a line written to memory that is not kept takes 2.4 times as long, and **up to 29 times** if two cores write |

The last one is the kit's: 14 clocks a line alone, 32 beside one core that writes within the level 2 cache, 217 beside two, and up to 331 in the video memory.
Of the 48 pairs of loops that were measured with one or two cores beside that write, the time here is typically off by a factor of 1.15; most off is
what the level 2 cache holds while two others write to the memory, which takes up to 1.6 times as long here. Two cores beside one line are not in it:
`ldrex` and `strex` on one word take 21 clocks alone, 42 if another core does the same and 134 with two, and here they wait only once in a turn.
Tested by `arm_caches_others_write`.

The translated code tells of an access (patch 0031) unless the line is in a small table of those that the core finds at once,
which is why most cost a look at one word. A console's home screen still takes the PC more than twice as long as without. A run
repeats as any other does, and for a core alone does not depend on how long the turns are. The performance monitor's counters for misses, wrong guesses and
waits, and those of the level 2 cache's controller, then count. Tested by `arm_caches_*`.

### Stale data

A console's caches have bytes of their own. Here all read the one memory, so a program works that would read old
bytes on a console because it forgot to clean or to drop a cache. `--cache-check`, which puts on `--arm-caches`, finds such
places: `ArmCaches` says where each line goes, and `ArmCacheCheck` (`src/cpu/arm/arm_cache_check.cpp`) keeps what the first caches, the level 2
cache and the memory of a console would have wherever that is not what all see here. It reports a read that would give something else there:

| Report | What was forgotten |
|---|---|
| "reads ... from the memory, but what ... wrote there is still in the caches" | to clean before a device, or a core that does not go through the caches, reads |
| "reads ... from its caches, from before ... wrote there" | to drop before reading what a device has written |
| "runs the code at ... from before ... wrote there" | to clean, or to invalidate the instruction cache |
| "reads ..., where what ... wrote was dropped before it was cleaned" | that the line had something else in it, too |
| "went back to the memory over what ... wrote there" | to clean or to drop before a device writes |

Each pair of a reader and a writer is told of once, with the instruction or the device of both, and at the end how often there was
something. It only looks: what the console does, and when, is the same as with `--arm-caches` alone. The DMA controllers go through the caches
where a command's or a channel's coherent bits say so. Not looked at: what the GPU draws with, what the processors for sound and films and the
security processor's program load by themselves, the picture on the display, the MMU's reads of its tables, and one memory at two addresses of the bus.

The firmware itself is clean: a start to the home screen, a film and the home screens of both shop consoles give no report.
That took three corrections of the machine, each of which the check had shown:

- PAR did not say what the memory is. The kernel took the buffer of every program that reads or writes a file for memory that no cache keeps,
  and left the caches alone.
- The kernel cleans and drops a program's new memory while the domains of programs are closed to it (DACR `0x15450000`). Operations on the
  data cache by address do not ask for the domain, or the console would stop there; here they were lost.
- Memory that is for the first cache alone does not go to the level 2 cache as it leaves it.

Tested by `arm_cache_check_*`.

### Waits that are learnt

To ask the caches at every access makes a run several times slower, too slow for playing a game on it. So `--arm-waits <file>`
with `--arm-caches` notes what each instruction waited for on the average (`ArmWaits`, `src/cpu/arm/arm_waits.cpp`), and without
`--arm-caches` that is added to `arm_work` in place of the flat share, as the code is translated. The run is then as fast as any other.

- The translated code counts how often each block runs (patch 0051); what the core waits in a block is shared by its instructions, and
  what a wrong guess costs goes to the block with the branch.
- An instruction is known by its code and that of the five after it, without the constants of `movw` and `movt` and the
  distances of calls. So it is found again when the program is loaded elsewhere, and most of it when the program was built again. One that is
  not in the file waits like the mean of all in user code, or in the kernel.
- It is a mean. A routine that waits long for one caller's data and not for another's has the same wait for both, and what
  the four cores do to each other is in it as it was then. Where that matters, measure with `--arm-caches`.
- The memory's share of a wait goes by the time, not by the clock. Learn at the clock that the program uses.

## The preload engine

Each core has one (`ArmPreload`, `src/cpu/arm/arm_preload.h`; the manual is ARM DDI 0388, chapters 4 and 9). A 64-bit write to
`p15, 0, c11` programs a channel: an address, and blocks of words (up to 256 blocks of up to 16384 words, within what PLEPCR allows) with a
stride. The engine takes one channel after the other and asks for its lines at the pace PLEPCR sets, one clock and the wait states apart.
The lines go to the level 2 cache, which only `--arm-caches` has: there a later access finds them, or waits for the rest of the way. Without
it the engine still works its channels off in the same time, so that its status, the free places and the events are the same.

A page that does not translate, or that is not memory, is skipped. Up to 16 channels wait; one more is lost without a word (event
`0xA4`). Channels belong to the address space (ASID) they were programmed in: what makes the translations of an address space void takes its
channels along, and so do DACR, SCTLR, PRRR and NMRR for all of them.

The kernel of the firmware flushes the FIFO at each switch of threads, and nothing in it programs a channel. What the manual leaves open and
we chose is in `docs/STANDINS.md`, 65. Tested by `arm_preload_engine_works`, `arm_preload_lines`, `arm_preload_channels`,
`arm_caches_preloaded` and `arm_jazelle_identity`.

## Performance monitor

`ArmMonitor` (`src/cpu/arm/arm_monitor.cpp`): the cycle counter and six event counters, by the
architecture manual's chapter on them and the Cortex-A9 manual's list of events. The kernel switches the
counters with its threads, `libperf` reads them from user mode, and `ScePamgr` and the debugger's
modules set them for a PC's profiler.

**A cycle is a clock as the core counts them** (above; `docs/STANDINS.md`, 60); a core asleep counts none. So the cycle
counter fits the timers, but does not say how long a Vita takes for one piece of code or another.

| Events | |
|---|---|
| `0x06`, `0x07`, `0x72` | loads, stores, and both together, by instruction |
| `0x04` | the doublewords that they touch: seven words from an address at the start of one are 4 |
| `0x0F` | loads and stores of a word or halfword at a misaligned address |
| `0x09`, `0x0A`, `0x0B`, `0x93` | exceptions, returns from them, writes of CONTEXTIDR, IRQ and FIQ |
| `0x0C`, `0x0D`, `0x12` | what changes the pc, immediate branches, branches; one not taken counts as a branch only, and an `isb` in the first two |
| `0x6E` | returns from functions: `bx lr`, and what loads the pc from the stack |
| `0x11`, `0x68` | cycles, instructions; an `isb` is two of these, a move to or from `cp15` none |
| `0x70`, `0x71` | operations of the two pipes that calculate |
| `0x73`, `0x74` | instructions of the floating-point unit, and of NEON |
| `0x63`, `0x64` | `strex` that stored, and that did not |
| `0x90`, `0x91`, `0x92` | `isb`, `dsb`, `dmb` |
| `0x00` | software, through PMSWINC |
| `0xA0` to `0xA5` | the preload engine: lines asked for, lines skipped, flushes, channels done, channels lost to a full FIFO, channels programmed |
| misses, stalls, wrong predictions, Java | stay at 0: there is none of it (`docs/STANDINS.md`, 314); the first three count with `--arm-caches` |

**What one instruction counts for was measured on a dev kit**, with loops of a thousand of one kind and a counter on each event
(2027-01-01, 129 loops). `arm_group()` (`src/cpu/arm/arm_group.cpp`) puts an instruction into one of 29 groups when it is translated, and a table
says what one of each counts for. So the code only has to count the groups. An instruction that is skipped because of its condition counts in its group too, as on the kit, but
not as a load, a store or a misaligned access. Some of what the kit showed is not what the names of the events say:

- A multiplication of words is two operations of the main pipe, a long one two of both. A shift by a register makes a
  calculation two operations.
- A load or store that writes its address back, `bl` and `bx` are an operation of a pipe that calculates as well; `ldm`, `stm` and plain
  `ldr` and `str` are none.
- A load or store of several registers is one instruction, and one misaligned access at most.
- A `strex` that fails touches no doubleword.

A simple calculation goes to the pipe that is free, and which one that is depends on what runs beside it. Here each gets half of it. Otherwise
128 of the 129 loops count as on the kit; the one that does not is a skipped `mul`. What is assumed beyond them is in `docs/STANDINS.md`, 314.

A counter that is to run on any other event (an external line, a number that the manual does not have) stops the run, and so does asking for the
overflow interrupt: no module does by itself.
What the code itself does is counted by the translated code, and only from the first time a counter asks for it, so a run that does not
use them is not slowed. Tested by `arm_performance_monitor`, `arm_performance_events`, `arm_performance_accesses`,
`arm_performance_device`, `arm_performance_groups`, `arm_performance_refusals`.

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

The operations on the data cache by address (`c7, c6, 1`, `c7, c10, 1`, `c7, c14, 1`) work at an address whose domain or
permissions keep the core from reading it. At one without a translation they do nothing (hardware gives an abort).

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
core. The wiki has only its name; the rest is from what psp2's kernel does with it. It works with `--arm-watch`
(`CoreWatch`, `src/hw/arm/core_watch.cpp`), at the cost of a twelfth more of the PC's time. Without that it is storage: no
exception interrupts, and there was no branch.

| Offset | Meaning |
|---|---|
| `+0x000` | which flags of the FPSCR (`0x0800009F`) interrupt. The kernel has `0x87` for its own threads, and for a program's what it asked for. A read stops the run: nobody has seen what it gives |
| `+0x004` | the flags that did; 1 written clears it. As long as it is not 0, interrupt 36 + the core's number is asked for |
| `+0x100` | bit 0: branches are recorded; 1 written forgets them all and begins. Bits 8 to 12: the last one |
| `+0x200` | the last 32 branches, four words each: CONTEXTIDR, the address of the instruction, where it leads, what it was |

The fourth word: bits 0 to 2 the kind (0 to an address in the instruction, 1 to another one, 2 an exception, 3 `dmb`, `dsb` or `isb`), 4 to 7
the exception (2 `smc`, 9 undefined instruction, A `svc`, B prefetch abort, C data abort, E IRQ, F FIQ), 8 a link, 9 a Thumb instruction in two
halves, 10 taken, 12 to Thumb code, 31 there is one. These are the signals that ARM's Cortex-A9 has for a trace unit, by the names in the public
manual of that unit (DDI 0401). As there, a branch is recorded whether it is taken or not, and the address of an exception is that at which the program
was to go on.

An exception is the last thing recorded: the kernel's entry copies all 32 first, and by then its own branches would be among them. The kernel begins anew
when it goes back to the program. That any exception does this, `svc` and `smc` as well, and that beginning forgets what was
there, are guesses (`docs/STANDINS.md`, 80).

The interrupt goes by the flags as they are after an instruction, whichever instruction set them, for the kernel clears the FPSCR before it
writes the mask of the next thread. A core takes it at the next branch and not at once, as the way through the interrupt controller takes a while on the chip too.

Tried on the firmware: a kernel thread sent to an address where nothing is, six seconds after the start, left a record that ends with the return that went there
and a prefetch abort. The first 31 seconds leave the same memory with and without the switch. Tested by `arm_ways_*`,
`arm_float_flags_told`, `core_watch_registers`, `vita_machine_watches_arm` and `vita_machine_set_up_blocks`.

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

- **A bus fault as an abort.** An access that nothing answers stops the run: here it is nearly always a device that the
  emulator lacks, and telling the kernel would hide that. With `--bus-errors` the kernel is told, by interrupt 32 or 33 and
  the bus error registers ([interconnect.md](interconnect.md#bus-errors)), but by no abort (`docs/STANDINS.md`, 321). SCR.EA has no effect for the same reason.
- **ACTLR's bits, the diagnostic register's bits**: stored, no effect.
- **A reset by a watchdog** ([arm-mpcore.md](arm-mpcore.md)): a stop.
- **A fetch that reaches a device or unmapped memory through the MMU**: it stops the
  run as any fetch outside RAM does, but whether the report names the virtual or the
  physical address has not been looked at.
