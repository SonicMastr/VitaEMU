# Unicorn, as VitaEMU builds it

The ARM cores (`src/cpu/arm`) are run by [Unicorn](https://github.com/unicorn-engine/unicorn),
which is the translator of QEMU 5.0.1 as a library. It is not stored here. CMake fetches
commit `7c5db94191defc1e04a4f66f4eb1220903cba837` (2026-02-17, reports version 2.1),
builds it for ARM only as a static library, and before building runs `apply.cmake`,
which puts the checkout back to that commit and applies every `*.patch` in this
directory in name order (`git apply`). Running it again gives the same tree.

Unicorn is GPL-2.0, and so are these patches. The files they change were changed for
VitaEMU on 2026-12-22; "Files changed" under each patch lists them, and the changes in
the source are marked `VitaEMU`.

Only `src/cpu/arm` includes `<unicorn/unicorn.h>`, and nothing outside the patches uses
Unicorn's private headers: what VitaEMU needs beyond the stock API is added by a patch
as a named function, declared in `include/unicorn/unicorn.h`.

## Patches

### 0001-system-mode.patch

Stock Unicorn runs user-level code: it starts an ARM CPU in the non-secure world, and a
guest exception (undefined instruction, `svc`, `smc`, an abort, an interrupt) ends the
run or goes to a host hook; nothing reaches the guest's vectors. There is no way to
drive the interrupt inputs.

| Function | What it does |
|---|---|
| `uc_err uc_vita_system(uc_engine*)` (patch 0005 adds the core's number) | Puts the instance in system mode, once, before the first run: guest exceptions are delivered to the guest's own vectors, as upstream QEMU does, and the CPU is in the secure world (SCR.NS clear). |
| `uc_err uc_vita_set_line(uc_engine*, int line, int level)` | Raises or lowers IRQ (`line` 0) or FIQ (`line` 1). Level-sensitive. |

Files changed:

- `include/unicorn/unicorn.h`: the two declarations.
- `include/uc_priv.h`: the mode flag and the two per-architecture entry points in `struct uc_struct`.
- `uc.c`: the two public functions.
- `qemu/target/arm/unicorn_arm.c`: the ARM side of both: clear SCR.NS and rebuild the
  translation flags; `cpu_interrupt` / `cpu_reset_interrupt` for the two lines.
- `qemu/accel/tcg/cpu-exec.c`: in system mode `cpu_handle_exception` does what upstream
  QEMU's does (the CPU's `do_interrupt`), before Unicorn's own handling.

### 0002-arm-state-exit-checks.patch

A fix. Unicorn runs a Thumb `it` and its block as one piece: while it translates
them it sets `uc->no_exit_request`, which leaves out the checks that let a stop request
take effect after a code hook or a memory access. Only the Thumb translator ever
assigns that flag. After a Thumb block that ends inside an IT block (`it eq; bxeq lr`
back to an ARM-state caller, or an ARM-state vector translated next) it stayed set, and
the ARM code was translated, and cached, with no exit checks: a stop took effect only at
the end of a translation block, so an instruction count overran and a stop made inside a
device access did not hold.

- `qemu/target/arm/translate.c`: `disas_arm_insn` clears the flag (ARM state has no IT blocks).

### 0003-halted.patch

| Function | What it does |
|---|---|
| `uc_err uc_vita_halted(uc_engine*, int *halted)` | Whether the CPU is halted by `wfi`. Meaningful right after `uc_emu_start` returns: a halt ends the run, and the next `uc_emu_start` clears it. |

- `include/unicorn/unicorn.h`: the declaration. `uc.c`: the function (it reads `CPUState.halted`).

### 0004-sysregs-and-trace.patch

What the secure boot loader's processor set-up needs beyond stock Unicorn, each found by
a test in `tests/tests_arm.cpp` failing first. `docs/hardware/cortex-a9.md` lists the
registers.

| Function | What it does |
|---|---|
| `uc_err uc_vita_sysreg_read(uc_engine*, int cp, int opc1, int crn, int crm, int opc2, int secure, uint32_t *value)` | Reads a 32-bit system register by its coprocessor coordinates, the secure or the non-secure copy. `UC_ERR_ARG` where there is nothing to read (no register there, a write-only operation, a register the model ignores). Stock `UC_ARM_REG_CP_REG` answers a missing register with a warning and success, and asserts on a write-only one. |
| `uc_err uc_vita_set_trace(uc_engine*, uc_vita_trace_t callback, void *user)` | Sets the function called when the CPU is about to take an exception to the guest's vectors (which one, the program counter, the faulting address) and when it has changed world. |

In system mode the instance also gets, from `uc_vita_system`:

- ACTLR (`p15, 0, c1, c0, 1`) and JOSCR (`p14, 7, c1, c0, 0`) as storage: the model has
  both as constants 0, so a write was lost.
- PLEUAR (`p15, 0, c11, c1, 0`) as storage: the model does not have it, so an access was
  an undefined instruction.
- Level 1 caches of 32 KiB (4 ways, 256 sets) in CCSIDR, where the model has 16 KiB.
- No wildcard registers. QEMU defines DACR, the `c7` cache operations, TLB lockdown and
  parts of the ID space with wildcards that accept thousands of coordinates no
  processor defines. Each entry made from a wildcard is marked (`vita_wild`), and
  `vita_cp_unmodelled` (`helper.c`) lists the coordinates the Cortex-A9 really has
  among them. An access to any other is not performed: the translator sends it to
  `access_check_cp_reg`, which calls the trace callback with
  `UC_VITA_TRACE_UNMODELLED` (or raises an undefined instruction if there is no
  callback). The check comes before the register's access rights, so reads, writes
  and every mode are treated alike. The preload engine's `p15, 0, c11` is defined as
  one such wildcard, so that all of it but PLEUAR is reported. The TLB lockdown
  register `p15, 0, c10, c0, 0` gets storage of its own in place of QEMU's no-op.

Files changed:

- `include/unicorn/unicorn.h`: the two declarations, the callback type and its kinds.
- `include/uc_priv.h`: the entry point for the register read, the callback, and the
  world last reported.
- `uc.c`: the two public functions.
- `qemu/target/arm/unicorn_arm.c`: the register read; the four registers
  (`vita_a9_cp_reginfo`, defined with `ARM_CP_OVERRIDE` so that they replace the
  model's); the cache geometry.
- `qemu/target/arm/cpu.h`: storage for the four registers in `CPUARMState`. It is
  placed after the vector registers on purpose. Generated code loads those with
  instructions that need 16-byte alignment, `QEMU_ALIGNED` is empty when Unicorn is
  built with MSVC, and so their alignment is whatever the offsets before them give:
  twelve bytes added further up made every NEON operation fault.
- `qemu/target/arm/translate.c`, `qemu/target/arm/op_helper.c`: the unmodelled-register
  path above. `cpu.h` also gains `ARMCPRegInfo.vita_wild`.
- `qemu/target/arm/helper.c`: the callback is called from `arm_cpu_do_interrupt`
  (every exception and interrupt goes through it), and a world change is looked for
  after an exception entry, after a write of the CPSR mode bits and after a write of SCR.

### 0005-a9-identity.patch

| Function | What it does |
|---|---|
| `uc_err uc_vita_system(uc_engine*, int core)` | Replaces the one-argument form of patch 0001. `core` is 0 to 3 (`UC_ERR_ARG` otherwise) and is what MPIDR's low bits give the guest. |

In system mode also:

- SCTLR's bits `0x00C50078` stay one whatever is written, as on a Cortex-A9. QEMU keeps
  exactly what is written. A guest that writes them as zero then loses bit 23, which
  before ARMv7 selected the page-table format and which QEMU's table walk still
  consults: a 64 KiB page then has four parts with their own permissions.
- Two registers of the preload engine: its activity status (`p15, 0, c11, c0, 2`, reads
  zero: not running) and its FIFO flush (`p15, 0, c11, c2, 1`, a write, nothing to do).
  The rest of `p15, 0, c11` is still reported as unmodelled.

Files changed:

- `include/unicorn/unicorn.h`, `include/uc_priv.h`, `uc.c`: the new argument.
- `qemu/target/arm/unicorn_arm.c`: `ARMCPU.mp_affinity` from it; the two registers.
- `qemu/target/arm/helper.c`: `sctlr_write`.

### 0006-events.patch

Stock Unicorn runs `wfe` as a yield (it never sleeps) and `sev` as a hint it does not
know.

| Function | What it does |
|---|---|
| `uc_err uc_vita_set_event(uc_engine*, int set)` | Sets or clears the event register. |
| `uc_err uc_vita_halted(uc_engine*, int *halted)` | As in patch 0003, but tells the two sleeps apart: 1 for `wfi`, 2 for `wfe`. |

In system mode a `wfe` that finds the event register set clears it and goes on; one that
finds it clear halts, which ends the run. `sev` sets the register and calls the trace
callback with `UC_VITA_TRACE_SEV`; the translated block ends there, so that a stop
requested by the callback holds before the next instruction.

Files changed:

- `include/unicorn/unicorn.h`, `include/uc_priv.h`, `uc.c`: the functions, the trace
  kind, the register and which instruction halted. They are in `struct uc_struct`, not
  in `CPUARMState`: generated code does not touch them.
- `qemu/target/arm/op_helper.c`, `helper.h`, `qemu/arm.h`, `qemu/aarch64.h`: `wfe`, and a
  helper for `sev`.
- `qemu/target/arm/translate.c`: `trans_NOP`, where the generated decoders send `sev`,
  recognises its three encodings.

### 0007-maintenance.patch

QEMU's Cortex-A9 has no caches, so instruction cache maintenance is a no-op, and QEMU
notices changed code by watching the core's own writes. That is not enough here: a
core's RAM is also written by other cores, by the Cmep, by devices and through a second
address.

| Function | What it does |
|---|---|
| `uc_err uc_vita_drop(uc_engine*, uc_vita_drop_what what, uint32_t line)` | Drops all translated code, the code of one 32-byte line at a physical address, or all address translations. Not while the instance is running. |

In system mode ICIALLU, ICIALLUIS and ICIMVAU call the trace callback with
`UC_VITA_TRACE_CODE` (everything or a line, and whether it is for every core), and drop
nothing themselves: code cannot be dropped while it runs. ICIMVAU's address is
translated with the guest's own tables; if that gives nothing, everything is reported.
The inner-shareable TLB operations do their work on this instance, as before, and then
call it with `UC_VITA_TRACE_TRANSLATIONS`.

Files changed:

- `include/unicorn/unicorn.h`, `include/uc_priv.h`, `uc.c`: the function and the two kinds.
- `qemu/target/arm/unicorn_arm.c`: the three operations, in `vita_a9_cp_reginfo`; the
  line drop (`tb_invalidate_phys_range`, which takes QEMU's own RAM addresses).
- `qemu/target/arm/helper.c`: the four inner-shareable TLB operations.

### 0008-strex-same-register.patch

`strex r12, r12, [r3]`, with one register for the data and the status, is unpredictable
by the architecture, and QEMU makes it an undefined instruction. The Cortex-A9 stores
the data and then writes the status over it, and the kernel of the console has such
instructions. In system mode this does the same, for every width of `strex`.

- `qemu/target/arm/translate.c`: `op_strex`.

### 0009-drop-changed.patch

A guest that invalidates its whole instruction cache nearly always has changed little or
no code (the console's kernel does it hundreds of times a second), and translating
everything again is slow. `uc_vita_drop` with `UC_VITA_DROP_CHANGED` compares each
translated block with the bytes it was translated from, a copy of which is kept behind
the block, and drops those that differ. The guest cannot tell this from dropping all.

- `include/unicorn/unicorn.h`, `include/uc_priv.h`, `uc.c`: the kind.
- `qemu/include/exec/exec-all.h`, `qemu/accel/tcg/translate-all.c`: the copy and the comparison.

### 0010-ram-offsets.patch

Unicorn numbers the bytes of all mapped memories one after the other, and knows translated
code by these numbers. It gave a new memory the numbers behind the last one of its list, which
goes by size: after a large memory had been mapped, those that followed shared its numbers, and
the code of one ran in place of another's when both were at the same virtual address in turn.
Now the numbers go on behind the highest one. Tested by `arm_code_of_each_memory`.

- `qemu/exec.c`: `find_ram_offset_last`.

### 0011-counted-runs.patch

A run of so many instructions, with no hook called for each of them. This is QEMU's own
counting (icount), which Unicorn had taken out: a block takes all its instructions off the
count when it begins, and does not begin when there are not enough of them left. The rest of a
count is run by a shorter form of the block, made and kept beside the whole one. So a run ends
after exactly the instructions asked for, inside a Thumb IT block too.

- `uc_vita_run(uc, count, left)` runs, and says how many of the count are left;
  `uc_vita_progress(uc, left, pc)` says the same in the middle of a run, for the instruction
  that is accessing memory; `uc_vita_abandon(uc)` gives that instruction up, not counted.
- An instruction that reaches a device is remembered by its address and gets a block of its
  own, so that the device sees the right time, and a stop it asks for takes effect right after
  the instruction. The first time, the block it is in is left and begun again at it.
- The trace callback of 0004 gives the address of the instruction with each event.

### 0012-kept-translations.patch

Address translations, and the table that finds translated code by virtual address, are kept for
16 address spaces of a core. QEMU emptied both with every write of DACR, and of CONTEXTIDR when
the value changed; the Vita's kernel writes them several hundred thousand times a second. A space
is what the short-descriptor walk depends on and changes without an invalidation: DACR, the ASID,
TTBR0 and TTBR1, of both worlds. Any invalidation, and any write of a register that made QEMU
empty the tables, drops all that is kept for spaces that are not current. The rest of CONTEXTIDR
(the name of a thread) no longer empties anything.

- `qemu/accel/tcg/cputlb.c`: `vita_space_enter`, `vita_space_free`, `vita_space_code_gone`;
  a page whose code is translated is protected in every space (`tlb_reset_dirty`).
- `qemu/target/arm/helper.c`: `vita_enter_space`, after the writes of those registers.
- `qemu/target/arm/cpu.h`: the vector registers are aligned to 16 bytes with MSVC too, where
  `QEMU_ALIGNED` is empty; they were so only by chance.

### 0013-stores-and-changed-pages.patch

Two costs of every run, together a third of the time that the console's start took. Neither
change can be seen by the guest.

- A store to a page that may be executed went the slow way every time, with two searches for
  its memory, and the Vita's kernel lets nearly all of its memory be executed. Now it is slow
  only for the first store after the page was translated by the MMU, and for as long as the page
  has translated code; when a page gets its first block, its writable translations of every kept
  space are made slow again (`vita_protect_code`). The searches for hooks and memory, which this
  mode does not need for loads and stores, are left out.
- `UC_VITA_DROP_CHANGED` compared every block of a core with its source. Now each page with
  code has a copy of what it held when all its blocks agreed with it, and only the blocks of a
  page that differs are looked at one by one; a page is marked when a block is made from bytes
  that are not those of the copy. Tested by `arm_stores_to_code` and `arm_code_dropped_when_mixed`.

- `qemu/accel/tcg/cputlb.c`: `vita_protect_code`, `notdirty_write`, `load_helper`, `store_helper`.
- `qemu/accel/tcg/translate-all.c`: `VitaPage`, `vita_drop_changed`, `vita_page_add`.

### 0014-jump-cache.patch

The table that finds translated code by virtual address had 64 places for the code of any one
page. A run of a few instructions can begin at any of them, so one look in five found another
block there and went on to the slow table. The hash now spreads code over the whole table, which
is twice as large; an invalidation of one page empties all of it. Six in ten of those misses are gone.

- `qemu/include/exec/tb-hash.h`, `qemu/include/hw/core/cpu.h`, `qemu/accel/tcg/translate-all.c`.

### 0015-dacr-aliases.patch

The domain access control register at `p15, 0, c3, c0` with opcode 1 and 2 as well: the kernel
keeps it through the second and sets it through the first when the console sleeps and wakes. The
rest of `c3` still stops the run. Tested by `arm_domain_register_aliases`.

- `qemu/target/arm/helper.c`: `not_v8_cp_reginfo`.

### 0016-turns-end-at-branches.patch

`uc_vita_run` takes two numbers: how many instructions a run is to do, and how many at most. In
between it ends as soon as the guest's code branches (or ends a block by itself in another way).
When a run has to end after an exact number, the block that crosses it is translated again in a
shorter form, and the next run begins in the middle: many short copies of the same code, each
entered for a few instructions.

Where blocks end must not decide it: they also end in front of an instruction that has reached a
device before, at the end of a page and when they are long, so it would depend on what was
translated when, and a run with tracing on would not be the run without. A block that ends for
such a reason leaves a mark (`VITA_FELL`), and the run goes on. What a block is given beyond the
count comes out of `vita_spare`, and goes back there if the block is left in its middle. Tested by
`arm_turns_end_at_branches`.

### 0017-fetched-before-the-mmu.patch

A core that switches its MMU on goes on with what it has already fetched, whether or not the new tables map it. A console that
wakes from a sleep does this at address 0. For up to 36 bytes from the write of SCTLR a fetch that the tables do not map is read
where it was before; an exception or an `isb` ends that. Tested by `arm_mmu_on_unmapped`.

- `include/uc_priv.h`; `qemu/target/arm/helper.c`: `sctlr_write`, exception entry;
  `qemu/target/arm/translate.c`: `trans_ISB`; `qemu/target/arm/tlb_helper.c`: `arm_cpu_tlb_fill`.

### 0018-sections-outlive-their-table.patch

QEMU empties its TLB when TTBR0 is written; a Cortex-A9 keeps its global entries until they are invalidated. The kernel
wakes up in code that needs a section of the tables it has just left. The last eight global sections are
kept, by address and world, and answer where the present tables have no entry; every TLB maintenance operation removes
its own. Tested by `arm_section_outlives_its_table`.

- `include/uc_priv.h`; `qemu/target/arm/helper.c`: `get_phys_addr_v6`, the TLB maintenance operations.

### 0019-monitor-and-debug.patch

What the kernel's crash screen, its debugger modules and `libperf` use of the core. **The performance monitor** is the host's:
`uc_vita_set_monitor` gives it every access to `p15, 0, c9, c12` to `c14`, and `uc_vita_counts` says how often the code has loaded, stored, branched and so
on. The translated code counts that only after `uc_vita_count_code`, which drops all of it. **Breakpoints and watchpoints**: Unicorn had taken the watchpoints
out of QEMU and handled no debug exception in system mode; both are back, together with breakpoints on any address but one, which QEMU 5.0.1 lacks. In the secure world too they count as privileged
code's; one whose instruction does not run is not counted as run. **Registers**: the rest of the preload engine, Jazelle's, and the debug registers of `p14`, with
what is not modelled refused through the trace callback (`vita_cp_refuse`). Tested by `arm_kernel_registers_are_there`,
`arm_performance_*`, `arm_debug_*` and `arm_preload_engine_idle`.

- `include/unicorn/unicorn.h`, `include/uc_priv.h`, `uc.c`: the three functions.
- `qemu/accel/tcg/cpu-exec.c`, `translator.c`, `qemu/exec.c`, `qemu/include/hw/core/cpu.h`: debug exceptions, watchpoints.
- `qemu/target/arm/cpu.h`, `cpu.c`, `debug_helper.c`, `helper.c`, `internals.h`, `op_helper.c`, `translate.c`, `translate.h`,
  `unicorn_arm.c`: matching, counting, the registers.

### 0025-pages-of-4k.patch

Unicorn builds the ARM translator for pages of 1 KiB, which only cores before ARMv7 have. So the TLB took four
entries, and four walks, for a page of 4 KiB, and translated blocks ended every 1 KiB. Now a page is 4 KiB.

- `qemu/target/arm/cpu-param.h`; `qemu/include/exec/cpu-all.h`: the page mask is signed, as QEMU has it where the
  size is chosen at run time.

### 0026-one-jump-table.patch

The table that finds translated code by virtual address held pointers to blocks, one table for each address space
(patch 0012), emptied with every change of the TLB. An entry was compared with the block itself, which is seldom in the
host's caches. While four cores take turns of 64 instructions that wait was a sixth of all the time.

An entry now has all that is compared (`VitaJump`, 16 bytes), and says which memory the address stood for: what the TLB
adds to it. The look-up asks the TLB whether it still does. So there is one table, a change of address space or of the
TLB leaves it alone, and only the end of a block takes its entry out. Blocks on two pages are not in it. The shorter
forms (patch 0011) have a small table of their own. Tested by `arm_code_of_remapped_page`, `arm_code_of_each_memory`,
`arm_code_on_two_pages` and `arm_shorter_forms_apart`.

- `qemu/include/exec/tb-lookup.h`, `tb-hash.h`, `exec-all.h`; `qemu/include/hw/core/cpu.h`; `qemu/arm.h`;
  `qemu/accel/tcg/cpu-exec.c`, `cputlb.c`, `tcg-runtime.c`, `translate-all.c`.

### 0027-counts-in-one-word.patch

A block had 42 bytes in front of the guest's code to count it: the count was kept in 16 bits, the other half of the word
stopped a chain, and `can_do_io` was cleared every time. Now the count is the whole word. To stop a chain, what is left
goes to `icount_extra` (`vita_stop_soon`), so the one comparison with the count is enough. `can_do_io` is clear when
translated code is entered, and the blocks that set it clear it. The mark for a block that ended only because blocks have
to (patch 0016) is the count at that place (`vita_fell_at`). What is due when the count is used up is done in
`vita_exec_tb`, without going round the main loop. Where a run ends is the same as before. Tested by
`arm_counts_at_any_length`, `arm_turns_end_at_branches`, `arm_long_chains` and `arm_ram_then_device`.

- `qemu/include/exec/gen-icount.h`, `tb-lookup.h`; `qemu/include/hw/core/cpu.h`; `qemu/include/tcg/tcg.h`;
  `qemu/accel/tcg/cpu-exec.c`, `translate-all.c`, `translator.c`; `qemu/hw/core/cpu.c`; `qemu/softmmu/cpus.c`;
  `qemu/target/arm/unicorn_arm.c`.

### 0028-cores-share-code.patch

Each of the four cores had an instance of its own, so what two of them run was translated twice: of the 40 MB of
translated code a film goes through in a second only 21 MB was different, more than the host's caches hold. Translated
code addresses a core only from the pointer to its state, so one copy serves them all, as in QEMU itself.

An instance can now hold up to four cores (`uc_vita_add_core`), and one of them is the current one, which the other
functions are about (`uc_vita_select`; the caller changes it between runs, there is no second thread). Shared are the
translated blocks, the pages they are on and the tables that find them, of which the one by virtual address has four
times the entries. Each core keeps its registers, TLB and address spaces (0012), its breakpoints, its world, its event
register, the sections it has walked and its counts: those moved from `uc_struct` to `CPUState::vita`. A page with
code is watched in the TLB of every core, and code is translated with a look at the breakpoints of all.
`uc_vita_reset_core` is a cold reset of one core, for which the instance used to be made again. Tested by
`arm_shared_code`, `arm_shared_cold_start` and `arm_shared_breakpoint`.

- `include/uc_priv.h`, `include/unicorn/unicorn.h`, `uc.c`; `qemu/include/hw/core/cpu.h`,
  `qemu/include/exec/exec-all.h`; `qemu/arm.h`; `qemu/exec.c`; `qemu/softmmu/cpus.c`; `qemu/accel/tcg/cputlb.c`,
  `translate-all.c`, `translator.c`; `qemu/target/arm/helper.c`, `op_helper.c`, `tlb_helper.c`, `translate.c`,
  `unicorn_arm.c`.

Measured on a quiet PC, three rounds side by side, seconds of the emulator's thread for the first 61 seconds of a
console that starts and then plays a film: 62.1 before, 55.7 with one copy, 55.2 with the larger table as well. The
start took 5 % less, the film 10 %. Memory was the same in all.

### 0029-end-of-the-code-memory.patch

On Windows the memory for translated code (1 GiB) is only reserved, and a handler makes the next 4 MiB of it real when
something is written there. For the last piece it asked for more than was left, which the host refuses, so the program
ended there: every console that had been on for long enough did. Now it asks for what is left, and when that is used up
QEMU drops all translated code and begins again, as it does elsewhere. The small routine that calls the handler also left
the stack unaligned and without the room that the callee may write to. Tested by `arm_code_memory_is_full`, with a small
memory (`uc_ctl_set_tcg_buffer_size`).

- `qemu/accel/tcg/translate-all.c`.

### 0030-instructions-take-their-time.patch

A run was so many instructions, and each took the same time. Now a run is so much *cost* (`uc_vita_run`), and the host says what an instruction costs
(`uc_vita_set_cost`): it is asked when the instruction is translated, with its code, its address, its privilege and the 4 KiB
of code around it. Without that, each costs 1 and a run is so many instructions as before.

The count that a block takes its share of at its start (0011, 0027) is now two numbers in one word of 64 bits: what the
run may still cost in the upper half, and how many instructions have begun in the lower one. So one addition does both. A block that costs more than what is left is run in a shorter form, as before; how many of its instructions that is
is read from the table that every block has for finding the guest's pc, which now also has what the ones before cost. The run ends
after the instruction with which the cost is used up. That one may cost more than was left, and `uc_vita_run` says how much. `uc_vita_progress` says, for a
device access, how far the run is, what the access costs and where it is. Tested by `arm_costs`, `arm_clocks`,
`arm_counts_at_any_length` and the machine's tests. With a cost of two clocks for all, the first 30 seconds of a console left the same memory
as before the patch, in the same time but for 2 %.

- `include/uc_priv.h`, `include/unicorn/unicorn.h`, `uc.c`; `qemu/arm.h`, `qemu/unicorn_common.h`;
  `qemu/include/exec/cpu-all.h`, `cpu-defs.h`, `exec-all.h`, `gen-icount.h`, `translator.h`; `qemu/include/hw/core/cpu.h`;
  `qemu/accel/tcg/cpu-exec.c`, `translate-all.c`, `translator.c`; `qemu/softmmu/cpus.c`; `qemu/target/arm/translate.c`,
  `translate-vfp.inc.c`.

### 0031-what-reaches-the-memory.patch

For caches that the host keeps (`uc_vita_set_memory`, one of them for each core): the translated code tells of loads, stores, fetches, preloads,
barriers and the operations on the data cache, with the physical address, the attributes that the page tables give and where in the run's time it
is; and of every branch, with where it went. What the host answers is taken off the run's cost at once (0030). Nothing of this is in the code if
no core has such a memory.

To tell of every access would be far too slow. So the host has a small table for each core and kind of access, of lines that are certain to cost
nothing: the code looks there first, and only tells if the line is not in it. It is cleared whenever address translations go. An access over the end of a
line is told in two parts, and a fetch at the start of a block and at each new line. The answer to `uc_vita_set_cost` got two more fields: what kind of branch an instruction is, and ten bits
that are handed on with its accesses. A run that ends in a wait longer than what was left says so as 0030 does for an instruction that costs
more. The old barriers in coprocessor 15 and the invalidation of one core's own translations are not told. Tested by `arm_caches_on_a_core`.

- `include/uc_priv.h`, `include/unicorn/unicorn.h`, `uc.c`; `qemu/include/exec/cpu-defs.h`, `exec-all.h`, `gen-icount.h`, `translator.h`;
  `qemu/include/hw/core/cpu.h`; `qemu/accel/tcg/cpu-exec.c`, `cputlb.c`, `translator.c`; `qemu/target/arm/helper.c`, `helper.h`, `internals.h`,
  `op_helper.c`, `translate.c`, `translate.h`.

### 0032-branches-and-float-flags.patch

What a trace unit would be told, for the Vita's record of the last branches (`uc_vita_set_ways`): each core remembers its last 32 in
its own part of `CPUState`. The host is asked when an instruction is translated whether it is a branch or a barrier, and which address it has; the
code before it then writes down where it is, and the next block, whichever it is, where it went. So nothing is worked out twice, and a branch
whose instruction is left in its middle, for an abort, is taken back with the count. An exception is written down too, and stops the record until the host has it
begin again (`uc_vita_watch_ways`).

Behind every VFP and NEON instruction the code looks at the flags that softfloat has gathered, and calls the host if one is among those it waits for
(`uc_vita_watch_float`); so does a write of the FPSCR. Nothing of this is in the code if the host has not asked for it; with it a start takes
8 % longer. Tested by `arm_ways_*` and `arm_float_flags_told`.

- `include/uc_priv.h`, `include/unicorn/unicorn.h`, `uc.c`; `qemu/arm.h`, `aarch64.h`; `qemu/include/hw/core/cpu.h`;
  `qemu/accel/tcg/translate-all.c`; `qemu/target/arm/helper.c`, `helper.h`, `op_helper.c`, `translate.c`, `unicorn_arm.c`, `vfp_helper.c`.

### 0033-preload-engine.patch

The preload engine (`p15, 0, c11`) is the host's now, like the performance monitor: its registers and operations, and the 64-bit write that
programs a channel, call out (`uc_vita_set_preload`). They end the block, since the engine goes by the clock. While any core
has a channel, whatever makes address translations void tells the host too, and `uc_vita_physical` gives it the
physical address of a page as the page tables are at that moment. JIDR reads what the A9's manual has. Tested by `arm_preload_*` and `arm_jazelle_identity`.

- `include/uc_priv.h`, `include/unicorn/unicorn.h`, `uc.c`; `qemu/target/arm/helper.c`, `internals.h`, `unicorn_arm.c`.

### 0034-declared-before-use.patch

`unicorn_arm.c` calls functions that 0012 and 0019 add, without the headers that declare them. Visual Studio only
warns about that; clang on macOS refuses it.

- `qemu/target/arm/unicorn_arm.c`.

### 0035-one-lane-on-arm-hosts.patch

On a 64-bit ARM host, sums, negations, shifts and comparisons of one number of 64 bits in a vector register were
written as the form for several, which that size does not have: the host stopped at an instruction it does not know, or
did another. They have an encoding of their own.

- `qemu/tcg/aarch64/tcg-target.inc.c`.

### 0036-jit-area-stays-executable.patch

A Mac with Apple silicon lets a thread either write to the memory of translated code or run it. Unicorn made it
writable after each run of a block and executable before the next, and asked the processor which it was at each call:
a quarter of the time the firmware's start took. In system mode it now stays executable; what writes there (a new
block, a link between two, a block that goes) already unlocks it itself. Two blocks that are linked are not linked again.
The thread's state is asked for once, as each call leaves it as it was.

- `qemu/accel/tcg/cpu-exec.c`, `cpu-exec-common.c`, `tcg-runtime.c`, `translate-all.c`, `uc.c`, `include/uc_priv.h`.

### 0037-host-floats-on-arm64.patch

Singles were added and multiplied by a call of a function in C each, four for one instruction of NEON, a seventh of the time
that Welcome Park takes. On an ARM64 host the translated code now calls routines that do it with the host's own
instruction and see whether that is what `softfloat.c` gives: operands and result are 0 or normal, the rounding is to
the nearest, and "inexact" is among the flags already. If not, `softfloat.c` does it as before, flags and all. So are
NEON's estimates and steps of reciprocals and roots. The look at the flags behind each such instruction, for
`watch_float()`, no longer ends a block of QEMU's intermediate code, which made it write all registers back.
0053 does the same for x86-64. `arm_singles_alike` compares the two ways.

- `qemu/tcg/aarch64/vita-float.inc.c` (new), `tcg-target.inc.c`, `tcg-target.h`, `qemu/tcg/tcg.c`, `qemu/include/tcg/tcg.h`,
  `tcg-opc.h`, `qemu/target/arm/translate.c`, `translate-vfp.inc.c`.

### 0038-compact-code.patch

On an M1, whose counters say so, the emulator's thread spent two fifths of a heavy scene waiting for instructions to come
from memory: nothing in translated code is hot, thousands of blocks take their turn. So what a block takes there matters more
than how many instructions it runs.

- What is known about a block (its `TranslationBlock`, what `encode_search()` made, the source of 0012) lies at the other end of
  the buffer, and the code of the blocks one after the other. It was half of the 800 bytes that a block took. Before the
  code of each is a pointer to its `TranslationBlock`.
- On ARM64 a block begins with 5 instructions instead of 9 (`vita_start`), and one that ends with a jump to an address from a
  register does so with 2 instead of 4 and a constant (`vita_next`).
- An instruction that may let interrupts in, such as `cpsie`, ended the chain of blocks for the main loop to look. Now a helper
  looks whether one waits (`helper_vita_next`), and if not the chain goes on: a third of the ways into translated code were this.
  Whatever else stops a chain does so where the next block begins.
- The way out of translated code was a `BL`, after which an ARM64 processor expects this return and those that follow
  at the wrong places. QEMU had that until version 6.

- `qemu/tcg/tcg.c`, `tcg-op.c`, `qemu/tcg/aarch64/tcg-target.inc.c`, `tcg-target.h`, `qemu/include/tcg/tcg.h`, `tcg-op.h`, `tcg-opc.h`,
  `qemu/include/exec/exec-all.h`, `gen-icount.h`, `tb-lookup.h`, `qemu/accel/tcg/translate-all.c`, `tcg-runtime.c`, `tcg-runtime.h`,
  `qemu/target/arm/translate.c`, and the names in `qemu/*.h`.

### What 0025 to 0027 brought

Measured on the first 7 seconds of a start, side by side on a loaded PC, CPU seconds of the emulator's thread, means of
three rounds: 46.8 before, 45.3 with 0025, 43.6 with 0026 as well, 41.9 with all three. Each step is small beside the noise
of one run, but every round had them in this order; memory and picture were the same in all. A second place for displaced
entries, a table twice as large, and later four places for each address in one line of the host's
caches were tried as well: fewer misses, no less time.

## Changing a patch

Work in a clone of Unicorn at the pinned commit, apply the patches, edit, and write
`git diff` back to the patch file. The next configure applies the patches again when
any of them changed or one was added (`CMakeLists.txt` puts a hash of them in the patch
command). The patch files must keep LF line ends
(`.gitattributes` here says so), so that `git apply` sees them as they were written.

### 0039-slow-paths-apart.patch

More of the same, for ARM64: a block took 390 bytes of code memory, and a third of that hardly ever ran.

- What a load or a store does when the page is not in the table (`tcg_out_ldst_finalize()`) no longer follows each block. The
  code comes in stretches of 512 KB, each with 192 KB behind it for that, near enough for a conditional branch (1 MB).
  A block that does not fit begins the next stretch. `tb->tc.size` counts the first part only: the slow paths hand the address
  in the block itself to whoever looks a block up by it.
- The data of the blocks, which come from the other end of the buffer, never enter the stretch in use. Checked with a buffer of
  24 MB, which is emptied about once a second: the same memory and picture. With one of 3 MB, emptied hundreds of times a
  second, the picture is the same but the memory is not. That is no news: without 0038 and this one it is another one as well.
  Why is not known. The machine's buffer has 1 GB and was never seen full.
- A C function too far for `BL` was called with its address from a constant after each block (16 bytes). There are now 256
  shared places near the prologue that jump there (`vita_via()`).

### 0040-count-without-leaving.patch

At the end of a turn there is mostly less of the count left than the next block needs, and it gets the rest of the spare
count (0016). For that the generated code was left and entered again, 1.2 million times a second in a scene with four busy
cores. On ARM64 a block that has not begun now goes to code near the prologue that calls `vita_more()`, which does the same
and gives the address of the block again. Whatever is not that simple is still for `vita_exec_tb()`, and until
`vita_more()` has decided that it changes nothing.

### 0041-stops-and-watches.patch

For a debugger that the guest cannot see.

| Function | What it does |
|---|---|
| `uc_err uc_vita_set_stops(uc_engine*, const uint32_t *places, uint32_t count, uc_vita_stop_t ask, void *user_data)` | Before an instruction at one of these virtual addresses `ask` is called. If its answer is not 0, the run ends there: the instruction is not done and does not count. |
| `uc_err uc_vita_watch_memory(uc_engine*, const uc_vita_watched *all, uint32_t count)` | The same before an instruction reads or writes one of these places, with the address and which of the two it is. |

The stops are looked up while code is translated, and only a block with one in it calls out: all other code is what it
would be without. Memory is watched by QEMU's own watchpoints, which take the slow way for the pages they are in and no
other.

### 0042-thumb-preloads.patch

QEMU's decoder has Thumb's `pld` and `pldw` with the hints that do nothing. They now go to the hook of patch 0031 as ARM's do, so that
a program's preloads are known where the caches are.

### 0043-count-written-once.patch

The count that a chain of blocks is given is known when `vita_grant()` writes it: whoever calls that has just made it 0. It was
added to the 0 in memory, though, and then read again for `vita_granted`, at every turn, and the processor waited for these. Now
both are written, and nothing is read.

### 0044-less-around-the-code.patch

On an ARM64 host the first instruction of a block holds nearly half of the samples of the translated code: the processor waits
for the code itself, so what counts is less code in the blocks, and less work between them. All of it gives the same
results.

- `vita_adds` and `vita_subs` give N, C and V of a sum at once with the host's own flags, and not from the operands
  afterwards. They have three outputs, so the register allocator now takes three. The four flags lie right after `regs`.
- Neighbouring 32-bit loads and stores of the core's state are one `ldp` or `stp`.
- `vita_range` checks the page once for all accesses of an LDM, STM, LDRD, STRD, VLDM or VSTM. If they do not lie on one page
  of plain RAM, each of them goes the slow way, as before, so faults and devices see the same accesses in the same order.
- Jumps are written in the state that `tb_reset_jump()` gives them, hot and cold code wait for the instruction cache
  together, and to link two blocks does not wait.
- The usual way through the lookup of a block is small, and the rest is a function of its own.
- `uc_vita_set_compare()` takes a function that compares pages of code with what was translated. Those that are due are
  collected and given to it together, so that the caller can share them out between threads.

### 0045-one-page-dropped.patch

An invalidation of one page (TLBIMVA, TLBIMVAA) dropped all that was kept for the other address spaces (0012), and the
inner-shareable ones emptied everything in the other cores: 74,000 times in the first 34 seconds of 3.74, which then walked the
tables 3.8 million times. Now it is that page everywhere, as in the processor, and there are 1.2 million walks.

- The current space drops it at once. The others do when they are entered, from a list of the last 16; a space that was away
  for longer starts empty.
- If it can be part of a large page or section, all of that goes, and not the whole table: which megabytes have such a page is
  noted. A supersection goes with all of its sixteen megabytes.
- `UC_VITA_TRACE_TRANSLATIONS` says whether it is one page and which, and `uc_vita_drop()` takes `UC_VITA_DROP_PAGE`.
- When a page of RAM gets its first code, all kept translations of all cores were searched for one that may write to it.
  `vita_page_written()` notes which cores have such a one, mostly none.

### 0046-no-idle-checks.patch

What a turn did again and again with the same answer:

- `vita_cp_allowed()`: DACR, CONTEXTIDR, TTBR, CPACR and, outside user mode, the performance monitor are asked for 14 million
  times in the first 34 seconds of 3.74 whether the access is trapped. Only EL2 could do that, and this processor has none.
- `vita_cp_no_flags()`: a write of these, but for CPACR, changes nothing that `hflags` are made from.
- `vita_note_flags()` keeps in one word what a block is looked up with besides address, state and IT bits. The look-up put it
  together from five places each time. All ones stand for what the quick way does not do, and match no block.
- CPS and MSR that only mask or allow interrupts change that bit and no more.
- If the look-up of a block fails because the TLB had put its page aside, it is fetched and the quick way tried again, before
  the table of all blocks is.

### 0047-masks-and-spaces.patch

- CPSID I and CPSIE I are three instructions of generated code; MSR, which has to look at more, does without the registers that
  the long way needs. The block ends there as before.
- The kernel goes to and fro between two address spaces, by DACR: the one entered last from here is compared first.

### 0048-writes-beside-code.patch

- A page that has both code and data keeps its map of where the code is while blocks come and go: to make the map, or to do
  without, all of the page's blocks are visited, most of them in no cache. It is made at the first write. A bit of a block that
  is no more only costs a visit in vain, after which the map is made again.
- Which translations have to be told that a page has code now is seen from the entry alone, without its other half in
  another table.
- LSL, LSR and ASR by a register with flags, and RBIT, are generated code.
- Tried without gain: blocks translated ahead, one instruction cache maintenance for several (the maintenance takes as long
  for one line as for 24, but too many of the blocks never run), and fetching the next block's place for writing.

### 0049-shorter-setjmp.patch

On an ARM64 Mac, the setjmp() at every entry into a core and the longjmp() out of it keep and give back the registers that a
function has to leave as they were, and nothing else: macOS's do several times as much.

### 0050-aligned-stack.patch

Words at a distance from SP or PC that is a multiple of four, and all halfwords, are taken for aligned: one mask then says
both that the page is the right one and that the access does not go beyond it, instead of an addition and a mask. One that is
unaligned all the same takes the slow way and is done right there.

Tried without gain: the same for every word (too many are unaligned: 2 % slower), also with a block made again when it meets
one; dropping at once what is left of a page's code when other code is being copied over it; and fetching the code a core
goes on with at the end of its turn.

### 0051-blocks-that-run.patch

| Function | What it does |
|---|---|
| `uc_err uc_vita_set_blocks(uc_engine*, uc_vita_block_t ask, void *user_data)` | As a block is translated, `ask` is told its first instruction and answers with where a number is, which goes up by 1 each time the block runs. |
| `uc_err uc_vita_blocks(uc_engine*, uint64_t **now, uint64_t **before)` | The numbers of the block that the current core is in, and of the one before it. |

The generated code counts by itself. Without `ask` it is what it was.

### 0052-two-instances-at-once.patch

| Function | What it does |
|---|---|
| `uc_err uc_vita_set_parallel(uc_engine*)` | Another instance may run in the same memory at the same time, on another thread. Before the first run. |

Exclusive stores are then atomic instructions of the host's, and the guest's barriers are barriers of the host's: QEMU's own
`CF_PARALLEL`. Some things of QEMU's had to be changed for it:

- With `CF_PARALLEL` it takes WFE and YIELD for nothing. Here they still end the run, as whoever runs the cores has to know.
- STREXD needs `CONFIG_ATOMIC64`, which Unicorn's `configure` does not find. Without it the instruction is tried again for ever.
  A 64-bit host that GCC or Clang compile for has it; on any other the function answers `UC_ERR_ARCH`.
- An exclusive store to watched memory (`uc_vita_watch_memory()`) is looked at like any other. One to a device, which nothing
  can make atomic, ends the run with `UC_ERR_EXCEPTION`, and is not tried again for ever.

What one instance is to forget (translated code, address translations) the other one has to be told by its caller. Without the
call the generated code is what it was.

### 0053-host-floats-on-x86-64.patch

What 0037 does on ARM64, for an x86-64 host with AVX. Nanoseconds for one of the guest's instructions, on a Ryzen 9 7950X:

| | Before | After |
|---|---|---|
| A product of matrices, VMUL and VMLA on four singles | 32 | 2.4 |
| VADD and VMLA of the VFP | 6.2 | 1.55 |
| Lengths made 1, with VRSQRTE and VRSQRTS | 237 | 3.1 |

- The routines are behind the prologue and have nine registers of their own, which neither the translated code nor a call from
  it ever holds anything in.
- NEON's two estimates are worked out from ARM's formulas in whole numbers. `arm_estimates` goes through all 512 operands that
  they tell apart.
- `qemu/tcg/i386/vita-float.inc.c` and `qemu/tcg/vita-singles.inc.c` (new: what both kinds of host do in all other cases),
  `tcg-target.inc.c` and `tcg-target.h` of both, `tcg.h`, `tcg-opc.h`.

### 0054-compact-code-on-x86-64.patch

A third of the time in translated code was waiting for the code itself. Of 71 bytes of it for each of the guest's
instructions 36 are left, and 24 that hardly ever run are in the stretch that 0039 has for them. The firmware's first 31
seconds take a quarter less time. What ARM64 hosts have had since 0038 to 0040 is there for x86-64 now:

- The count of a block is taken and, in the rare case, given back by three instructions.
- Carry and overflow of a sum come from the host's flags.
- LDM and STM look a page up once.
- The slow paths of loads and stores are apart, and a block that lacks count gets more without leaving the code.

And what only x86-64 has, as its jumps reach any stretch (`TCG_TARGET_HAS_vita_cold_exits`): all that a block does to leave for
the main loop is apart as well. A jump to another block goes there until it is linked.

- What is too far for a call is called through one table for all blocks, not through a constant beside each.
- `qemu/tcg/i386/tcg-target.inc.c`, `tcg-target.h`, `qemu/tcg/tcg.c`, `tcg.h`, `tcg-opc.h`, `exec-all.h`,
  `qemu/target/arm/translate.c`.

### 0055-aligned-addresses.patch

An ARMv7 processor takes a data abort for a misaligned address in many instructions whatever SCTLR.A says, and QEMU's
translator asked for it in LDREX, STREX and SWP only.

- LDM, STM, LDRD, STRD, RFE, SRS and the VFP's loads and stores want a multiple of 4, NEON's what the instruction names: 2 to
  32 bytes. The first access of an instruction asks for it, in the comparison that looks the page up, so it costs nothing.
- The one look-up of a page for a whole LDM or STM (0044, 0054) takes aligned addresses only.
- A store over the end of a page is done byte by byte, and of these none is misaligned.
- `qemu/target/arm/translate.c`, `translate-vfp.inc.c`, `qemu/accel/tcg/cputlb.c`, `tcg.h`, `tcg-target.inc.c` of both hosts.

### 0056-what-maintenance-drops.patch

Whoever has the caches (0031) is told which address translations the guest has dropped, for which address, which space and which
cores, and that it empties the branch predictor: `UC_VITA_TOUCH_FORGET`. Without caches nothing changes.

- `qemu/target/arm/helper.c`, `internals.h`, `unicorn_arm.c`, `unicorn.h`.

### 0057-exclusive-stores-counted.patch

STREX that stored and STREX that did not, for the performance monitor.

- `qemu/target/arm/translate.c`, `unicorn.h`.

### 0058-who-asks-for-memory.patch

Whoever has the caches (0031) can have the address of the instruction with each access: `uc_vita_memory_t.pc`. It is looked up
in the block's tables, so only who wants it pays for it.

- `qemu/target/arm/op_helper.c`, `unicorn.h`.

### 0059-what-memory-par-says.patch

The operations that translate an address (ATS1CPR and the others) say in PAR what the memory is, too: how each cache keeps it,
whether the cores share it, a device, strongly ordered. QEMU leaves these bits 0 for the short descriptors, which is memory
that no cache keeps.

- `qemu/target/arm/helper.c`, `unicorn.h`.

### 0060-caches-behind-closed-domains.patch

Whoever has the caches is told of operations on the data cache by address where the domain or the permissions keep the
core from the memory: these do not ask for either.

- `qemu/target/arm/helper.c`, `internals.h`, `op_helper.c`.

### 0061-ldm-on-arm64.patch

On an ARM64 host the check of 0055 for a whole LDM or STM lost the page: the mask has to come with its sign, and as
0x00000000FFFFF003 it was encoded as 3. Every LDM and STM went the slow way, except with page 0 in the same place of the
TLB: then any address with the same low bits was taken for it.

- `qemu/tcg/aarch64/tcg-target.inc.c`.

### 0062-misaligned-by-memory.patch

A misaligned access to a device, to strongly ordered memory and, with SCTLR.A, to any memory is a data abort, as on a
Cortex-A9. Such memory leaves the fast way of the TLB, which does not look; normal memory keeps it. NEON's loads and stores
that name no alignment ask for that of their elements. A page that has flags is found in the victim TLB, too.

- `qemu/accel/tcg/cputlb.c`, `qemu/include/exec/memop.h`, `qemu/target/arm/helper.c`, `translate.c`, `unicorn.h`.

### 0063-processor-events.patch

For the performance monitor the code counts the instructions by their kind, which the owner gives with the cost of each
(0030): a number below 32, the last ones for returns from functions. It counts the doublewords that loads and stores touch, and
their misaligned accesses. An access that is begun anew because it is to a device counts once.

- `qemu/target/arm/translate.c`, `qemu/accel/tcg/translator.c`, `translate-all.c`, `qemu/include/exec/translator.h`,
  `qemu/include/hw/core/cpu.h`, `unicorn.h`.

### 0064-no-vfp-vectors.patch

The Cortex-A9's VFP has no vectors. MVFR0 says so, and while FPSCR has a length every calculation of the VFP is undefined and
sets FPEXC.DEX, which a write of FPEXC keeps or clears. A stride alone changes nothing.

- `qemu/target/arm/cpu.c`, `translate.c`, `translate-vfp.inc.c`.
