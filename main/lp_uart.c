#include "lp_uart.h"
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <esp_system.h>
#include <esp_log.h>
#include <hal/gpio_ll.h>
#include "driver/uart.h"

#define TAG "lp_uart"

static QueueHandle_t     uart_event_queue;
static SemaphoreHandle_t write_lock;  // one writer on the line at a time
static StaticSemaphore_t write_lock_mem;

/* --- uplink subscriptions: LP UART RX bytes toward the transports --- */

#define SUBSCRIBERS_MAX 4

static LpUartSubCallbacks* subscribers[SUBSCRIBERS_MAX] = {NULL};
static portMUX_TYPE        subscribers_lock;  // zero-initialized = unlocked

void lp_uart_subscribe(LpUartSubCallbacks* cb)
{
    taskENTER_CRITICAL(&subscribers_lock);
    for (uint8_t i = 0; i < SUBSCRIBERS_MAX; i++)
    {
        if (subscribers[i] == NULL)
        {
            subscribers[i] = cb;
            cb             = NULL;
            break;
        }
    }
    taskEXIT_CRITICAL(&subscribers_lock);
    if (cb != NULL)
        ESP_LOGW(TAG, "LP UART subscriber table full, a transport is muted");
}

void lp_uart_unsubscribe(LpUartSubCallbacks* cb)
{
    taskENTER_CRITICAL(&subscribers_lock);
    for (uint8_t i = 0; i < SUBSCRIBERS_MAX; i++)
    {
        if (subscribers[i] == cb)
            subscribers[i] = NULL;  // deliver skips the hole
    }
    taskEXIT_CRITICAL(&subscribers_lock);
}

static void lp_uart_deliver(const uint8_t* buffer, size_t size)
{
    for (uint8_t i = 0; i < SUBSCRIBERS_MAX; i++)
    {
        LpUartSubCallbacks* s = subscribers[i];
        if (s == NULL)
            continue;  // a hole must not end the walk
        if (s->connected_callback(s->context))
            s->send_callback(buffer, size, s->context);
    }
}

static void lp_uart_rx_task(void* pvParameters)
{
    uart_event_t event;
    uint8_t      buffer_rx[128];

    while (1)
    {
        if (xQueueReceive(uart_event_queue, &event, portMAX_DELAY) != pdTRUE)
            continue;

        switch (event.type)
        {
        case UART_DATA:
        {
            size_t buffered_size = 0;
            ESP_ERROR_CHECK(uart_get_buffered_data_len(LP_UART_NUM_0, &buffered_size));

            while (buffered_size > 0)
            {
                int to_read   = MIN((size_t) sizeof(buffer_rx), buffered_size);
                int read_size = uart_read_bytes(LP_UART_NUM_0, buffer_rx, to_read, portMAX_DELAY);
                if (read_size > 0)
                    lp_uart_deliver(buffer_rx, read_size);

                buffered_size -= read_size > 0 ? read_size : 0;
            }
            break;
        }
        case UART_FIFO_OVF:
        case UART_BUFFER_FULL:
            ESP_LOGW(TAG, "UART overflow, flushing input");
            uart_flush_input(LP_UART_NUM_0);
            xQueueReset(uart_event_queue);
            break;
        default:
            break;
        }
    }
}

void lp_uart_init(void)
{
    if (uart_event_queue != NULL)
        return;  // already up: a second driver install would abort

    const uart_config_t uart_config = {
        .baud_rate  = 115200,
        .data_bits  = UART_DATA_8_BITS,
        .parity     = UART_PARITY_DISABLE,
        .stop_bits  = UART_STOP_BITS_1,
        .flow_ctrl  = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = LP_UART_SCLK_DEFAULT,
    };
    ESP_ERROR_CHECK(uart_param_config(LP_UART_NUM_0, &uart_config));
    // LP UART on ESP32-C5 uses fixed pins: TX=GPIO5, RX=GPIO4
    ESP_ERROR_CHECK(uart_set_pin(LP_UART_NUM_0, 5, 4, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE));
    // LP UART FIFO is only 16 bytes, so use a TX buffer and an event queue for RX interrupts
    ESP_ERROR_CHECK(uart_driver_install(LP_UART_NUM_0, 256, 512, 16, &uart_event_queue, 0));

    write_lock = xSemaphoreCreateMutexStatic(&write_lock_mem);

    xTaskCreate(lp_uart_rx_task, "lp_uart_rx_task", 1024, NULL, 5, NULL);
}

int lp_uart_write(const void* src, size_t size)
{
    if (write_lock == NULL || src == NULL || size == 0)
        return -1;
    // several transports may push toward the target at once: the lock keeps
    // each call's bytes contiguous on the line
    const uint8_t* tail = src;
    size_t         left = size;
    xSemaphoreTake(write_lock, portMAX_DELAY);
    while (left > 0)
    {
        int written = uart_write_bytes(LP_UART_NUM_0, tail, left);
        if (written < 0)
            break;  // driver refused the rest: report what did go out
        tail += written;
        left -= written;
    }
    xSemaphoreGive(write_lock);
    return left == size ? -1 : (int) (size - left);
}
