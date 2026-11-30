/*
 * The start of a FreeRTOS Guest under rustvisor: the image header, the
 * entry and the EL1 vector table.
 *
 * EL2 checks the header at the first byte of the Guest's NVM window and
 * enters at its `entry` in Supervisor mode, A/I/F masked, with the Guest's
 * RAM window cleared (rustvisor abi/SPEC.md "Guest image header"). The
 * entry is A32 (bit 0 of `entry` clear): the FreeRTOS port's handlers are
 * A32, so exceptions are taken in A32 too (SCTLR.TE = 0) and the vector
 * table is A32. Code compiled as T32 is called through BLX as usual.
 *
 * Modes: Supervisor runs the start-up, main() until vTaskStartScheduler(),
 * and the body of every IRQ (the port switches to it to allow nesting);
 * IRQ mode only saves LR and SPSR; tasks run in System mode on their own
 * stacks.
 */
    .syntax unified
    .arm

    .set MODE_IRQ, 0x12
    .set MODE_SVC, 0x13

/* rustvisor abi/SPEC.md "Guest image header": magic "RVG0", version 1,
 * header size 16, entry, end of the image in NVM. */
    .section .image_header, "a"
    .word   0x30475652
    .hword  1
    .hword  16
    .word   _start
    .word   __image_end__

    .section .text.start, "ax"
    .globl  _start
    .type   _start, %function
_start:
    ldr     r0, =rv_vectors
    mcr     p15, 0, r0, c12, c0, 0      /* VBAR: own vectors first */

    /* SCTLR written in full (Cortex-R52 TRM 100026_0104, 4.3.92):
     *   TE      bit 30 = 0  EL1 exceptions enter in A32, the vectors' state
     *   RES1    [29:28], [23:22], [11], [4:3]
     *   EE      bit 25 = 0  little-endian exception entry
     *   UWXN, WXN       = 0
     *   nTWE, nTWI      = 1  EL0 WFE/WFI not trapped to EL1
     *   BR      bit 17 = 0  no background region (the MPU is off anyway)
     *   I, C            = 0  stage 1 Non-cacheable: caches stay off for now
     *   SED, ITD        = 0
     *   CP15BEN bit 5  = 1
     *   A       bit 1  = 0  no alignment checks
     *   M       bit 0  = 0  EL1 MPU off: stage 1 is the default memory map
     * This is the value rustvisor's Rust Guests write, with TE cleared. */
    ldr     r0, =0x30C50838
    mcr     p15, 0, r0, c1, c0, 0
    isb

    /* FPU: CPACR cp10/cp11 full access, then FPEXC.EN. The hypervisor's
     * HCPTR already lets the Guest use it. Every task carries an FPU
     * context (configUSE_TASK_FPU_SUPPORT 2), because the compiler may use
     * the FPU anywhere. */
    mrc     p15, 0, r0, c1, c0, 2
    orr     r0, r0, #(0xF << 20)
    mcr     p15, 0, r0, c1, c0, 2
    isb
    vmrs    r0, fpexc
    orr     r0, r0, #(1 << 30)
    vmsr    fpexc, r0

    /* Stacks: IRQ mode keeps two words per nested interrupt; Supervisor
     * mode takes the rest, at the top of the RAM window. */
    cps     #MODE_IRQ
    ldr     sp, =__irq_stack_top__
    cps     #MODE_SVC
    ldr     sp, =__svc_stack_top__

    ldr     r0, =__data_load__          /* .data from NVM to RAM */
    ldr     r1, =__data_start__
    ldr     r2, =__data_end__
1:  cmp     r1, r2
    ldrlo   r3, [r0], #4
    strlo   r3, [r1], #4
    blo     1b
    ldr     r1, =__bss_start__          /* .bss cleared */
    ldr     r2, =__bss_end__
    mov     r3, #0
2:  cmp     r1, r2
    strlo   r3, [r1], #4
    blo     2b

    bl      main                        /* starts the scheduler: never returns */
    b       rv_stop
    .ltorg

/* The EL1 vector table: SVC and IRQ go to the port; every other exception
 * stops in rv_stop with r0 = the vector's offset, where a debugger sees it. */
    .section .text.vectors, "ax"
    .balign 32
    .globl  rv_vectors
rv_vectors:
    b       rv_vector_reset
    b       rv_vector_undef
    ldr     pc, =FreeRTOS_SWI_Handler
    b       rv_vector_pabort
    b       rv_vector_dabort
    b       rv_vector_unused
    ldr     pc, =FreeRTOS_IRQ_Handler
    b       rv_vector_fiq
    .ltorg

rv_vector_reset:  mov r0, #0x00
                  b   rv_stop
rv_vector_undef:  mov r0, #0x04
                  b   rv_stop
rv_vector_pabort: mov r0, #0x0C
                  b   rv_stop
rv_vector_dabort: mov r0, #0x10
                  b   rv_stop
rv_vector_unused: mov r0, #0x14
                  b   rv_stop
rv_vector_fiq:    mov r0, #0x1C
                  b   rv_stop

    .globl  rv_stop
    .type   rv_stop, %function
rv_stop:
    cpsid   aif
1:  wfi
    b       1b
