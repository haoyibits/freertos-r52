/* Slot 0 (C0C0) built with CAN_XFER=dma: as ld/slot0, but `ram` ends
 * 4 KiB short of the window, at 0x6003F000. Those 4 KiB are the DMA buffer
 * the `can-gw-dma` deployment gives eDMA_0 (rustvisor tests/boards/
 * sr6p6-boot deployment.rs CAN_DMA_BUF): the NoC firewall admits eDMA_0 to
 * them and to no other RAM, so nothing the linker places may lie there. */
MEMORY {
    nvm (rx) : ORIGIN = 0x28010000 + IMAGE_OFFSET, LENGTH = 0x3B0000 - IMAGE_OFFSET
    ram (rw) : ORIGIN = 0x60010000 + 0x40, LENGTH = 0x30000 - 64 - 0x1000
}

MAILBOX = 0x60010000;
