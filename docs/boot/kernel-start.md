# From 0xA9 to the shell

What happens on the 3.65 firmware after the last progress code of the boot loaders
([kernel-boot-loader.md](kernel-boot-loader.md)). **Seen** is from runs of the unmodified
firmware here; **psp2** and **wiki** are those sources' claims.

## In order

1. **The card (seen).** The non-secure kernel boot loader (NSKBL) sets up the SD
   controllers and asks the card on the first one whether it is an SD or SDIO card: CMD8
   and CMD55, CMD5, five tries each. An eMMC answers none of them. Then CMD0, 1, 2, 3, 9, 7, a CMD6 for the
   erase group size, CMD8 for the EXT_CSD, CMD16, and two more CMD6 for high speed and the
   8-bit bus ([sdif-emmc.md](../hardware/sdif-emmc.md)).
2. **os0 (seen).** It reads the partition table and the kernel's modules from os0, always
   with CMD23 and CMD18 through ADMA2. Nothing writes to the card before point 10.
3. **Decryption (seen).** Every module is decrypted on the Cmep, by a secure module that
   secure_kernel loads for it (`kprx_auth_sm`). The ARM asks and the Cmep answers over the
   mailbox's second channel, each with an interrupt: about 190 messages each way
   ([cmep-io.md](../hardware/cmep-io.md), "Mailbox"). Core 3 takes the ARM's.
4. **`psp2bootconfig` (seen).** The first module of the kernel proper. It loads every
   module on its list before it starts the first: the card is not read again after that.
5. **The 13 core modules (seen)**, one after the other on core 0:

   | # | Module | What it does to the hardware |
   |---|---|---|
   | 1 | `SceSysmem` | |
   | 2 | `SceExcpmgr` | VFP interrupt registers `+0x100` of each core's page ([cortex-a9.md](../hardware/cortex-a9.md)) |
   | 3 | `SceKernelIntrMgr` | |
   | 4 | `SceKernelBusError` | |
   | 5 | `SceSystimer` | clears long timers 0-4 and word timers 0-6 ([timers.md](../hardware/timers.md)) |
   | 6 | `SceSblACMgr` | |
   | 7 | `SceKernelThreadMgr` | |
   | 8 | `SceKernelDmacMgr` | the interrupt gates of DMA controller 4 ([dmac.md](../hardware/dmac.md)) |
   | 9 | `SceSblSmschedProxy` | |
   | 10 | `SceSblAuthMgr` | |
   | 11 | `SceProcessmgr` | |
   | 12 | `SceIofilemgr` | |
   | 13 | `SceKernelModulemgr` | |

   The right-hand column names only the blocks that were new here. Which module makes an
   access is read from its place between two reports.
6. **Where the consoles part (seen).** The default one is a development kit in development mode and goes on to the
   kit's debug modules: `SceSDbgSdio` and `SceDeci4pSDfMgr` talk to the communication processor over the debug SDIO
   blocks ([debug-sdio.md](../hardware/debug-sdio.md)), which answers that no PC is there. `SceSDfMgr` reads the
   interrupt controller's set-pending registers ([arm-mpcore.md](../hardware/arm-mpcore.md)). Later in the list
   `ScePamgr` starts the performance monitor's timebase ([interconnect.md](../hardware/interconnect.md)) and the DTrace
   driver the global timer. The `--dip 32` one is in release mode: it skips all of them and begins to use threads:
   `0x87` goes into the VFP interrupt registers' `+0x000` (by psp2 the thread manager's doing, when it switches
   threads), and core 3 sets long timer 5's limit.
7. **Threads (seen).** The thread manager's alarm is long timer 5 with a limit and
   interrupt 141. From here on the cores wait for interrupts most of the time.
8. **The drivers (seen).** `psp2bootconfig` starts the device modules: `lowio`, `syscon`
   (the ARM's first talk with the syscon, over SPI2 and a pair of GPIO lines), display, DMA,
   sound, touch, Venezia, the GPU. Each looks for its device and stays when it finds it. The
   blocks have pages of their own in [`docs/hardware`](../hardware).
9. **The logo (seen).** The display driver turns the panel on through DSI and SPI and points
   the window at a picture in memory. It is on screen a little more than one second after
   the reset, by the machine's own clock.
10. **The partitions (seen).** The file manager mounts what the start needs: `vs0`, `sa0`,
    `vd0`, `tm0`, `ur0`, `ux0`, `pd0`. A partition that is not formatted is refused, and the
    shell then ends in an error of its own; the installer therefore formats them
    ([STANDINS](../STANDINS.md), row 13). The first writes to the card are here, CMD24 for
    one block and CMD25 for more. Each partition has rights in the table of the storage's first sector, and without them
    `ux0` is there for the kernel but not for the shell. With them, and with no card in the slot, the shell's first start turns the
    console's own card on (bit 0 of the syscon's setting `0x486`) and restarts the console, once.
11. **The shell (seen).** `SceShell` starts as a user process about two seconds in, loads its
    libraries, starts the GPU's microkernel and draws with it. What it draws is laid over the
    logo's plane by the IFTU. A console whose clock has never been set takes the time of its communication
    processor; the home screen is there after ten seconds, and what is started from it runs as a
    process of its own.

## What runs today

| Console | What happens |
|---|---|
| as generated | the home screen, marked as a kit in development mode: 3,002,272,460 instructions of all processors (107,198,939 on the Cmep, 2,895,073,521 on the ARM cores) for 15 emulated seconds with `--cp-time 1790000000` |
| `--release` | the home screen: 2,978,583,470 instructions with the same time |

On the first console the serial port says so: a line for `psp2bootconfig`, one for each
of the 13 and one for each module after them. The other prints nothing, and is known to have started them by the writes in
the table above and the `0x87`, which come in that order.

**An activation is missing.** The console is a development kit, and the shell asks the kernel
whether the kit is activated. The answer needs the time from the kit's communication
processor, and files that only Sony can make. There are none, none are made up here, and the shell says in a corner of
its screens that the kit is not activated. It goes on all the same, and the system's applications start.

Tests, all on the real firmware, skipped without `VITAEMU_KEYS` and `VITAEMU_FW_365`:

- `kernel_starts`: the card gets no command but those above, single-block reads, write-protection queries and writes (it gets as far as the
  partitions), the fourteen names in order and then the kit's first two, and the run goes to a set time on the
  machine's clock, 0.45 s. The text of the lines is the firmware's and is not in the test.
- `kernel_starts_silent`: the same commands, no character sent, the four writes in order.
- `kernel_shows_logo`: the picture on the panel, by its digest, for a quarter of a second.
- `skbl_repeatable`, `skbl_slice_16`, `skbl_slice_4096`, `skbl_fresh`, compared by
  `skbl_same_run`: the same end to the instruction, whatever the emulator's own settings.
  `skbl_slice_1` ends at `0xA9`, for time: a slice of one instruction is slow in a Debug
  build. Run by hand in Release on 2026-12-22, it reaches the same end with the same counts.
- `run_command_real_to_a9`: what `vitaemu run` prints of it.
