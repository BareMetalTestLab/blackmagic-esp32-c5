#include <stdint.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include "network.h"
#include "network-gdb.h"
#include "network-http.h"
#include "network-lp_uart.h"
#include "network-rtt.h"
#include "uart0-lp_uart.h"
#ifdef ENABLE_USB_GDB
#    include "usb_serial-gdb.h"
#    include "uart1-rtt.h"
#endif

#include "platform.h"
#include "lp_uart.h"
#include "nvs-config.h"
#include "probe.h"

#if !defined GPIO_MD_PIN
#    define GPIO_MD_PIN -1
#endif

const uint32_t md_pin = GPIO_MD_PIN;

void app_main(void)
{
    nvs_init();
    // Load pin configuration from NVS and apply to platform
    nvs_config_get_pins(&g_pin_tms_swdio, &g_pin_tck_swclk, &g_pin_tdi, &g_pin_tdo_swo, &g_pin_trst);

    // The gdb pump and the target-consumer arbitration
    probe_init();

    lp_uart_init();

    // A transport per peripheral on each side, several may run at once:
    //   gdb     over USB-Serial-JTAG (the console/logs stay on UART0) and TCP 2345,
    //   rtt     over UART1 (TX=10, RX=9, an external USB-TTL) and TCP 2346,
    //   lp_uart over the target line (TX=5, RX=4): TCP 2347 always, UART0
    //           bridge under ENABLE_UART_SERIAL.

    platform_gpio_out_mode(md_pin);
    if (network_start() == 0)
    {
        platform_gpio_set_level(md_pin, 0);
    }
    else
    {
        platform_gpio_set_level(md_pin, 1);
    }
    network_http_server_init();
    network_gdb_server_init();
    network_rtt_server_init();
    network_lp_uart_init();

    usb_serial_gdb_server_init();
    uart1_rtt_init();
    uart0_lp_uart_init();
}
