/*
 * What a FreeRTOS Guest under rustvisor gets from this repository besides
 * the kernel: interrupt handlers by INTID, the tick on the EL1 virtual timer
 * and the hypercall instruction.
 *
 * The Guest never touches the GIC Distributor or Redistributor. Which
 * interrupts reach it, their priority and trigger are the hypervisor's
 * deployment; the Guest only acknowledges and ends them at its CPU
 * interface. See README "Using it in a Guest".
 */
#ifndef RUSTVISOR_H
#define RUSTVISOR_H

#include <stdint.h>

/* The EL1 virtual timer's interrupt, the FreeRTOS tick (Arm: PPI 27). The
 * deployment must give it to the core this Guest runs on, at a priority
 * numerically at or above configMAX_API_CALL_INTERRUPT_PRIORITY << 3. */
#define RV_TICK_INTID    27u

/* The largest INTID a handler can be set for: rustvisor hands a Guest
 * SGIs, PPIs, SPIs and virtual-only INTIDs below 1020. */
#define RV_MAX_INTID     1019u

typedef void ( * RvIrqHandler_t )( uint32_t ulIntId, void * pvContext );

/* Calls `handler` for each interrupt `intid` taken, with interrupts still
 * masked in the CPU and the priority not yet dropped. Returns 0, or -1 if
 * `intid` is out of range or is the tick's. Not for use from an interrupt. */
int xRvSetIrqHandler( uint32_t ulIntId, RvIrqHandler_t pxHandler, void * pvContext );

/* Called for an interrupt that has no handler. The default asserts; a weak
 * symbol, so a Guest may define its own. */
void vRvUnhandledInterrupt( uint32_t ulIntId );

/* The tick's setup, for FreeRTOSConfig.h:
 *   #define configSETUP_TICK_INTERRUPT()    vRvSetupTickInterrupt()
 * It programs the virtual timer at configTICK_RATE_HZ from CNTFRQ and
 * enables virtual Group 1 at the CPU interface. */
void vRvSetupTickInterrupt( void );

/* The four result registers of one hypercall (rustvisor abi/SPEC.md
 * "Registers": r0 is the status). */
typedef struct
{
    uint32_t r0, r1, r2, r3;
} RvHvcResult_t;

/* `hvc #0` with r0 = function, r1-r3 = arguments (abi/SPEC.md). */
static inline RvHvcResult_t xRvHvc( uint32_t ulFunction, uint32_t ulA1, uint32_t ulA2, uint32_t ulA3 )
{
    register uint32_t r0 __asm__( "r0" ) = ulFunction;
    register uint32_t r1 __asm__( "r1" ) = ulA1;
    register uint32_t r2 __asm__( "r2" ) = ulA2;
    register uint32_t r3 __asm__( "r3" ) = ulA3;

    __asm__ volatile ( "hvc #0" : "+r" ( r0 ), "+r" ( r1 ), "+r" ( r2 ), "+r" ( r3 ) : : "memory" );

    RvHvcResult_t xResult = { r0, r1, r2, r3 };
    return xResult;
}

/* abi/SPEC.md "Function numbers": ABI_VERSION, module 0, function 0. */
#define RV_FN_ABI_VERSION    0x00000000u

/* Stops the Guest where a debugger sees it, interrupts masked (start.S). A
 * weak symbol, so a Guest may define its own: every EL1 exception the port does
 * not handle ends in it, in the exception's mode and in A32 state. */
void rv_stop( void ) __attribute__( ( noreturn ) );

#endif /* RUSTVISOR_H */
