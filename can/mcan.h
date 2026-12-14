/* A small driver for one Bosch M_CAN (release 3.3) on the ST SR6P6, for a
 * FreeRTOS Guest under rustvisor.
 *
 * What it does: CAN FD with bit rate switching, one Rx FIFO (FIFO 0) that
 * accepts every standard frame, four Tx buffers run as a FIFO or as a
 * queue, transmitter delay compensation for the data phase on a real bus,
 * and optionally the M_CAN's internal loopback (a frame sent is received
 * by the same controller, the Tx pin held recessive). What it does not do:
 * filters, dedicated Rx/Tx buffers, extended identifiers, the Tx event
 * FIFO, error recovery.
 *
 * What it never touches: clocks, resets, pins, the GIC. The hypervisor
 * turns the controller's clocks and its protocol clock on when the
 * deployment grants it, and owns the pins and the interrupt routing; this
 * driver only writes the controller's registers and its part of the
 * message RAM, the two windows the Guest is given.
 *
 * Register and field names are those of RM0496 Rev 3 chapter 57 (M_CAN).
 */
#ifndef MCAN_H
#define MCAN_H

#include <stdint.h>

/* One controller and its part of the message RAM. */
typedef struct
{
    uintptr_t uxRegs;       /* the controller's registers (CREL at +0) */
    uintptr_t uxRamBase;    /* the subsystem's message RAM: the start
                             * addresses in the registers count from here */
    uint32_t ulPartOffset;  /* this controller's part, in bytes from
                             * uxRamBase, 4-byte aligned */
    uint32_t ulPartSize;    /* its length in bytes */
} McanPort_t;

/* Bit timing, as the register fields hold it (each value minus one). */
typedef struct
{
    uint16_t usPrescaler;   /* time quanta of one bit: clock / (n + 1) */
    uint8_t ucSeg1;         /* propagation and phase 1, in time quanta - 1 */
    uint8_t ucSeg2;         /* phase 2, in time quanta - 1 */
    uint8_t ucSjw;          /* resynchronisation jump width - 1 */
} McanBitTiming_t;

typedef struct
{
    McanBitTiming_t xNominal;   /* arbitration phase (NBTP) */
    McanBitTiming_t xData;      /* data phase with bit rate switching (DBTP) */
    int xInternalLoopback;      /* nonzero: TEST.LBCK with CCCR.MON */
    int xTxQueue;               /* nonzero: the Tx buffers are a queue
                                 * (TXBC.TFQM), which sends the lowest ID
                                 * waiting first; zero: a FIFO, which sends
                                 * in the order queued */
    uint8_t ucTdcOffset;        /* nonzero: transmitter delay compensation
                                 * on (DBTP.TDC), with the secondary sample
                                 * point this many CAN clock periods after
                                 * the measured delay (TDCR.TDCO, 1-127);
                                 * zero: off, as in internal loopback, where
                                 * there is no transceiver delay */
    int xOneShot;               /* nonzero: no automatic retransmission
                                 * (CCCR.DAR): a frame that loses
                                 * arbitration or meets an error, a missing
                                 * acknowledge included, is sent once and
                                 * dropped; zero: retried until sent */
} McanConfig_t;

/* A frame: standard identifier, CAN FD, up to 64 data bytes. */
typedef struct
{
    uint32_t ulId;          /* 11-bit standard identifier */
    uint8_t ucLength;       /* data bytes: 0-8, 12, 16, 20, 24, 32, 48, 64 */
    uint8_t ucBrs;          /* nonzero: data phase at the data bit rate */
    uint8_t ucEsi;          /* Rx only: error state indicator from R0 */
    uint8_t aucData[ 64 ];
} McanFrame_t;

/* Results. */
#define MCAN_OK               0
#define MCAN_ERR_TIMEOUT      ( -1 )    /* INIT did not change */
#define MCAN_ERR_LAYOUT       ( -2 )    /* the sections do not fit the part */
#define MCAN_ERR_FULL         ( -3 )    /* the Tx FIFO or queue is full */
#define MCAN_ERR_EMPTY        ( -4 )    /* the Rx FIFO is empty */
#define MCAN_ERR_LENGTH       ( -5 )    /* not a CAN FD data length */
#define MCAN_ERR_FORMAT       ( -6 )    /* consumed an unsupported Rx element */

/* Zero the port's part of the message RAM with word writes (its ECC takes
 * only 32-bit writes, RM0496 §56.8.1, and a word read before it was ever
 * written may report an ECC error), put the controller in configuration
 * mode, program the bit timing, the RAM layout and the test mode, and
 * leave it in configuration mode. Interrupts stay disabled. */
int xMcanInit( const McanPort_t * pxPort, const McanConfig_t * pxConfig );

/* Leave configuration mode: the controller joins the bus (or its
 * loopback) after 11 recessive bits. */
int xMcanStart( const McanPort_t * pxPort );

/* Queue a frame in the Tx FIFO or queue: at the put index, which is valid
 * in both modes while TXFQS.TFQF is 0 (RM0496 §57.2.11.3, §57.2.11.4). */
int xMcanSend( const McanPort_t * pxPort, const McanFrame_t * pxFrame );

/* Take one Rx FIFO 0 element. On MCAN_ERR_FORMAT it was acknowledged
 * without copying its payload. Continue draining until MCAN_ERR_EMPTY. */
int xMcanReceive( const McanPort_t * pxPort, McanFrame_t * pxFrame );

/* Raise interrupt line 0 for each new frame in Rx FIFO 0 (IE.RF0NE on
 * line 0, ILE.EINT0). Call after xMcanStart. */
void vMcanEnableRxInterrupt( const McanPort_t * pxPort );

/* Read IR and clear the flags read (write 1 to clear). Line 0 drops once
 * no enabled flag on it is set, so an interrupt handler calls this before
 * it returns. */
uint32_t ulMcanTakeInterrupts( const McanPort_t * pxPort );

/* IR.RF0N: a new frame in Rx FIFO 0. */
#define MCAN_IR_RF0N          ( 1u << 0 )

/* Raw registers, for reports. */
uint32_t ulMcanRelease( const McanPort_t * pxPort );         /* CREL */
uint32_t ulMcanErrorCounters( const McanPort_t * pxPort );   /* ECR */
uint32_t ulMcanProtocolStatus( const McanPort_t * pxPort );  /* PSR */

#endif /* MCAN_H */
