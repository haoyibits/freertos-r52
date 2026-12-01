# A Guest that sends CAN FD frames to itself on M_CAN_1, for Guest 0 on C0C0
# under rustvisor's `can` deployment (main.c).
#   make            build/freertos-can.elf
#   make clean

FREERTOS_R52 := ..
GUEST              := freertos-can
GUEST_SRCS         := main.c mcan.c

include $(FREERTOS_R52)/rustvisor.mk
