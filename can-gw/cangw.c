/* What the gateway and the Slaves share: the deployment's two tables,
 * failure, the counter and the FreeRTOS hooks. */
#include <stdint.h>

#include "FreeRTOS.h"
#include "task.h"
#include "rustvisor.h"

#include "cangw.h"

/* ---- the deployment's tables (docs/archive/can_gateway_plan.md §3.2) ------------------------------
 *
 * Fixed when the deployment is written: the gateway only looks them up and never reads meaning into an
 * ID's bits. The demo's IDs keep their old shape, 0xVT1 for a frame VM V
 * sends to T (0 itself, F every other Slave), but only as rows here. */

const CangwSender_t axCangwSenders[] =
{
    { 0x100u, 0x1FFu, 1u },
    { 0x200u, 0x2FFu, 2u },
    { 0x300u, 0x3FFu, 3u },
};
const uint32_t ulCangwSenderCount = sizeof( axCangwSenders ) / sizeof( axCangwSenders[ 0 ] );

const CangwSubscription_t axCangwSubscriptions[] =
{
    { 0x101u, SLAVE_BIT( 1 ) },     /* VM1's echo */
    { 0x121u, SLAVE_BIT( 2 ) },
    { 0x131u, SLAVE_BIT( 3 ) },
    { 0x1F1u, SLAVE_BIT( 2 ) | SLAVE_BIT( 3 ) },
    { 0x201u, SLAVE_BIT( 2 ) },     /* VM2's echo */
    { 0x211u, SLAVE_BIT( 1 ) },
    { 0x231u, SLAVE_BIT( 3 ) },
    { 0x2F1u, SLAVE_BIT( 1 ) | SLAVE_BIT( 3 ) },
    { 0x301u, SLAVE_BIT( 3 ) },     /* VM3's echo */
    { 0x311u, SLAVE_BIT( 1 ) },
    { 0x321u, SLAVE_BIT( 2 ) },
    { 0x3F1u, SLAVE_BIT( 1 ) | SLAVE_BIT( 2 ) },
};
const uint32_t ulCangwSubscriptionCount = sizeof( axCangwSubscriptions ) / sizeof( axCangwSubscriptions[ 0 ] );

uint32_t ulCangwSender( uint32_t ulId )
{
    for( uint32_t i = 0; i < ulCangwSenderCount; i++ )
    {
        if( ( ulId >= axCangwSenders[ i ].usFirst ) && ( ulId <= axCangwSenders[ i ].usLast ) )
        {
            return axCangwSenders[ i ].ucVm;
        }
    }

    return 0;
}

uint32_t ulCangwSubscribers( uint32_t ulId )
{
    for( uint32_t i = 0; i < ulCangwSubscriptionCount; i++ )
    {
        if( axCangwSubscriptions[ i ].usId == ulId )
        {
            return axCangwSubscriptions[ i ].ucSlaves;
        }
    }

    return 0;
}

uint32_t ulCangwIdFor( uint32_t ulVm, uint32_t ulSlaves )
{
    for( uint32_t i = 0; i < ulCangwSubscriptionCount; i++ )
    {
        uint32_t ulId = axCangwSubscriptions[ i ].usId;

        if( ( axCangwSubscriptions[ i ].ucSlaves == ulSlaves ) && ( ulCangwSender( ulId ) == ulVm ) )
        {
            return ulId;
        }
    }

    return 0xFFFFFFFFu;
}

/* ---- failure, progress and time ------------------------------------------ */

/* In place of start.S's, which waits forever: ends the run with a stage-2
 * fault, which the hypervisor answers with a restart of the VM. 0x60000000 is
 * the hypervisor's RAM, which it maps for no Guest. Reached from vCangwFail
 * and from every EL1 exception the port does not handle, in A32 state and in
 * any mode, perhaps without a usable stack: hence A32, and no stack. */
__attribute__( ( naked, noreturn, target( "arm" ) ) ) void rv_stop( void )
{
    __asm volatile (
        "cpsid  aif                 \n"
        "movw   r12, #0x0000        \n"
        "movt   r12, #0x6000        \n"
        "1: ldr r12, [r12]          \n"
        "b      1b                  \n" );
}

void vCangwFail( uint32_t ulCode )
{
    MAILBOX[ MB_FAILURE ] = ulCode;
    __asm volatile ( "dsb" ::: "memory" );
    rv_stop();
}

void vCangwProgress( uint32_t ulStep )
{
    taskENTER_CRITICAL();
    MAILBOX[ MB_PROGRESS ] = ( MAILBOX[ MB_PROGRESS ] & ~0xFFu ) | ulStep;
    taskEXIT_CRITICAL();
}

/* At most 255 restarts fit; the deployment allows three. */
void vCangwPeerRestarted( uint32_t ulChannel )
{
    taskENTER_CRITICAL();
    MAILBOX[ MB_PROGRESS ] = MAILBOX[ MB_PROGRESS ] + ( 0x100u << ( 8u * ulChannel ) );
    taskEXIT_CRITICAL();
}

uint32_t ulCangwPeerRestarts( uint32_t ulChannel )
{
    return ( MAILBOX[ MB_PROGRESS ] >> ( 8u * ( ulChannel + 1u ) ) ) & 0xFFu;
}

uint64_t ullCangwNow( void )
{
    uint32_t ulLow, ulHigh;

    __asm volatile ( "ISB\n MRRC p15, 1, %0, %1, c14" : "=r" ( ulLow ), "=r" ( ulHigh ) ); /* CNTVCT */
    return ( ( uint64_t ) ulHigh << 32 ) | ulLow;
}

uint32_t ulCangwFrequency( void )
{
    uint32_t ulValue;

    __asm volatile ( "MRC p15, 0, %0, c14, c0, 0" : "=r" ( ulValue ) ); /* CNTFRQ */
    return ulValue;
}

/* ---- FreeRTOS hooks: record and end the run ------------------------------------ */

void vAssertCalled( const char * pcFile, unsigned long ulLine )
{
    ( void ) pcFile;
    vCangwFail( ( uint32_t ) ulLine );
}

void vApplicationStackOverflowHook( TaskHandle_t xTask, char * pcTaskName )
{
    ( void ) xTask;
    ( void ) pcTaskName;
    vCangwFail( 0xF0000001u );
}

void vApplicationMallocFailedHook( void )
{
    vCangwFail( 0xF0000002u );
}
