#include <stdint.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include "esp_ota_ops.h"
#include "console.h"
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

// A pending-verify self-update image is confirmed by uptime alone: a fresh
// device has no cloud token and a cloud-free build has no cloud. The check
// rides the idle hook: the system must be healthy enough to go idle to earn
// its confirmation, and a reboot earlier than this rolls back to the
// previous slot
#define OTA_CONFIRM_UPTIME_MS (15 * 60 * 1000)

void vApplicationIdleHook(void)
{
    static bool checked;

    if (checked || platform_time_ms() < OTA_CONFIRM_UPTIME_MS)
        return;
    checked = true;
    // no-op unless the running image is pending-verify
    esp_ota_mark_app_valid_cancel_rollback();
}

void app_main(void)
{
    nvs_init();
    console_cli_start();
    // Load pin configuration from NVS and apply to platform
    nvs_config_get_pins(&g_pin_tms_swdio, &g_pin_tck_swclk, &g_pin_tdi, &g_pin_tdo_swo, &g_pin_trst);

    // The gdb pump and the target-consumer arbitration
    probe_init();

    lp_uart_init();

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
