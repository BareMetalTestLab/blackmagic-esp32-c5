#pragma once

/* The RTT console: stdio redirected onto SEGGER RTT channel 0 (write wrap in
 * console.c) and a polled line CLI over the down buffer (the rhs pattern:
 * getchar never blocks). */
void console_cli_start(void);
