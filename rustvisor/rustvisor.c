/*
 * The interrupt dispatch and the tick of a FreeRTOS Guest under rustvisor.
 *
 * The port (portable/GCC/ARM_CR52/portASM.S) acknowledges each interrupt at
 * ICC_IAR1, calls vApplicationIRQHandler, which saves the FPU registers and
 * calls vApplicationFPUSafeIRQHandler below, and then writes ICC_EOIR1.
 * Under the hypervisor these are the virtual CPU interface's registers: EL2
 * has already acknowledged the physical interrupt and put it in a list
 * register, and this end of interrupt deactivates the physical one too.
 */
#include <stddef.h>

#include "FreeRTOS.h"
#include "task.h"
#include "rustvisor.h"

#if ( configUSE_TASK_FPU_SUPPORT != 2 )
    #error freertos-r52 builds with the FPU (-mfpu=fpv5-sp-d16) and needs configUSE_TASK_FPU_SUPPORT 2
#endif

/* ICC_IAR1.INTID: bits [23:0]; 1020-1023 are special (spurious). */
#define rvIAR_INTID_MASK      0x00FFFFFFu
#define rvFIRST_SPECIAL_ID    1020u

static struct
{
    RvIrqHandler_t pxHandler;
    void * pvContext;
} xHandlers[ RV_MAX_INTID + 1u ];

/* Timer counts per tick, from CNTFRQ. */
static uint64_t ullTickPeriod;

int xRvSetIrqHandler( uint32_t ulIntId, RvIrqHandler_t pxHandler, void * pvContext )
{
    if( ( ulIntId > RV_MAX_INTID ) || ( ulIntId == RV_TICK_INTID ) )
    {
        return -1;
    }

    taskENTER_CRITICAL();
    xHandlers[ ulIntId ].pxHandler = pxHandler;
    xHandlers[ ulIntId ].pvContext = pvContext;
    taskEXIT_CRITICAL();
    return 0;
}

/* ---- the EL1 virtual timer -------------------------------------------- */

static inline uint32_t prvReadCNTFRQ( void )
{
    uint32_t ulValue;
    __asm volatile ( "MRC p15, 0, %0, c14, c0, 0" : "=r" ( ulValue ) ); /* CNTFRQ */
    return ulValue;
}

static inline uint64_t prvReadCNTVCT( void )
{
    uint32_t ulLow, ulHigh;
    __asm volatile ( "ISB\n MRRC p15, 1, %0, %1, c14" : "=r" ( ulLow ), "=r" ( ulHigh ) ); /* CNTVCT */
    return ( ( uint64_t ) ulHigh << 32 ) | ulLow;
}

static inline uint64_t prvReadCNTV_CVAL( void )
{
    uint32_t ulLow, ulHigh;
    __asm volatile ( "MRRC p15, 3, %0, %1, c14" : "=r" ( ulLow ), "=r" ( ulHigh ) ); /* CNTV_CVAL */
    return ( ( uint64_t ) ulHigh << 32 ) | ulLow;
}

static inline void prvWriteCNTV_CVAL( uint64_t ullValue )
{
    __asm volatile ( "MCRR p15, 3, %0, %1, c14\n ISB" :: "r" ( ( uint32_t ) ullValue ), "r" ( ( uint32_t ) ( ullValue >> 32 ) ) : "memory" );
}

static inline void prvWriteCNTV_CTL( uint32_t ulValue )
{
    __asm volatile ( "MCR p15, 0, %0, c14, c3, 1\n ISB" :: "r" ( ulValue ) : "memory" ); /* CNTV_CTL */
}

static inline void prvWriteIGRPEN1( uint32_t ulValue )
{
    __asm volatile ( "MCR p15, 0, %0, c12, c12, 7\n ISB" :: "r" ( ulValue ) : "memory" ); /* ICC_IGRPEN1 */
}

/* configSETUP_TICK_INTERRUPT(): called by xPortStartScheduler with IRQs
 * masked in the CPU. The timer compares against an absolute count (CVAL),
 * advanced by one period per tick, so a late tick does not shift the ones
 * after it. On SR6P6 the counter runs only once the hypervisor has started
 * the GST stretch, which it does before entering any Guest. */
void vRvSetupTickInterrupt( void )
{
    uint32_t ulFrequency = prvReadCNTFRQ();

    configASSERT( ulFrequency != 0u );
    ullTickPeriod = ulFrequency / configTICK_RATE_HZ;
    configASSERT( ullTickPeriod != 0u );

    prvWriteCNTV_CVAL( prvReadCNTVCT() + ullTickPeriod );
    prvWriteCNTV_CTL( 1u ); /* ENABLE = 1, IMASK = 0 */
    prvWriteIGRPEN1( 1u );  /* virtual Group 1 enabled at this CPU interface */
}

/* The tick: the next compare value first, so the timer's level output drops
 * before the port's end of interrupt; then the kernel's tick. */
static void prvTick( void )
{
    uint64_t ullNext = prvReadCNTV_CVAL() + ullTickPeriod;
    uint64_t ullNow = prvReadCNTVCT();

    /* Behind by more than a period (stopped at a breakpoint, say): resume
     * from now rather than raise a burst of ticks. */
    if( ullNext <= ullNow )
    {
        ullNext = ullNow + ullTickPeriod;
    }

    prvWriteCNTV_CVAL( ullNext );
    FreeRTOS_Tick_Handler();
}

/* ---- dispatch ---------------------------------------------------------- */

void vApplicationFPUSafeIRQHandler( uint32_t ulICCIAR )
{
    uint32_t ulIntId = ulICCIAR & rvIAR_INTID_MASK;

    if( ulIntId == RV_TICK_INTID )
    {
        prvTick();
    }
    else if( ulIntId < rvFIRST_SPECIAL_ID )
    {
        if( xHandlers[ ulIntId ].pxHandler != NULL )
        {
            xHandlers[ ulIntId ].pxHandler( ulIntId, xHandlers[ ulIntId ].pvContext );
        }
        else
        {
            vRvUnhandledInterrupt( ulIntId );
        }
    }
    else
    {
        /* Spurious: nothing to do; the port's EOIR write of 1020-1023 has no
         * effect (GICv3, ICC_EOIR1). */
    }
}

/* An interrupt with no handler: the deployment gives this Guest an INTID
 * its code does not expect. A Guest may define its own. */
__attribute__( ( weak ) ) void vRvUnhandledInterrupt( uint32_t ulIntId )
{
    ( void ) ulIntId;
    configASSERT( 0 );
}
