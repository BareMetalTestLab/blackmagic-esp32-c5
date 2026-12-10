#include "probe.h"

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <esp_log.h>

#include "gdb_if.h"
#include "gdb_main.h"
#include "platform.h"

#ifdef ENABLE_RTT
#    include "rtt.h"
#endif

#include "just_flasher.h"

#include <hal/gpio_ll.h>
#include <driver/gpio.h>
#include <soc/gpio_sig_map.h>  // SIG_GPIO_OUT_IDX: no longer pulled in transitively since IDF v6

#define TAG "probe"

#if !defined(GPIO_IDLE_PIN)
#    define GPIO_IDLE_PIN -1
#endif

const uint32_t idle_pin = GPIO_IDLE_PIN;

static void probe_gdb_task(void* pvParameters)
{
    (void) pvParameters;

    platform_gpio_out_mode(idle_pin);
    platform_gpio_set_level(idle_pin, 0);

    while (1)
    {
        platform_gpio_set_level(idle_pin, 0);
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
        }

#ifdef ENABLE_RTT
        target_s* target = just_flasher_stream_target();
        if (target)
        {
            platform_gpio_set_level(idle_pin, 1);
            poll_rtt(target);
            vTaskDelay(pdMS_TO_TICKS(10));  // poll_rtt rate-limits itself via rtt_poll_ms
            continue;
        }
#endif

        platform_gpio_set_level(idle_pin, 1);
        const gdb_packet_s* const packet = gdb_packet_receive();
        // If port closed and target detached, stay idle
        if (packet->data[0] != '\x04' || cur_target)
            platform_gpio_set_level(idle_pin, 0);
        gdb_main(packet);
    }
}

void probe_init(void)
{
    platform_init();

    xTaskCreate(probe_gdb_task, "gdb_thread", 4096, NULL, 5, NULL);
}
