/* Slot 2 (C1C0): the windows bsp-sr6p6 memory.rs SLOT_WINDOWS gives this
 * core's Guest, NVM 0x28810000 and RAM 0x60810000. The first 64 bytes of RAM
 * are the mailbox (cangw.h), so `ram` starts after them; MAILBOX is a
 * symbol, so that rvdbg finds it by name. */
MEMORY {
    nvm (rx) : ORIGIN = 0x28810000 + IMAGE_OFFSET, LENGTH = 0x1F0000 - IMAGE_OFFSET
    ram (rw) : ORIGIN = 0x60810000 + 0x40, LENGTH = 0x10000 - 64
}

MAILBOX = 0x60810000;
