/* The gateway counts compact echoes during auto and forwards a standard
 * canfd_frame without changing it. The last eight bytes of a timed frame
 * are "CGW", a byte, and CNTVCT[31:0] (little endian). For an 8-byte echo
 * the byte is the round number (255 for self-test). Otherwise it is the
 * user length before zero padding. This is a format marker, not identity. */
#ifndef DEMO_PAYLOAD_H
#define DEMO_PAYLOAD_H

#include <string.h>
#include "cangw.h"

#define DEMO_TAG      "CGW"
#define DEMO_TRAILER  8u
#define DEMO_MAX      ( CANFD_MAX_DLEN - DEMO_TRAILER )

/* Call with a zero-initialized frame and at most 64 bytes. Returns 1
 * if the caller must add a timestamp. Long manual messages travel raw. */
static inline int xDemoEncode( struct canfd_frame * pxFrame, const uint8_t * pucData,
                               uint32_t ulLength, int xEcho )
{
    if( !xEcho && ( ulLength > DEMO_MAX ) )
    {
        pxFrame->len = ucCangwFdLength( ulLength );
        memcpy( pxFrame->data, pucData, ulLength );
        return 0;
    }

    /* Even an empty manual message must be distinct from a compact echo. */
    pxFrame->len = xEcho ? DEMO_TRAILER : ucCangwFdLength( ( ulLength ? ulLength : 1u ) + DEMO_TRAILER );
    uint8_t * pucTag = &pxFrame->data[ pxFrame->len - DEMO_TRAILER ];
    memcpy( pucTag, DEMO_TAG, 3 );
    pucTag[ 3 ] = xEcho ? pucData[ 0 ] : ( uint8_t ) ulLength;
    if( !xEcho )
    {
        memcpy( pxFrame->data, pucData, ulLength );
    }
    return 1;
}

/* The caller has validated the frame length. On raw input leave all
 * outputs untouched so every byte is shown, including the final four. */
static inline int xDemoDecode( const struct canfd_frame * pxFrame, const uint8_t ** ppucData,
                               uint32_t * pulLength, uint32_t * pulStamp )
{
    if( pxFrame->len < DEMO_TRAILER )
    {
        return 0;
    }

    const uint8_t * pucTag = &pxFrame->data[ pxFrame->len - DEMO_TRAILER ];
    if( memcmp( pucTag, DEMO_TAG, 3 ) != 0 )
    {
        return 0;
    }

    if( pxFrame->len == DEMO_TRAILER )
    {
        *ppucData = &pucTag[ 3 ];
        *pulLength = 1u;
    }
    else
    {
        uint32_t n = pucTag[ 3 ];
        if( ( n > DEMO_MAX ) || ( ucCangwFdLength( ( n ? n : 1u ) + DEMO_TRAILER ) != pxFrame->len ) )
        {
            return 0;
        }
        for( uint32_t i = n; i < pxFrame->len - DEMO_TRAILER; i++ )
        {
            if( pxFrame->data[ i ] != 0u )
            {
                return 0;
            }
        }
        *ppucData = pxFrame->data;
        *pulLength = n;
    }

    memcpy( pulStamp, &pucTag[ 4 ], STAMP_BYTES );
    return 1;
}

#endif /* DEMO_PAYLOAD_H */
