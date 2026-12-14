/* Identical Rx element layout in message RAM and the DMU slot
 * (RM0496 §57.2.4). Only standard CAN FD data frames reach the caller. */
#ifndef MCAN_RX_H
#define MCAN_RX_H

#include "mcan.h"

static inline int prvDecodeRx( const volatile uint32_t * pulElement, McanFrame_t * pxFrame )
{
    static const uint8_t aucLength[ 16 ] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 12, 16, 20, 24, 32, 48, 64 };
    uint32_t ulR0 = pulElement[ 0 ];
    uint32_t ulR1 = pulElement[ 1 ];

    /* R0.XTD/RTR, R1.FDF. Classical DLCs 9..15 mean eight bytes, so
     * reject before indexing the FD table or reading any data word. */
    if( ( ulR0 & ( ( 1u << 30 ) | ( 1u << 29 ) ) ) || !( ulR1 & ( 1u << 21 ) ) )
    {
        return MCAN_ERR_FORMAT;
    }

    pxFrame->ulId = ( ulR0 >> 18 ) & 0x7FFu;
    pxFrame->ucEsi = ( uint8_t ) ( ulR0 >> 31 );
    pxFrame->ucBrs = ( ulR1 >> 20 ) & 1u;
    pxFrame->ucLength = aucLength[ ( ulR1 >> 16 ) & 0xFu ];

    for( uint32_t i = 0; i < pxFrame->ucLength; i += 4u )
    {
        uint32_t ulWord = pulElement[ 2u + i / 4u ];

        for( uint32_t b = 0; ( b < 4u ) && ( i + b < pxFrame->ucLength ); b++ )
        {
            pxFrame->aucData[ i + b ] = ( uint8_t ) ( ulWord >> ( 8u * b ) );
        }
    }

    return MCAN_OK;
}

#endif /* MCAN_RX_H */
