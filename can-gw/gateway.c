/* The CAN gateway: slot 0, C0C0, VM0 (rustvisor docs/archive/can_gateway_plan.md §3).
 *
 * VM0 owns M_CAN_1, in internal loopback (500 kbit/s, 2 Mbit/s data phase
 * with bit rate switching, CAN_CLK0 40 MHz, as freertos-r52 can/), and a
 * channel to each Slave: SHM_0n out, SHM_n0 in (cangw.h). Two tasks move
 * the frames:
 *
 *   CanTx   woken by DB_10 or DB_20 (Slaves 1 and 2 ring after writing) and
 *           every tick (Slave 3 rings nothing): takes each request, a
 *           SocketCAN canfd_frame, checks its form and that the whitelist
 *           gives its ID to the VM of the channel it came on (the frame
 *           names no sender), and queues it in M_CAN_1's Tx queue, or
 *           answers an error frame (docs/archive/can_gateway_plan.md §3.2);
 *   CanRx   woken by M_CAN_1's line 0 (SPI 176): takes each frame from Rx
 *           FIFO 0 and writes it unchanged to the Slaves subscribed to its
 *           ID, then rings the doorbell of Slaves 1 and 2.
 *
 * Both tables are constants (cangw.c). M_CAN_1 runs its Tx buffers as a
 * queue, so of the frames waiting it sends the lowest ID first, as the bus
 * would if each Slave had its own controller (RM0496 §57.2.11.4).
 *
 * Built with CAN_XFER=dma (CAN_XFER_DMA, the `can-gw-dma` deployment), the
 * frames move by eDMA_0 through M_CAN_1's DMU instead (can/mcandma.h):
 * channel 16 copies each frame CanTx stages to the Tx queue, channel 17 each
 * frame of Rx FIFO 0 to the DMA buffer, and CanRx is woken by eDMA_0's done
 * line of channels 16-23 (SPI 38) instead of line 0. The buffer is the
 * deployment's, the top 4 KiB of this Guest's RAM window, which its
 * memory.ld (ld/slot0-dma) leaves out; eDMA_0's error line (SPI 35) stops
 * the Guest with ES in MB_GW_DMA_ES.
 *
 * Built with CAN_BUS=wire (CAN_BUS_WIRE, the `can-gw-wire` deployment, G-CAN
 * ⑨), the frames cross a real bus instead of M_CAN_1's internal loopback:
 * VM0 owns M_CAN_2 and M_CAN_3, whose transceivers the evaluation board
 * wires to each other (rustvisor bsp-sr6p6 pins.rs, which also says how the
 * hypervisor gives them their pads). CanTx queues on M_CAN_2's Tx queue,
 * M_CAN_3 acknowledges and receives, and CanRx is woken by M_CAN_3's line 0
 * (SPI 182). Both run the data phase with transmitter delay compensation.
 *
 * A third, lowest-priority task owns the FDX link (cli.c): it prints what
 * the other two post and answers `help`, `stat`, `stat clear`, `sub` (the
 * two tables), `auto <n>`, G-CAN ④'s measured run: quiet, it waits for GO in the start
 * word (MB_GO) and writes DONE once `n` auto echoes have come off the bus,
 * and `send <can> <id> <hex>`, a debugging aid: the gateway itself queues
 * one frame on the controller named (`can2` or `can3` with CAN_BUS=wire,
 * `can1` otherwise), exactly the bytes given, zero-padded to a CAN FD
 * length, with no whitelist and no stamp. On the wire the other controller
 * acknowledges it; CanRx takes what M_CAN_3 receives on its line 0 and,
 * every 10 ms, what M_CAN_2 receives (it has no interrupt in the
 * deployment), and routes both by the subscription table. Not in the DMA
 * build, whose Tx queue is fed by eDMA.
 * The Slaves' channels are touched by both CAN tasks, so each call on an
 * endpoint holds xIpcLock; a Tx queue is filled by CanTx and by `send`, so
 * each send holds xSendLock.
 */
#include <stdint.h>
#include <string.h>

#include "FreeRTOS.h"
#include "task.h"
#include "semphr.h"
#include "rustvisor.h"
#include "rustvisor_guest.h"

#include "cangw.h"
#include "demo_payload.h"
#include "cli.h"
#include "mcan.h"
#ifdef CAN_XFER_DMA
#include "mcandma.h"
#endif

#if defined( CAN_BUS_WIRE ) && defined( CAN_XFER_DMA )
#error "CAN_BUS=wire is with CAN_XFER=cpu: the DMA build moves frames through M_CAN_1's DMU"
#endif

#define EDMA0_ERROR_INTID   35u
#define EDMA0_DONE_16_23_INTID 38u
#define SLAVES              3u
/* How long a request waits for room in the Tx queue (four frames). */
#define TX_WAIT_TICKS       pdMS_TO_TICKS( 5 )
/* How long `auto` waits for GO, and then for its frames. */
#define AUTO_GO_TICKS       pdMS_TO_TICKS( 60000 )
#define AUTO_RUN_TICKS      pdMS_TO_TICKS( 10000 )

enum
{
    EV_GW_TX = 1,   /* ucA source VM, usId, ucLength */
    EV_GW_RX,       /* usId, ucA source VM, ucB delivered mask, ucC dropped mask */
    EV_GW_DENY,     /* ucA source VM, usId, ucB reason, ulValue denied count */
};

#ifdef CAN_BUS_WIRE
/* M_CAN_2 sends, M_CAN_3 receives; each has its quarter of the subsystem's
 * message RAM (rustvisor tests/boards/sr6p6-boot deployment.rs
 * CAN23_RAM_WINDOW). */
static const McanPort_t xCanTx =
{
    .uxRegs       = 0x70208000u,
    .uxRamBase    = 0x7021C000u,
    .ulPartOffset = 0x2000u,
    .ulPartSize   = 0x1000u,
};
static const McanPort_t xCanRx =
{
    .uxRegs       = 0x7020C000u,
    .uxRamBase    = 0x7021C000u,
    .ulPartOffset = 0x3000u,
    .ulPartSize   = 0x1000u,
};
#define CAN_RX_LINE0_INTID  182u
#define CAN_TX_NAME         "M_CAN_2"
#define CAN_RX_NAME         "M_CAN_3(SPI182)"
#define CAN_BUS_NAME        "M_CAN_2 -> M_CAN_3 on the wire"
/* What M_CAN_2 receives: frames `send can3` put on the bus. */
#define CAN_TX_RX_NAME      "M_CAN_2(poll)"
#else
/* M_CAN_1 sends and receives its own frames. */
static const McanPort_t xCanTx =
{
    .uxRegs       = 0x70204000u,
    .uxRamBase    = 0x7021C000u,
    .ulPartOffset = 0x1000u,
    .ulPartSize   = 0x1000u,
};
#define xCanRx              xCanTx
#define CAN_RX_LINE0_INTID  176u
#define CAN_TX_NAME         "M_CAN_1"
#define CAN_RX_NAME         "M_CAN_1(SPI176)"
#define CAN_BUS_NAME        "M_CAN_1 loopback"
#endif

#ifdef CAN_BUS_WIRE
#define CONSOLE_PORTS_HELP  "can2|can3"
#else
#define CONSOLE_PORTS_HELP  "can1"
#endif

#ifndef CAN_XFER_DMA
/* The controllers `send` may name. */
static const struct
{
    const char * pcArg;
    const char * pcName;
    const McanPort_t * pxPort;
} axConsolePorts[] =
{
#ifdef CAN_BUS_WIRE
    { "can2", "M_CAN_2", &xCanTx },
    { "can3", "M_CAN_3", &xCanRx },
#else
    { "can1", "M_CAN_1", &xCanTx },
#endif
};
#endif

#ifdef CAN_XFER_DMA
/* eDMA_0 channels 16 and 17 through DMAMUX_1_SYS_0 CHCFG0 and CHCFG1, fed
 * by DMU_1's Tx and Rx 0 requests (sources 12 and 14, the vendor's
 * edma_define.h); the slots are the first 144 bytes of the DMA buffer
 * (rustvisor tests/boards/sr6p6-boot deployment.rs CAN_DMA_BUF). */
static const McanDma_t xCan1Dma =
{
    .uxDmu       = 0x70204000u,
    .uxEdma      = 0x703CC000u,
    .uxDmamux    = 0x703DC200u,
    .ucTxChannel = 16u,
    .ucRxChannel = 17u,
    .ucTxSource  = 12u,
    .ucRxSource  = 14u,
    .uxTxSlot    = 0x6003F000u,
    .uxRxSlot    = 0x6003F080u,
};

#define prvCanSend( pxFrame )       xMcanDmaSend( &xCan1Dma, ( pxFrame ) )
#define prvCanReceive( pxFrame )    xMcanDmaReceive( &xCan1Dma, ( pxFrame ) )
#else
#define prvCanSend( pxFrame )       xMcanSend( &xCanTx, ( pxFrame ) )
#define prvCanReceive( pxFrame )    xMcanReceive( &xCanRx, ( pxFrame ) )
#endif

/* As can/main.c: nominal 500 kbit/s, data 2 Mbit/s, 80 % sample points.
 * On the wire the data phase's secondary sample point sits at that same 80
 * %, 16 CAN clock periods (DBRP 0, 1 + 15 time quanta) after the measured
 * transceiver delay. With CAN_DATA=500k the data phase takes the nominal
 * timing (DBRP 3, 20 time quanta of 4 CAN clock periods) and transmitter
 * delay compensation is off: with DBTP.TDC = 1, DBRP is limited to 0 or 1
 * (RM0496 §57.2.3.3), and a 2 us data bit needs no compensation for the
 * transceivers' 100 ns. (Set with TDC, both controllers stayed silent on
 * the board, 2026-12-11: no acknowledge, M_CAN_2 at TEC 128.) */
#ifdef CAN_DATA_500K
#define DATA_PRESCALER    3u
#define DATA_TDC_OFFSET   0u
#define DATA_RATE_NAME    "500k"
#else
#define DATA_PRESCALER    0u
#define DATA_TDC_OFFSET   16u
#define DATA_RATE_NAME    "2M"
#endif

/* CAN_RETRY=off: each frame is sent once, acknowledged or not (CCCR.DAR),
 * e.g. to see one frame per request on an oscilloscope while nothing
 * acknowledges. */
#ifdef CAN_ONE_SHOT
#define RETRY_NAME        ", one shot"
#else
#define RETRY_NAME        ""
#endif

static const McanConfig_t xConfig =
{
    .xNominal          = { .usPrescaler = 3, .ucSeg1 = 14, .ucSeg2 = 3, .ucSjw = 3 },
    .xData             = { .usPrescaler = DATA_PRESCALER, .ucSeg1 = 14, .ucSeg2 = 3, .ucSjw = 3 },
#ifdef CAN_BUS_WIRE
    .xInternalLoopback = 0,
    .ucTdcOffset       = DATA_TDC_OFFSET,
#else
    .xInternalLoopback = 1,
#endif
    .xTxQueue          = 1,
#ifdef CAN_ONE_SHOT
    .xOneShot          = 1,
#endif
};

/* Slave n (1-3): its channel, the region it reads and the doorbell that
 * wakes it. */
static const struct
{
    uintptr_t uxOut;    /* SHM_0n: this Guest writes, Slave n reads */
    uintptr_t uxIn;     /* SHM_n0 */
    uint32_t ulDoorbell;
    const char * pcIn;
} xSlaves[ SLAVES ] =
{
    { SHM_01, SHM_10, DB_01,   "SHM_10" },
    { SHM_02, SHM_20, DB_02,   "SHM_20" },
    { SHM_03, SHM_30, DB_NONE, "SHM_30" },
};

static rv_ipc_endpoint xEndpoints[ SLAVES ];
static SemaphoreHandle_t xIpcLock;
/* Held across one attempt to queue a frame: CanTx and `send` share
 * M_CAN_2's (or M_CAN_1's) Tx queue, and a send reads the put index and
 * then writes TXBAR. */
static SemaphoreHandle_t xSendLock;
/* Frames `send` queued: in `stat`, not in the mailbox. */
static uint32_t ulConsoleSent;
/* The receive task counts only compact auto echoes while GO is active.
 * The CLI resets the counter before announcing readiness. */
static volatile uint32_t ulAutoRx;
static TaskHandle_t xTxTask, xRxTask;
/* A ring of Slave n's doorbell answered BUSY: rung again by CanTx. */
static volatile uint32_t aulOwed[ SLAVES ];

/* ---- counters ----------------------------------------------------------- */

static void prvCount( uint32_t ulWord )
{
    MAILBOX[ ulWord ] = MAILBOX[ ulWord ] + 1u;
}

/* ---- the Slaves' channels ---------------------------------------------- */

static void prvRing( uint32_t ulSlave )
{
    uint32_t ulDoorbell = xSlaves[ ulSlave - 1u ].ulDoorbell;

    if( ulDoorbell == DB_NONE )
    {
        return;
    }

    if( rv_notify( ulDoorbell ) == RV_NOTIFY_BUSY )
    {
        /* The message is in the queue; CanTx rings again (docs/archive/can_gateway_plan.md §3.2). */
        aulOwed[ ulSlave - 1u ] = 1;
        prvCount( MB_GW_BUSY );
    }
    else
    {
        aulOwed[ ulSlave - 1u ] = 0;
    }
}

/* Writes `pxFrame` to Slave n's region and rings it. Returns 1 if written. */
static int prvDeliver( uint32_t ulSlave, const struct canfd_frame * pxFrame )
{
    int32_t lStatus;

    xSemaphoreTake( xIpcLock, portMAX_DELAY );
    lStatus = rv_ipc_send( &xEndpoints[ ulSlave - 1u ], ( const uint8_t * ) pxFrame, FRAME_HEADER + pxFrame->len );
    xSemaphoreGive( xIpcLock );

    if( lStatus != RV_IPC_OK )
    {
        /* Full (the Slave is not reading: stopped, or slow) or not
         * connected: dropped, never waited for (IPC-7). */
        prvCount( MB_GW_DROPPED );
        return 0;
    }

    prvCount( MB_GW_DELIVERED );
    prvRing( ulSlave );
    return 1;
}

/* ---- CanTx: requests to the bus ----------------------------------------- */

/* Answers a refused request with an error frame (docs/archive/can_gateway_plan.md §3.1). */
static void prvReject( uint32_t ulSlave, const struct canfd_frame * pxRequest, uint32_t ulReason )
{
    struct canfd_frame xReply = { .can_id = CAN_ERR_FLAG, .len = CAN_ERR_DLC };

    memcpy( &xReply.data[ 0 ], &pxRequest->can_id, 4 );
    xReply.data[ 4 ] = ( uint8_t ) ulReason;
    prvCount( MB_GW_DENIED );
    ( void ) prvDeliver( ulSlave, &xReply );

    UiEvent_t xEvent = {
        .ucKind = EV_GW_DENY, .ucA = ( uint8_t ) ulSlave, .ucB = ( uint8_t ) ulReason,
        .usId = ( uint16_t ) pxRequest->can_id, .ulValue = MAILBOX[ MB_GW_DENIED ],
    };
    vCliPost( &xEvent );
}

/* A request as docs/archive/can_gateway_plan.md §3.2 allows it: the slot holds exactly the frame, a
 * CAN FD data frame with an 11-bit ID and nothing reserved set. */
static int prvWellFormed( const struct canfd_frame * pxRequest, uint32_t ulLength )
{
    return ( ulLength >= FRAME_HEADER ) && ( pxRequest->len <= CANFD_MAX_DLEN ) &&
           ( ulLength == FRAME_HEADER + pxRequest->len ) &&
           ( ucCangwFdLength( pxRequest->len ) == pxRequest->len ) &&
           ( ( pxRequest->can_id & ~CAN_SFF_MASK ) == 0u ) &&
           ( ( pxRequest->flags & CANFD_FDF ) != 0u ) &&
           ( ( pxRequest->flags & ~( CANFD_FDF | CANFD_BRS ) ) == 0u ) &&
           ( pxRequest->__res0 == 0u ) && ( pxRequest->__res1 == 0u );
}

static void prvRequest( uint32_t ulSlave, const struct canfd_frame * pxRequest, uint32_t ulLength )
{
    /* 1. The form. */
    if( !prvWellFormed( pxRequest, ulLength ) )
    {
        prvReject( ulSlave, pxRequest, REJECT_LENGTH );
        return;
    }

    /* 2. The whitelist: the sender is the channel, not anything the frame
     * says. */
    if( ulCangwSender( pxRequest->can_id ) != ulSlave )
    {
        prvReject( ulSlave, pxRequest, REJECT_ACL );
        return;
    }

    /* 3. The Tx queue, which sends the lowest waiting ID first. */
    McanFrame_t xFrame = {
        .ulId = pxRequest->can_id,
        .ucLength = pxRequest->len,
        .ucBrs = ( pxRequest->flags & CANFD_BRS ) != 0u,
    };
    memcpy( xFrame.aucData, pxRequest->data, pxRequest->len );

    TickType_t xStart = xTaskGetTickCount();

    for( ; ; )
    {
        xSemaphoreTake( xSendLock, portMAX_DELAY );
        int xSent = prvCanSend( &xFrame );
        xSemaphoreGive( xSendLock );

        if( xSent != MCAN_ERR_FULL )
        {
            break;
        }

        if( ( xTaskGetTickCount() - xStart ) > TX_WAIT_TICKS )
        {
            prvReject( ulSlave, pxRequest, REJECT_BUS );
            return;
        }

        vTaskDelay( 1 );
    }

    prvCount( MB_GW_TX );

    UiEvent_t xEvent = {
        .ucKind = EV_GW_TX, .ucA = ( uint8_t ) ulSlave,
        .usId = ( uint16_t ) xFrame.ulId, .ucLength = xFrame.ucLength,
    };
    vCliPost( &xEvent );
}

static void prvDoorbellInterrupt( uint32_t ulIntId, void * pvContext )
{
    BaseType_t xWoken = pdFALSE;

    ( void ) ulIntId;
    ( void ) pvContext;
    prvCount( MB_GW_DOORBELLS );
    vTaskNotifyGiveFromISR( xTxTask, &xWoken );
    portYIELD_FROM_ISR( xWoken );
}

#ifndef CAN_XFER_DMA
static void prvCanInterrupt( uint32_t ulIntId, void * pvContext )
{
    BaseType_t xWoken = pdFALSE;

    ( void ) ulIntId;
    ( void ) pvContext;

    /* Clear before the end of interrupt: line 0 is level-sensitive. */
    if( ( ulMcanTakeInterrupts( &xCanRx ) & MCAN_IR_RF0N ) != 0u )
    {
        prvCount( MB_GW_CAN_IRQS );
        vTaskNotifyGiveFromISR( xRxTask, &xWoken );
    }

    portYIELD_FROM_ISR( xWoken );
}
#endif

#ifdef CAN_XFER_DMA
/* Channel 17 brought a frame into the buffer. */
static void prvDmaDoneInterrupt( uint32_t ulIntId, void * pvContext )
{
    BaseType_t xWoken = pdFALSE;

    ( void ) ulIntId;
    ( void ) pvContext;

    /* Clear before the end of interrupt: the line is level-sensitive. */
    if( xMcanDmaTakeInterrupt( &xCan1Dma ) )
    {
        prvCount( MB_GW_CAN_IRQS );
        vTaskNotifyGiveFromISR( xRxTask, &xWoken );
    }

    portYIELD_FROM_ISR( xWoken );
}

/* A transfer error: nothing here recovers from one. */
static void prvDmaErrorInterrupt( uint32_t ulIntId, void * pvContext )
{
    ( void ) ulIntId;
    ( void ) pvContext;
    MAILBOX[ MB_GW_DMA_ES ] = ulMcanDmaErrorStatus( &xCan1Dma );
    vCangwFail( 0xDA000001u );
}
#endif

static void prvRxTask( void * pvParameters );

static void prvSetup( void )
{
    int xResult = xMcanInit( &xCanTx, &xConfig );

    if( xResult != MCAN_OK )
    {
        vCangwFail( 0xCA000001u | ( ( ( uint32_t ) -xResult & 0xFFu ) << 8 ) );
    }

#ifdef CAN_BUS_WIRE
    xResult = xMcanInit( &xCanRx, &xConfig );
    if( xResult != MCAN_OK )
    {
        vCangwFail( 0xCA000003u | ( ( ( uint32_t ) -xResult & 0xFFu ) << 8 ) );
    }

    /* The receiver first: it is on the bus, to acknowledge, before the
     * sender sends. */
    xResult = xMcanStart( &xCanRx );
    if( xResult != MCAN_OK )
    {
        vCangwFail( 0xCA000004u | ( ( ( uint32_t ) -xResult & 0xFFu ) << 8 ) );
    }
#endif

    MAILBOX[ MB_GW_CREL ] = ulMcanRelease( &xCanTx );

    xResult = xMcanStart( &xCanTx );
    if( xResult != MCAN_OK )
    {
        vCangwFail( 0xCA000002u | ( ( ( uint32_t ) -xResult & 0xFFu ) << 8 ) );
    }

#ifdef CAN_XFER_DMA
    xResult = xMcanDmaInit( &xCan1Dma );
    if( xResult != MCAN_OK )
    {
        vCangwFail( 0xDA000002u | ( ( ( uint32_t ) -xResult & 0xFFu ) << 8 ) );
    }
#endif

    const rv_ipc_queue xQueue = { .slots = QUEUE_SLOTS, .slot_words = QUEUE_WORDS };

    for( uint32_t i = 0; i < SLAVES; i++ )
    {
        if( rv_ipc_open( &xEndpoints[ i ], ( uint32_t * ) xSlaves[ i ].uxOut, SHM_SIZE,
                         ( const uint32_t * ) xSlaves[ i ].uxIn, SHM_SIZE, xQueue, xQueue ) != RV_IPC_OK )
        {
            vCangwFail( 0x1B000000u | i );
        }
    }

    if( ( xTaskCreate( prvRxTask, "CanRx", configMINIMAL_STACK_SIZE * 2, NULL, 4, &xRxTask ) != pdPASS ) ||
#ifdef CAN_XFER_DMA
        ( xRvSetIrqHandler( EDMA0_DONE_16_23_INTID, prvDmaDoneInterrupt, NULL ) != 0 ) ||
        ( xRvSetIrqHandler( EDMA0_ERROR_INTID, prvDmaErrorInterrupt, NULL ) != 0 ) ||
#else
        ( xRvSetIrqHandler( CAN_RX_LINE0_INTID, prvCanInterrupt, NULL ) != 0 ) ||
#endif
        ( xRvSetIrqHandler( DB_10_IRQ, prvDoorbellInterrupt, NULL ) != 0 ) ||
        ( xRvSetIrqHandler( DB_20_IRQ, prvDoorbellInterrupt, NULL ) != 0 ) )
    {
        vCangwFail( 0xF0000004u );
    }

#ifndef CAN_XFER_DMA
    vMcanEnableRxInterrupt( &xCanRx );
#endif
    MAILBOX[ MB_PROGRESS ] = PROGRESS_OPEN;
    __asm volatile ( "dsb" ::: "memory" );
    MAILBOX[ MB_MAGIC ] = MAGIC | 0u;
}

static void prvTxTask( void * pvParameters )
{
    ( void ) pvParameters;
    prvSetup();

    uint32_t ulFirst = 0;
    for( ; ; )
    {
        /* A doorbell or the next tick. Take one request per Slave per
         * round, at most one queue depth per wake. A producer can refill
         * its slots while we run. Never wait for its queue to empty. */
        ( void ) ulTaskNotifyTake( pdTRUE, 1 );
        for( uint32_t i = 0; i < SLAVES; i++ )
        {
            if( aulOwed[ i ] != 0u )
            {
                prvRing( i + 1u );
            }
        }

        for( uint32_t round = 0; round < QUEUE_SLOTS; round++ )
        {
            int xProgress = 0;

            for( uint32_t n = 0; n < SLAVES; n++ )
            {
                uint32_t i = ( ulFirst + n ) % SLAVES;
                /* Even a short malformed request has a defined ID. */
                struct canfd_frame xRequest = { .can_id = 0 };
                uint32_t ulLength = 0;

                xSemaphoreTake( xIpcLock, portMAX_DELAY );
                int32_t lStatus = rv_ipc_recv( &xEndpoints[ i ], ( uint8_t * ) &xRequest,
                                               sizeof( xRequest ), &ulLength );
                xSemaphoreGive( xIpcLock );

                if( lStatus == RV_IPC_OK )
                {
                    xProgress = 1;
                    prvRequest( i + 1u, &xRequest, ulLength );
                }
            }

            if( !xProgress )
            {
                break;
            }
        }
        ulFirst = ( ulFirst + 1u ) % SLAVES;
    }
}

/* ---- CanRx: the bus to the Slaves --------------------------------------- */

/* Routes one frame off the bus to its subscribers; `ulPort` 0 is the
 * receiving controller (line 0), 1 M_CAN_2 (polled, CAN_BUS=wire). */
static void prvRoute( const McanFrame_t * pxFrame, uint32_t ulPort )
{
    /* The whitelist names the sender: CanTx puts frames on this bus only
     * under the sender's own IDs. `send` may use any ID; the line then
     * names the ID's owner, or none. */
    uint32_t ulSource = ulCangwSender( pxFrame->ulId );
    uint32_t ulMask = ulCangwSubscribers( pxFrame->ulId );
    uint32_t ulDelivered = 0, ulDropped = 0;

    prvCount( MB_GW_RX );
    if( ( MAILBOX[ MB_GO ] == GO_WORD ) && ( ulSource != 0u ) &&
        ( ulMask == SLAVE_BIT( ulSource ) ) && ( pxFrame->ucLength == DEMO_TRAILER ) &&
        ( memcmp( pxFrame->aucData, DEMO_TAG, 3 ) == 0 ) && ( pxFrame->aucData[ 3 ] != 0xFFu ) )
    {
        ulAutoRx++;
    }

    /* The frame as the bus carried it. */
    struct canfd_frame xOut = {
        .can_id = pxFrame->ulId,
        .len = pxFrame->ucLength,
        .flags = ( uint8_t ) ( CANFD_FDF | ( pxFrame->ucBrs ? CANFD_BRS : 0u ) |
                              ( pxFrame->ucEsi ? CANFD_ESI : 0u ) ),
    };
    memcpy( xOut.data, pxFrame->aucData, pxFrame->ucLength );

    for( uint32_t n = 1; n <= SLAVES; n++ )
    {
        if( ( ulMask & SLAVE_BIT( n ) ) != 0u )
        {
            if( prvDeliver( n, &xOut ) )
            {
                ulDelivered |= SLAVE_BIT( n );
            }
            else
            {
                ulDropped |= SLAVE_BIT( n );
            }
        }
    }

    UiEvent_t xEvent = {
        .ucKind = EV_GW_RX, .ucA = ( uint8_t ) ulSource, .ucB = ( uint8_t ) ulDelivered,
        .ucC = ( uint8_t ) ulDropped, .usId = ( uint16_t ) pxFrame->ulId, .ucLength = pxFrame->ucLength,
        .ulValue = ulPort,
    };
    uint32_t ulShown = pxFrame->ucLength < sizeof( xEvent.aucData ) ? pxFrame->ucLength : sizeof( xEvent.aucData );

    memcpy( xEvent.aucData, pxFrame->aucData, ulShown );
    vCliPost( &xEvent );
}

static void prvRxTask( void * pvParameters )
{
    ( void ) pvParameters;

    for( ; ; )
    {
        /* Line 0, or every 10 ms in case a frame came without it. */
        ( void ) ulTaskNotifyTake( pdTRUE, pdMS_TO_TICKS( 10 ) );

        McanFrame_t xFrame;
        int xStatus;

        while( ( xStatus = prvCanReceive( &xFrame ) ) != MCAN_ERR_EMPTY )
        {
            if( xStatus == MCAN_OK )
            {
                prvRoute( &xFrame, 0u );
            }
        }

#ifdef CAN_BUS_WIRE
        /* What `send can3` put on the bus. Only this task reads M_CAN_2's
         * Rx FIFO; CanTx and `send` touch only its Tx queue. */
        while( ( xStatus = xMcanReceive( &xCanTx, &xFrame ) ) != MCAN_ERR_EMPTY )
        {
            if( xStatus == MCAN_OK )
            {
                prvRoute( &xFrame, 1u );
            }
        }

        /* For the board check, which cannot read the controllers (their
         * slots are VM0's): the sender's error counters and status, each
         * time this task wakes. Reading PSR sets its LEC and DLEC to 7
         * (RM0496 §57.2.3.13), so they say nothing here; BO, EP, EW and
         * TDCV hold. */
        MAILBOX[ MB_GW_ECR ] = ulMcanErrorCounters( &xCanTx );
        MAILBOX[ MB_GW_TX_PSR ] = ulMcanProtocolStatus( &xCanTx );
#endif
    }
}

/* ---- the command line --------------------------------------------------- */

static const char * const apcReasons[] = { "?", "ACL", "LENGTH", "BUS" };

static void prvMask( Line_t * pxLine, uint32_t ulMask )
{
    for( uint32_t n = 1; n <= SLAVES; n++ )
    {
        if( ( ulMask & SLAVE_BIT( n ) ) != 0u )
        {
            vLineStr( pxLine, " VM" );
            vLineDec( pxLine, n );
        }
    }
}

static void prvShow( const UiEvent_t * pxEvent )
{
    Line_t xLine = { .n = 0 };

    switch( pxEvent->ucKind )
    {
        case EV_GW_TX:
            vLineStr( &xLine, "[GW-TX C0C0/VM0] <- " );
            vLineStr( &xLine, xSlaves[ pxEvent->ucA - 1u ].pcIn );
            vLineStr( &xLine, "(VM" );
            vLineDec( &xLine, pxEvent->ucA );
            vLineStr( &xLine, ") ACL=OK id=" );
            vLineHex( &xLine, pxEvent->usId );
            vLineStr( &xLine, " len=" );
            vLineDec( &xLine, pxEvent->ucLength );
            vLineStr( &xLine, " -> " CAN_TX_NAME " (FD+BRS)" );
            break;

        case EV_GW_RX:
#ifdef CAN_BUS_WIRE
            vLineStr( &xLine, pxEvent->ulValue == 0u ? "[GW-RX C0C0/VM0] <- " CAN_RX_NAME " id="
                                                     : "[GW-RX C0C0/VM0] <- " CAN_TX_RX_NAME " id=" );
#else
            vLineStr( &xLine, "[GW-RX C0C0/VM0] <- " CAN_RX_NAME " id=" );
#endif
            vLineHex( &xLine, pxEvent->usId );

            if( pxEvent->ucA != 0u )
            {
                vLineStr( &xLine, " from VM" );
                vLineDec( &xLine, pxEvent->ucA );
            }
            else
            {
                vLineStr( &xLine, " from no VM (not whitelisted)" );
            }

            vLineStr( &xLine, " len=" );
            vLineDec( &xLine, pxEvent->ucLength );
            vLineStr( &xLine, " data=" );
            vLineBytes( &xLine, pxEvent->aucData,
                        pxEvent->ucLength < sizeof( pxEvent->aucData ) ? pxEvent->ucLength : sizeof( pxEvent->aucData ) );

            if( pxEvent->ucLength > sizeof( pxEvent->aucData ) )
            {
                vLineStr( &xLine, ".." );
            }

            vLineStr( &xLine, " -> route" );
            prvMask( &xLine, pxEvent->ucB );

            if( ( pxEvent->ucB | pxEvent->ucC ) == 0u )
            {
                vLineStr( &xLine, " none (rx_unrouted)" );
            }

            if( pxEvent->ucC != 0u )
            {
                vLineStr( &xLine, "; dropped" );
                prvMask( &xLine, pxEvent->ucC );
            }

            break;

        case EV_GW_DENY:
            vLineStr( &xLine, "[GW-DENY C0C0/VM0] <- " );
            vLineStr( &xLine, xSlaves[ pxEvent->ucA - 1u ].pcIn );
            vLineStr( &xLine, "(VM" );
            vLineDec( &xLine, pxEvent->ucA );
            vLineStr( &xLine, ") DENIED id=" );
            vLineHex( &xLine, pxEvent->usId );
            vLineStr( &xLine, " " );
            vLineStr( &xLine, apcReasons[ pxEvent->ucB & 3u ] );

            if( pxEvent->ucB == REJECT_ACL )
            {
                vLineStr( &xLine, " (allowed" );

                for( uint32_t i = 0; i < ulCangwSenderCount; i++ )
                {
                    if( axCangwSenders[ i ].ucVm == pxEvent->ucA )
                    {
                        vLineStr( &xLine, " " );
                        vLineHex( &xLine, axCangwSenders[ i ].usFirst );
                        vLineStr( &xLine, ".." );
                        vLineHex( &xLine, axCangwSenders[ i ].usLast );
                    }
                }

                vLineStr( &xLine, ")" );
            }

            vLineStr( &xLine, ", denied_cnt=" );
            vLineDec( &xLine, pxEvent->ulValue );
            break;

        default:
            return;
    }

    vCliSend( &xLine );
}

static void prvStat( void )
{
    static const struct { const char * pcName; uint32_t ulWord; } axWords[] =
    {
        { "tx=", MB_GW_TX }, { " rx=", MB_GW_RX }, { " delivered=", MB_GW_DELIVERED },
        { " denied=", MB_GW_DENIED }, { " dropped=", MB_GW_DROPPED }, { " busy=", MB_GW_BUSY },
        { " doorbells=", MB_GW_DOORBELLS }, { " can_irqs=", MB_GW_CAN_IRQS },
    };
    Line_t xLine = { .n = 0 };

    MAILBOX[ MB_GW_ECR ] = ulMcanErrorCounters( &xCanTx );
    vLineStr( &xLine, "stat C0C0/VM0 gateway: " );

    for( uint32_t i = 0; i < sizeof( axWords ) / sizeof( axWords[ 0 ] ); i++ )
    {
        vLineStr( &xLine, axWords[ i ].pcName );
        vLineDec( &xLine, MAILBOX[ axWords[ i ].ulWord ] );
    }

    vLineStr( &xLine, " ecr=" );
    vLineHex( &xLine, MAILBOX[ MB_GW_ECR ] );
    vLineStr( &xLine, " psr=" );
    vLineHex( &xLine, ulMcanProtocolStatus( &xCanTx ) );
#ifdef CAN_BUS_WIRE
    vLineStr( &xLine, " rx_ecr=" );
    vLineHex( &xLine, ulMcanErrorCounters( &xCanRx ) );
    vLineStr( &xLine, " rx_psr=" );
    vLineHex( &xLine, ulMcanProtocolStatus( &xCanRx ) );
#endif
    vLineStr( &xLine, " console_sent=" );
    vLineDec( &xLine, ulConsoleSent );
    vLineStr( &xLine, " poll_ms=1 ticks=" );
    vLineDec( &xLine, xTaskGetTickCount() );
    vCliSend( &xLine );
}

/* `sub`: the two tables, one line each; they are constants (cangw.c). */
static void prvSub( void )
{
    Line_t xLine = { .n = 0 };

    vLineStr( &xLine, "whitelist:" );

    for( uint32_t i = 0; i < ulCangwSenderCount; i++ )
    {
        vLineStr( &xLine, " " );
        vLineHex( &xLine, axCangwSenders[ i ].usFirst );
        vLineStr( &xLine, ".." );
        vLineHex( &xLine, axCangwSenders[ i ].usLast );
        vLineStr( &xLine, "=VM" );
        vLineDec( &xLine, axCangwSenders[ i ].ucVm );
    }

    vCliSend( &xLine );
    xLine.n = 0;
    vLineStr( &xLine, "sub:" );

    for( uint32_t i = 0; i < ulCangwSubscriptionCount; i++ )
    {
        vLineStr( &xLine, " " );
        vLineHex( &xLine, axCangwSubscriptions[ i ].usId );
        vLineStr( &xLine, "->" );

        for( uint32_t n = 1; n <= SLAVES; n++ )
        {
            if( ( axCangwSubscriptions[ i ].ucSlaves & SLAVE_BIT( n ) ) != 0u )
            {
                vLineStr( &xLine, "VM" );
                vLineDec( &xLine, n );
            }
        }
    }

    vCliSend( &xLine );
}

/* `send <can> <id> <hex>`: one frame from the gateway itself, on the
 * controller named, as a debugging aid (the header says what it skips). */
static void prvConsoleSend( uint32_t argc, char * argv[] )
{
#ifdef CAN_XFER_DMA
    ( void ) argc;
    ( void ) argv;
    vCliSay( "error: send: not in the DMA build (eDMA feeds the Tx queue)" );
#else
    uint32_t ulId = 0, ulPort;
    uint8_t aucData[ 64 ] = { 0 };
    int32_t lLength = -1;

    for( ulPort = 0; ulPort < sizeof( axConsolePorts ) / sizeof( axConsolePorts[ 0 ] ); ulPort++ )
    {
        if( ( argc == 4u ) && ( strcmp( argv[ 1 ], axConsolePorts[ ulPort ].pcArg ) == 0 ) )
        {
            break;
        }
    }

    if( ( argc == 4u ) && ( xCliNumber( argv[ 2 ], &ulId ) == 0 ) )
    {
        lLength = lCliHexBytes( argv[ 3 ], aucData, sizeof( aucData ) );
    }

    if( ( ulPort == sizeof( axConsolePorts ) / sizeof( axConsolePorts[ 0 ] ) ) || ( lLength < 0 ) ||
        ( ulId > 0x7FFu ) )
    {
        vCliSay( "usage: send <" CONSOLE_PORTS_HELP "> <id up to 0x7FF> <hex, up to 64 bytes as digit pairs>" );
        return;
    }

    /* The rest of aucData is zero: the padding up to a CAN FD length. */
    McanFrame_t xFrame = {
        .ulId = ulId,
        .ucLength = ucCangwFdLength( ( uint32_t ) lLength ),
        .ucBrs = 1u,
    };
    memcpy( xFrame.aucData, aucData, xFrame.ucLength );

    const McanPort_t * pxPort = axConsolePorts[ ulPort ].pxPort;
    TickType_t xStart = xTaskGetTickCount();
    int xSent;

    for( ; ; )
    {
        xSemaphoreTake( xSendLock, portMAX_DELAY );
        xSent = xMcanSend( pxPort, &xFrame );
        xSemaphoreGive( xSendLock );

        if( ( xSent != MCAN_ERR_FULL ) || ( ( xTaskGetTickCount() - xStart ) > TX_WAIT_TICKS ) )
        {
            break;
        }

        vTaskDelay( 1 );
    }

    Line_t xLine = { .n = 0 };

    vLineStr( &xLine, "[GW-SEND C0C0/VM0] console id=" );
    vLineHex( &xLine, ulId );
    vLineStr( &xLine, " len=" );
    vLineDec( &xLine, xFrame.ucLength );
    vLineStr( &xLine, " data=" );
    vLineBytes( &xLine, xFrame.aucData, xFrame.ucLength );
    vLineStr( &xLine, " -> " );
    vLineStr( &xLine, axConsolePorts[ ulPort ].pcName );

    if( xSent == MCAN_OK )
    {
        ulConsoleSent++;
        vLineStr( &xLine, " (FD+BRS, no whitelist)" );
    }
    else
    {
        vLineStr( &xLine, xSent == MCAN_ERR_FULL ? " FAILED: Tx queue full" : " FAILED" );
    }

    vCliSend( &xLine );
#endif
}

/* `auto <n>`: answered before the run. The CAN tasks run as always; this
 * task only waits, without polling the command line or printing events. */
static void prvAuto( uint32_t ulCount )
{
    TickType_t xStart = xTaskGetTickCount();
    /* CanRx may run before this task sees GO. Arm before advertising
     * readiness, and retire any stale GO from a previous timeout. */
    ulUiQuiet = 1;
    MAILBOX[ MB_GO ] = 0;
    ulAutoRx = 0;
    vCliSay( "ok auto" );

    while( MAILBOX[ MB_GO ] != GO_WORD )
    {
        if( ( xTaskGetTickCount() - xStart ) > AUTO_GO_TICKS )
        {
            ulUiQuiet = 0;
            vCliSay( "error: auto: no GO within 60 s" );
            return;
        }

        vTaskDelay( 1 );
    }

    xStart = xTaskGetTickCount();

    while( ( ulAutoRx < ulCount ) &&
           ( ( xTaskGetTickCount() - xStart ) <= AUTO_RUN_TICKS ) )
    {
        vTaskDelay( pdMS_TO_TICKS( 5 ) );
    }

    uint32_t ulTaken = ulAutoRx;

    /* Leave a failed run disarmed. The debugger waits for DONE only. */
    MAILBOX[ MB_GO ] = ulTaken >= ulCount ? DONE_WORD : 0u;

    ulUiQuiet = 0;

    Line_t xLine = { .n = 0 };

    vLineStr( &xLine, ulTaken >= ulCount ? "[AUTO C0C0/VM0] done: rx=" : "[AUTO C0C0/VM0] timed out: rx=" );
    vLineDec( &xLine, ulTaken );
    vLineStr( &xLine, " of " );
    vLineDec( &xLine, ulCount );
    vCliSend( &xLine );
}

static void prvCommand( uint32_t argc, char * argv[] )
{
    uint32_t ulCount;

    if( strcmp( argv[ 0 ], "help" ) == 0 )
    {
        vCliSay( "gateway C0C0/VM0: help | stat [clear] | sub | auto <n> | send <" CONSOLE_PORTS_HELP "> <id> <hex>" );
    }
    else if( strcmp( argv[ 0 ], "stat" ) == 0 )
    {
        if( ( argc > 1u ) && ( strcmp( argv[ 1 ], "clear" ) == 0 ) )
        {
            for( uint32_t w = MB_GW_TX; w <= MB_GW_CAN_IRQS; w++ )
            {
                MAILBOX[ w ] = 0;
            }

            vCliSay( "ok stat clear" );
        }
        else
        {
            prvStat();
        }
    }
    else if( ( strcmp( argv[ 0 ], "sub" ) == 0 ) && ( argc == 1u ) )
    {
        prvSub();
    }
    else if( ( strcmp( argv[ 0 ], "auto" ) == 0 ) && ( argc == 2u ) &&
             ( xCliNumber( argv[ 1 ], &ulCount ) == 0 ) && ( ulCount >= 1u ) )
    {
        prvAuto( ulCount );
    }
    else if( strcmp( argv[ 0 ], "send" ) == 0 )
    {
        prvConsoleSend( argc, argv );
    }
    else
    {
        vCliSay( "error: unknown command (help)" );
    }
}

static void prvCliTask( void * pvParameters )
{
    ( void ) pvParameters;
    vCliOpen();
    vCliSay( "ready can-gw slot 0 C0C0/VM0 gateway (" CAN_BUS_NAME ", CAN FD 500k/" DATA_RATE_NAME RETRY_NAME ")" );

    for( ; ; )
    {
        UiEvent_t xEvent;

        while( xQueueReceive( xUiQueue, &xEvent, 0 ) == pdPASS )
        {
            prvShow( &xEvent );
        }

        ( void ) ulCliPoll( prvCommand );
        vTaskDelay( pdMS_TO_TICKS( 5 ) );
    }
}

int main( void )
{
    MAILBOX[ MB_PROGRESS ] = PROGRESS_MAIN;
    MAILBOX[ MB_VERSION_R0 ] = xRvHvc( RV_FN_ABI_VERSION, 0, 0, 0 ).r0;
    MAILBOX[ MB_PROGRESS ] = PROGRESS_HVC;

    vCliCreateQueue();
    xIpcLock = xSemaphoreCreateMutex();
    xSendLock = xSemaphoreCreateMutex();

    if( ( xIpcLock == NULL ) || ( xSendLock == NULL ) ||
        ( xTaskCreate( prvTxTask, "CanTx", configMINIMAL_STACK_SIZE * 2, NULL, 3, &xTxTask ) != pdPASS ) ||
        ( xTaskCreate( prvCliTask, "FdxCli", configMINIMAL_STACK_SIZE * 2, NULL, tskIDLE_PRIORITY + 1, NULL ) != pdPASS ) )
    {
        vCangwFail( 0xF0000002u );
    }

    vTaskStartScheduler();
    vCangwFail( 0xF0000002u );
}
