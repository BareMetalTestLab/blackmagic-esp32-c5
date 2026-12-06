#include <stdint.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include "network.h"
#include "network-gdb.h"
#include "network-http.h"
#include "network-lp_uart.h"
#include "uart0-lp_uart.h"
#ifdef ENABLE_USB_GDB
#    include "usb_serial-gdb.h"
#    include "uart1-rtt.h"
#endif
#include <hal/gpio_ll.h>
#include <driver/gpio.h>
#include <soc/gpio_sig_map.h>  // SIG_GPIO_OUT_IDX: no longer pulled in transitively since IDF v6

#include "gdb_main.h"
#include "gdb_if.h"
#include "platform.h"
#include "lp_uart.h"
#include "nvs-config.h"
#include "platform.h"

#ifdef ENABLE_RTT
#    include "network-rtt.h"
#    include "rtt.h"
#endif

#define MD_PIN   7
#define IDLE_PIN 8

void support_gpio_init(void)
{
    uint32_t output_mask = 0;
    if (MD_PIN >= 0)
        output_mask |= (1U << MD_PIN);
    if (IDLE_PIN >= 0)
        output_mask |= (1U << IDLE_PIN);

    if (output_mask != 0)
    {
        GPIO.enable_w1ts.val = output_mask;
    }

    if (MD_PIN >= 0)
    {
        esp_rom_gpio_connect_out_signal(MD_PIN, SIG_GPIO_OUT_IDX, false, false);
        platform_gpio_set_level(MD_PIN, 0);
    }
    if (IDLE_PIN >= 0)
    {
        esp_rom_gpio_connect_out_signal(IDLE_PIN, SIG_GPIO_OUT_IDX, false, false);
        platform_gpio_set_level(IDLE_PIN, 0);
    }
}

void gdb_application_thread(void* pvParameters)
{
    while (1)
    {
        platform_gpio_set_level(IDLE_PIN, 0);
        while (gdb_target_running && cur_target)
        {
            gdb_poll_target();

            // Check again, as `gdb_poll_target()` may
            // alter these variables.
            if (!gdb_target_running || !cur_target)
                break;
            char c = gdb_if_getchar_to(0);

            if (c == '\x03' || c == '\x04')
                target_halt_request(cur_target);
#ifdef ENABLE_RTT
            else if (rtt_enabled)
                poll_rtt(cur_target);
#endif
            // platform_pace_poll();
        }

        platform_gpio_set_level(IDLE_PIN, 1);
        const gdb_packet_s* const packet = gdb_packet_receive();
        // If port closed and target detached, stay idle
        if (packet->data[0] != '\x04' || cur_target)
            platform_gpio_set_level(IDLE_PIN, 0);
        gdb_main(packet);
    }
}

void app_main(void)
{
    support_gpio_init();

    nvs_init();
    // Load pin configuration from NVS and apply to platform
    nvs_config_get_pins(&g_pin_tms_swdio, &g_pin_tck_swclk, &g_pin_tdi, &g_pin_tdo_swo, &g_pin_trst);

    platform_init();

    lp_uart_init();

    // A transport per peripheral on each side, several may run at once:
    //   gdb     over USB-Serial-JTAG (the console/logs stay on UART0) and TCP 2345,
    //   rtt     over UART1 (TX=10, RX=9, an external USB-TTL) and TCP 2346,
    //   lp_uart over the target line (TX=5, RX=4): TCP 2347 always, UART0
    //           bridge under ENABLE_UART_SERIAL.

    if (network_start() == 0)
    {
        platform_gpio_set_level(MD_PIN, 0);
    }
    else
    {
        platform_gpio_set_level(MD_PIN, 1);
    }
    network_http_server_init();
    network_gdb_server_init();
    network_rtt_server_init();
    network_lp_uart_init();

    usb_serial_gdb_server_init();
    uart1_rtt_init();
    uart0_lp_uart_init();

    xTaskCreate(&gdb_application_thread, "gdb_thread", 4096, NULL, 5, NULL);
}
