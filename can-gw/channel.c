/* channel.h's functions. */
#include <stddef.h>

#include "FreeRTOS.h"
#include "task.h"

#include "channel.h"

CangwRx_t xCangwRx[ CHANNELS ];

/* What vCangwFail records for a channel: which, and guest-capi's status. */
static uint32_t prvChannelError( uint32_t ulChannel, int32_t lStatus )
{
    return 0x1B000000u | ( ulChannel << 8 ) | ( ( uint32_t ) -lStatus & 0xFFu );
}

void vCangwAttach( CangwRx_t * pxRx, uint32_t ulChannel, RvIrqHandler_t pxHandler )
{
    rv_channel_info xInfo;
    int32_t lStatus;
    int xSet = 0;

    /* A message may come before rv_channel_attach returns, and its interrupt
     * is not raised again: keep it pending until its handler is set. The
     * channel interrupts' priority is one this masks (FreeRTOSConfig.h). */
    taskENTER_CRITICAL();
    lStatus = rv_channel_attach( &pxRx->xChannel, ulChannel, pxRx->xRing.aulWords,
                                 sizeof( pxRx->xRing ), &xInfo );

    if( ( lStatus == RV_CHANNEL_OK ) && ( xInfo.irq != 0u ) )
    {
        xSet = xRvSetIrqHandler( xInfo.irq, pxHandler, NULL );
    }

    taskEXIT_CRITICAL();

    if( ( lStatus != RV_CHANNEL_OK ) || ( xSet != 0 ) )
    {
        vCangwFail( prvChannelError( ulChannel, lStatus ) );
    }

    /* Room for a whole frame out, and no message in that is longer than one:
     * xCangwReceive could never take it. */
    if( ( xInfo.max_message < CANFD_MTU ) || ( xInfo.slot_words != RING_WORDS ) )
    {
        vCangwFail( prvChannelError( ulChannel, RV_CHANNEL_INVALID ) );
    }

    pxRx->ulChannel = ulChannel;
    pxRx->ulIrq = xInfo.irq;
}

int32_t lCangwSend( uint32_t ulChannel, const struct canfd_frame * pxFrame, volatile uint32_t * pulNotTold )
{
    int32_t lStatus = rv_channel_send( ulChannel, ( const uint8_t * ) pxFrame, FRAME_HEADER + pxFrame->len );

    /* The receiver restarted: said once, with nothing sent. A frame stands
     * for itself, so it is as good for the new run. Tried again only once: a
     * receiver that attaches over and over must not hold the sender. */
    if( lStatus == RV_CHANNEL_PEER_RESTARTED )
    {
        lStatus = rv_channel_send( ulChannel, ( const uint8_t * ) pxFrame, FRAME_HEADER + pxFrame->len );
    }

    if( lStatus == RV_CHANNEL_NOT_TOLD )
    {
        /* Two tasks of the gateway send. */
        taskENTER_CRITICAL();
        *pulNotTold = *pulNotTold + 1u;
        taskEXIT_CRITICAL();
        return 0;
    }

    return lStatus;
}

int xCangwReceive( CangwRx_t * pxRx, struct canfd_frame * pxFrame, uint32_t * pulLength )
{
    int32_t lStatus;

    /* The sender restarted: reported once, and the next message is its new
     * run's. Nothing here is owed to an earlier run: a request that was taken
     * has been answered or is on the bus. */
    while( ( lStatus = rv_channel_recv( &pxRx->xChannel, ( uint8_t * ) pxFrame, sizeof( *pxFrame ),
                                        pulLength, NULL ) ) == RV_CHANNEL_PEER_RESTARTED )
    {
        vCangwPeerRestarted( pxRx->ulChannel );
    }

    if( lStatus == RV_CHANNEL_OK )
    {
        return 1;
    }

    if( lStatus != RV_CHANNEL_EMPTY )
    {
        vCangwFail( prvChannelError( pxRx->ulChannel, lStatus ) );
    }

    return 0;
}
