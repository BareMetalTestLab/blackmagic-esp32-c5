#pragma once

#include <stdbool.h>
#include <stddef.h>

/**
 * @brief Start the UART0 <-> LP UART serial bridge task
 *
 * The task sets up UART0, subscribes to the LP UART uplink and pumps UART0
 * bytes toward the target line. A no-op without ENABLE_UART_SERIAL.
 */
void uart0_lp_uart_init(void);
