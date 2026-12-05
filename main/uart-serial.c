#include <string.h>
#include <sys/param.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#include "esp_err.h"
#include "esp_log.h"
#include "driver/uart.h"

#include "lp_uart.h"
#include "uart-serial.h"

#ifdef ENABLE_UART_SERIAL

#define TAG "uart-serial"

typedef struct
{
    bool connected;
} UartSerial;

static UartSerial uart_serial;

bool uart_serial_connected(void)
{
    return uart_serial.connected;
}

void uart_serial_send(uint8_t *buffer, size_t size)
{
    if (!uart_serial.connected)
        return;

    int to_write = size;
    while (to_write > 0)
    {
        int written = uart_write_bytes(UART_NUM_0, (const char *)buffer + (size - to_write), to_write);
        if (written <= 0)
        {
            ESP_LOGE(TAG, "Error sending data to UART0");
            uart_serial.connected = false;
            break;
        }
        to_write -= written;
    }
}

/* LP UART uplink: bytes arrive while the bridge is up */
static bool usb_serial_lp_uart_connected(void* context)
{
    (void) context;
    return uart_serial_connected();
}

static void usb_serial_lp_uart_send(const uint8_t* buffer, size_t size, void* context)
{
    (void) context;
    uart_serial_send((uint8_t*) buffer, size);
}

// UART0 -> LP UART: read from UART0 and forward the data to the LP UART
static void uart0_rx_task(void *pvParameters)
{
    uint8_t buffer_rx[128];
    while (1)
    {
        int rx_size = uart_read_bytes(UART_NUM_0, buffer_rx, sizeof(buffer_rx), portMAX_DELAY);
        if (rx_size > 0)
        {
            lp_uart_write(buffer_rx, rx_size);
        }
    }
    vTaskDelete(NULL);
}

void uart_serial_init(void)
{
    // The LP UART driver and its RX task live in lp_uart; this bridge only
    // subscribes. A USB bridge has no disconnect event: once up it stays
    // subscribed for the session lifetime.
    static LpUartSubCallbacks lp_uart_cb = {
        .connected_callback = usb_serial_lp_uart_connected,
        .send_callback      = usb_serial_lp_uart_send,
    };
    lp_uart_subscribe(&lp_uart_cb);

    // UART0 (console port): 115200 8N1, keep the default console pins
    const uart_config_t uart0_config = {
        .baud_rate = 115200,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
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

    // Unlike TCP, a UART has no connection events: once both drivers are
    // installed the bridge is considered "connected".
    uart_serial.connected = true;

    // UART0 -> LP UART
    xTaskCreate(uart0_rx_task, "uart0_rx_task", 4096, NULL, 5, NULL);

    ESP_LOGI(TAG, "Serial bridge UART0 <-> LP UART started (TX=5, RX=4, 115200 baud)");
}

#endif // ENABLE_UART_SERIAL
