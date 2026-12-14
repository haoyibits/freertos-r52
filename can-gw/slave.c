/* A Slave of the CAN gateway: slots 1-3 (rustvisor docs/archive/can_gateway_plan.md §2.1, §5).
 *
 * One source for all three; SLOT (1, 2 or 3, from the Makefile) picks the
 * channel and how the Slave learns of a message:
 *
 *   SLOT 1  C0C1  VM1  rings DB_10, woken by DB_01 (vIRQ 544): an SGI in
 *                      cluster 0
 *   SLOT 2  C1C0  VM2  rings DB_20, woken by DB_02 (vIRQ 546): the IBCM
 *                      across clusters
 *   SLOT 3  C1C1  VM3  rings nothing, polls SHM_03 every POLL_MS
 *
 * The code is otherwise the same: same-cluster and cross-cluster
 * doorbells look alike to a Guest.
 *
 * Every message, both ways, is a SocketCAN canfd_frame (cangw.h). At start
 * it tests itself once, recorded in the mailbox: a frame under its echo ID
 * must come back, and a frame under another VM's echo ID must be refused
 * by the gateway with an error frame. Both IDs come from the deployment's
 * subscription table, as `send-to`'s do (cangw.c). Then the command line
 * (`help`): send, send-to, burst, stat, fault, and auto, G-CAN ④'s
 * measured run: quiet, it waits for GO in the start word (MB_GO), sends
 * `n` frames under its echo ID one at a time, each after the last one came
 * back, and writes DONE.
 *
 * Timed frames carry a demo trailer (demo_payload.h). Raw frames retain
 * every data byte and have no end-to-end time. Timing needs the
 * cores' counters aligned: against the ETM's clock they agree to within
 * 0.16 us on C0C1, C1C0 and C1C1 (rustvisor docs/archive/can_gateway_plan.md §7, G-CAN ④).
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

#if ( SLOT == 1 )
    #define CORE        "C0C1"
    #define TX_REGION   SHM_10
    #define RX_REGION   SHM_01
    #define RX_NAME     "SHM_01"
    #define TX_NAME     "SHM_10"
    #define RING        DB_10
    #define RX_IRQ      DB_01_IRQ
    #define BAD_DB      DB_01   /* the gateway's: VM1 may not ring it */
#elif ( SLOT == 2 )
    #define CORE        "C1C0"
    #define TX_REGION   SHM_20
    #define RX_REGION   SHM_02
    #define RX_NAME     "SHM_02"
    #define TX_NAME     "SHM_20"
    #define RING        DB_20
    #define RX_IRQ      DB_02_IRQ
    #define BAD_DB      DB_02
#elif ( SLOT == 3 )
    #define CORE        "C1C1"
    #define TX_REGION   SHM_30
    #define RX_REGION   SHM_03
    #define RX_NAME     "SHM_03"
    #define TX_NAME     "SHM_30"
    #define RING        DB_NONE
    #define BAD_DB      DB_10   /* VM1's */
#else
    #error SLOT must be 1, 2 or 3 for a Slave
#endif

#define VM              SLOT
#define POLL_MS         5u
/* How long the self-test waits for each answer. */
#define SELFTEST_TICKS  pdMS_TO_TICKS( 1000 )
/* How long `auto` waits for each echo, and for GO. */
#define AUTO_ECHO_TICKS pdMS_TO_TICKS( 50 )
#define AUTO_GO_TICKS   pdMS_TO_TICKS( 60000 )
#define AUTO_MAX        255u
/* Long commands use the full data area without timing. */
#define USER_MAX        CANFD_MAX_DLEN
/* The Slaves other than this one. */
#define OTHERS          ( ALL_SLAVES & ~SLAVE_BIT( VM ) )

enum
{
    EV_RX = 1,      /* ucA ID owner, ucB timed, usId, ucLength, ulValue e2e ticks */
    EV_REJECT,      /* ulValue the refused can_id, ucB reason */
};

/* The self-test's wait: 1 for the echo, 2 for the reject. */
enum { WAIT_ECHO = 1, WAIT_REJECT = 2 };

static rv_ipc_endpoint xEndpoint;
static SemaphoreHandle_t xIpcLock;
static TaskHandle_t xRxTask, xCliTask;
static volatile uint32_t ulOwed;
/* Frames this Slave has tried to send: the `seq` it prints. Not in the
 * frame; guest-ipc numbers the messages itself. */
static uint32_t ulSent;
/* The self-test's and auto's: what they wait for, and the stamp of the last
 * frame sent, set before the frame is published so that an echo that comes
 * back at once is still recognised. */
static volatile uint32_t ulWaiting, ulEchoStamp;
static uint32_t ulFrequency;

static void prvCount( uint32_t ulWord )
{
    MAILBOX[ ulWord ] = MAILBOX[ ulWord ] + 1u;
}

/* ---- sending ------------------------------------------------------------ */

static void prvRing( void )
{
#if ( SLOT != 3 )
    if( rv_notify( RING ) == RV_NOTIFY_BUSY )
    {
        /* The message is queued; the receive task rings again. */
        ulOwed = 1;
        prvCount( MB_SL_BUSY );
    }
    else
    {
        ulOwed = 0;
    }
#endif
}

/* A timed echo contains a one-byte round number. Stamp immediately before
 * publishing, after taking the endpoint lock. */
static int32_t prvSend( uint32_t ulId, const uint8_t * pucData, uint32_t ulLength, int xEcho )
{
    struct canfd_frame xFrame = { .can_id = ulId, .flags = CANFD_FDF | CANFD_BRS };
    int32_t lStatus;

    int xTimed = xDemoEncode( &xFrame, pucData, ulLength, xEcho );
    xSemaphoreTake( xIpcLock, portMAX_DELAY );
    ++ulSent;
    if( xTimed )
    {
        uint32_t ulStamp = ( uint32_t ) ullCangwNow();
        memcpy( &xFrame.data[ xFrame.len - STAMP_BYTES ], &ulStamp, STAMP_BYTES );
        if( xEcho )
        {
            ulEchoStamp = ulStamp;
        }
    }
    lStatus = rv_ipc_send( &xEndpoint, ( const uint8_t * ) &xFrame, FRAME_HEADER + xFrame.len );
    xSemaphoreGive( xIpcLock );

    if( lStatus == RV_IPC_OK )
    {
        prvCount( MB_SL_SENT );
        prvRing();
    }

    return lStatus;
}

/* ---- receiving ---------------------------------------------------------- */

#if ( SLOT != 3 )
static void prvDoorbellInterrupt( uint32_t ulIntId, void * pvContext )
{
    BaseType_t xWoken = pdFALSE;

    ( void ) ulIntId;
    ( void ) pvContext;
    prvCount( MB_SL_DOORBELLS );
    vTaskNotifyGiveFromISR( xRxTask, &xWoken );
    portYIELD_FROM_ISR( xWoken );
}
#endif

static void prvTake( const struct canfd_frame * pxFrame, uint32_t ulLength )
{
    uint32_t ulNow = ( uint32_t ) ullCangwNow();

    /* Not a frame as docs/archive/can_gateway_plan.md §3.1 sends one: ignored. */
    if( ( ulLength < FRAME_HEADER ) || ( pxFrame->len > CANFD_MAX_DLEN ) ||
        ( ulLength != FRAME_HEADER + pxFrame->len ) || ( ucCangwFdLength( pxFrame->len ) != pxFrame->len ) )
    {
        return;
    }

    if( ( pxFrame->can_id & CAN_ERR_FLAG ) != 0u )
    {
        uint32_t ulRefused;

        if( pxFrame->len != CAN_ERR_DLC )
        {
            return;
        }

        prvCount( MB_SL_REJECTS );

        if( ulWaiting == WAIT_REJECT )
        {
            ulWaiting = 0;
            xTaskNotifyGive( xCliTask );
        }

        memcpy( &ulRefused, &pxFrame->data[ 0 ], 4 );

        UiEvent_t xEvent = { .ucKind = EV_REJECT, .ulValue = ulRefused, .ucB = pxFrame->data[ 4 ] };
        vCliPost( &xEvent );
        return;
    }

    uint32_t ulStamp = 0, ulTicks = 0;
    uint32_t ulData = pxFrame->len;

    const uint8_t * pucData = pxFrame->data;
    int xTimed = xDemoDecode( pxFrame, &pucData, &ulData, &ulStamp );
    if( xTimed )
    {
        ulTicks = ulNow - ulStamp;
    }

    prvCount( MB_SL_RECEIVED );

    /* The whitelist names the sender (docs/archive/can_gateway_plan.md §3.2). */
    uint32_t ulSource = ulCangwSender( pxFrame->can_id & CAN_SFF_MASK );

    if( xTimed && ( pxFrame->len == DEMO_TRAILER ) && ( ulWaiting == WAIT_ECHO ) &&
        ( pxFrame->can_id == ulCangwIdFor( VM, SLAVE_BIT( VM ) ) ) && ( ulStamp == ulEchoStamp ) )
    {
        MAILBOX[ MB_SL_ECHO_TICKS ] = ulTicks;
        ulWaiting = 0;
        xTaskNotifyGive( xCliTask );
    }

    UiEvent_t xEvent = {
        .ucKind = EV_RX, .ucA = ( uint8_t ) ulSource, .ucB = ( uint8_t ) xTimed,
        .usId = ( uint16_t ) pxFrame->can_id, .ucLength = ( uint8_t ) ulData, .ulValue = ulTicks,
    };
    memcpy( xEvent.aucData, pucData, ulData < sizeof( xEvent.aucData ) ? ulData : sizeof( xEvent.aucData ) );
    vCliPost( &xEvent );
}

static void prvRxTask( void * pvParameters )
{
    ( void ) pvParameters;

#if ( SLOT != 3 )
    if( xRvSetIrqHandler( RX_IRQ, prvDoorbellInterrupt, NULL ) != 0 )
    {
        vCangwFail( 0xF0000004u );
    }
#endif

    for( ; ; )
    {
#if ( SLOT == 3 )
        vTaskDelay( pdMS_TO_TICKS( POLL_MS ) );
#else
        /* The doorbell, or every 100 ms: the channel connects without one,
         * and a missed ring must not leave a message unread. */
        ( void ) ulTaskNotifyTake( pdTRUE, pdMS_TO_TICKS( 100 ) );

        if( ulOwed != 0u )
        {
            prvRing();
        }
#endif

        for( ; ; )
        {
            struct canfd_frame xFrame;
            uint32_t ulLength = 0;
            int32_t lStatus;

            xSemaphoreTake( xIpcLock, portMAX_DELAY );
            lStatus = rv_ipc_recv( &xEndpoint, ( uint8_t * ) &xFrame, sizeof( xFrame ), &ulLength );
            xSemaphoreGive( xIpcLock );

            if( lStatus != RV_IPC_OK )
            {
                break;
            }

            prvTake( &xFrame, ulLength );
        }
    }
}

/* ---- the self-test ------------------------------------------------------ */

/* Sends until the channel is up (the gateway may open its end later). */
static int32_t prvSendWhenUp( uint32_t ulId )
{
    static const uint8_t ucHello = 0xFFu;
    int32_t lStatus;

    for( uint32_t i = 0; i < 1000u; i++ )
    {
        lStatus = prvSend( ulId, &ucHello, 1, 1 );

        if( lStatus != RV_IPC_NOT_CONNECTED )
        {
            return lStatus;
        }

        vTaskDelay( pdMS_TO_TICKS( 5 ) );
    }

    return lStatus;
}

static void prvSelfTest( void )
{
    /* 1. A frame under its echo ID comes back. */
    ulWaiting = WAIT_ECHO;
    ( void ) ulTaskNotifyTake( pdTRUE, 0 );

    if( prvSendWhenUp( ulCangwIdFor( VM, SLAVE_BIT( VM ) ) ) != RV_IPC_OK )
    {
        MAILBOX[ MB_FAILURE ] = 0x5E000001u;
        return;
    }

    if( ulTaskNotifyTake( pdTRUE, SELFTEST_TICKS ) == 0u )
    {
        MAILBOX[ MB_FAILURE ] = 0x5E000002u;
        return;
    }

    MAILBOX[ MB_SL_SELFTEST ] |= 1u;

    /* 2. The next VM's echo ID is refused, never put on the bus. */
    ulWaiting = WAIT_REJECT;

    static const uint8_t ucNone = 0;
    const uint32_t ulOther = VM % 3u + 1u;

    if( prvSend( ulCangwIdFor( ulOther, SLAVE_BIT( ulOther ) ), &ucNone, 0, 0 ) != RV_IPC_OK )
    {
        MAILBOX[ MB_FAILURE ] = 0x5E000003u;
        return;
    }

    if( ulTaskNotifyTake( pdTRUE, SELFTEST_TICKS ) == 0u )
    {
        MAILBOX[ MB_FAILURE ] = 0x5E000004u;
        return;
    }

    MAILBOX[ MB_SL_SELFTEST ] |= 2u;
    MAILBOX[ MB_PROGRESS ] = PROGRESS_SELFTEST;
    __asm volatile ( "dsb" ::: "memory" );
    MAILBOX[ MB_MAGIC ] = MAGIC | SLOT;
}

/* ---- the command line --------------------------------------------------- */

static const char * const apcReasons[] = { "?", "ACL", "LENGTH", "BUS" };

static void prvPrefix( Line_t * pxLine, const char * pcWhat )
{
    vLineStr( pxLine, "[" );
    vLineStr( pxLine, pcWhat );
    vLineStr( pxLine, " " CORE "/VM" );
    vLineDec( pxLine, VM );
    vLineStr( pxLine, "] " );
}

/* Ticks of CNTVCT as microseconds, with one decimal. */
static void prvMicroseconds( Line_t * pxLine, uint32_t ulTicks )
{
    uint64_t ullTenths = ( ( uint64_t ) ulTicks * 10000000u ) / ulFrequency;

    vLineTenths( pxLine, ( uint32_t ) ullTenths );
    vLineStr( pxLine, "us" );
}

static void prvShow( const UiEvent_t * pxEvent )
{
    Line_t xLine = { .n = 0 };

    if( pxEvent->ucKind == EV_RX )
    {
#if ( SLOT == 3 )
        prvPrefix( &xLine, "RX" );
        vLineStr( &xLine, "poll <- " RX_NAME );
#else
        prvPrefix( &xLine, "RX" );
        vLineStr( &xLine, "irq=" );
        vLineDec( &xLine, RX_IRQ );
        vLineStr( &xLine, " <- " RX_NAME );
#endif
        vLineStr( &xLine, pxEvent->ucB ? " from=VM" : " id_owner=VM" );
        vLineDec( &xLine, pxEvent->ucA );
        vLineStr( &xLine, " id=" );
        vLineHex( &xLine, pxEvent->usId );
        vLineStr( &xLine, " len=" );
        vLineDec( &xLine, pxEvent->ucLength );
        vLineStr( &xLine, " data=" );
        vLineBytes( &xLine, pxEvent->aucData,
                    pxEvent->ucLength < sizeof( pxEvent->aucData ) ? pxEvent->ucLength : sizeof( pxEvent->aucData ) );

        if( pxEvent->ucLength > sizeof( pxEvent->aucData ) )
        {
            vLineStr( &xLine, ".." );
        }

        if( pxEvent->ucB )
        {
            vLineStr( &xLine, " e2e=" );
            prvMicroseconds( &xLine, pxEvent->ulValue );
        }
        else
        {
            vLineStr( &xLine, " raw" );
        }
    }
    else if( pxEvent->ucKind == EV_REJECT )
    {
        prvPrefix( &xLine, "ERR" );
        vLineStr( &xLine, "<- " RX_NAME " error frame: gw refused id=" );
        vLineHex( &xLine, pxEvent->ulValue );
        vLineStr( &xLine, " reason=" );
        vLineStr( &xLine, apcReasons[ pxEvent->ucB & 3u ] );
    }
    else
    {
        return;
    }

    vCliSend( &xLine );
}

static void prvReportSend( uint32_t ulId, const uint8_t * pucData, uint32_t ulLength, int32_t lStatus )
{
    Line_t xLine = { .n = 0 };

    prvPrefix( &xLine, "TX" );
    vLineStr( &xLine, "seq=" );
    vLineDec( &xLine, ulSent );
    vLineStr( &xLine, " id=" );
    vLineHex( &xLine, ulId );
    vLineStr( &xLine, " len=" );
    vLineDec( &xLine, ulLength );
    vLineStr( &xLine, " data=" );
    vLineBytes( &xLine, pucData, ulLength );
    if( ulLength > DEMO_MAX )
    {
        vLineStr( &xLine, " raw" );
    }

    if( lStatus == RV_IPC_OK )
    {
#if ( SLOT == 3 )
        vLineStr( &xLine, " -> " TX_NAME " (polled)" );
#else
        vLineStr( &xLine, " -> " TX_NAME " + ring DB" );
        vLineDec( &xLine, RING );
#endif
    }
    else
    {
        vLineStr( &xLine, " not sent: ipc " );
        vLineSigned( &xLine, lStatus );
    }

    vCliSend( &xLine );
}

static void prvSendCommand( uint32_t ulId, const char * pcHex )
{
    uint8_t aucData[ USER_MAX ];
    int32_t lLength = lCliHexBytes( pcHex, aucData, USER_MAX );

    if( ( lLength < 0 ) || ( ulId > 0x7FFu ) )
    {
        vCliSay( "error: <id> up to 0x7FF, <hex> up to 64 bytes as digit pairs" );
        return;
    }

    prvReportSend( ulId, aucData, ( uint32_t ) lLength, prvSend( ulId, aucData, ( uint32_t ) lLength, 0 ) );
}

static void prvStat( void )
{
    static const struct { const char * pcName; uint32_t ulWord; } axWords[] =
    {
        { "sent=", MB_SL_SENT }, { " received=", MB_SL_RECEIVED }, { " rejects=", MB_SL_REJECTS },
        { " busy=", MB_SL_BUSY }, { " doorbells=", MB_SL_DOORBELLS }, { " selftest=", MB_SL_SELFTEST },
    };
    Line_t xLine = { .n = 0 };

    vLineStr( &xLine, "stat " CORE "/VM" );
    vLineDec( &xLine, VM );
    vLineStr( &xLine, ": " );

    for( uint32_t i = 0; i < sizeof( axWords ) / sizeof( axWords[ 0 ] ); i++ )
    {
        vLineStr( &xLine, axWords[ i ].pcName );
        vLineDec( &xLine, MAILBOX[ axWords[ i ].ulWord ] );
    }

#if ( SLOT == 3 )
    vLineStr( &xLine, " poll_ms=" );
    vLineDec( &xLine, POLL_MS );
#endif
    vLineStr( &xLine, " ticks=" );
    vLineDec( &xLine, xTaskGetTickCount() );
    vCliSend( &xLine );
}

static void prvFault( const char * pcKind )
{
    Line_t xLine = { .n = 0 };

    prvPrefix( &xLine, "FAULT" );

    if( strcmp( pcKind, "can-mmio" ) == 0 )
    {
        vLineStr( &xLine, "reading M_CAN_1 0x70204000 without grant..." );
        vCliSend( &xLine );
        vTaskDelay( pdMS_TO_TICKS( 20 ) );  /* let the line reach the debugger */
        ( void ) *( volatile uint32_t * ) 0x70204000u;
        vCliSay( "error: the read returned (no stage-2 fault)" );
    }
    else if( strcmp( pcKind, "shm-ro" ) == 0 )
    {
        vLineStr( &xLine, "writing " RX_NAME ", which this VM only reads..." );
        vCliSend( &xLine );
        vTaskDelay( pdMS_TO_TICKS( 20 ) );
        *( volatile uint32_t * ) ( RX_REGION + SHM_SIZE - 4u ) = 0xBADu;
        vCliSay( "error: the write returned (no stage-2 fault)" );
    }
    else if( strcmp( pcKind, "bad-db" ) == 0 )
    {
        int32_t lStatus = rv_notify( BAD_DB );

        vLineStr( &xLine, "rv_notify(" );
        vLineDec( &xLine, BAD_DB );
        vLineStr( &xLine, "), a doorbell this VM does not own: " );
        vLineStr( &xLine, lStatus == RV_NOTIFY_DENIED ? "DENIED" : "unexpected " );

        if( lStatus != RV_NOTIFY_DENIED )
        {
            vLineSigned( &xLine, lStatus );
        }

        vLineStr( &xLine, "; still running" );
        vCliSend( &xLine );
    }
    else
    {
        vCliSay( "usage: fault <can-mmio|shm-ro|bad-db>" );
    }
}

/* `auto <n>`: answered before the run, which then waits for GO. The
 * command line is not polled until DONE, and events are not posted. */
static void prvAuto( uint32_t ulCount )
{
    const uint32_t ulId = ulCangwIdFor( VM, SLAVE_BIT( VM ) );
    uint32_t ulEchoed = 0, ulMin = 0xFFFFFFFFu, ulMax = 0, ulSum = 0;
    TickType_t xStart = xTaskGetTickCount();

    ulUiQuiet = 1;
    MAILBOX[ MB_GO ] = 0;
    MAILBOX[ MB_SL_AUTO_ECHOED ] = 0;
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

    for( uint32_t n = 0; n < ulCount; n++ )
    {
        uint8_t ucRound = ( uint8_t ) n;
        ulWaiting = WAIT_ECHO;
        ( void ) ulTaskNotifyTake( pdTRUE, 0 );

        if( prvSend( ulId, &ucRound, 1, 1 ) != RV_IPC_OK )
        {
            ulWaiting = 0;
            vTaskDelay( 1 );
            continue;
        }

        if( ulTaskNotifyTake( pdTRUE, AUTO_ECHO_TICKS ) != 0u )
        {
            uint32_t ulTicks = MAILBOX[ MB_SL_ECHO_TICKS ];

            ulEchoed++;
            ulSum += ulTicks;
            ulMin = ulTicks < ulMin ? ulTicks : ulMin;
            ulMax = ulTicks > ulMax ? ulTicks : ulMax;
        }

        ulWaiting = 0;
    }

    MAILBOX[ MB_SL_AUTO_ECHOED ] = ulEchoed;
    MAILBOX[ MB_SL_AUTO_MIN ] = ulEchoed != 0u ? ulMin : 0u;
    MAILBOX[ MB_SL_AUTO_MAX ] = ulMax;
    MAILBOX[ MB_SL_AUTO_SUM ] = ulSum;
    __asm volatile ( "dsb" ::: "memory" );
    MAILBOX[ MB_GO ] = DONE_WORD;
    ulUiQuiet = 0;

    Line_t xLine = { .n = 0 };

    prvPrefix( &xLine, "AUTO" );
    vLineStr( &xLine, "sent=" );
    vLineDec( &xLine, ulCount );
    vLineStr( &xLine, " echoed=" );
    vLineDec( &xLine, ulEchoed );

    if( ulEchoed != 0u )
    {
        vLineStr( &xLine, " e2e min=" );
        prvMicroseconds( &xLine, ulMin );
        vLineStr( &xLine, " mean=" );
        prvMicroseconds( &xLine, ulSum / ulEchoed );
        vLineStr( &xLine, " max=" );
        prvMicroseconds( &xLine, ulMax );
    }

    vCliSend( &xLine );
}

static void prvCommand( uint32_t argc, char * argv[] )
{
    uint32_t ulId, ulCount, ulGap = 0;

    if( strcmp( argv[ 0 ], "help" ) == 0 )
    {
        vCliSay( "slave " CORE ": help | send <id> <hex> | send-to <1|2|3|all|self> <hex> | "
                 "burst <id> <count> [gap_ms] | stat [clear] | fault <can-mmio|shm-ro|bad-db> | auto <n>" );
    }
    else if( ( strcmp( argv[ 0 ], "send" ) == 0 ) && ( argc == 3u ) && ( xCliNumber( argv[ 1 ], &ulId ) == 0 ) )
    {
        prvSendCommand( ulId, argv[ 2 ] );
    }
    else if( ( strcmp( argv[ 0 ], "send-to" ) == 0 ) && ( argc == 3u ) )
    {
        /* The ID this VM sends and exactly these Slaves receive. */
        uint32_t ulTarget, ulSlaves;

        if( strcmp( argv[ 1 ], "all" ) == 0 )
        {
            ulSlaves = OTHERS;
        }
        else if( strcmp( argv[ 1 ], "self" ) == 0 )
        {
            ulSlaves = SLAVE_BIT( VM );
        }
        else if( ( xCliNumber( argv[ 1 ], &ulTarget ) == 0 ) && ( ulTarget >= 1u ) && ( ulTarget <= 3u ) )
        {
            ulSlaves = SLAVE_BIT( ulTarget );
        }
        else
        {
            vCliSay( "usage: send-to <1|2|3|all|self> <hex>" );
            return;
        }

        uint32_t ulId = ulCangwIdFor( VM, ulSlaves );

        if( ulId == 0xFFFFFFFFu )
        {
            vCliSay( "error: no ID in the subscription table for that" );
            return;
        }

        prvSendCommand( ulId, argv[ 2 ] );
    }
    else if( ( strcmp( argv[ 0 ], "burst" ) == 0 ) && ( ( argc == 3u ) || ( argc == 4u ) ) &&
             ( xCliNumber( argv[ 1 ], &ulId ) == 0 ) && ( ulId <= 0x7FFu ) &&
             ( xCliNumber( argv[ 2 ], &ulCount ) == 0 ) &&
             ( ( argc == 3u ) || ( xCliNumber( argv[ 3 ], &ulGap ) == 0 ) ) )
    {
        uint32_t ulSent = 0, ulFull = 0;

        for( uint32_t n = 0; n < ulCount; n++ )
        {
            uint8_t aucData[ 4 ];

            memcpy( aucData, &n, sizeof( aucData ) );

            if( prvSend( ulId, aucData, sizeof( aucData ), 0 ) == RV_IPC_OK )
            {
                ulSent++;
            }
            else
            {
                ulFull++;
            }

            if( ulGap != 0u )
            {
                vTaskDelay( pdMS_TO_TICKS( ulGap ) );
            }
        }

        Line_t xLine = { .n = 0 };

        prvPrefix( &xLine, "BURST" );
        vLineStr( &xLine, "id=" );
        vLineHex( &xLine, ulId );
        vLineStr( &xLine, " sent=" );
        vLineDec( &xLine, ulSent );
        vLineStr( &xLine, " not_sent=" );
        vLineDec( &xLine, ulFull );
        vLineStr( &xLine, " busy=" );
        vLineDec( &xLine, MAILBOX[ MB_SL_BUSY ] );
        vCliSend( &xLine );
    }
    else if( strcmp( argv[ 0 ], "stat" ) == 0 )
    {
        if( ( argc > 1u ) && ( strcmp( argv[ 1 ], "clear" ) == 0 ) )
        {
            for( uint32_t w = MB_SL_SENT; w <= MB_SL_DOORBELLS; w++ )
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
    else if( ( strcmp( argv[ 0 ], "fault" ) == 0 ) && ( argc == 2u ) )
    {
        prvFault( argv[ 1 ] );
    }
    else if( ( strcmp( argv[ 0 ], "auto" ) == 0 ) && ( argc == 2u ) &&
             ( xCliNumber( argv[ 1 ], &ulCount ) == 0 ) && ( ulCount >= 1u ) && ( ulCount <= AUTO_MAX ) )
    {
        prvAuto( ulCount );
    }
    else
    {
        vCliSay( "error: unknown command or arguments (help)" );
    }
}

static void prvCliTask( void * pvParameters )
{
    ( void ) pvParameters;
    vCliOpen();
    prvSelfTest();

    Line_t xLine = { .n = 0 };

    vLineStr( &xLine, "ready can-gw slot " );
    vLineDec( &xLine, SLOT );
    vLineStr( &xLine, " " CORE "/VM" );
    vLineDec( &xLine, VM );
    vLineStr( &xLine, MAILBOX[ MB_SL_SELFTEST ] == 3u ? " slave, self-test passed (echo " : " slave, SELF-TEST FAILED (" );

    if( MAILBOX[ MB_SL_SELFTEST ] == 3u )
    {
        prvMicroseconds( &xLine, MAILBOX[ MB_SL_ECHO_TICKS ] );
    }
    else
    {
        vLineHex( &xLine, MAILBOX[ MB_FAILURE ] );
    }

    vLineStr( &xLine, ")" );
    vCliSend( &xLine );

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

    ulFrequency = ulCangwFrequency();

    const rv_ipc_queue xQueue = { .slots = QUEUE_SLOTS, .slot_words = QUEUE_WORDS };

    vCliCreateQueue();
    xIpcLock = xSemaphoreCreateMutex();

    if( ( xIpcLock == NULL ) || ( ulFrequency == 0u ) ||
        ( rv_ipc_open( &xEndpoint, ( uint32_t * ) TX_REGION, SHM_SIZE, ( const uint32_t * ) RX_REGION,
                       SHM_SIZE, xQueue, xQueue ) != RV_IPC_OK ) )
    {
        vCangwFail( 0x1B000000u | SLOT );
    }

    MAILBOX[ MB_PROGRESS ] = PROGRESS_OPEN;

    if( ( xTaskCreate( prvRxTask, "SlaveRx", configMINIMAL_STACK_SIZE * 2, NULL, 3, &xRxTask ) != pdPASS ) ||
        ( xTaskCreate( prvCliTask, "FdxCli", configMINIMAL_STACK_SIZE * 2, NULL, tskIDLE_PRIORITY + 1, &xCliTask ) != pdPASS ) )
    {
        vCangwFail( 0xF0000002u );
    }

    vTaskStartScheduler();
    vCangwFail( 0xF0000002u );
}
