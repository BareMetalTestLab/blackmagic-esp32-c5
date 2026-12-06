#include "uart0-lp_uart.h"

#ifdef ENABLE_UART_SERIAL

#    include <string.h>
#    include <sys/param.h>

#    include "freertos/FreeRTOS.h"
#    include "freertos/queue.h"
#    include "freertos/task.h"

#    include "esp_err.h"
#    include "esp_log.h"
#    include "driver/uart.h"

#    include "lp_uart.h"

#    define TAG "uart0-lp_uart"

typedef struct
{
    bool connected;
} UsbSerial;

static bool _lp_uart_connected(void* context)
{
    UsbSerial* uart0 = (UsbSerial*) context;
    assert(uart0);

    return uart0->connected;
}

static void _lp_uart_send(const uint8_t* buffer, size_t size, void* context)
{
    UsbSerial* uart0 = (UsbSerial*) context;
    assert(uart0);
    if (!uart0->connected)
        return;

    int to_write = size;
    while (to_write > 0)
    {
        int written = uart_write_bytes(UART_NUM_0, (const char*) buffer + (size - to_write), to_write);
        if (written <= 0)
        {
            ESP_LOGE(TAG, "Error sending data to UART0");
            uart0->connected = false;
            break;
        }
        to_write -= written;
    }
}

// UART0 -> LP UART: read from UART0 and forward the data to the LP UART
static void uart0_rx_task(void* pvParameters)
{
    UsbSerial uart0 = {.connected = false};

    // UART0 (console port): 115200 8N1, keep the default console pins
    const uart_config_t uart0_config = {
        .baud_rate  = 115200,
        .data_bits  = UART_DATA_8_BITS,
        .parity     = UART_PARITY_DISABLE,
        .stop_bits  = UART_STOP_BITS_1,
        .flow_ctrl  = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    esp_err_t err = uart_param_config(UART_NUM_0, &uart0_config);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "UART0 uart_param_config failed: %s", esp_err_to_name(err));
        return;
    }
    err = uart_set_pin(UART_NUM_0, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "UART0 uart_set_pin failed: %s", esp_err_to_name(err));
        return;
    }
    err = uart_driver_install(UART_NUM_0, 256, 512, 0, NULL, 0);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "UART0 uart_driver_install failed: %s", esp_err_to_name(err));
        return;
    }

    // subscribe only once the bridge is up: a dead task must not leave its
    // stack-allocated callbacks behind in the table
    LpUartSubCallbacks lp_uart_cb = {
        .connected_callback = _lp_uart_connected,
        .send_callback      = _lp_uart_send,
        .context            = &uart0,
    };
    lp_uart_subscribe(&lp_uart_cb);

    // Unlike TCP, a UART has no connection events: once the driver is
    // installed the bridge is "connected" for the task lifetime.
    uart0.connected = true;
    ESP_LOGI(TAG, "Serial bridge UART0 <-> LP UART started");

    uint8_t buffer_rx[128];
    while (1)
    {
        int rx_size = uart_read_bytes(UART_NUM_0, buffer_rx, sizeof(buffer_rx), portMAX_DELAY);
        if (rx_size > 0)
        {
            lp_uart_write(buffer_rx, rx_size);
        }
    }
}
#endif  // ENABLE_UART_SERIAL

void uart0_lp_uart_init(void)
{
#ifdef ENABLE_UART_SERIAL
    xTaskCreate(uart0_rx_task, "uart0_rx_task", 4096, NULL, 5, NULL);
#endif  // ENABLE_UART_SERIAL
}
