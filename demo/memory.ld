/* The demo's windows: Guest 0 on C0C0 in the rustvisor board deployment
 * (bsp-sr6p6 memory.rs: NVM 0x28010000-0x283BFFFF, RAM 0x60010000-
 * 0x6003FFFF). The first 64 bytes of RAM are the mailbox (main.c), so
 * `ram` starts after them. */
MEMORY {
    nvm (rx) : ORIGIN = 0x28010000 + IMAGE_OFFSET, LENGTH = 0x3B0000 - IMAGE_OFFSET
    ram (rw) : ORIGIN = 0x60010040, LENGTH = 0x30000 - 64
}
