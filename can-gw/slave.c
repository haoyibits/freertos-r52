/* A Slave of the CAN gateway: slots 1-3 (rustvisor docs/archive/can_gateway_plan.md §2.1, §5).
 *
 * One source for all three; SLOT (1, 2 or 3, from the Makefile) picks the
 * identifiers it sends under. All three use channel CH_GATEWAY, which the
 * hypervisor carries (channel.h). How a Slave learns of a message is the
 * deployment's choice, and the Slave is told of it when it attaches its ring:
 *
 *   SLOT 1  C0C1  VM1  an interrupt; the hypervisors' notice is an SGI in
 *                      cluster 0
 *   SLOT 2  C1C0  VM2  an interrupt; the notice is the IBCM across clusters
 *   SLOT 3  C1C1  VM3  no interrupt: it asks every POLL_MS
 *
 * Every message, both ways, is a SocketCAN canfd_frame (cangw.h). At start
 * it tests itself once, recorded in the mailbox: a frame under its echo ID
 * must come back, and a frame under another VM's echo ID must be refused
 * by the gateway with an error frame. Both IDs come from the deployment's
 * subscription table, as `send-to`'s do (cangw.c). A test that fails is tried
 * again, since the gateway may restart during it. Then the command line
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
#include "rustvisor.h"

#include "cangw.h"
#include "channel.h"
#include "demo_payload.h"
#include "cli.h"

#if ( SLOT == 1 )
    #define CORE        "C0C1"
#elif ( SLOT == 2 )
    #define CORE        "C1C0"
#elif ( SLOT == 3 )
    #define CORE        "C1C1"
#else
    #error SLOT must be 1, 2 or 3 for a Slave
#endif

#define VM              SLOT
#define POLL_MS         5u
/* How often the self-test is tried. */
#define SELFTEST_TRIES  3u
/* For `fault`: a channel number this VM does not have, and where the
 * deployment puts the queues (rustvisor board-commands `queue`), which no
 * Guest maps. */
#define CH_NONE         7u
#define QUEUE_ADDRESS   0x64000000u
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

static TaskHandle_t xRxTask, xCliTask;
/* Frames this Slave has tried to send: the `seq` it prints. Not in the
 * frame; the hypervisor numbers the messages itself. */
static uint32_t ulSent;
/* The self-test's and auto's: what they wait for, and the stamp of the last
 * frame sent, set before it is sent so that an echo that comes back at once
 * is still recognised. */
static volatile uint32_t ulWaiting, ulEchoStamp;
static uint32_t ulFrequency;

static void prvCount( uint32_t ulWord )
{
    MAILBOX[ ulWord ] = MAILBOX[ ulWord ] + 1u;
}

/* ---- sending ------------------------------------------------------------ */

/* A timed echo contains a one-byte round number. Stamp immediately before
 * sending. Only the CLI task sends. */
static int32_t prvSend( uint32_t ulId, const uint8_t * pucData, uint32_t ulLength, int xEcho )
{
    struct canfd_frame xFrame = { .can_id = ulId, .flags = CANFD_FDF | CANFD_BRS };
    int32_t lStatus;

    int xTimed = xDemoEncode( &xFrame, pucData, ulLength, xEcho );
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
    lStatus = lCangwSend( CH_GATEWAY, &xFrame, &MAILBOX[ MB_SL_NOT_TOLD ] );

    if( lStatus == 0 )
    {
        prvCount( MB_SL_SENT );
    }

    return lStatus;
}

/* ---- receiving ---------------------------------------------------------- */

static void prvChannelInterrupt( uint32_t ulIntId, void * pvContext )
{
    BaseType_t xWoken = pdFALSE;

    ( void ) ulIntId;
    ( void ) pvContext;
    prvCount( MB_SL_CHANNEL_IRQS );
    vTaskNotifyGiveFromISR( xRxTask, &xWoken );
    portYIELD_FROM_ISR( xWoken );
}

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

    vCangwAttach( &xCangwRx[ CH_GATEWAY ], CH_GATEWAY, prvChannelInterrupt );
    vCangwProgress( PROGRESS_OPEN );

    for( ; ; )
    {
        /* rv_channel_recv asks for an initialised buffer. */
        struct canfd_frame xFrame = { .can_id = 0 };
        uint32_t ulLength;

        if( xCangwRx[ CH_GATEWAY ].ulIrq != 0u )
        {
            ( void ) ulTaskNotifyTake( pdTRUE, portMAX_DELAY );
        }
        else
        {
            vTaskDelay( pdMS_TO_TICKS( POLL_MS ) );
            ( void ) rv_channel_fetch();
        }

        while( xCangwReceive( &xCangwRx[ CH_GATEWAY ], &xFrame, &ulLength ) )
        {
            prvTake( &xFrame, ulLength );
        }
    }
}

/* ---- the self-test ------------------------------------------------------ */

/* Sends until the gateway has attached its end. */
static int32_t prvSendWhenUp( uint32_t ulId )
{
    static const uint8_t ucHello = 0xFFu;
    int32_t lStatus;

    for( uint32_t i = 0; i < 1000u; i++ )
    {
        lStatus = prvSend( ulId, &ucHello, 1, 1 );

        if( lStatus != RV_CHANNEL_NOT_CONNECTED )
        {
            return lStatus;
        }

        vTaskDelay( pdMS_TO_TICKS( 5 ) );
    }

    return lStatus;
}

/* One try. Returns 0, or what failed. */
static uint32_t ulSelfTestOnce( void )
{
    MAILBOX[ MB_SL_SELFTEST ] = 0;

    /* 1. A frame under its echo ID comes back. */
    ulWaiting = WAIT_ECHO;
    ( void ) ulTaskNotifyTake( pdTRUE, 0 );

    if( prvSendWhenUp( ulCangwIdFor( VM, SLAVE_BIT( VM ) ) ) != 0 )
    {
        return 0x5E000001u;
    }

    if( ulTaskNotifyTake( pdTRUE, SELFTEST_TICKS ) == 0u )
    {
        return 0x5E000002u;
    }

    MAILBOX[ MB_SL_SELFTEST ] |= 1u;

    /* 2. The next VM's echo ID is refused, never put on the bus. */
    ulWaiting = WAIT_REJECT;
    ( void ) ulTaskNotifyTake( pdTRUE, 0 );

    static const uint8_t ucNone = 0;
    const uint32_t ulOther = VM % 3u + 1u;

    if( prvSend( ulCangwIdFor( ulOther, SLAVE_BIT( ulOther ) ), &ucNone, 0, 0 ) != 0 )
    {
        return 0x5E000003u;
    }

    if( ulTaskNotifyTake( pdTRUE, SELFTEST_TICKS ) == 0u )
    {
        return 0x5E000004u;
    }

    MAILBOX[ MB_SL_SELFTEST ] |= 2u;
    return 0;
}

static void prvSelfTest( void )
{
    uint32_t ulFailure = 0;

    for( uint32_t n = 0; n < SELFTEST_TRIES; n++ )
    {
        ulFailure = ulSelfTestOnce();
        ulWaiting = 0;

        if( ulFailure == 0u )
        {
            break;
        }
    }

    if( ulFailure != 0u )
    {
        MAILBOX[ MB_FAILURE ] = ulFailure;
        return;
    }

    vCangwProgress( PROGRESS_SELFTEST );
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
        prvPrefix( &xLine, "RX" );

        if( xCangwRx[ CH_GATEWAY ].ulIrq != 0u )
        {
            vLineStr( &xLine, "irq=" );
            vLineDec( &xLine, xCangwRx[ CH_GATEWAY ].ulIrq );
        }
        else
        {
            vLineStr( &xLine, "poll" );
        }

        vLineStr( &xLine, " <- gw" );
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
        vLineStr( &xLine, "<- gw error frame: refused id=" );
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

    if( lStatus == 0 )
    {
        vLineStr( &xLine, " -> gw" );
    }
    else
    {
        vLineStr( &xLine, " not sent: channel " );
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
        { " not_told=", MB_SL_NOT_TOLD }, { " channel_irqs=", MB_SL_CHANNEL_IRQS }, { " selftest=", MB_SL_SELFTEST },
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

    if( xCangwRx[ CH_GATEWAY ].ulIrq == 0u )
    {
        vLineStr( &xLine, " poll_ms=" );
        vLineDec( &xLine, POLL_MS );
    }

    vLineStr( &xLine, " gw_restarts=" );
    vLineDec( &xLine, ulCangwPeerRestarts( CH_GATEWAY ) );
    vLineStr( &xLine, " ticks=" );
    vLineDec( &xLine, xTaskGetTickCount() );
    vCliSend( &xLine );
}

/* `fault`: every kind but bad-ch ends this run, and the VM restarts. */
static void prvFault( const char * pcKind )
{
    Line_t xLine = { .n = 0 };

    prvPrefix( &xLine, "FAULT" );

    if( strcmp( pcKind, "can-mmio" ) == 0 )
    {
        vLineStr( &xLine, "reading M_CAN_1 0x70204000 without grant..." );
        vCliFaultRead( &xLine, 0x70204000u );
    }
    else if( strcmp( pcKind, "queue" ) == 0 )
    {
        vLineStr( &xLine, "reading the queues at 0x64000000, which only the hypervisor maps..." );
        vCliFaultRead( &xLine, QUEUE_ADDRESS );
    }
    else if( strcmp( pcKind, "undef" ) == 0 )
    {
        vLineStr( &xLine, "executing an undefined instruction..." );
        vCliFaultUndefined( &xLine );
    }
    else if( strcmp( pcKind, "bad-ch" ) == 0 )
    {
        struct canfd_frame xFrame = { .can_id = 0 };
        int32_t lStatus = lCangwSend( CH_NONE, &xFrame, &MAILBOX[ MB_SL_NOT_TOLD ] );

        vLineStr( &xLine, "sending on channel " );
        vLineDec( &xLine, CH_NONE );
        vLineStr( &xLine, ", which this VM does not have: " );
        vLineStr( &xLine, lStatus == RV_CHANNEL_DENIED ? "DENIED" : "unexpected " );

        if( lStatus != RV_CHANNEL_DENIED )
        {
            vLineSigned( &xLine, lStatus );
        }

        vLineStr( &xLine, "; still running" );
        vCliSend( &xLine );
    }
    else
    {
        vCliSay( "usage: fault <can-mmio|queue|undef|bad-ch>" );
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

        if( prvSend( ulId, &ucRound, 1, 1 ) != 0 )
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
                 "burst <id> <count> [gap_ms] | stat [clear] | fault <can-mmio|queue|undef|bad-ch> | auto <n>" );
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

            if( prvSend( ulId, aucData, sizeof( aucData ), 0 ) == 0 )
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
        vLineStr( &xLine, " not_told=" );
        vLineDec( &xLine, MAILBOX[ MB_SL_NOT_TOLD ] );
        vCliSend( &xLine );
    }
    else if( strcmp( argv[ 0 ], "stat" ) == 0 )
    {
        if( ( argc > 1u ) && ( strcmp( argv[ 1 ], "clear" ) == 0 ) )
        {
            for( uint32_t w = MB_SL_SENT; w <= MB_SL_CHANNEL_IRQS; w++ )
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

    vCliCreateQueue();

    if( ulFrequency == 0u )
    {
        vCangwFail( 0xF0000005u );    /* no counter frequency */
    }

    if( ( xTaskCreate( prvRxTask, "SlaveRx", configMINIMAL_STACK_SIZE * 2, NULL, 3, &xRxTask ) != pdPASS ) ||
        ( xTaskCreate( prvCliTask, "FdxCli", configMINIMAL_STACK_SIZE * 2, NULL, tskIDLE_PRIORITY + 1, &xCliTask ) != pdPASS ) )
    {
        vCangwFail( 0xF0000002u );
    }

    vTaskStartScheduler();
    vCangwFail( 0xF0000002u );
}
