/* M_CAN frames by eDMA through the DMU: see mcandma.h. Offsets: RM0496
 * Rev 3 §15.4 and the vendor SVD (EDMA_0, DMAMUX_1_SYS_0); the DMU's
 * virtual buffers §60.2.2 Table 1408. */
#include <stddef.h>

#include "mcandma.h"

/* ---- eDMA ----------------------------------------------------------------- */

#define EDMA_ES        0x004u   /* VLD [31] */
#define EDMA_ERQL      0x00Cu   /* request enables of channels 0-31 */
#define EDMA_SEEI      0x019u   /* enable the error interrupt of channel n */
#define EDMA_CERQ      0x01Au   /* clear ERQ of channel n (write n) */
#define EDMA_SERQ      0x01Bu   /* set ERQ of channel n */
#define EDMA_CDNE      0x01Cu   /* clear DONE of channel n */
#define EDMA_CERR      0x01Eu   /* clear the error of channel n */
#define EDMA_CINT      0x01Fu   /* clear the interrupt flag of channel n */
#define EDMA_INTL      0x024u   /* interrupt flags of channels 0-31 */
#define EDMA_TCD( n )  ( 0x1000u + 0x20u * ( n ) )

/* TCD words, from the channel's TCD. */
#define TCD_SADDR      0x00u
#define TCD_SOFF       0x04u    /* 16 bits */
#define TCD_ATTR       0x06u    /* 16 bits */
#define TCD_NBYTES     0x08u
#define TCD_SLAST      0x0Cu
#define TCD_DADDR      0x10u
#define TCD_DOFF       0x14u    /* 16 bits */
#define TCD_CITER      0x16u    /* 16 bits */
#define TCD_DLASTSGA   0x18u
#define TCD_CSR        0x1Cu    /* 16 bits */
#define TCD_BITER      0x1Eu    /* 16 bits */

#define ATTR_32BIT     0x0202u  /* SSIZE = DSIZE = 2: words */
#define CSR_INTMAJOR   ( 1u << 1 )
#define CSR_DREQ       ( 1u << 3 )
#define CSR_DONE       ( 1u << 7 )

/* DMAMUX CHCFGn: one byte per channel, from channel 16; ENBL [7],
 * SOURCE [5:0]. */
#define CHCFG_ENBL     0x80u

/* How long xMcanDmaSend waits for the previous frame's copy. */
#define TX_POLLS       2000u

/* ---- DMU ------------------------------------------------------------------ */

#define DMU_TX         0x200u
#define DMU_RX0        0x280u
#define ELEMENT_WORDS  18u      /* two header words and 64 data bytes */
#define ELEMENT_BYTES  ( 4u * ELEMENT_WORDS )

/* Element header bits, as mcan.c. */
#define T1_FDF         ( 1u << 21 )
#define T1_BRS         ( 1u << 20 )
#define DLC_SHIFT      16u
#define STD_ID_SHIFT   18u

static inline volatile uint8_t * prvByte( uintptr_t uxBase, uint32_t ulOffset )
{
    return ( volatile uint8_t * ) ( uxBase + ulOffset );
}

static inline volatile uint16_t * prvHalf( uintptr_t uxBase, uint32_t ulOffset )
{
    return ( volatile uint16_t * ) ( uxBase + ulOffset );
}

static inline volatile uint32_t * prvWord( uintptr_t uxBase, uint32_t ulOffset )
{
    return ( volatile uint32_t * ) ( uxBase + ulOffset );
}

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

/* One major iteration of `ulBytes` from `ulSource` to `ulDest`, words both
 * ways, both addresses back to where they started after it, stopping the
 * channel's requests at its end (DREQ). */
static void prvProgram( const McanDma_t * pxDma, uint8_t ucChannel, uint32_t ulSource,
                        uint32_t ulDest, uint32_t ulBytes, uint16_t usCsr )
{
    uintptr_t uxTcd = pxDma->uxEdma + EDMA_TCD( ucChannel );

    *prvWord( uxTcd, TCD_SADDR ) = ulSource;
    *prvHalf( uxTcd, TCD_SOFF ) = 4u;
    *prvHalf( uxTcd, TCD_ATTR ) = ATTR_32BIT;
    *prvWord( uxTcd, TCD_NBYTES ) = ulBytes;
    *prvWord( uxTcd, TCD_SLAST ) = ( uint32_t ) -( int32_t ) ulBytes;
    *prvWord( uxTcd, TCD_DADDR ) = ulDest;
    *prvHalf( uxTcd, TCD_DOFF ) = 4u;
    *prvHalf( uxTcd, TCD_CITER ) = 1u;
    *prvWord( uxTcd, TCD_DLASTSGA ) = ( uint32_t ) -( int32_t ) ulBytes;
    *prvHalf( uxTcd, TCD_BITER ) = 1u;
    *prvHalf( uxTcd, TCD_CSR ) = usCsr;
}

static uint16_t prvCsr( const McanDma_t * pxDma, uint8_t ucChannel )
{
    return *prvHalf( pxDma->uxEdma + EDMA_TCD( ucChannel ), TCD_CSR );
}

int xMcanDmaInit( const McanDma_t * pxDma )
{
    if( ( pxDma->ucTxChannel < 16u ) || ( pxDma->ucTxChannel > 31u ) ||
        ( pxDma->ucRxChannel < 16u ) || ( pxDma->ucRxChannel > 31u ) ||
        ( ( pxDma->uxTxSlot & 3u ) != 0u ) || ( ( pxDma->uxRxSlot & 3u ) != 0u ) )
    {
        return MCAN_ERR_LAYOUT;
    }

    /* Both channels idle and clean before they are routed. */
    *prvByte( pxDma->uxEdma, EDMA_CERQ ) = pxDma->ucTxChannel;
    *prvByte( pxDma->uxEdma, EDMA_CERQ ) = pxDma->ucRxChannel;
    *prvByte( pxDma->uxEdma, EDMA_CERR ) = pxDma->ucTxChannel;
    *prvByte( pxDma->uxEdma, EDMA_CERR ) = pxDma->ucRxChannel;
    *prvByte( pxDma->uxEdma, EDMA_CINT ) = pxDma->ucTxChannel;
    *prvByte( pxDma->uxEdma, EDMA_CINT ) = pxDma->ucRxChannel;

    /* A CHCFG is changed only while disabled (RM0496 §5.3.13). */
    volatile uint8_t * pucTx = prvByte( pxDma->uxDmamux, pxDma->ucTxChannel - 16u );
    volatile uint8_t * pucRx = prvByte( pxDma->uxDmamux, pxDma->ucRxChannel - 16u );

    *pucTx = 0u;
    *pucRx = 0u;
    *pucTx = CHCFG_ENBL | pxDma->ucTxSource;
    *pucRx = CHCFG_ENBL | pxDma->ucRxSource;

    /* Tx: programmed per frame (xMcanDmaSend). */
    *prvByte( pxDma->uxEdma, EDMA_SEEI ) = pxDma->ucTxChannel;
    *prvByte( pxDma->uxEdma, EDMA_SEEI ) = pxDma->ucRxChannel;

    /* Rx: one whole element per request, as RXESC.F0DS = 7 makes it (the
     * trigger address is R17, §60.3.2.1). */
    prvProgram( pxDma, pxDma->ucRxChannel, ( uint32_t ) ( pxDma->uxDmu + DMU_RX0 ),
                ( uint32_t ) pxDma->uxRxSlot, ELEMENT_BYTES, CSR_DREQ | CSR_INTMAJOR );
    *prvByte( pxDma->uxEdma, EDMA_CDNE ) = pxDma->ucRxChannel;
    __asm volatile ( "dsb" ::: "memory" );
    *prvByte( pxDma->uxEdma, EDMA_SERQ ) = pxDma->ucRxChannel;

    return MCAN_OK;
}

int xMcanDmaSend( const McanDma_t * pxDma, const McanFrame_t * pxFrame )
{
    int xDlc = prvDlc( pxFrame->ucLength );

    if( xDlc < 0 )
    {
        return MCAN_ERR_LENGTH;
    }

    /* The previous frame left the buffer once its major loop ended, which
     * clears the channel's ERQ (DREQ). That takes one copy while the Tx
     * FIFO or queue has room, so wait a little before calling it full. */
    uint32_t ulTxBit = 1u << pxDma->ucTxChannel;
    uint32_t ulPolls = 0;

    while( ( *prvWord( pxDma->uxEdma, EDMA_ERQL ) & ulTxBit ) != 0u )
    {
        if( ++ulPolls == TX_POLLS )
        {
            return MCAN_ERR_FULL;
        }
    }

    volatile uint32_t * pulSlot = ( volatile uint32_t * ) pxDma->uxTxSlot;
    uint32_t ulWords = 2u + ( pxFrame->ucLength + 3u ) / 4u;

    pulSlot[ 0 ] = ( pxFrame->ulId & 0x7FFu ) << STD_ID_SHIFT;
    pulSlot[ 1 ] = T1_FDF | ( pxFrame->ucBrs ? T1_BRS : 0u ) | ( ( uint32_t ) xDlc << DLC_SHIFT );

    for( uint32_t i = 0; i < pxFrame->ucLength; i += 4u )
    {
        uint32_t ulWord = 0;

        for( uint32_t b = 0; ( b < 4u ) && ( i + b < pxFrame->ucLength ); b++ )
        {
            ulWord |= ( uint32_t ) pxFrame->aucData[ i + b ] << ( 8u * b );
        }

        pulSlot[ 2u + i / 4u ] = ulWord;
    }

    /* Exactly the words up to the trigger address Tn, which the DMU derives
     * from FDF and DLC (§60.3.1.1): the element is queued on the last. */
    prvProgram( pxDma, pxDma->ucTxChannel, ( uint32_t ) pxDma->uxTxSlot,
                ( uint32_t ) ( pxDma->uxDmu + DMU_TX ), 4u * ulWords, CSR_DREQ );
    __asm volatile ( "dsb" ::: "memory" );
    *prvByte( pxDma->uxEdma, EDMA_SERQ ) = pxDma->ucTxChannel;

    return MCAN_OK;
}

int xMcanDmaReceive( const McanDma_t * pxDma, McanFrame_t * pxFrame )
{
    if( ( prvCsr( pxDma, pxDma->ucRxChannel ) & CSR_DONE ) == 0u )
    {
        return MCAN_ERR_EMPTY;
    }

    const volatile uint32_t * pulSlot = ( const volatile uint32_t * ) pxDma->uxRxSlot;
    uint32_t ulR0 = pulSlot[ 0 ];
    uint32_t ulR1 = pulSlot[ 1 ];

    pxFrame->ulId = ( ulR0 >> STD_ID_SHIFT ) & 0x7FFu;
    pxFrame->ucBrs = ( ulR1 & T1_BRS ) != 0u;
    pxFrame->ucLength = prvLength( ulR1 >> DLC_SHIFT );

    for( uint32_t i = 0; i < pxFrame->ucLength; i += 4u )
    {
        uint32_t ulWord = pulSlot[ 2u + i / 4u ];

        for( uint32_t b = 0; ( b < 4u ) && ( i + b < pxFrame->ucLength ); b++ )
        {
            pxFrame->aucData[ i + b ] = ( uint8_t ) ( ulWord >> ( 8u * b ) );
        }
    }

    /* The slot is read: the next request may overwrite it. */
    *prvByte( pxDma->uxEdma, EDMA_CDNE ) = pxDma->ucRxChannel;
    __asm volatile ( "dsb" ::: "memory" );
    *prvByte( pxDma->uxEdma, EDMA_SERQ ) = pxDma->ucRxChannel;

    return MCAN_OK;
}

int xMcanDmaTakeInterrupt( const McanDma_t * pxDma )
{
    uint32_t ulFlags = *prvWord( pxDma->uxEdma, EDMA_INTL );

    *prvByte( pxDma->uxEdma, EDMA_CINT ) = pxDma->ucRxChannel;
    *prvByte( pxDma->uxEdma, EDMA_CINT ) = pxDma->ucTxChannel;
    /* The flag must clear before the end of interrupt: the line is level. */
    __asm volatile ( "dsb" ::: "memory" );

    return ( ulFlags & ( 1u << pxDma->ucRxChannel ) ) != 0u;
}

uint32_t ulMcanDmaErrorStatus( const McanDma_t * pxDma )
{
    return *prvWord( pxDma->uxEdma, EDMA_ES );
}
