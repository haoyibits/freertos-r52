/* A FreeRTOS Guest that sends CAN FD frames to itself.
 *
 * M_CAN_1 of the SR6P6's CAN subsystem 0 runs in internal loopback: what it
 * sends it receives, and its Tx pin stays recessive, so nothing needs to be
 * wired. Nominal bit rate 500 kbit/s, data phase 2 Mbit/s with bit rate
 * switching, 64-byte frames, on the 40 MHz CAN_CLK0 the hypervisor turns
 * on when it grants the controller (rustvisor bsp-sr6p6 devices.rs).
 *
 * One task does two rounds of FRAMES frames each:
 *   1. polled: send one, poll Rx FIFO 0 until it arrives, compare;
 *   2. interrupt-driven: send one, wait for the notification the line 0
 *      handler (M_CAN_1, SPI 176, injected by EL2) gives, then compare.
 *
 * The deployment (rustvisor tests/boards/sr6p6-boot, feature `can`) gives
 * the Guest on C0C0 two windows: M_CAN_1's registers and M_CAN_1's 4 KiB
 * quarter of the message RAM; and its line 0 with the virtual timer.
 *
 * Mailbox at the start of the RAM window (0x60010000), in words:
 *
 *   0x00  magic 0x43414E30 ("CAN0"), written once both rounds passed
 *   0x04  progress: 1 main entered, 2 hypercall returned, 3 controller
 *         running, 4 polled round done, 5 interrupt round done
 *   0x08  ABI_VERSION r0 (status)
 *   0x0C  CREL: the M_CAN release (0x33081114 on SR6P6)
 *   0x10  polled frames received and matched
 *   0x14  interrupt-driven frames received and matched
 *   0x18  line 0 interrupts taken with RF0N set
 *   0x1C  ECR at the end: transmit and receive error counters
 *   0x20  PSR at the end: protocol status
 *   0x24  failure: 0 none; the line of a failed assertion; 0xF0000000 | n
 *         for hook n (1 stack overflow, 2 malloc failed); 0xCA000000 | n
 *         for CAN step n (CAN_FAIL_*), with the driver's result in bits
 *         [15:8] where there is one
 *   0x3C  built RESTART=1: CLEAN once the run found the whole mailbox 0,
 *         else DIRTY
 *
 * Built RESTART=1 (CAN_RESTART), for rustvisor's `restart-can` deployment,
 * whose VM restarts after a fault (rustvisor docs/archive/guest_lifecycle_plan.md,
 * roadmap L ③): each run first checks that the hypervisor cleared its
 * mailbox, and stops forever if not; once both rounds passed and the magic
 * is written, it reads the hypervisor's RAM, a fault that restarts the VM.
 * The hypervisor reset M_CAN_1 and cleared its RAM quarter in between, so
 * each run starts the controller from its reset state.
 */
#include <stdint.h>
#include <string.h>

#include "FreeRTOS.h"
#include "task.h"
#include "rustvisor.h"
#include "mcan.h"

#define MAILBOX         ( ( volatile uint32_t * ) 0x60010000u )
#define MAGIC           0x43414E30u
#define FRAMES          100u
#define FRAME_ID        0x123u
#define RX_TIMEOUT      pdMS_TO_TICKS( 20 )

/* M_CAN_1's line 0 (rustvisor bsp-sr6p6 devices.rs, CAN_SUB_0_M_CAN_1). */
#define CAN1_LINE0_INTID    176u

enum
{
    MB_MAGIC, MB_PROGRESS, MB_VERSION_R0, MB_CREL, MB_POLLED, MB_IRQ_FRAMES,
    MB_IRQS, MB_ECR, MB_PSR, MB_FAILURE, MB_RESTART = 15
};

#ifdef CAN_RESTART
#define CLEAN           0xC1EA0001u
#define DIRTY           0xD1D1D1D1u
/* EL2's RAM: no window of this Guest reaches it, so a read is a stage-2
 * fault, which the hypervisor answers with a restart. */
#define HYPERVISOR_RAM  ( ( volatile uint32_t * ) 0x60000000u )
#endif

enum
{
    CAN_FAIL_INIT = 1,      /* xMcanInit */
    CAN_FAIL_START,         /* xMcanStart */
    CAN_FAIL_SEND,          /* xMcanSend */
    CAN_FAIL_POLL_TIMEOUT,  /* polled: nothing arrived */
    CAN_FAIL_MISMATCH,      /* a frame came back different */
    CAN_FAIL_IRQ_TIMEOUT,   /* no interrupt, or nothing in the FIFO after it */
    CAN_FAIL_HANDLER        /* xRvSetIrqHandler */
};

/* CAN subsystem 0's message RAM at 0x7021C000; M_CAN_1's quarter is the
 * second 4 KiB (the windows the deployment gives this Guest). */
static const McanPort_t xCan1 =
{
    .uxRegs       = 0x70204000u,
    .uxRamBase    = 0x7021C000u,
    .ulPartOffset = 0x1000u,
    .ulPartSize   = 0x1000u,
};

/* CAN_CLK0 40 MHz. Nominal: prescaler 4, 10 MHz time quanta, 20 per bit
 * (1 + 15 + 4), sample point 80 %: 500 kbit/s. Data: prescaler 1, 40 MHz
 * time quanta, 20 per bit (1 + 15 + 4), 80 %: 2 Mbit/s. Fields hold n - 1. */
static const McanConfig_t xConfig =
{
    .xNominal          = { .usPrescaler = 3, .ucSeg1 = 14, .ucSeg2 = 3, .ucSjw = 3 },
    .xData             = { .usPrescaler = 0, .ucSeg1 = 14, .ucSeg2 = 3, .ucSjw = 3 },
    .xInternalLoopback = 1,
};

static TaskHandle_t xCanTask;

static void prvFail( uint32_t ulCode )
{
    MAILBOX[ MB_FAILURE ] = ulCode;
    __asm volatile ( "dsb" ::: "memory" );
    rv_stop();
}

static void prvCanFail( uint32_t ulStep, int xResult )
{
    prvFail( 0xCA000000u | ( ( ( uint32_t ) -xResult & 0xFFu ) << 8 ) | ulStep );
}

/* Frame n: its number in the first four bytes, then a pattern from it. */
static void prvMakeFrame( McanFrame_t * pxFrame, uint32_t ulNumber )
{
    pxFrame->ulId = FRAME_ID;
    pxFrame->ucLength = 64;
    pxFrame->ucBrs = 1;
    memcpy( pxFrame->aucData, &ulNumber, sizeof( ulNumber ) );

    for( uint32_t i = 4; i < 64u; i++ )
    {
        pxFrame->aucData[ i ] = ( uint8_t ) ( ulNumber * 7u + i );
    }
}

static int prvSame( const McanFrame_t * pxA, const McanFrame_t * pxB )
{
    return ( pxA->ulId == pxB->ulId ) && ( pxA->ucLength == pxB->ucLength ) &&
           ( pxA->ucBrs == pxB->ucBrs ) &&
           ( memcmp( pxA->aucData, pxB->aucData, pxA->ucLength ) == 0 );
}

/* Line 0: clear the flags (the line is level-sensitive and drops once no
 * enabled flag is set), count, and wake the task. */
static void prvCanInterrupt( uint32_t ulIntId, void * pvContext )
{
    BaseType_t xWoken = pdFALSE;

    ( void ) ulIntId;
    ( void ) pvContext;

    if( ( ulMcanTakeInterrupts( &xCan1 ) & MCAN_IR_RF0N ) != 0u )
    {
        MAILBOX[ MB_IRQS ]++;
        vTaskNotifyGiveFromISR( xCanTask, &xWoken );
    }

    portYIELD_FROM_ISR( xWoken );
}

static void prvSend( uint32_t ulNumber, McanFrame_t * pxSent )
{
    int xResult;

    prvMakeFrame( pxSent, ulNumber );
    xResult = xMcanSend( &xCan1, pxSent );

    if( xResult != MCAN_OK )
    {
        prvCanFail( CAN_FAIL_SEND, xResult );
    }
}

static void prvCanTask( void * pvParameters )
{
    McanFrame_t xSent, xReceived;
    int xResult;

    ( void ) pvParameters;

    xResult = xMcanInit( &xCan1, &xConfig );
    if( xResult != MCAN_OK )
    {
        prvCanFail( CAN_FAIL_INIT, xResult );
    }

    MAILBOX[ MB_CREL ] = ulMcanRelease( &xCan1 );

    xResult = xMcanStart( &xCan1 );
    if( xResult != MCAN_OK )
    {
        prvCanFail( CAN_FAIL_START, xResult );
    }

    MAILBOX[ MB_PROGRESS ] = 3;

    /* Round 1: polled. */
    for( uint32_t n = 1; n <= FRAMES; n++ )
    {
        TickType_t xStart = xTaskGetTickCount();

        prvSend( n, &xSent );

        while( xMcanReceive( &xCan1, &xReceived ) != MCAN_OK )
        {
            if( ( xTaskGetTickCount() - xStart ) > RX_TIMEOUT )
            {
                prvCanFail( CAN_FAIL_POLL_TIMEOUT, 0 );
            }

            taskYIELD();
        }

        if( !prvSame( &xSent, &xReceived ) )
        {
            prvCanFail( CAN_FAIL_MISMATCH, 0 );
        }

        MAILBOX[ MB_POLLED ] = n;
    }

    MAILBOX[ MB_PROGRESS ] = 4;

    /* Round 2: on the interrupt. */
    if( xRvSetIrqHandler( CAN1_LINE0_INTID, prvCanInterrupt, NULL ) != 0 )
    {
        prvCanFail( CAN_FAIL_HANDLER, 0 );
    }

    vMcanEnableRxInterrupt( &xCan1 );

    for( uint32_t n = 1; n <= FRAMES; n++ )
    {
        prvSend( n, &xSent );

        if( ( ulTaskNotifyTake( pdTRUE, RX_TIMEOUT ) == 0u ) ||
            ( xMcanReceive( &xCan1, &xReceived ) != MCAN_OK ) )
        {
            prvCanFail( CAN_FAIL_IRQ_TIMEOUT, 0 );
        }

        if( !prvSame( &xSent, &xReceived ) )
        {
            prvCanFail( CAN_FAIL_MISMATCH, 0 );
        }

        MAILBOX[ MB_IRQ_FRAMES ] = n;
    }

    MAILBOX[ MB_ECR ] = ulMcanErrorCounters( &xCan1 );
    MAILBOX[ MB_PSR ] = ulMcanProtocolStatus( &xCan1 );
    __asm volatile ( "dsb" ::: "memory" );
    MAILBOX[ MB_MAGIC ] = MAGIC;
    MAILBOX[ MB_PROGRESS ] = 5;

#ifdef CAN_RESTART
    __asm volatile ( "dsb" ::: "memory" );
    ( void ) *HYPERVISOR_RAM;
#endif

    for( ; ; )
    {
        vTaskDelay( portMAX_DELAY );
    }
}

int main( void )
{
#ifdef CAN_RESTART
    /* Before this run writes any of it. */
    uint32_t ulWritten = 0;

    for( uint32_t n = 0; n < 16u; n++ )
    {
        ulWritten |= MAILBOX[ n ];
    }

    MAILBOX[ MB_RESTART ] = ( ulWritten == 0u ) ? CLEAN : DIRTY;

    if( ulWritten != 0u )
    {
        rv_stop();
    }
#endif

    MAILBOX[ MB_PROGRESS ] = 1;

    RvHvcResult_t xVersion = xRvHvc( RV_FN_ABI_VERSION, 0, 0, 0 );
    MAILBOX[ MB_VERSION_R0 ] = xVersion.r0;
    MAILBOX[ MB_PROGRESS ] = 2;

    if( xTaskCreate( prvCanTask, "can", configMINIMAL_STACK_SIZE * 2, NULL, 2, &xCanTask ) != pdPASS )
    {
        prvFail( 0xF0000002u );
    }

    vTaskStartScheduler();

    /* Only if the idle task could not be created. */
    prvFail( 0xF0000002u );
}

void vAssertCalled( const char * pcFile, unsigned long ulLine )
{
    ( void ) pcFile;
    prvFail( ( uint32_t ) ulLine );
}

void vApplicationStackOverflowHook( TaskHandle_t xTask, char * pcTaskName )
{
    ( void ) xTask;
    ( void ) pcTaskName;
    prvFail( 0xF0000001u );
}

void vApplicationMallocFailedHook( void )
{
    prvFail( 0xF0000002u );
}
