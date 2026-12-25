/* Slot 1 (C0C1): the windows bsp-sr6p6 memory.rs SLOT_WINDOWS gives this
 * core's Guest, NVM 0x28410000 and RAM 0x60410000. The first 64 bytes of RAM
 * are the mailbox (cangw.h), so `ram` starts after them; MAILBOX is a
 * symbol, so that rvdbg finds it by name. */
MEMORY {
    nvm (rx) : ORIGIN = 0x28410000 + IMAGE_OFFSET, LENGTH = 0x3B0000 - IMAGE_OFFSET
    ram (rw) : ORIGIN = 0x60410000 + 0x40, LENGTH = 0x30000 - 64
}

MAILBOX = 0x60410000;
