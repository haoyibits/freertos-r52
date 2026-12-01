# freertos-r52

FreeRTOS for a Guest of rustvisor, the static-partitioning
hypervisor for the Arm Cortex-R52 on the ST Stellar SR6P6. The Guest runs at
EL1 on one core, in place from its NVM window. It reaches the interrupt
controller only through its CPU interface; the hypervisor sets up everything
else.

| Path | What |
|---|---|
| `kernel/` | [FreeRTOS-Kernel](https://github.com/FreeRTOS/FreeRTOS-Kernel) **V11.3.1**, a git submodule, unmodified. It is the kernel of FreeRTOS LTS 202604.01. |
| `portable/GCC/ARM_CR52/` | The Cortex-R52 port: the kernel's `portable/GCC/ARM_CR5`, changed only where the R52 interrupt controller differs (see [Porting changes](#porting-changes)). |
| `rustvisor/` | What the hypervisor needs and FreeRTOS does not provide: the image header, the entry and EL1 vectors (`start.S`), interrupt dispatch by INTID and the tick on the virtual timer (`rustvisor.c`, `rustvisor.h`), and the linker script (`sections.ld`). |
| `rustvisor.mk` | The make fragment a Guest includes. |
| `demo/` | A Guest with two tasks, a queue and the tick, for Guest 0 on C0C0. |
| `can/` | A Guest that sends CAN FD frames to itself on one M_CAN, with its own small M_CAN driver (`mcan.c`), for Guest 0 on C0C0 under rustvisor's `can` deployment. |

What a rustvisor Guest must do and avoid, whatever its OS, is in rustvisor's
`docs/18-guest-porting.md`; this repository is its worked example.

Clone with the kernel:

```sh
git clone --recurse-submodules <this repository>
# or, in an existing clone:
git submodule update --init
```

Building needs the Arm GNU Toolchain (`arm-none-eabi-gcc`, tested with 15.3.Rel1).

## Using it in a Guest

A Guest does not copy FreeRTOS. Its directory holds only what is its own:

```
my-guest/
  Makefile           FREERTOS_R52, GUEST, GUEST_SRCS, then include rustvisor.mk
  FreeRTOSConfig.h   start from demo/FreeRTOSConfig.h; keep the lines marked "rustvisor"
  memory.ld          the regions `nvm` and `ram`: this Guest's windows in the deployment
  main.c ...         its tasks
```

```make
FREERTOS_R52 := ../freertos-r52
GUEST              := my-guest
GUEST_SRCS         := main.c

include $(FREERTOS_R52)/rustvisor.mk
```

`make` writes `build/my-guest.elf`. Flash it into the Guest's NVM window
next to the hypervisor image, as with any rustvisor Guest.

In the code:

- **Interrupts.** Register a handler for an interrupt with
  `xRvSetIrqHandler(intid, handler, context)`. Do not enable, prioritise or
  route interrupts yourself. The hypervisor's deployment gives a core its
  interrupts with their priorities, and it sets up the Distributor and
  Redistributor before the Guest starts. An interrupt with no handler goes to
  `vRvUnhandledInterrupt`, which asserts by default.
- **Priorities.** An interrupt whose handler calls a FreeRTOS `...FromISR`
  function needs a priority value of at least
  `configMAX_API_CALL_INTERRUPT_PRIORITY << 3` (`0x90` with the demo's 18).
  The value is set in the deployment.
- **Hypercalls.** `xRvHvc(function, a1, a2, a3)` issues `hvc #0` as rustvisor
  `abi/SPEC.md` describes. For the IPC channels, link `guest-capi` from the
  SDK.

What the deployment must give the Guest's core:

- **PPI 27**, the EL1 virtual timer: this is the FreeRTOS tick. Its priority
  must be at least `0x90` (see above); `0xF0` is a good choice.
- Its NVM and RAM windows, matching `memory.ld`.

## Porting changes

Against `kernel/portable/GCC/ARM_CR5` (diff the two directories to see each
line):

1. **The CPU interface is reached through system registers.** ARM_CR5 assumes
   a GICv2 CPU interface mapped at `configINTERRUPT_CONTROLLER_BASE_ADDRESS`.
   The R52 has a GICv3 CPU interface. `ICC_IAR1`, `ICC_EOIR1`, `ICC_PMR`,
   `ICC_BPR1`, `ICC_RPR` and `ICC_CTLR` are read and written with `MRC`/`MCR`.
   Under the hypervisor (`HCR.IMO = 1`) the same encodings reach the virtual
   interface, `ICV_*` (Cortex-R52 TRM 100026_0104, 10.3.5).
2. **No Distributor access.** With asserts enabled, ARM_CR5's
   `xPortStartScheduler` finds the number of priority bits by writing a
   Distributor priority register, which a Guest cannot reach. The port reads
   `ICC_CTLR.PRIbits` instead (TRM Table 10-118: five bits, 32 priorities).
3. **Binary point.** On the R52, `ICV_BPR1 = 3` already makes all five
   priority bits preempt, and 3 is its reset value (TRM 10.3.5.8,
   Table 10-114). So `portMAX_BINARY_POINT_VALUE` is 3 for 32 priorities, not
   ARM_CR5's 2. The binary-point mask covers the register's three bits, not
   two.

The FPU code is ARM_CR5's unchanged. The SR6P6's R52 FPU is single precision
(S0–S31, which overlay D0–D15), so the build uses `-mfpu=fpv5-sp-d16` and
`configUSE_TASK_FPU_SUPPORT 2`, and every task saves D0–D15 and FPSCR.

ST's StellarSDK has its own R52 port of an older kernel (V10.4.6). It shows
which registers change, but it includes ST-licensed headers and sets up the
tick through ST's timer and interrupt drivers, which write the Redistributor.
Nothing from it is used here.

## Updating the kernel

```sh
cd kernel && git fetch --tags && git checkout <tag> && cd ..
diff -r kernel/portable/GCC/ARM_CR5 portable/GCC/ARM_CR52   # carry upstream fixes across
```

Update this README's version line when you change the kernel tag.

## Status

The port and the demo build without warnings, and the demo passes the SDK's
offline ELF check (`tools/t32/offline/elf_check.py`) as Guest 0.

**Board-verified on 2026-11-30.** The SDK's board case `guest-rtos`
(`cargo board run -y guest-rtos`) ran the demo as Guest 0 on C0C0 under the
`hypervisor` bin, whose deployment gives C0C0 PPI 27 at priority `0xA0`. All
ten checks passed. While the runner waited 3 s:

- the Guest counted 3010 ticks, about what 1000 Hz from `CNTFRQ` gives (a
  rough cross-check: no check measures the interval);
- each task ran 301 rounds, and every queue value arrived in order;
- `ABI_VERSION` returned OK with version 0.1, the ABI of that day (0.2 since rustvisor I3);
- no failure code was written, and EL2 recorded no stop.

This is rustvisor roadmap G0. Only one core is tested; the caches and the EL1
MPU are off.

## The CAN Guest

`can/` drives M_CAN_1 of the SR6P6's CAN subsystem 0 in the controller's
internal loopback: what it sends it receives, its Tx pin stays recessive,
and nothing needs wiring. CAN FD, 500 kbit/s nominal and 2 Mbit/s data
phase on a 40 MHz CAN clock, 64-byte frames: 100 polled, then 100 woken by
the controller's interrupt line 0 (SPI 176). `can/main.c` has the mailbox
layout.

The Guest touches only what rustvisor's `can` deployment
(`tests/boards/sr6p6-boot`, feature `can`) gives it: M_CAN_1's registers
and its 4 KiB quarter of the subsystem's message RAM. The hypervisor turns
on the CAN clock (`CAN_CLK0`) and the subsystem's clocks when it grants the
controller, and routes the interrupt; the driver never writes a clock, a
reset, a pin or the GIC. It is written from RM0496 chapter 57 rather than
taken from ST's StellarSDK, whose CAN driver is ST-licensed and also sets
up clocks and interrupts itself. The message RAM's ECC takes only 32-bit
writes; the hypervisor zeroes the whole RAM before the Guest starts, and
the driver zeroes its part again, word by word, before using it.

Status: board-verified 2026-12-01 with the SDK's board case `guest-rtos-can`:
all 100 polled and 100 interrupt-driven 64-byte frames came back intact, with
bit rate switching, no error counts, and CAN_CLK0 read as 40 MHz.

## Licence

MIT, like the kernel (`kernel/LICENSE.md`). The files in
`portable/GCC/ARM_CR52/` keep the kernel's copyright notice.
