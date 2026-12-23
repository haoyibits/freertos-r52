/* The command line over FDX and the line formatter: see cli.h. */
#include <stddef.h>
#include <string.h>

#include "FreeRTOS.h"
#include "queue.h"
#include "rustvisor_guest.h"

#include "cangw.h"
#include "cli.h"

#define UI_QUEUE_LENGTH     16u

QueueHandle_t xUiQueue;
volatile uint32_t ulUiQuiet;

/* ---- the formatter ------------------------------------------------------ */

static void prvPut( Line_t * pxLine, char c )
{
    if( pxLine->n < LINE_MAX )
    {
        pxLine->ac[ pxLine->n++ ] = c;
    }
}

void vLineStr( Line_t * pxLine, const char * pcText )
{
    while( *pcText != '\0' )
    {
        prvPut( pxLine, *pcText++ );
    }
}

void vLineDec( Line_t * pxLine, uint32_t ulValue )
{
    char ac[ 10 ];
    uint32_t n = 0;

    do
    {
        ac[ n++ ] = ( char ) ( '0' + ulValue % 10u );
        ulValue /= 10u;
    } while( ulValue != 0u );

    while( n > 0u )
    {
        prvPut( pxLine, ac[ --n ] );
    }
}

void vLineSigned( Line_t * pxLine, int32_t lValue )
{
    if( lValue < 0 )
    {
        prvPut( pxLine, '-' );
        vLineDec( pxLine, ( uint32_t ) -( lValue + 1 ) + 1u );
    }
    else
    {
        vLineDec( pxLine, ( uint32_t ) lValue );
    }
}

static const char acDigits[] = "0123456789ABCDEF";

void vLineHex( Line_t * pxLine, uint32_t ulValue )
{
    int xStarted = 0;

    vLineStr( pxLine, "0x" );

    for( int i = 28; i >= 0; i -= 4 )
    {
        uint32_t ulDigit = ( ulValue >> i ) & 0xFu;

        if( ( ulDigit != 0u ) || xStarted || ( i == 0 ) )
        {
            prvPut( pxLine, acDigits[ ulDigit ] );
            xStarted = 1;
        }
    }
}

void vLineBytes( Line_t * pxLine, const uint8_t * pucData, uint32_t ulLength )
{
    for( uint32_t i = 0; i < ulLength; i++ )
    {
        prvPut( pxLine, acDigits[ pucData[ i ] >> 4 ] );
        prvPut( pxLine, acDigits[ pucData[ i ] & 0xFu ] );
    }
}

void vLineTenths( Line_t * pxLine, uint32_t ulTenths )
{
    vLineDec( pxLine, ulTenths / 10u );
    prvPut( pxLine, '.' );
    prvPut( pxLine, ( char ) ( '0' + ulTenths % 10u ) );
}

void vCliSend( Line_t * pxLine )
{
    if( pxLine->n > 0u )
    {
        /* RV_FDX_FULL or RV_FDX_NOT_OPEN: no one is reading; the line is
         * lost, as a console's would be. */
        ( void ) rv_fdx_send( ( const uint8_t * ) pxLine->ac, pxLine->n );
    }

    pxLine->n = 0;
}

void vCliSay( const char * pcText )
{
    Line_t xLine = { .n = 0 };

    vLineStr( &xLine, pcText );
    vCliSend( &xLine );
}

/* ---- the command line --------------------------------------------------- */

void vCliCreateQueue( void )
{
    xUiQueue = xQueueCreate( UI_QUEUE_LENGTH, sizeof( UiEvent_t ) );

    if( xUiQueue == NULL )
    {
        vCangwFail( 0xF0000003u );
    }
}

void vCliOpen( void )
{
    if( rv_fdx_init() != RV_FDX_OK )
    {
        vCangwFail( 0xF0000003u );
    }
}

uint32_t ulCliPoll( CliHandler_t pxHandler )
{
    uint32_t ulTaken = 0;

    for( ; ; )
    {
        static char acPacket[ LINE_MAX + 1u ];
        uint32_t ulLength = 0;
        int32_t lStatus = rv_fdx_recv( ( uint8_t * ) acPacket, LINE_MAX, &ulLength );

        if( lStatus == RV_FDX_TRUNCATED )
        {
            vCliSay( "error: command too long" );
            continue;
        }

        if( lStatus != RV_FDX_OK )
        {
            /* RV_FDX_EMPTY, or the link is not open yet. */
            return ulTaken;
        }

        ulTaken++;
        acPacket[ ulLength ] = '\0';

        char * argv[ CLI_ARGS ];
        uint32_t argc = 0;
        char * p = acPacket;

        while( argc < CLI_ARGS )
        {
            while( ( *p == ' ' ) || ( *p == '\r' ) || ( *p == '\n' ) )
            {
                *p++ = '\0';
            }

            if( *p == '\0' )
            {
                break;
            }

            argv[ argc++ ] = p;

            while( ( *p != '\0' ) && ( *p != ' ' ) && ( *p != '\r' ) && ( *p != '\n' ) )
            {
                p++;
            }
        }

        if( argc > 0u )
        {
            pxHandler( argc, argv );
        }
    }
}

/* Sends the line and lets it reach the debugger: a restart clears the link. */
static void prvLastWords( Line_t * pxLine )
{
    vCliSend( pxLine );
    vTaskDelay( pdMS_TO_TICKS( 20 ) );
}

void vCliFaultRead( Line_t * pxLine, uint32_t ulAddress )
{
    prvLastWords( pxLine );
    ( void ) *( volatile uint32_t * ) ulAddress;
    vCliSay( "error: the read returned (no stage-2 fault)" );
}

void vCliFaultUndefined( Line_t * pxLine )
{
    prvLastWords( pxLine );
    __asm volatile ( "udf #0" );
}

static int prvHexDigit( char c )
{
    if( ( c >= '0' ) && ( c <= '9' ) )
    {
        return c - '0';
    }

    if( ( c >= 'a' ) && ( c <= 'f' ) )
    {
        return c - 'a' + 10;
    }

    if( ( c >= 'A' ) && ( c <= 'F' ) )
    {
        return c - 'A' + 10;
    }

    return -1;
}

int xCliNumber( const char * pcText, uint32_t * pulValue )
{
    uint32_t ulValue = 0;
    uint32_t ulBase = 10;

    if( ( pcText[ 0 ] == '0' ) && ( ( pcText[ 1 ] == 'x' ) || ( pcText[ 1 ] == 'X' ) ) )
    {
        ulBase = 16;
        pcText += 2;
    }

    if( *pcText == '\0' )
    {
        return -1;
    }

    for( ; *pcText != '\0'; pcText++ )
    {
        int xDigit = prvHexDigit( *pcText );

        if( ( xDigit < 0 ) || ( ( uint32_t ) xDigit >= ulBase ) )
        {
            return -1;
        }

        if( ulValue > ( UINT32_MAX - ( uint32_t ) xDigit ) / ulBase )
        {
            return -1;
        }

        ulValue = ulValue * ulBase + ( uint32_t ) xDigit;
    }

    *pulValue = ulValue;
    return 0;
}

int32_t lCliHexBytes( const char * pcText, uint8_t * pucOut, uint32_t ulMax )
{
    uint32_t n = 0;

    if( ( pcText[ 0 ] == '0' ) && ( ( pcText[ 1 ] == 'x' ) || ( pcText[ 1 ] == 'X' ) ) )
    {
        pcText += 2;
    }

    while( *pcText != '\0' )
    {
        int xHigh = prvHexDigit( pcText[ 0 ] );
        int xLow = ( pcText[ 1 ] == '\0' ) ? -1 : prvHexDigit( pcText[ 1 ] );

        if( ( xHigh < 0 ) || ( xLow < 0 ) || ( n == ulMax ) )
        {
            return -1;
        }

        pucOut[ n++ ] = ( uint8_t ) ( ( xHigh << 4 ) | xLow );
        pcText += 2;
    }

    return ( int32_t ) n;
}

void vCliPost( const UiEvent_t * pxEvent )
{
    if( ulUiQuiet == 0u )
    {
        ( void ) xQueueSend( xUiQueue, pxEvent, 0 );
    }
}
