/* The four-core CAN gateway (rustvisor docs/archive/can_gateway_plan.md,
 * G-CAN): what the gateway (slot 0, C0C0) and the three Slaves (slots 1-3)
 * share.
 *
 *   slot  core  VM   role       its channel to the gateway
 *   0     C0C0  VM0  gateway    -
 *   1     C0C1  VM1  Slave 1    CH_GATEWAY; the gateway's CH_SLAVE( 1 )
 *   2     C1C0  VM2  Slave 2    CH_GATEWAY; the gateway's CH_SLAVE( 2 )
 *   3     C1C1  VM3  Slave 3    CH_GATEWAY; the gateway's CH_SLAVE( 3 )
 *
 * The hypervisor carries every channel (rustvisor abi/SPEC.md "Channels",
 * guest-capi's rv_channel_*): it copies a message out of the sender's memory
 * and into the receiver's ring, and no Guest maps what lies between. So a
 * Guest here knows a channel's number and the size of its ring and nothing
 * else. Where the queue is, which interrupt announces a message and whether
 * there is one is rustvisor's `can-gw` deployment (tests/boards/sr6p6-boot,
 * queue_table.rs); the hypervisor says so when the ring is attached (channel.h).
 *
 * "VMn" is the plan's name, not the hardware VMID (VMn is VmId n + 1).
 *
 * The deployment restarts each VM on its own, up to three times since reset:
 * when its Guest faults, the hypervisor clears its RAM, resets its devices
 * and enters it again, while the other three run on. A Guest that finds
 * something wrong itself faults on purpose (rv_stop, cangw.c), so that too
 * is a restart. What the others see:
 *
 *   while a VM restarts   sending to it gives RV_CHANNEL_NOT_CONNECTED; the
 *                         gateway counts the frame as dropped
 *   once it is back       the next send goes through (lCangwSend), and the
 *                         next message from it is counted as a restart
 *                         (MB_PROGRESS)
 *
 * Nothing has to be set up again between them: the gateway keeps no state
 * about a Slave, and its tables are constants. Frames under way when a VM
 * restarts are lost, as on a CAN bus whose node resets; one that a Slave's
 * last run put on the bus may still come to its next run.
 */
#ifndef CANGW_H
#define CANGW_H

#include <stdint.h>

/* ---- the channels -------------------------------------------------------- */

/* A Slave's only channel, and the gateway's with Slave n. */
#define CH_GATEWAY      0u
#define CH_SLAVE( n )   ( ( n ) - 1u )

/* ---- one message on a channel: a SocketCAN CAN FD frame (docs/archive/can_gateway_plan.md §3.1) -- */

/* Linux include/uapi/linux/can.h, little-endian. A message is the first
 * 8 + len bytes of the frame: 72 at most, one slot of a ring. Requests and
 * forwarded frames carry an 11-bit identifier; the gateway's refusals are
 * error frames (CAN_ERR_FLAG). */
#define CAN_EFF_FLAG    0x80000000u
#define CAN_RTR_FLAG    0x40000000u
#define CAN_ERR_FLAG    0x20000000u
#define CAN_SFF_MASK    0x000007FFu

#define CANFD_BRS       0x01u
#define CANFD_ESI       0x02u
#define CANFD_FDF       0x04u

#define CAN_ERR_DLC     8u
#define CANFD_MAX_DLEN  64u
#define CANFD_MTU       72u

struct canfd_frame
{
    uint32_t can_id;    /* identifier and the EFF/RTR/ERR flags */
    uint8_t len;        /* data bytes: a CAN FD data length, 0..64 */
    uint8_t flags;      /* CANFD_BRS, CANFD_ESI, CANFD_FDF */
    uint8_t __res0;
    uint8_t __res1;
    uint8_t data[ CANFD_MAX_DLEN ] __attribute__( ( aligned( 8 ) ) );
};

#define FRAME_HEADER    8u

/* A refusal: an error frame whose class bits are all 0 (not an error the
 * bus or a controller reported), data[0..3] the refused request's can_id,
 * data[4] why. Only the gateway sends one. */
#define REJECT_ACL      1u      /* the ID's sender is another VM */
#define REJECT_LENGTH   2u      /* not a well-formed request */
#define REJECT_BUS      3u      /* M_CAN_1's Tx queue stayed full */

/* Timed demo payloads end with CNTVCT[31:0] (demo_payload.h). */
#define STAMP_BYTES     4u

/* ---- the deployment's tables (docs/archive/can_gateway_plan.md §3.2, cangw.c) -------------------- */

/* The send whitelist: every identifier has exactly one sender, so a frame
 * from the bus names its source VM by its ID alone. */
typedef struct
{
    uint16_t usFirst;
    uint16_t usLast;
    uint8_t ucVm;
} CangwSender_t;

/* The subscriptions: who receives an identifier, bit n-1 for Slave n. A
 * sender subscribed to its own ID gets its echo. */
typedef struct
{
    uint16_t usId;
    uint8_t ucSlaves;
} CangwSubscription_t;

#define SLAVE_BIT( n )  ( 1u << ( ( n ) - 1u ) )
#define ALL_SLAVES      0x7u

extern const CangwSender_t axCangwSenders[];
extern const uint32_t ulCangwSenderCount;
extern const CangwSubscription_t axCangwSubscriptions[];
extern const uint32_t ulCangwSubscriptionCount;

/* The VM allowed to send `ulId` (1-3), or 0 for an ID no one may send. */
uint32_t ulCangwSender( uint32_t ulId );

/* The Slaves subscribed to `ulId`, as SLAVE_BIT()s. */
uint32_t ulCangwSubscribers( uint32_t ulId );

/* The ID that `ulVm` sends and exactly the Slaves `ulSlaves` receive, or
 * 0xFFFFFFFF if the tables have none. */
uint32_t ulCangwIdFor( uint32_t ulVm, uint32_t ulSlaves );

/* ---- the mailbox: the first 64 bytes of each RAM window ---------------- */

extern volatile uint32_t MAILBOX[ 16 ];

/* Words common to all four. */
#define MB_MAGIC        0       /* MAGIC | slot once the Guest is up */
#define MB_PROGRESS     1       /* bits [7:0]: PROGRESS_*; byte n, 1 to 3: the
                                 * restarts seen, in this run, of the VM at
                                 * the other end of channel n - 1 */
#define MB_VERSION_R0   2       /* ABI_VERSION's status */
#define MB_FAILURE      3       /* 0, what this run ended with (cangw.c), or a
                                 * Slave's failed self-test, after which it
                                 * runs on. A restart clears it, so what ended
                                 * a run is seen only once the VM stopped for
                                 * good */
#define MB_GO           15      /* `auto`'s start word: GO_WORD, then DONE_WORD */

/* The start word's values (docs/archive/can_gateway_plan.md §6.2, as rustvisor's tests/commands
 * guest::GO and guest::DONE): the debugger writes GO_WORD to every Guest
 * that answered `ok auto`; each writes DONE_WORD when its run has ended. */
#define GO_WORD         0x474F474Fu     /* "GOGO" */
#define DONE_WORD       0x444F4E45u     /* "DONE" */

/* The gateway's. */
#define MB_GW_CREL      4       /* the sending M_CAN's release (M_CAN_1;
                                 * M_CAN_2 with CAN_BUS_WIRE) */
#define MB_GW_TX        5       /* frames put on the bus */
#define MB_GW_RX        6       /* frames taken from Rx FIFO 0 */
#define MB_GW_DENIED    7       /* requests refused (any reason) */
#define MB_GW_DELIVERED 8       /* messages sent to the Slaves */
#define MB_GW_DROPPED   9       /* messages a Slave's channel did not take: full,
                                 * not attached, or over the budget */
#define MB_GW_NOT_TOLD  10      /* sent, but the Slave is told later (channel.h) */
#define MB_GW_ECR       11      /* the sending M_CAN's ECR, refreshed by stat
                                 * and, with CAN_BUS_WIRE, each time CanRx
                                 * wakes (a frame, or every 10 ms) */
#define MB_GW_CHANNEL_IRQS 12   /* channel interrupts taken */
#define MB_GW_CAN_IRQS  13      /* line 0 interrupts taken (CAN_XFER_DMA:
                                 * eDMA_0 done interrupts of channel 17) */
#define MB_GW_DMA_ES    14      /* CAN_XFER_DMA: eDMA_0 ES at an error */
#define MB_GW_TX_PSR    14      /* CAN_BUS_WIRE: M_CAN_2's PSR, each time
                                 * CanRx wakes; its TDCV is the measured
                                 * transceiver delay plus TDCO */

/* A Slave's. */
#define MB_SL_SENT      4       /* requests sent to the gateway */
#define MB_SL_RECEIVED  5       /* data frames received */
#define MB_SL_REJECTS   6       /* error frames received: refusals */
#define MB_SL_ECHO_TICKS 7      /* the self-test echo's CNTVCT ticks */
#define MB_SL_NOT_TOLD  8       /* sent, but the gateway is told later (channel.h) */
#define MB_SL_CHANNEL_IRQS 9    /* channel interrupts taken */
#define MB_SL_SELFTEST  10      /* 1 echo back, 2 reject back: 3 is both */
/* The last `auto` run's: echoes back, and their CNTVCT ticks. */
#define MB_SL_AUTO_ECHOED 11
#define MB_SL_AUTO_MIN  12
#define MB_SL_AUTO_MAX  13
#define MB_SL_AUTO_SUM  14

#define MAGIC           0x43475700u     /* "CGW" and the slot */

/* Progress. */
#define PROGRESS_MAIN       1u
#define PROGRESS_HVC        2u
#define PROGRESS_OPEN       3u  /* channels attached (gateway: CAN running) */
#define PROGRESS_SELFTEST   4u  /* Slave: self-test passed */

/* ---- shared helpers (cangw.c) ------------------------------------------ */

/* Records `code` as the failure and ends this run (rv_stop): the VM restarts,
 * or stops for good after its last restart. */
void vCangwFail( uint32_t ulCode ) __attribute__( ( noreturn ) );

/* Records in MB_PROGRESS the step reached, and one more restart of the VM at the
 * other end of channel `ulChannel`; and reads that count. From tasks. */
void vCangwProgress( uint32_t ulStep );
void vCangwPeerRestarted( uint32_t ulChannel );
uint32_t ulCangwPeerRestarts( uint32_t ulChannel );

/* CNTVCT and CNTFRQ. */
uint64_t ullCangwNow( void );
uint32_t ulCangwFrequency( void );

/* The smallest CAN FD data length that holds `n` bytes, or 0xFF past 64. */
static inline uint8_t ucCangwFdLength( uint32_t n )
{
    static const uint8_t aucFd[] = { 12, 16, 20, 24, 32, 48, 64 };

    if( n <= 8u )
    {
        return ( uint8_t ) n;
    }

    for( uint32_t i = 0; i < sizeof( aucFd ); i++ )
    {
        if( n <= aucFd[ i ] )
        {
            return aucFd[ i ];
        }
    }

    return 0xFFu;
}

#endif /* CANGW_H */
