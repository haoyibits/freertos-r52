/* A small M_CAN driver: see mcan.h. Register offsets and fields are RM0496
 * Rev 3 §57.2.3 (checked against the vendor SVD, CAN_SUB_0_M_CAN_1, CREL
 * 0x33081114: release 3.3.0); element layouts §57.2.4. */
#include <stddef.h>

#include "mcan.h"

/* ---- registers ----------------------------------------------------------- */

#define CREL      0x000u
#define DBTP      0x00Cu
#define TEST      0x010u
#define CCCR      0x018u
#define NBTP      0x01Cu
#define ECR       0x040u
#define PSR       0x044u
#define TDCR      0x048u
#define IR        0x050u
#define IE        0x054u
#define ILS       0x058u
#define ILE       0x05Cu
#define GFC       0x080u
#define SIDFC     0x084u
#define XIDFC     0x088u
#define RXF0C     0x0A0u
#define RXF0S     0x0A4u
#define RXF0A     0x0A8u
#define RXESC     0x0BCu
#define TXBC      0x0C0u
#define TXFQS     0x0C4u
#define TXESC     0x0C8u
#define TXBAR     0x0D0u

/* CCCR. CCE, TEST, DAR, MON, FDOE and BRSE are writable only while INIT
 * and CCE are 1; TEST.LBCK only while CCCR.TEST is 1. DAR [6] disables
 * automatic retransmission (RM0496 §57.2.3.6). */
#define CCCR_INIT          ( 1u << 0 )
#define CCCR_CCE           ( 1u << 1 )
#define CCCR_MON           ( 1u << 5 )
#define CCCR_DAR           ( 1u << 6 )
#define CCCR_TEST          ( 1u << 7 )
#define CCCR_FDOE          ( 1u << 8 )
#define CCCR_BRSE          ( 1u << 9 )
#define TEST_LBCK          ( 1u << 4 )

/* NBTP: NSJW [31:25], NBRP [24:16], NTSEG1 [15:8], NTSEG2 [6:0].
 * DBTP: DBRP [20:16], DTSEG1 [12:8], DTSEG2 [7:4], DSJW [3:0]. */
#define NBTP_VALUE( t ) \
    ( ( ( uint32_t ) ( t ).ucSjw << 25 ) | ( ( uint32_t ) ( t ).usPrescaler << 16 ) | \
      ( ( uint32_t ) ( t ).ucSeg1 << 8 ) | ( uint32_t ) ( t ).ucSeg2 )
#define DBTP_VALUE( t ) \
    ( ( ( uint32_t ) ( t ).usPrescaler << 16 ) | ( ( uint32_t ) ( t ).ucSeg1 << 8 ) | \
      ( ( uint32_t ) ( t ).ucSeg2 << 4 ) | ( uint32_t ) ( t ).ucSjw )

/* DBTP.TDC [23]; TDCR: TDCO [14:8], TDCF [6:0] (§57.2.3.3, §57.2.3.14).
 * TDCF stays 0, which leaves the filter window off (it is on only when
 * TDCF > TDCO). The secondary sample point is the measured Tx-to-Rx delay
 * plus TDCO, in CAN clock periods (§57.2.5.4). */
#define DBTP_TDC           ( 1u << 23 )
#define TDCR_TDCO( n )     ( ( ( uint32_t ) ( n ) & 0x7Fu ) << 8 )

/* GFC: ANFS [5:4] = 0 stores standard frames no filter matched in Rx FIFO
 * 0; ANFE [3:2] = 2 rejects such extended frames; RRFS, RRFE reject remote
 * frames. With SIDFC.LSS = 0 there are no filters, so every standard data
 * frame lands in Rx FIFO 0. */
#define GFC_VALUE          ( ( 2u << 2 ) | ( 1u << 1 ) | ( 1u << 0 ) )

/* RXF0S: F0FL [6:0] fill level, F0GI [13:8] get index.
 * TXFQS: TFQPI [20:16] put index, TFQF [21] full; both hold in Tx queue
 * mode too, where TFGI and TFFL read 0 (§57.2.3.35). */
#define RXF0S_F0FL( v )    ( ( v ) & 0x7Fu )
#define RXF0S_F0GI( v )    ( ( ( v ) >> 8 ) & 0x3Fu )
#define TXFQS_TFQPI( v )   ( ( ( v ) >> 16 ) & 0x1Fu )
#define TXFQS_TFQF         ( 1u << 21 )

/* TXBC: TFQM [30] 1 Tx queue, TFQS [29:24] its size, TBSA [15:2]. */
#define TXBC_TFQM          ( 1u << 30 )

#define ILE_EINT0          ( 1u << 0 )
#define IE_RF0NE           ( 1u << 0 )

/* ---- message RAM layout ---------------------------------------------------
 *
 * Every element holds 64 data bytes (RXESC.F0DS = TXESC.TBDS = 7): two
 * header words and sixteen data words, 72 bytes. The part holds Rx FIFO 0
 * and then the Tx FIFO; the start-address fields hold byte offsets from the
 * subsystem RAM's base (their bits [1:0] are 0). */
#define ELEMENT_BYTES      72u
#define DATA_SIZE_64       7u
#define RX_FIFO_ELEMENTS   8u
#define TX_FIFO_ELEMENTS   4u

/* Element header bits (R1, T1): FDF/EDL [21], BRS [20], DLC [19:16];
 * standard identifier in R0/T0 [28:18]. */
#define T1_FDF             ( 1u << 21 )
#define T1_BRS             ( 1u << 20 )
#define DLC_SHIFT          16u
#define STD_ID_SHIFT       18u

/* How many reads of CCCR to wait for INIT to change: it changes after a
 * few CAN clock cycles, or once the bus is idle for INIT = 0. */
#define INIT_WAIT          1000000u

static inline volatile uint32_t * prvReg( const McanPort_t * pxPort, uint32_t ulOffset )
{
    return ( volatile uint32_t * ) ( pxPort->uxRegs + ulOffset );
}

static inline volatile uint32_t * prvRam( const McanPort_t * pxPort, uint32_t ulOffset )
{
    return ( volatile uint32_t * ) ( pxPort->uxRamBase + ulOffset );
}

/* The DLC of a CAN FD data length, or -1. */
static int prvDlc( uint8_t ucLength )
{
    static const uint8_t aucFd[] = { 12, 16, 20, 24, 32, 48, 64 };

    if( ucLength <= 8u )
    {
        return ucLength;
    }

    for( unsigned i = 0; i < sizeof( aucFd ); i++ )
    {
        if( aucFd[ i ] == ucLength )
        {
            return ( int ) ( 9u + i );
        }
    }

    return -1;
}

static uint8_t prvLength( uint32_t ulDlc )
{
    static const uint8_t aucLength[ 16 ] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 12, 16, 20, 24, 32, 48, 64 };

    return aucLength[ ulDlc & 0xFu ];
}

static int prvWaitInit( const McanPort_t * pxPort, uint32_t ulWanted )
{
    for( uint32_t i = 0; i < INIT_WAIT; i++ )
    {
        if( ( *prvReg( pxPort, CCCR ) & CCCR_INIT ) == ulWanted )
        {
            return MCAN_OK;
        }
    }

    return MCAN_ERR_TIMEOUT;
}

static uint32_t prvRxFifoOffset( const McanPort_t * pxPort )
{
    return pxPort->ulPartOffset;
}

static uint32_t prvTxFifoOffset( const McanPort_t * pxPort )
{
    return pxPort->ulPartOffset + RX_FIFO_ELEMENTS * ELEMENT_BYTES;
}

int xMcanInit( const McanPort_t * pxPort, const McanConfig_t * pxConfig )
{
    uint32_t ulEnd = prvTxFifoOffset( pxPort ) + TX_FIFO_ELEMENTS * ELEMENT_BYTES;

    if( ( ( pxPort->ulPartOffset & 3u ) != 0u ) ||
        ( ulEnd > pxPort->ulPartOffset + pxPort->ulPartSize ) ||
        ( ulEnd > 0x10000u ) )
    {
        return MCAN_ERR_LAYOUT;
    }

    /* The part, one word at a time. */
    for( uint32_t ulOffset = 0; ulOffset < pxPort->ulPartSize; ulOffset += 4u )
    {
        *prvRam( pxPort, pxPort->ulPartOffset + ulOffset ) = 0u;
    }

    *prvReg( pxPort, CCCR ) = CCCR_INIT;

    if( prvWaitInit( pxPort, CCCR_INIT ) != MCAN_OK )
    {
        return MCAN_ERR_TIMEOUT;
    }

    uint32_t ulCccr = CCCR_INIT | CCCR_CCE | CCCR_FDOE | CCCR_BRSE;

    if( pxConfig->xInternalLoopback )
    {
        ulCccr |= CCCR_TEST | CCCR_MON;
    }

    if( pxConfig->xOneShot )
    {
        ulCccr |= CCCR_DAR;
    }

    *prvReg( pxPort, CCCR ) = CCCR_INIT | CCCR_CCE;
    *prvReg( pxPort, CCCR ) = ulCccr;
    *prvReg( pxPort, TEST ) = pxConfig->xInternalLoopback ? TEST_LBCK : 0u;

    *prvReg( pxPort, NBTP ) = NBTP_VALUE( pxConfig->xNominal );
    *prvReg( pxPort, DBTP ) = DBTP_VALUE( pxConfig->xData ) |
                              ( pxConfig->ucTdcOffset != 0u ? DBTP_TDC : 0u );
    *prvReg( pxPort, TDCR ) = TDCR_TDCO( pxConfig->ucTdcOffset );

    *prvReg( pxPort, GFC ) = GFC_VALUE;
    *prvReg( pxPort, SIDFC ) = 0u;
    *prvReg( pxPort, XIDFC ) = 0u;
    *prvReg( pxPort, RXESC ) = DATA_SIZE_64;
    *prvReg( pxPort, TXESC ) = DATA_SIZE_64;
    /* RXF0C: blocking mode, no watermark, F0S [22:16], F0SA. */
    *prvReg( pxPort, RXF0C ) = ( RX_FIFO_ELEMENTS << 16 ) | prvRxFifoOffset( pxPort );
    /* TXBC: FIFO or queue mode, TFQS [29:24], no dedicated buffers, TBSA. */
    *prvReg( pxPort, TXBC ) = ( pxConfig->xTxQueue ? TXBC_TFQM : 0u ) | ( TX_FIFO_ELEMENTS << 24 ) |
                              prvTxFifoOffset( pxPort );

    *prvReg( pxPort, IE ) = 0u;
    *prvReg( pxPort, ILE ) = 0u;
    *prvReg( pxPort, IR ) = 0xFFFFFFFFu;

    return MCAN_OK;
}

int xMcanStart( const McanPort_t * pxPort )
{
    /* CCE goes with INIT: the configuration registers lock again. */
    *prvReg( pxPort, CCCR ) = *prvReg( pxPort, CCCR ) & ~( CCCR_INIT | CCCR_CCE );

    return prvWaitInit( pxPort, 0u );
}

int xMcanSend( const McanPort_t * pxPort, const McanFrame_t * pxFrame )
{
    int xDlc = prvDlc( pxFrame->ucLength );

    if( xDlc < 0 )
    {
        return MCAN_ERR_LENGTH;
    }

    uint32_t ulStatus = *prvReg( pxPort, TXFQS );

    if( ( ulStatus & TXFQS_TFQF ) != 0u )
    {
        return MCAN_ERR_FULL;
    }

    uint32_t ulIndex = TXFQS_TFQPI( ulStatus );
    uint32_t ulElement = prvTxFifoOffset( pxPort ) + ulIndex * ELEMENT_BYTES;
    volatile uint32_t * pulElement = prvRam( pxPort, ulElement );

    pulElement[ 0 ] = ( pxFrame->ulId & 0x7FFu ) << STD_ID_SHIFT;
    pulElement[ 1 ] = T1_FDF | ( pxFrame->ucBrs ? T1_BRS : 0u ) | ( ( uint32_t ) xDlc << DLC_SHIFT );

    /* Data as little-endian words: byte 0 in bits [7:0] of the first. */
    for( uint32_t i = 0; i < pxFrame->ucLength; i += 4u )
    {
        uint32_t ulWord = 0;

        for( uint32_t b = 0; ( b < 4u ) && ( i + b < pxFrame->ucLength ); b++ )
        {
            ulWord |= ( uint32_t ) pxFrame->aucData[ i + b ] << ( 8u * b );
        }

        pulElement[ 2u + i / 4u ] = ulWord;
    }

    __asm volatile ( "dsb" ::: "memory" );
    *prvReg( pxPort, TXBAR ) = 1u << ulIndex;

    return MCAN_OK;
}

int xMcanReceive( const McanPort_t * pxPort, McanFrame_t * pxFrame )
{
    uint32_t ulStatus = *prvReg( pxPort, RXF0S );

    if( RXF0S_F0FL( ulStatus ) == 0u )
    {
        return MCAN_ERR_EMPTY;
    }

    uint32_t ulIndex = RXF0S_F0GI( ulStatus );
    volatile uint32_t * pulElement = prvRam( pxPort, prvRxFifoOffset( pxPort ) + ulIndex * ELEMENT_BYTES );
    uint32_t ulR0 = pulElement[ 0 ];
    uint32_t ulR1 = pulElement[ 1 ];

    pxFrame->ulId = ( ulR0 >> STD_ID_SHIFT ) & 0x7FFu;
    pxFrame->ucBrs = ( ulR1 & T1_BRS ) != 0u;
    pxFrame->ucLength = prvLength( ulR1 >> DLC_SHIFT );

    for( uint32_t i = 0; i < pxFrame->ucLength; i += 4u )
    {
        uint32_t ulWord = pulElement[ 2u + i / 4u ];

        for( uint32_t b = 0; ( b < 4u ) && ( i + b < pxFrame->ucLength ); b++ )
        {
            pxFrame->aucData[ i + b ] = ( uint8_t ) ( ulWord >> ( 8u * b ) );
        }
    }

    *prvReg( pxPort, RXF0A ) = ulIndex;

    return MCAN_OK;
}

void vMcanEnableRxInterrupt( const McanPort_t * pxPort )
{
    *prvReg( pxPort, IR ) = MCAN_IR_RF0N;
    *prvReg( pxPort, ILS ) = 0u;        /* every source on line 0 */
    *prvReg( pxPort, IE ) = IE_RF0NE;
    *prvReg( pxPort, ILE ) = ILE_EINT0;
}

uint32_t ulMcanTakeInterrupts( const McanPort_t * pxPort )
{
    uint32_t ulFlags = *prvReg( pxPort, IR );

    *prvReg( pxPort, IR ) = ulFlags;
    /* The write must reach the controller before the end of interrupt the
     * caller's return leads to, or the level line may still be high. */
    __asm volatile ( "dsb" ::: "memory" );

    return ulFlags;
}

uint32_t ulMcanRelease( const McanPort_t * pxPort )
{
    return *prvReg( pxPort, CREL );
}

uint32_t ulMcanErrorCounters( const McanPort_t * pxPort )
{
    return *prvReg( pxPort, ECR );
}

uint32_t ulMcanProtocolStatus( const McanPort_t * pxPort )
{
    return *prvReg( pxPort, PSR );
}
