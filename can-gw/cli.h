/* The CAN gateway Guests' command line over TRACE32 FDX (guest-capi's
 * rv_fdx_*), and a small line formatter: no printf, so nothing from newlib
 * that needs a heap or system calls.
 *
 * One task owns the link (docs/archive/can_gateway_plan.md §4.2): only the CLI task calls
 * vCliPoll and xCliSend. Other tasks and interrupts hand it UiEvent_t
 * records through xCliPost, which never blocks and drops when the queue is
 * full.
 */
#ifndef CLI_H
#define CLI_H

#include <stdint.h>

#include "FreeRTOS.h"
#include "queue.h"

/* ---- a line under construction ---------------------------------------- */

#define LINE_MAX    251u        /* RV_FDX_MAX_PACKET */

typedef struct
{
    char ac[ LINE_MAX ];
    uint32_t n;
} Line_t;

void vLineStr( Line_t * pxLine, const char * pcText );
void vLineDec( Line_t * pxLine, uint32_t ulValue );
void vLineSigned( Line_t * pxLine, int32_t lValue );
void vLineHex( Line_t * pxLine, uint32_t ulValue );           /* 0x%X */
void vLineBytes( Line_t * pxLine, const uint8_t * pucData, uint32_t ulLength );  /* %02X... */
/* `ulTenths` tenths, as "12.3". */
void vLineTenths( Line_t * pxLine, uint32_t ulTenths );

/* Sends the line as one packet; drops it if the link is full or not yet
 * opened by the debugger. Clears the line. */
void vCliSend( Line_t * pxLine );
/* One line of text. */
void vCliSay( const char * pcText );

/* ---- the command line --------------------------------------------------- */

#define CLI_ARGS    8u

/* Called by vCliPoll for each command: argv[0] is the command. */
typedef void ( * CliHandler_t )( uint32_t argc, char * argv[] );

/* Called before the scheduler can run any event producer. */
void vCliCreateQueue( void );

/* Opens the link (rv_fdx_init); ends the run if that fails. */
void vCliOpen( void );

/* Takes every command waiting on the link and calls `handler` for each,
 * split at spaces. Returns the number taken. */
uint32_t ulCliPoll( CliHandler_t pxHandler );

/* `fault`'s ends, after `pxLine` said what comes: a read of `ulAddress`, which
 * the hypervisor refuses, and an undefined instruction, which this Guest takes
 * itself and ends in rv_stop. Each ends the run, so neither returns unless the
 * hypervisor let the read through. */
void vCliFaultRead( Line_t * pxLine, uint32_t ulAddress );
void vCliFaultUndefined( Line_t * pxLine );

/* Parses a number, 0x-prefixed hex or decimal; returns 0 on success. */
int xCliNumber( const char * pcText, uint32_t * pulValue );

/* Parses hex digit pairs into at most `ulMax` bytes; returns the count,
 * or -1. */
int32_t lCliHexBytes( const char * pcText, uint8_t * pucOut, uint32_t ulMax );

/* ---- events from the other tasks --------------------------------------- */

typedef struct
{
    uint8_t ucKind;     /* the Guest's own EV_* */
    uint8_t ucA;
    uint8_t ucB;
    uint8_t ucPad;
    uint16_t usId;
    uint8_t ucLength;
    uint8_t ucC;
    uint32_t ulValue;
    uint8_t aucData[ 12 ];  /* the first data bytes */
} UiEvent_t;

/* The queue the CLI task drains; created by vCliCreateQueue. */
extern QueueHandle_t xUiQueue;
/* 1 while events are not wanted (G-CAN ④'s automatic runs). */
extern volatile uint32_t ulUiQuiet;

/* Posts an event from a task (never blocks). */
void vCliPost( const UiEvent_t * pxEvent );

#endif /* CLI_H */
