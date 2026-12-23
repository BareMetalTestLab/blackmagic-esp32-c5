#include "probe.h"

#include <driver/gpio.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <hal/gpio_ll.h>
#include <soc/gpio_sig_map.h>  // SIG_GPIO_OUT_IDX: no longer pulled in transitively since IDF v6
#include <target.h>
#include "general.h"
#include "gdb-glue.h"
#include "gdb_if.h"
#include "gdb_main.h"
#include "platform.h"
#include "target_internal.h"

#ifdef ENABLE_RTT
#    include "rtt.h"
#endif

#define TAG "probe"

/* The target can be driven by the gdb server, the web flasher or the cloud job
 * worker at the same time, so every operation runs under this lock */
static StaticSemaphore_t s_lock_mem;
static SemaphoreHandle_t s_lock   = NULL;
static target_s*         s_target = NULL;
static bool              s_held   = false;  // lock + NoAckMode owned by the current operation
static bool              s_wrote  = false;  // flasher_write() was called, end() must flush
static bool              s_stream = false;  // the cloud RTT stream owns the target

/* Reset the target through the gdb glue and wait for the gdb server
 * to let go of its attached targets */
static void flasher_gdb_reset(void)
{
    char cmd_reset[] = "$qRcmd,7265736574#37";
    gdb_glue_receive((uint8_t*) cmd_reset, sizeof(cmd_reset));

    int try = 5;
    while (target_list && try-- > 0)
    {
        ESP_LOGI(TAG, "Wait for target to detach...");
        vTaskDelay(3000 / portTICK_PERIOD_MS);
    }
}

/* Detach, hand the target back to the gdb server and release the lock.
 * The only full release: it also ends the stream session, so the target is
 * handed back and a flashing begin stops failing fast on a dead stream. */
static void flasher_release(void)
{
    s_stream = false;
    if (s_target)
    {
        target_detach(s_target);
        s_target = NULL;
    }
    flasher_gdb_reset();
    gdb_glue_receive((uint8_t*) "\x04", 1);  // disable NoAckMode
    s_held = false;
    xSemaphoreGive(s_lock);
}

/* Release without touching the target: used when begin() failed before attach */
static void flasher_release_early(void)
{
    gdb_glue_receive((uint8_t*) "\x04", 1);  // disable NoAckMode
    s_held = false;
    xSemaphoreGive(s_lock);
}

ProbeError probe_target_begin(bool use_swd, bool halt, uint32_t lock_wait_ms)
{
    if (s_lock == NULL)
        s_lock = xSemaphoreCreateMutexStatic(&s_lock_mem); // If first begin create Mutex

    if (s_stream)
        return ProbeErrBusy;  // the RTT stream owns the target: its session is long-lived, fail fast

    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(lock_wait_ms)) != pdTRUE)
        return ProbeErrBusy;

    s_target = NULL;
    s_wrote  = false;
    s_held   = true;

    char pkt_enable_noack[] = "$QStartNoAckMode#B0";
    gdb_glue_receive((uint8_t*) pkt_enable_noack, sizeof(pkt_enable_noack));  // enable NoAckMode

    flasher_gdb_reset();

    // Scan for targets
    ESP_LOGI(TAG, "Scanning via %s...", use_swd ? "SWD" : "JTAG");
    if (!(use_swd ? adiv5_swd_scan() : jtag_scan()))
    {
        ESP_LOGE(TAG, "No target found");
        flasher_release_early();
        return ProbeErrNoTarget;
    }
    ESP_LOGI(TAG, "Target found via %s", use_swd ? "SWD" : "JTAG");

    // Attach to target
    s_target = target_attach_n(1, NULL);
    if (!s_target)
    {
        ESP_LOGE(TAG, "Failed to attach to target");
        flasher_gdb_reset();
        flasher_release_early();
        return ProbeErrAttach;
    }

    // RTT stream session: RTT reads a running target, a halted one produces nothing
    if (!halt)
    {
        target_halt_resume(s_target, false);
        s_stream = true;
        ESP_LOGI(TAG, "Target attached for the RTT stream");
        // Raw EOT into the gdb rx stream: the pump is parked in
        // gdb_packet_receive() and only an incoming byte makes it loop and
        // notice s_stream. With no target attached gdb_main ignores \x04
        gdb_glue_receive((uint8_t*) "\x04", 1);
        return ProbeOk;
    }

    // Halt the target
    target_halt_request(s_target);
    vTaskDelay(pdMS_TO_TICKS(100));

    target_halt_reason_e halt_reason = target_halt_poll(s_target, NULL);
    if (halt_reason == TARGET_HALT_RUNNING || halt_reason == TARGET_HALT_ERROR)
    {
        ESP_LOGE(TAG, "Failed to halt target");
        flasher_release();
        return ProbeErrHalt;
    }

    ESP_LOGI(TAG, "Target attached and halted");

    // Log target and flash region information for diagnostics
    if (!s_target->flash)
    {
        ESP_LOGE(TAG, "Target has no flash region");
    }
    else
    {
        ESP_LOGI(TAG,
                 "Target: core=%s driver=%s cpuid=%#08lx designer=%#04x part_id=%#04x",
                 s_target->core ? s_target->core : "unknown",
                 s_target->driver ? s_target->driver : "unknown",
                 (unsigned long) s_target->cpuid,
                 (unsigned) s_target->designer_code,
                 (unsigned) s_target->part_id);
        for (target_flash_s* it = s_target->flash; it; it = it->next)
        {
            ESP_LOGI(TAG,
                     "Flash region: start=%#08lx length=%zu bytes (%zu KiB) blocksize=%zu",
                     (unsigned long) it->start,
                     it->length,
                     it->length / 1024,
                     it->blocksize);
        }
    }

    return ProbeOk;
}

ProbeError probe_target_erase(uint32_t addr, size_t length)
{
    if (s_target == NULL)
        return ProbeErrNoTarget;

    if (length == 0)
    {
        length = probe_target_flash_size();
        if (length == 0)
        {
            ESP_LOGE(TAG, "No flash regions to erase");
            return ProbeErrErase;
        }
    }

    ESP_LOGI(TAG, "Erasing flash at 0x%08lX, size: %zu bytes", (unsigned long) addr, length);
    if (!target_flash_erase(s_target, addr, length))
    {
        ESP_LOGE(TAG, "Flash erase failed");
        return ProbeErrErase;
    }
    return ProbeOk;
}

ProbeError probe_target_write(uint32_t addr, const void* data, size_t length)
{
    if (s_target == NULL)
        return ProbeErrNoTarget;

    if (!target_flash_write(s_target, addr, data, length))
        return ProbeErrWrite;

    s_wrote = true;
    return ProbeOk;
}

ProbeError probe_target_read(uint32_t addr, void* buffer, size_t length)
{
    if (s_target == NULL)
        return ProbeErrNoTarget;

    if (target_mem32_read(s_target, buffer, addr, length))
        return ProbeErrRead;

    return ProbeOk;
}

size_t probe_target_flash_size(void)
{
    if (s_target == NULL)
        return 0;

    size_t total = 0;
    for (target_flash_s* it = s_target->flash; it; it = it->next)
    {
        // Address bit test as in the original code: matches the STM32 main flash bank
        if (it->start & 0x08000000)
            total += it->length;
    }
    return total;
}

ProbeError probe_target_complete(void)
{
    if (s_target == NULL)
        return ProbeErrNoTarget;

    if (s_wrote)
    {
        if (!target_flash_complete(s_target))
        {
            ESP_LOGW(TAG, "Flash complete operation returned false");
            return ProbeErrWrite;
        }
        s_wrote = false;
    }

    return ProbeOk;
}

ProbeError probe_target_end(void)
{
    if (s_target == NULL)
        return ProbeErrNoTarget;

    ProbeError complete_error = probe_target_complete();

    // Reset and resume the target
    target_reset(s_target);
    target_halt_resume(s_target, false);

    flasher_release();
    return complete_error;
}

void probe_target_abort(void)
{
    if (!s_held)
        return;
    flasher_release();
}

const char* probe_target_err_str(ProbeError err)
{
    switch (err)
    {
    case ProbeOk:
        return "ok";
    case ProbeErrBusy:
        return "device busy";
    case ProbeErrNoTarget:
        return "no target device found";
    case ProbeErrAttach:
        return "failed to attach to target";
    case ProbeErrHalt:
        return "failed to halt target";
    case ProbeErrErase:
        return "flash erase failed";
    case ProbeErrWrite:
        return "flash write failed";
    case ProbeErrRead:
        return "flash read failed";
    }
    return "unknown flasher error";
}

#if !defined(GPIO_IDLE_PIN)
#    define GPIO_IDLE_PIN -1
#endif

const uint32_t idle_pin = GPIO_IDLE_PIN;

static void probe_gdb_task(void* pvParameters)
{
    (void) pvParameters;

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
        if (s_stream)
        {
            platform_gpio_set_level(idle_pin, 1);
            poll_rtt(s_target);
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
    platform_gpio_out_mode(idle_pin);

    xTaskCreate(probe_gdb_task, "gdb_thread", 2048, NULL, 5, NULL);
}
