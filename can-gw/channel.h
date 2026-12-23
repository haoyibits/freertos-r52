/* A CAN FD frame over a channel that the hypervisor carries: guest-capi's
 * rv_channel_* with this deployment's ring, for the gateway and the Slaves.
 */
#ifndef CHANNEL_H
#define CHANNEL_H

#include <stdint.h>

#include "rustvisor.h"
#include "rustvisor_guest.h"

#include "cangw.h"

/* Every ring: 8 messages of one CAN FD frame, 72 bytes, each behind a header
 * of four words. The deployment's queues have the same size; attaching a ring
 * that is too small fails. */
#define RING_SLOTS      8u
#define RING_WORDS      ( 4u + CANFD_MTU / 4u )

typedef struct
{
    uint32_t aulWords[ RV_CHANNEL_RING_BYTES( RING_SLOTS, RING_WORDS ) / 4u ]
        __attribute__( ( aligned( RV_CHANNEL_RING_ALIGN ) ) );
} CangwRing_t;

/* The receiving end of a channel. */
typedef struct
{
    rv_channel xChannel;
    uint32_t ulChannel;
    CangwRing_t xRing;
    uint32_t ulIrq;     /* that announces messages; 0: call rv_channel_fetch */
} CangwRx_t;

/* This Guest's receiving ends, by channel number; each belongs to the task
 * that attached it. In channel.c, whose data is linked after every task's
 * stack: a trace of the rings then does not record the stacks as well
 * (rustvisor debug/can_gw_etr_arm.cmm). */
#if SLOT == 0
#define CHANNELS        3u      /* the gateway: one with each Slave */
#else
#define CHANNELS        1u      /* a Slave: the one with the gateway */
#endif
extern CangwRx_t xCangwRx[ CHANNELS ];

/* Attaches `pxRx`'s ring to channel `ulChannel` and sets `pxHandler` for the
 * interrupt that announces its messages, if the deployment gives one; several
 * channels may share it. Ends the run if either fails. From the task that
 * calls xCangwReceive. */
void vCangwAttach( CangwRx_t * pxRx, uint32_t ulChannel, RvIrqHandler_t pxHandler );

/* Sends the frame, its first 8 + len bytes, on channel `ulChannel`. Never
 * waits; if the receiver restarted since the last send, tries its new run once.
 * Returns 0, or guest-capi's RV_CHANNEL_* error with nothing sent.
 * `pulNotTold` is counted up if the receiver has not been told yet: it is told
 * of a later message, or by the hypervisor's own look, at most 10 ms later. */
int32_t lCangwSend( uint32_t ulChannel, const struct canfd_frame * pxFrame, volatile uint32_t * pulNotTold );

/* Takes the next message into `pxFrame` and its length into `pulLength`.
 * Returns 1, or 0 if there is none. Counts a restart of the sender in
 * MB_PROGRESS. Ends the run on an error that would stay (the ring is
 * damaged). */
int xCangwReceive( CangwRx_t * pxRx, struct canfd_frame * pxFrame, uint32_t * pulLength );

#endif /* CHANNEL_H */
