# A Guest that sends CAN FD frames to itself on M_CAN_1, for Guest 0 on C0C0
# under rustvisor's `can` deployment (main.c).
#   make            build/freertos-can.elf
#   make RESTART=1  build/restart/freertos-can.elf: for rustvisor's
#                   `restart-can` deployment (roadmap L ③), whose VM
#                   restarts: each run checks that its mailbox was cleared,
#                   and faults on purpose once both rounds passed
#   make clean

FREERTOS_R52 := ..
GUEST              := freertos-can
GUEST_SRCS         := main.c mcan.c

RESTART ?= 0
ifeq ($(filter $(RESTART),0 1),)
$(error RESTART must be 0 or 1)
endif
ifeq ($(RESTART),1)
BUILD    := build/restart
CPPFLAGS += -DCAN_RESTART
endif

include $(FREERTOS_R52)/rustvisor.mk
