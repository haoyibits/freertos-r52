/* The sections of a FreeRTOS Guest under rustvisor.
 *
 * The Guest's own memory.ld (found on the linker's search path, the Guest's
 * directory) defines the regions `nvm` and `ram`: its NVM and RAM windows
 * in the hypervisor's deployment. Code and constants run in place from
 * `nvm`, which starts with the image header EL2 checks (rustvisor
 * abi/SPEC.md "Guest image header"); .data, .bss, the FreeRTOS heap (in
 * .bss, heap_4) and the start-up stacks are in `ram`. start.S copies .data
 * and clears .uncached and .bss.
 *
 * `ram` is two parts. First .uncached: memory that another master reads or
 * writes behind this core's back, today guest-capi's FDX link (its section
 * .bss.rustvisor_fdx, which the debugger reads and writes). Then the rest,
 * [__cached_start__, __cached_end__), which only this core uses. Built with
 * caches on (RV_GUEST_CACHE, start.S) the second part is the one region the
 * EL1 MPU makes cacheable; everything else, .uncached and whatever the
 * Guest's memory.ld leaves outside `ram` (a mailbox, a DMA buffer)
 * included, keeps the default memory map's Non-cacheable attributes. Both
 * parts start and end on the MPU's 64-byte granule.
 */

INCLUDE memory.ld

ENTRY(_start)

/* The IRQ-mode stack keeps LR and SPSR per nested interrupt; the
 * Supervisor-mode stack runs main() before the scheduler and the body of
 * every interrupt. Task stacks come from the FreeRTOS heap. */
PROVIDE(RV_IRQ_STACK_SIZE = 0x100);
PROVIDE(RV_SVC_STACK_SIZE = 0x1000);

SECTIONS {
    .image_header : {
        KEEP(*(.image_header))          /* the first 16 bytes of the window */
    } > nvm

    .text : {
        KEEP(*(.text.start))
        . = ALIGN(32);
        KEEP(*(.text.vectors))          /* VBAR needs 32-byte alignment */
        *(.text .text.*)
    } > nvm

    .rodata : {
        *(.rodata .rodata.*)
    } > nvm

    /* Memory others reach, never cached: first in `ram`, so that it ends
     * where the cached part begins. */
    .uncached (NOLOAD) : ALIGN(64) {
        __uncached_start__ = .;
        *(.bss.rustvisor_fdx)
        . = ALIGN(64);
        __uncached_end__ = .;
    } > ram

    .data : ALIGN(64) {
        __cached_start__ = .;
        __data_start__ = .;
        *(.data .data.*)
        . = ALIGN(8);
        __data_end__ = .;
    } > ram AT> nvm
    __data_load__ = LOADADDR(.data);

    .bss (NOLOAD) : ALIGN(8) {
        __bss_start__ = .;
        *(.bss .bss.*)
        *(COMMON)
        . = ALIGN(8);
        __bss_end__ = .;
    } > ram

    /* The header's `end`: past the last byte that is flashed. */
    __image_end__ = LOADADDR(.data) + SIZEOF(.data);

    /* Full descending stacks at the top of the RAM window. */
    __svc_stack_top__ = ORIGIN(ram) + LENGTH(ram);
    __irq_stack_top__ = __svc_stack_top__ - RV_SVC_STACK_SIZE;
    __stacks_bottom__ = __irq_stack_top__ - RV_IRQ_STACK_SIZE;

    /* The cached part runs to the top of `ram`; the MPU's limit register
     * holds the start of its last 64-byte granule. */
    __cached_end__ = ORIGIN(ram) + LENGTH(ram);
    __cached_limit__ = __cached_end__ - 64;

    /DISCARD/ : { *(.ARM.exidx*) *(.comment) }

    ASSERT(ADDR(.image_header) == ORIGIN(nvm), "the image header must be first in the NVM window")
    ASSERT(SIZEOF(.image_header) == 16, "the image header is 16 bytes")
    ASSERT(__bss_end__ <= __stacks_bottom__, "the RAM window is too small for .data, .bss and the stacks")
    ASSERT(ADDR(.uncached) == ORIGIN(ram), ".uncached must be first in ram")
    ASSERT(__cached_start__ == __uncached_end__, "the cached part must begin where .uncached ends")
    ASSERT(__cached_start__ % 64 == 0 && __cached_end__ % 64 == 0, "the cached part must be in whole 64-byte granules")
}
