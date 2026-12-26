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
  SDK (`can-gw/channel.c` is an example).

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

Measured once on the board, with the code not kept (rustvisor
`docs/16-device-assignment.md` §6.1): at the same bit rates, CAN_CLK0 at
80 MHz from the PLL instead of 40 MHz from XOSC made no measurable
difference, from the TXBAR write to the interrupt handler's first
instruction, 341 µs for a 64-byte frame at 500 kbit/s and 2 Mbit/s. The
time is the frame on the bus, set by the bit rate. A driver that waits for
IR.TC must set the buffer's bit in TXBTIE: without it, TC stays 0 even
though the frame was sent.

## The CAN gateway Guests

`can-gw/` is four Guests from two sources, for rustvisor's `can-gw`
deployment (`tests/boards/sr6p6-boot`, feature `can-gw`; rustvisor
`docs/archive/can_gateway_plan.md`, G-CAN):

| slot | core | build | role |
|---|---|---|---|
| 0 | C0C0 | `make SLOT=0` | the gateway: owns M_CAN_1 (loopback, as `can/`) |
| 1 | C0C1 | `make SLOT=1` | Slave 1: told of its frames by an interrupt, from its own cluster |
| 2 | C1C0 | `make SLOT=2` | Slave 2: the same, across clusters |
| 3 | C1C1 | `make SLOT=3` | Slave 3: polls for its frames every 5 ms |

`make all-slots` builds all four into `build/slot<n>/can-gw-slot<n>.elf`.
`make SLOT=0 CAN_BUS=wire` builds the gateway for a real bus instead
(`build/slot0-wire`), for rustvisor's `can-gw-wire` deployment (G-CAN ⑨):
it sends on M_CAN_2 and receives on M_CAN_3, the pair whose transceivers
the evaluation board (EVBC8000P rev B) gives transceivers U14 and U15,
whose bus sides come out on connector P7: wire P7[1] to P7[5] (CAN_H) and
P7[3] to P7[7] (CAN_L); both nodes are terminated on the board. The
hypervisor sets their pads; the driver adds transmitter delay compensation
for the data phase (`McanConfig_t.ucTdcOffset`). Board-verified 2026-12-11
with the SDK's board case `guest-can-gw-wire`: every self-test's frame
crossed the wire, M_CAN_2 counted no error, and its transmitter delay
compensation measured about 100 ns through the transceivers (TDCV 20 with
TDCO 16).
Each Slave has one channel to the gateway, which the hypervisor carries
(rustvisor `docs/19-el2-ipc-queue.md`, HVC ABI 0.4): it copies each message
into a ring in the receiver's own RAM, and no Guest maps the queue. The
Guests know their channels' numbers (`cangw.h`: a Slave's is 0, the gateway's
with Slave n is n - 1) and the size of a ring (`channel.h`), and no address
or interrupt number. When a Guest attaches its ring, the hypervisor says
which interrupt announces messages; if there is none, the Guest polls. So
which Slave polls is the deployment's choice, not the image's.

One interrupt tells the gateway of all Slaves' requests. CanTx then takes
them in rounds, one request per Slave, up to eight rounds per wake. The starting Slave rotates. M_CAN still arbitrates
by identifier. The sender whitelist and exact subscriptions are in
`can-gw/cangw.c`. Both the CPU and DMA drivers consume and skip Classical,
remote and extended frames. Standard FD frames retain BRS and ESI.

The four Guests should be rebuilt together. A message is a SocketCAN
`canfd_frame`, as much of it as the data needs. The demo reserves a payload trailer (`demo_payload.h`) for
timing. Slave `send`, `send-to` and `burst` carry the original bytes, zero
padding, `CGW`, a length byte and the low 32 bits of CNTVCT. Above 56
user bytes, up to 64, the data travels raw with CAN FD padding and no
timing. Self-test and `auto` stay at eight bytes, using the byte after
`CGW` for the round (255 for self-test). Raw data, including gateway
console traffic, is displayed with its full wire length and no latency
unless it matches that reserved format. The marker cannot authenticate
a sender. Use the same payload format for both runs of a timing comparison.

The Guests link rustvisor's `guest-capi` with its `fdx` feature: the
channels (`rv_channel_*`) and a command line over
TRACE32 FDX (`rv_fdx_*`), which `rvdbg fdx` and its FDX panel reach by the
symbol `RUSTVISOR_FDX`. `RUSTVISOR_SDK` names the rustvisor-sdk checkout
(next to this one by default); the Makefile builds the archive there with
`cargo xcapi --release --features fdx`. Type `help` to a Guest for its
commands: the Slaves take `send`, `send-to`, `burst`, `stat` and `fault`
(`can-mmio` and `queue`, a read of the queues' memory, are refused by EL2,
and `undef` is an exception the Guest takes itself: each ends the run and
the VM restarts; `bad-ch` sends on a channel the VM does not have and gets
`DENIED`), the gateway `stat`, `sub`, `fault <queue|undef>` and `send <can> <id> <hex>`, a debugging aid
that queues one frame from the gateway itself on the controller named
(`can2` or `can3` with `CAN_BUS=wire`, `can1` in loopback; not in the
DMA build): exactly the bytes given, zero-padded to a CAN FD length, FD
with bit rate switching, no whitelist and no stamp. On the wire the other
controller acknowledges and receives it, and the gateway routes it by the
subscription table like any frame off the bus. All four take `auto <n>`, the measured run
of rustvisor's G-CAN ④ (`t32/debug/can-gw-auto.rvdbg`): each answers
`ok auto`, stops printing and waits for GO (`0x474F474F`) in mailbox word
15; then each Slave sends `n` frames to itself, one after the other came
back, keeps its own echo times in words 11-14, and writes DONE
(`0x444F4E45`); the gateway arms its counter before `ok auto` and writes DONE after
`n` compact auto echoes received while GO is active. Each Guest exports `MAILBOX`, the first 64
bytes of its RAM window; `cangw.h` lists its words.

At start each Slave tests itself: a frame routed back to itself must
come back, and one under another VM's identifier must be refused. It tries
up to three times, since the gateway may restart meanwhile.

The deployment restarts each of the four VMs on its own, up to three times
since reset; then a VM stops for good. The hypervisor sees only a fault, so
these Guests replace `rv_stop` (`cangw.c`): a failed assertion or an
exception the port does not handle ends in a refused read, which restarts
the VM instead of leaving it waiting. The others run on. They set nothing up
again: a frame to a VM that is restarting is dropped, the next one after it
is back goes through, and `stat` shows the restarts seen of each peer
(`cangw.h`). The SDK's board cases `restart-can-gw`, `-dma`, `-cache` and
`-wire` restart every VM this way (board-verified 2026-12-23).

Status: with the channels the hypervisor carries, board-verified 2026-12-22
with the SDK's board cases `guest-can-gw`, `-dma`, `-cache` and `-wire`: every
self-test passed, no message was dropped, Slaves 1 and 2 were told by
interrupt and Slave 3 polled. `auto` was run under trace on 2026-12-23
(rustvisor docs/19-el2-ipc-queue.md §10); the other FDX commands, `fault`
among them, have not been run by hand since. Before that the Guests used shared memory instead
(`rv_ipc_*`, `rv_notify`, up to commit c1c0ce1), and what follows was measured
with that: board-verified 2026-12-02 with the SDK's board case `guest-can-gw`
(every self-test, the gateway's counts, no firewall refusal), and by hand
over FDX: a broadcast from Slave 1 reached Slave 2 through the cross-cluster
doorbell in 208 µs and Slave 3 polled in 5.0 ms; Slave 1's forged
identifier was refused; `bad-db` answered `DENIED` on all three; `can-mmio`
on Slave 3 and `shm-ro` on Slave 2 stopped those VMs while the gateway and
Slave 1 went on. Under the SDK's four-core ETM/ETR run (G-CAN ④,
2026-12-02) every Slave's 30 `auto` frames came back, and the three Slaves'
counters agree with the trace clock to within 0.16 µs, Slave 3's included
(with the stamp taken just before `rv_ipc_send`).

## Licence

MIT, like the kernel (`kernel/LICENSE.md`). The files in
`portable/GCC/ARM_CR52/` keep the kernel's copyright notice.
