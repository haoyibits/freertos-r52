/* Moving M_CAN frames with eDMA through the M_CAN's DMA interface (DMU),
 * for a FreeRTOS Guest under rustvisor that is given a whole eDMA instance
 * and a DMA buffer (rustvisor docs/archive/can_gateway_plan.md §3.3,
 * the `can-gw-dma` deployment).
 *
 * The DMU maps the element at the put index of the Tx FIFO or queue, and
 * the head element of Rx FIFO 0, to fixed "virtual buffers" in the
 * controller's registers, 72 bytes each (RM0496 Rev 3 §60.1.2, Table
 * 1407): writing a Tx element there word by word queues it and sends it,
 * reading an Rx element there word by word takes it from the FIFO and
 * acknowledges it. The DMU asks the eDMA for each one: `dmu_txr` while the
 * Tx FIFO or queue is not full, `dmu_rx0r` while Rx FIFO 0 is not empty.
 *
 * Two channels of one eDMA, both fed by its DMAMUX:
 *
 *   Tx  copies one element staged in the buffer to the Tx virtual buffer.
 *       It is enabled for each frame and stops after it (DREQ): `dmu_txr`
 *       is asserted whenever there is room, so an enabled channel with
 *       nothing staged would send its old element again.
 *   Rx  copies one element from the Rx virtual buffer to the buffer and
 *       stops after it (DREQ), raising its done interrupt. The task that
 *       decodes it enables the channel again; frames that arrive meanwhile
 *       wait in Rx FIFO 0.
 *
 * The controller is set up by mcan.c as before (xMcanInit, xMcanStart):
 * the DMU starts itself when CCCR.CCE goes from 1 to 0 (§60.3.6), and the
 * FIFOs' places and element sizes stay the M_CAN's. The buffer must be
 * memory the eDMA may reach (the deployment's DMA buffer, which the NoC
 * firewall admits it to and nothing else) and Non-cacheable for this core.
 *
 * Register and field names: RM0496 Rev 3 chapter 15 (eDMA), §5.3.13
 * (DMAMUX) and chapter 60 (DMU), checked against the vendor SVD (EDMA_0,
 * DMAMUX_1_SYS_0).
 */
#ifndef MCANDMA_H
#define MCANDMA_H

#include <stdint.h>

#include "mcan.h"

typedef struct
{
    uintptr_t uxDmu;        /* the controller's registers: the virtual
                             * buffers are at +0x200 (Tx) and +0x280 (Rx 0) */
    uintptr_t uxEdma;       /* the eDMA instance's registers */
    uintptr_t uxDmamux;     /* the DMAMUX of channels 16-31 */
    uint8_t ucTxChannel;    /* eDMA channel, 16-31 */
    uint8_t ucRxChannel;
    uint8_t ucTxSource;     /* DMAMUX request source of dmu_txr */
    uint8_t ucRxSource;     /* of dmu_rx0r */
    uintptr_t uxTxSlot;     /* 72 bytes of the DMA buffer, word aligned */
    uintptr_t uxRxSlot;     /* 72 more */
} McanDma_t;

/* Route both requests to their channels, enable both channels' error
 * interrupts, program the Rx channel and enable it. Call after
 * xMcanStart. */
int xMcanDmaInit( const McanDma_t * pxDma );

/* Stage the frame and let the Tx channel send it. MCAN_ERR_FULL if the
 * previous frame has not left the buffer after a short wait (the Tx FIFO
 * or queue is full). */
int xMcanDmaSend( const McanDma_t * pxDma, const McanFrame_t * pxFrame );

/* The frame the Rx channel brought, if it has finished one; then enable
 * it for the next, even on MCAN_ERR_FORMAT. MCAN_ERR_EMPTY otherwise. */
int xMcanDmaReceive( const McanDma_t * pxDma, McanFrame_t * pxFrame );

/* For the done interrupt of the channels' group: clear both channels'
 * interrupt flags and return whether the Rx channel's was set. */
int xMcanDmaTakeInterrupt( const McanDma_t * pxDma );

/* eDMA ES, for the error interrupt: VLD bit 31 once an error is recorded. */
uint32_t ulMcanDmaErrorStatus( const McanDma_t * pxDma );

#endif /* MCANDMA_H */
