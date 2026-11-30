/* The demo Guest: FreeRTOS on one core under rustvisor.
 *
 * One hypercall (ABI_VERSION) before the scheduler, then two tasks: the
 * producer wakes every 10 ticks and sends its count on a queue, the
 * consumer, at a higher priority, waits on the queue. Both run only if the
 * tick (the virtual timer's PPI 27, injected by EL2), the context switch
 * from an interrupt and the SVC yield all work.
 *
 * Mailbox at the start of the RAM window (0x60010000), in words:
 *
 *   0x00  magic 0x52544F53 ("RTOS"), written once both tasks have run
 *         100 rounds
 *   0x04  progress: 1 main entered, 2 hypercall returned, 3 the first task
 *         ran, 4 magic written
 *   0x08  ABI_VERSION r0 (status)
 *   0x0C  ABI_VERSION r1 (version)
 *   0x10  ticks (xTaskGetTickCount), updated by the producer
 *   0x14  producer rounds
 *   0x18  consumer rounds, each with the value it expected
 *   0x1C  failure: 0 none, else the line of a failed assertion, or
 *         0xF0000000 | n for hook n (1 stack overflow, 2 malloc failed,
 *         3 a queue operation failed or a value came out of order)
 */
#include <stdint.h>

#include "FreeRTOS.h"
#include "task.h"
#include "queue.h"
#include "rustvisor.h"

#define MAILBOX       ( ( volatile uint32_t * ) 0x60010000u )
#define MAGIC         0x52544F53u
#define ROUNDS        100u

enum
{
    MB_MAGIC, MB_PROGRESS, MB_VERSION_R0, MB_VERSION_R1, MB_TICKS,
    MB_PRODUCER, MB_CONSUMER, MB_FAILURE
};

static QueueHandle_t xQueue;

static void prvFail( uint32_t ulCode )
{
    MAILBOX[ MB_FAILURE ] = ulCode;
    __asm volatile ( "dsb" ::: "memory" );
    rv_stop();
}

static void prvProducer( void * pvParameters )
{
    TickType_t xWake = xTaskGetTickCount();
    uint32_t ulRound = 0;

    ( void ) pvParameters;
    MAILBOX[ MB_PROGRESS ] = 3;

    for( ; ; )
    {
        vTaskDelayUntil( &xWake, pdMS_TO_TICKS( 10 ) );
        ulRound++;
        MAILBOX[ MB_TICKS ] = xTaskGetTickCount();
        MAILBOX[ MB_PRODUCER ] = ulRound;
        if( xQueueSend( xQueue, &ulRound, portMAX_DELAY ) != pdPASS )
        {
            prvFail( 0xF0000003u );
        }
    }
}

static void prvConsumer( void * pvParameters )
{
    uint32_t ulExpected = 1, ulValue;

    ( void ) pvParameters;

    for( ; ; )
    {
        if( ( xQueueReceive( xQueue, &ulValue, portMAX_DELAY ) != pdPASS ) || ( ulValue != ulExpected ) )
        {
            prvFail( 0xF0000003u );
        }

        MAILBOX[ MB_CONSUMER ] = ulExpected;

        if( ulExpected == ROUNDS )
        {
            __asm volatile ( "dsb" ::: "memory" );
            MAILBOX[ MB_MAGIC ] = MAGIC;
            MAILBOX[ MB_PROGRESS ] = 4;
        }

        ulExpected++;
    }
}

int main( void )
{
    MAILBOX[ MB_PROGRESS ] = 1;

    RvHvcResult_t xVersion = xRvHvc( RV_FN_ABI_VERSION, 0, 0, 0 );
    MAILBOX[ MB_VERSION_R0 ] = xVersion.r0;
    MAILBOX[ MB_VERSION_R1 ] = xVersion.r1;
    MAILBOX[ MB_PROGRESS ] = 2;

    xQueue = xQueueCreate( 4, sizeof( uint32_t ) );
    if( ( xQueue == NULL ) ||
        ( xTaskCreate( prvProducer, "producer", configMINIMAL_STACK_SIZE, NULL, 1, NULL ) != pdPASS ) ||
        ( xTaskCreate( prvConsumer, "consumer", configMINIMAL_STACK_SIZE, NULL, 2, NULL ) != pdPASS ) )
    {
        prvFail( 0xF0000002u );
    }

    vTaskStartScheduler();

    /* Only if the idle task could not be created. */
    prvFail( 0xF0000002u );
}

void vAssertCalled( const char * pcFile, unsigned long ulLine )
{
    ( void ) pcFile;
    prvFail( ( uint32_t ) ulLine );
}

void vApplicationStackOverflowHook( TaskHandle_t xTask, char * pcTaskName )
{
    ( void ) xTask;
    ( void ) pcTaskName;
    prvFail( 0xF0000001u );
}

void vApplicationMallocFailedHook( void )
{
    prvFail( 0xF0000002u );
}
