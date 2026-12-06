#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/**
 * @brief Start the LP UART driver and its RX task
 *
 * Installs the driver once; received bytes leave through the subscriptions
 * below, bytes toward the target through lp_uart_write.
 */
void lp_uart_init(void);

/* Uplink subscription (target -> transports): RX bytes are offered to every
 * subscriber whose connected_callback returns true. Register once at startup;
 * the table is walk-safe from then on. */
typedef struct
{
    bool (*connected_callback)(void* context);
    void (*send_callback)(const uint8_t* buffer, size_t size, void* context);
    void* context;
} LpUartSubCallbacks;

void lp_uart_subscribe(LpUartSubCallbacks* callbacks);

/**
 * @brief Drop a subscription registered by lp_uart_subscribe
 */
void lp_uart_unsubscribe(LpUartSubCallbacks* callbacks);

/**
 * @brief UART send bytes toward the target; safe from several tasks
 *
 * One writer at a time: each call's bytes stay contiguous on the line.
 *
 * @param src   data buffer address
 * @param size  data length to send
 *
 * @return
 *     - (-1) Parameter error or the driver is not up
 *     - OTHERS (>=0) The number of bytes pushed to the TX FIFO
 */
int lp_uart_write(const void* src, size_t size);
