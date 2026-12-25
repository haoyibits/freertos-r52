# Build a FreeRTOS Guest for rustvisor. A Guest's Makefile sets
#
#   FREERTOS_R52        this repository (absolute, or relative to the Guest)
#   GUEST               the output name: build/$(GUEST).elf
#   GUEST_SRCS          the Guest's own C sources
#   GUEST_SRCS_LAST     more of them, linked in this order after everything
#                       but the libraries (optional)
#
# and includes this file; `CACHE=on` builds it with the EL1 MPU and both
# caches on (start.S RV_GUEST_CACHE), `CACHE=off`, the default, with them
# off. `IMAGE=n` links it n MiB into its NVM window, into $(BUILD)/image<n>,
# for a hypervisor that has several Guests' images there and chooses one when
# it boots (rustvisor's board tests); `IMAGE=0`, the default, at its start.
# The Guest's directory holds FreeRTOSConfig.h and
# memory.ld (its NVM and RAM windows, the first moved by IMAGE_OFFSET);
# everything else comes from here: the
# kernel (the kernel/ submodule), the Cortex-R52 port, start.S, the
# dispatch and tick, and the linker script.

ifndef FREERTOS_R52
$(error set FREERTOS_R52 to the freertos-r52 checkout)
endif
ifndef GUEST
$(error set GUEST to the Guest's name)
endif

RVF      := $(FREERTOS_R52)
# The Guest's Makefile and this file: the image is linked again when either
# changes, since they fix the objects' order.
MAKEFILES_READ := $(MAKEFILE_LIST)
# make's built-in CC is the host compiler; take the Arm one unless the
# Guest or the command line names another.
ifeq ($(origin CC),default)
CC       := arm-none-eabi-gcc
endif
BUILD    ?= build
CACHE    ?= off
IMAGE    ?= 0

ifeq ($(filter $(CACHE),on off),)
$(error CACHE must be on or off)
endif
ifeq ($(filter $(IMAGE),0 1 2),)
$(error IMAGE must be 0, 1 or 2)
endif
ifneq ($(IMAGE),0)
BUILD    := $(BUILD)/image$(IMAGE)
endif

# Cortex-R52, A32 for the port's assembly, T32 for C. The SR6P6 R52 FPU is
# single precision with sixteen D registers.
ARCH     := -mcpu=cortex-r52 -mfpu=fpv5-sp-d16 -mfloat-abi=hard
CFLAGS   += $(ARCH) -mthumb -O2 -g -ffreestanding -ffunction-sections \
            -fdata-sections -Wall -Wextra
CPPFLAGS += -I. -I$(RVF)/kernel/include -I$(RVF)/portable/GCC/ARM_CR52 \
            -I$(RVF)/rustvisor
ASFLAGS  += $(ARCH) -marm -g
ifeq ($(CACHE),on)
ASFLAGS  += -DRV_GUEST_CACHE
endif
# IMAGE_OFFSET before the script that reads it.
LDFLAGS  += $(ARCH) -nostartfiles -L. -L$(RVF)/rustvisor \
            -Wl,--defsym=IMAGE_OFFSET=$(IMAGE)*0x100000 -T sections.ld \
            -Wl,--gc-sections -Wl,--build-id=none
LDLIBS   += -lc -lgcc

KERNEL_SRCS := $(addprefix $(RVF)/kernel/, tasks.c list.c queue.c timers.c \
               event_groups.c stream_buffer.c portable/MemMang/heap_4.c)
PORT_SRCS   := $(RVF)/portable/GCC/ARM_CR52/port.c $(RVF)/rustvisor/rustvisor.c
PORT_ASM    := $(RVF)/portable/GCC/ARM_CR52/portASM.S $(RVF)/rustvisor/start.S

FIRST_C  := $(GUEST_SRCS) $(KERNEL_SRCS) $(PORT_SRCS)
ALL_C    := $(FIRST_C) $(GUEST_SRCS_LAST)
OBJS     := $(patsubst %.c,$(BUILD)/obj/%.o,$(notdir $(FIRST_C))) \
            $(patsubst %.S,$(BUILD)/obj/%.o,$(notdir $(PORT_ASM))) \
            $(patsubst %.c,$(BUILD)/obj/%.o,$(notdir $(GUEST_SRCS_LAST)))

vpath %.c $(sort $(dir $(ALL_C)))
vpath %.S $(sort $(dir $(PORT_ASM)))

$(BUILD)/$(GUEST).elf: $(OBJS) memory.ld $(RVF)/rustvisor/sections.ld $(MAKEFILES_READ)
	$(CC) $(LDFLAGS) -o $@ $(OBJS) $(LDLIBS)

$(BUILD)/obj/%.o: %.c FreeRTOSConfig.h | $(BUILD)/obj
	$(CC) $(CPPFLAGS) $(CFLAGS) -MMD -c -o $@ $<

$(BUILD)/obj/%.o: %.S FreeRTOSConfig.h | $(BUILD)/obj
	$(CC) $(CPPFLAGS) $(ASFLAGS) -MMD -c -o $@ $<

$(BUILD)/obj:
	mkdir -p $@

clean:
	rm -rf $(BUILD)

.PHONY: clean
-include $(OBJS:.o=.d)
