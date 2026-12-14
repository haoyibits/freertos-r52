/* The CAN gateway Guests' FreeRTOS configuration: demo/FreeRTOSConfig.h
 * with a 24 KiB heap, which fits the 64 KiB RAM windows of slots 2 and 3.
 * The lines marked "rustvisor" follow from the port and the hypervisor and
 * stay as they are. */
#ifndef FREERTOS_CONFIG_H
#define FREERTOS_CONFIG_H

/* ---- scheduling ---- */
#define configUSE_PREEMPTION                       1
#define configUSE_TIME_SLICING                     1
#define configTICK_RATE_HZ                         1000
#define configMAX_PRIORITIES                       8
#define configMINIMAL_STACK_SIZE                   256          /* words */
#define configMAX_TASK_NAME_LEN                    16
#define configTICK_TYPE_WIDTH_IN_BITS              TICK_TYPE_WIDTH_32_BITS
#define configIDLE_SHOULD_YIELD                    1
#define configUSE_PORT_OPTIMISED_TASK_SELECTION    1

/* ---- memory: heap_4, in .bss ---- */
#define configSUPPORT_DYNAMIC_ALLOCATION           1
#define configSUPPORT_STATIC_ALLOCATION            0
#define configTOTAL_HEAP_SIZE                      ( 24 * 1024 )

/* ---- features ---- */
#define configUSE_MUTEXES                          1
#define configUSE_COUNTING_SEMAPHORES              1
#define configUSE_TIMERS                           0
#define configUSE_IDLE_HOOK                        0
#define configUSE_TICK_HOOK                        0
#define configUSE_MALLOC_FAILED_HOOK               1
#define configCHECK_FOR_STACK_OVERFLOW             2
#define INCLUDE_vTaskDelay                         1
#define INCLUDE_vTaskDelayUntil                    1
#define INCLUDE_xTaskGetSchedulerState             1

/* ---- rustvisor: the R52 GIC CPU interface ----
 * Five priority bits (ICV_CTLR.PRIbits), so 32 priorities; port.c checks
 * this against the CPU interface when configASSERT is defined.
 * Interrupts at priority values numerically at or above
 * configMAX_API_CALL_INTERRUPT_PRIORITY << 3 = 0x90 may call FreeRTOS
 * "FromISR" functions; the deployment sets each interrupt's priority, and
 * the hypervisor's own floor already keeps every Guest interrupt at 0x80 or
 * below in urgency. */
#define configUNIQUE_INTERRUPT_PRIORITIES          32
#define configMAX_API_CALL_INTERRUPT_PRIORITY      18

/* ---- rustvisor: the tick on the EL1 virtual timer (PPI 27) ---- */
void vRvSetupTickInterrupt( void );
#define configSETUP_TICK_INTERRUPT()               vRvSetupTickInterrupt()

/* ---- rustvisor: every task carries an FPU context (-mfpu=fpv5-sp-d16) ---- */
#define configUSE_TASK_FPU_SUPPORT                 2

/* ---- assertions: main.c records the line and stops ---- */
void vAssertCalled( const char * pcFile, unsigned long ulLine );
#define configASSERT( x )    do { if( ( x ) == 0 ) { vAssertCalled( __FILE__, __LINE__ ); } } while( 0 )

#endif /* FREERTOS_CONFIG_H */
