# The four Guests of the CAN gateway (rustvisor docs/archive/can_gateway_plan.md,
# G-CAN), under rustvisor's `can-gw` deployment (tests/boards/sr6p6-boot):
#
#   make SLOT=0     build/slot0/can-gw-slot0.elf   the gateway, C0C0
#   make SLOT=1     build/slot1/can-gw-slot1.elf   Slave 1, C0C1
#   make SLOT=2     ...                            Slave 2, C1C0
#   make SLOT=3     ...                            Slave 3, C1C1 (polled)
#   make SLOT=0 CAN_XFER=dma   build/slot0-dma/can-gw-slot0.elf   the gateway
#                   moving frames by eDMA_0 through M_CAN_1's DMU, for the
#                   `can-gw-dma` deployment (can/mcandma.h)
#   make SLOT=0 CAN_BUS=wire   build/slot0-wire/can-gw-slot0.elf   the gateway
#                   on a real bus: sending on M_CAN_2, receiving on M_CAN_3,
#                   wired to each other through the evaluation board's
#                   transceivers, for the `can-gw-wire` deployment (G-CAN ⑨);
#                   not with CAN_XFER=dma
#   make SLOT=0 CAN_DATA=500k  build/slot0[-wire]-500k/...   the gateway with
#                   the data phase at 500 kbit/s like arbitration (CAN FD
#                   500k/500k) instead of 2 Mbit/s, e.g. for a bus tool set
#                   to 500/500; the board case builds the default, 2M
#   make SLOT=0 CAN_RETRY=off  build/slot0[-wire][-500k]-oneshot/...   the
#                   gateway sending each frame once, with no automatic
#                   retransmission (CCCR.DAR), acknowledged or not
#   make SLOT=n CACHE=on       build/slotn-cache/...   with the EL1 MPU and
#                   both caches on (rustvisor/start.S; rustvisor docs/archive/can_gateway_plan.md
#                   G-CAN ⑧); also with CAN_XFER=dma, build/slot0-dma-cache
#   make all-slots [CACHE=on]  all four
#   make clean
#
# Each links rustvisor's guest-capi with its `fdx` feature (the channels the
# hypervisor carries and the FDX command line): RUSTVISOR_SDK is the rustvisor-sdk
# checkout, next to this repository unless set, and the archive is built
# there with `cargo xcapi --release --features fdx` on every link (cargo
# does nothing when it is up to date).

FREERTOS_R52  := ..
RUSTVISOR_SDK ?= $(abspath $(FREERTOS_R52)/../rustvisor-sdk)
SLOT          ?= 0
CAN_XFER      ?= cpu
CAN_BUS       ?= loopback
CAN_DATA      ?= 2M
CAN_RETRY     ?= on

ifeq ($(filter $(SLOT),0 1 2 3),)
$(error SLOT must be 0, 1, 2 or 3)
endif

ifeq ($(filter $(CAN_XFER),cpu dma),)
$(error CAN_XFER must be cpu or dma)
endif
ifeq ($(filter $(CAN_BUS),loopback wire),)
$(error CAN_BUS must be loopback or wire)
endif
ifeq ($(CAN_BUS),wire)
ifneq ($(SLOT)$(CAN_XFER),0cpu)
$(error CAN_BUS=wire is for SLOT=0, the gateway, with CAN_XFER=cpu)
endif
CPPFLAGS += -DCAN_BUS_WIRE
WIRE     := -wire
endif

ifeq ($(CAN_XFER)$(SLOT),dma0)
LAYOUT := slot0-dma
else ifeq ($(CAN_XFER),dma)
$(error CAN_XFER=dma is for SLOT=0, the gateway)
else
LAYOUT := slot$(SLOT)
endif

ifeq ($(filter $(CAN_DATA),2M 500k),)
$(error CAN_DATA must be 2M or 500k)
endif
ifeq ($(CAN_DATA),500k)
ifneq ($(SLOT),0)
$(error CAN_DATA=500k is for SLOT=0, the gateway)
endif
CPPFLAGS += -DCAN_DATA_500K
WIRE     := $(WIRE)-500k
endif

ifeq ($(filter $(CAN_RETRY),on off),)
$(error CAN_RETRY must be on or off)
endif
ifeq ($(CAN_RETRY),off)
ifneq ($(SLOT),0)
$(error CAN_RETRY=off is for SLOT=0, the gateway)
endif
CPPFLAGS += -DCAN_ONE_SHOT
WIRE     := $(WIRE)-oneshot
endif

GUEST := can-gw-slot$(SLOT)
ifeq ($(CACHE),on)
BUILD := build/$(LAYOUT)$(WIRE)-cache
else
BUILD := build/$(LAYOUT)$(WIRE)
endif

# The calls of a channel and the CAN driver come last, next to guest-capi's
# rv_channel_*: an ETM has four address comparator pairs, and one of them
# then covers all of this code (rustvisor debug/can_gw_etr_arm.cmm).
GUEST_SRCS_LAST := channel.c
ifeq ($(SLOT),0)
GUEST_SRCS := gateway.c cli.c cangw.c
GUEST_SRCS_LAST += ../can/mcan.c
else
GUEST_SRCS := slave.c cli.c cangw.c
endif
ifeq ($(CAN_XFER),dma)
GUEST_SRCS_LAST += ../can/mcandma.c
CPPFLAGS   += -DCAN_XFER_DMA
endif

CAPI     := $(RUSTVISOR_SDK)/target/thumbv8r-none-eabihf/release/libguest_capi.a
# -I. first: this directory's FreeRTOSConfig.h, not can/'s.
CPPFLAGS += -I. -DSLOT=$(SLOT) -DRV_FEATURE_FDX -I../can -I$(RUSTVISOR_SDK)/el1/capi/include
# This layout's memory.ld comes first on the search path.
LDFLAGS  += -Lld/$(LAYOUT)
LDLIBS   := $(CAPI)

vpath memory.ld ld/$(LAYOUT)

include $(FREERTOS_R52)/rustvisor.mk

$(BUILD)/$(GUEST).elf: $(CAPI)

$(CAPI): FORCE
	cd $(RUSTVISOR_SDK) && cargo xcapi --release --features fdx

all-slots:
	for slot in 0 1 2 3; do $(MAKE) SLOT=$$slot CACHE=$(CACHE) || exit 1; done

FORCE:
.PHONY: FORCE all-slots
