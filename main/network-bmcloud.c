#include "network-bmcloud.h"
#include "probe.h"
#include "lp_uart.h"
#include "network-bmcloud-ws.h"
#include "freertos/idf_additions.h"
#include "m-string.h"
#include "nvs-config.h"
#include <psa/crypto.h>
#include <esp_ota_ops.h>
#include <esp_system.h>
#include <stdint.h>
#include <string.h>
#include "esp_log.h"

#ifdef ENABLE_RTT
#    include "rtt_if_esp32.h"
#endif

#define TAG "cloud"

/* --- Job runner --- */

#define CLOUD_STARTUP_DELAY_MS     (5 * 1000)   // give the network time to come up after boot
#define CLOUD_POLL_PERIOD_MS       (500)        // job queue poll while idle
#define CLOUD_UNCONFIGURED_MS      (10 * 1000)  // re-read NVS while host/token are not set
#define CLOUD_FLASHER_LOCK_WAIT_MS (5 * 1000)   // bounded short: a longer wait turns "device busy" into a stall

#define FW_BEGIN_TIMEOUT_MS (15 * 1000)  // the transfer follows its Job frame immediately
#define FW_READ_TIMEOUT_MS  (10 * 1000)  // no chunk within this: the transfer is stalled
#define FW_END_TIMEOUT_MS   (3 * 1000)   // the End frame trails the last chunk closely
#define FW_CHUNK            (1024)       // flash write granularity
#define FW_ACK_STEP         (4 * 1024)   // cumulative ack granularity, paces the server window
#define FW_REPORT_FLUSH_MS  (5 * 1000)   // JobDone wait before the self-update reboot

static bool bmcloud_rtt_connected(void* context)
{
    bmcloud_ws_t* ws = (bmcloud_ws_t*) context;
    assert(ws);
    return bmcloud_ws_stream_active(ws, WS_PER_RTT);
}

static void bmcloud_rtt_send(const uint8_t* buffer, size_t size, void* context)
{
    bmcloud_ws_t* ws = (bmcloud_ws_t*) context;
    assert(ws);
    bmcloud_ws_stream_feed(ws, WS_PER_RTT, buffer, size);
}

static bool bmcloud_uart_connected(void* context)
{
    bmcloud_ws_t* ws = (bmcloud_ws_t*) context;
    assert(ws);
    return bmcloud_ws_stream_active(ws, WS_PER_UART);
}

static void bmcloud_uart_send(const uint8_t* buffer, size_t size, void* context)
{
    bmcloud_ws_t* ws = (bmcloud_ws_t*) context;
    assert(ws);
    bmcloud_ws_stream_feed(ws, WS_PER_UART, buffer, size);
}

static bool verify_flash_digest(const uint8_t* sha256, size_t written, char* buffer, size_t buffer_size)
{
    bool                 success = true;
    psa_hash_operation_t sha     = PSA_HASH_OPERATION_INIT;

    if (psa_hash_setup(&sha, PSA_ALG_SHA_256) != PSA_SUCCESS)
    {
        return false;
    }

    for (size_t off = 0; off < written && success;)
    {
        size_t chunk = written - off < buffer_size ? written - off : buffer_size;
        if (probe_target_read(FLASHER_DEFAULT_BASE_ADDR + off, buffer, chunk) == ProbeOk)
            psa_hash_update(&sha, (const uint8_t*) buffer, chunk);
        else
            success = false;
        off += chunk;
    }

    uint8_t digest[32];
    if (success && psa_hash_finish(&sha, digest, sizeof(digest), (size_t[]) {0}) != PSA_SUCCESS)
    {
        success = false;
    }
    psa_hash_abort(&sha);

    if (success && memcmp(digest, sha256, sizeof(digest)) != 0)
    {
        ESP_LOGW(TAG, "Flash SHA256 mismatch");
        return false;
    }

    return true;
}

/* What the job loop streams into flash: the DUT via the probe, or — for a
 * self-update — the stand's own inactive OTA slot */
typedef struct
{
    bmcloud_ws_t* ws;
    uint64_t      job_id;
    uint32_t      transfer_id;
    size_t        total;
    size_t        written;
    size_t        acked;
    int           last_progress;
    esp_ota_handle_t     ota;   // 0 = the DUT flasher
    bool                 hash;  // mirror the stream into sha
    psa_hash_operation_t sha;
} fw_sink_t;

/* Hash, write and account for one buffer of transferred firmware */
static bool fw_sink_write(fw_sink_t* sink, const char* buffer, size_t len, const char** error)
{
    if (sink->ota != 0)
    {
        if (esp_ota_write(sink->ota, buffer, len) != ESP_OK)
        {
            *error = "ota write failed";
            return false;
        }
        if (sink->hash && psa_hash_update(&sink->sha, (const uint8_t*) buffer, len) != PSA_SUCCESS)
        {
            *error = "digest failed";
            return false;
        }
    }
    else
    {
        ProbeError ferr = probe_target_write(FLASHER_DEFAULT_BASE_ADDR + sink->written, buffer, len);
        if (ferr != ProbeOk)
        {
            *error = probe_target_err_str(ferr);
            return false;
        }
    }
    sink->written += len;

    if (sink->written - sink->acked >= FW_ACK_STEP || sink->written == sink->total)
    {
        bmcloud_ws_fw_transfer_ack(sink->ws, sink->transfer_id, sink->written);
        sink->acked = sink->written;
    }

    // Log progress every 10%; each step also refreshes the job on the server,
    // so a long flash is not reaped
    int progress = (int) (sink->written * 100 / sink->total);
    if (progress / 10 > sink->last_progress / 10)
    {
        ESP_LOGI(TAG, "Flash progress: %zu / %zu bytes (%d%%)", sink->written, sink->total, progress);
        sink->last_progress = progress;
        bmcloud_ws_job_report(sink->ws, sink->job_id, BmChannelJobFlashing, NULL);
    }
    return true;
}

/* Drain the rest of the transfer into the sink; false with *error set on any
 * receiver or write failure */
static bool fw_drain(bmcloud_ws_t* ws, fw_sink_t* sink, const char** error)
{
    char buffer[FW_CHUNK];
    while (sink->written < sink->total)
    {
        if (bmcloud_ws_fw_transfer_error(ws) != NULL)
            break;
        size_t n = bmcloud_ws_fw_transfer_read(ws, buffer, sizeof(buffer), FW_READ_TIMEOUT_MS);
        if (n == 0)
            break;
        if (!fw_sink_write(sink, buffer, n, error))
            return false;
    }
    if (sink->written != sink->total || bmcloud_ws_fw_transfer_error(ws) != NULL)
    {
        *error = bmcloud_ws_fw_transfer_error(ws) != NULL ? bmcloud_ws_fw_transfer_error(ws) : "transfer stalled";
        return false;
    }
    return true;
}

/* The End frame trails the last chunk closely; wait it out */
static bool fw_wait_end(bmcloud_ws_t* ws)
{
    for (int i = 0; i < FW_END_TIMEOUT_MS / 100 && !bmcloud_ws_fw_transfer_is_done(ws); i++)
        vTaskDelay(pdMS_TO_TICKS(100));
    return bmcloud_ws_fw_transfer_is_done(ws);
}

static bool flash_from_transfer(bmcloud_ws_t* ws, const BmChannelJobType* job, const char** error)
{
    *error = "firmware transfer failed";

    // the stream owns the target from the moment its id is set, before the
    // poller even attaches: refuse the job up front instead of mid-transfer
    if (bmcloud_ws_stream_active(ws, WS_PER_RTT))
    {
        *error = "rtt stream holds the target";
        return false;
    }

    BmChannelTransferInfoType info;
    if (!bmcloud_ws_fw_transfer_wait_begin(ws, FW_BEGIN_TIMEOUT_MS, &info))
    {
        *error =
            bmcloud_ws_fw_transfer_error(ws) != NULL ? bmcloud_ws_fw_transfer_error(ws) : "no transfer from the server";
        return false;
    }
    if (info.total_size != job->size)
    {
        ESP_LOGE(TAG,
                 "Transfer %u size %llu, job says %llu",
                 (unsigned) info.transfer_id,
                 (unsigned long long) info.total_size,
                 (unsigned long long) job->size);
        *error = "transfer size mismatch";
        return false;
    }
    if (info.total_size == 0 || info.total_size > 16 * 1024 * 1024)
    {
        *error = "bad firmware size";
        return false;
    }

    ProbeError ferr = probe_target_begin(true, true, CLOUD_FLASHER_LOCK_WAIT_MS);
    if (ferr != ProbeOk)
    {
        *error = probe_target_err_str(ferr);
        return false;
    }

    char buffer[FW_CHUNK];

    fw_sink_t sink = {
        .ws            = ws,
        .job_id        = job->job_id,
        .transfer_id   = info.transfer_id,
        .total         = (size_t) info.total_size,
        .written       = 0,
        .acked         = 0,
        .last_progress = -1,
    };

    bool ok = false;

    // erase before the first write: an erase after a write discards the
    // driver's unwritten tail, punching 1 KB holes in the image
    ferr = probe_target_erase(FLASHER_DEFAULT_BASE_ADDR, sink.total);
    if (ferr != ProbeOk)
    {
        *error = probe_target_err_str(ferr);
        probe_target_abort();
        goto out;
    }
    bmcloud_ws_job_report(ws, job->job_id, BmChannelJobFlashing, NULL);  // keep the watchdog fresh

    // Everything is erased: drain the rest of the transfer
    if (!fw_drain(ws, &sink, error))
    {
        probe_target_abort();
        goto out;
    }

    if (!fw_wait_end(ws))
    {
        *error = "transfer end missing";
        probe_target_abort();
        goto out;
    }

    ferr = probe_target_complete();
    if (ferr != ProbeOk)
    {
        *error = probe_target_err_str(ferr);
        probe_target_abort();
        goto out;
    }

    if (!verify_flash_digest(job->sha256, sink.written, buffer, sizeof(buffer)))
    {
        *error = "firmware digest mismatch";
        probe_target_abort();
        goto out;
    }

    // Reset the target and release it
    ferr = probe_target_end();
    if (ferr != ProbeOk)
    {
        *error = probe_target_err_str(ferr);
        goto out;
    }
    ESP_LOGI(TAG, "Flashed %zu firmware bytes", sink.written);
    ok = true;

out:
    return ok;
}

/* Self-update: stage the transfer into the stand's own inactive OTA slot. The
 * image boots on the next restart; the idle hook confirms it after 15 min of
 * uptime, any earlier reboot rolls back to this slot. */
static bool selfupdate_from_transfer(bmcloud_ws_t* ws, const BmChannelJobType* job, const char** error)
{
    *error = "firmware transfer failed";

    const esp_partition_t* part = esp_ota_get_next_update_partition(NULL);
    if (part == NULL)
    {
        *error = "no spare OTA slot";
        return false;
    }

    BmChannelTransferInfoType info;
    if (!bmcloud_ws_fw_transfer_wait_begin(ws, FW_BEGIN_TIMEOUT_MS, &info))
    {
        *error =
            bmcloud_ws_fw_transfer_error(ws) != NULL ? bmcloud_ws_fw_transfer_error(ws) : "no transfer from the server";
        return false;
    }
    if (info.total_size != job->size)
    {
        ESP_LOGE(TAG,
                 "Transfer %u size %llu, job says %llu",
                 (unsigned) info.transfer_id,
                 (unsigned long long) info.total_size,
                 (unsigned long long) job->size);
        *error = "transfer size mismatch";
        return false;
    }
    if (info.total_size == 0 || info.total_size > part->size)
    {
        *error = "bad firmware size";
        return false;
    }

    esp_ota_handle_t ota = 0;
    if (esp_ota_begin(part, OTA_SIZE_UNKNOWN, &ota) != ESP_OK)
    {
        *error = "ota begin failed";
        return false;
    }

    fw_sink_t sink = {
        .ws            = ws,
        .job_id        = job->job_id,
        .transfer_id   = info.transfer_id,
        .total         = (size_t) info.total_size,
        .last_progress = -1,
        .ota           = ota,
        .hash          = true, // digest the stream on the way in, no readback
        .sha           = PSA_HASH_OPERATION_INIT,
    };

    bool        ok  = false;
    const char* why = "firmware transfer failed";

    if (psa_hash_setup(&sink.sha, PSA_ALG_SHA_256) != PSA_SUCCESS)
    {
        why = "digest failed";
        goto out;
    }

    if (!fw_drain(ws, &sink, &why))
        goto out;

    if (!fw_wait_end(ws))
    {
        why = "transfer end missing";
        goto out;
    }

    uint8_t digest[32];
    size_t  digest_len = 0;
    if (psa_hash_finish(&sink.sha, digest, sizeof(digest), &digest_len) != PSA_SUCCESS ||
        digest_len != sizeof(digest) || memcmp(digest, job->sha256, sizeof(digest)) != 0)
    {
        why = "firmware digest mismatch";
        goto out;
    }

    if (esp_ota_end(ota) != ESP_OK)
    {
        why = "ota end failed";
        goto out;
    }

    if (esp_ota_set_boot_partition(part) != ESP_OK)
    {
        why = "boot partition select failed";
        goto out;
    }

    ESP_LOGI(TAG, "Staged %zu self-update bytes in %s", sink.written, part->label);
    ok = true;

out:
    // both no-ops once their op finished successfully
    psa_hash_abort(&sink.sha);
    esp_ota_abort(ota);
    *error = why;
    return ok;
}

/* Run one pushed job: receive the firmware transfer, flash it, report the
 * outcome. The websocket reports are queued and shipped by the sender task,
 * so a dropped connection does not lose the result. A failed job resyncs the
 * receiver in place and keeps the connection: the failure report then lands
 * on the live socket, ahead of any reconnect replay. Returns the outcome. */
static bool run_job(bmcloud_ws_t* ws, const BmChannelJobType* job)
{
    ESP_LOGI(TAG,
             "Running job %llu: firmware %llu, %llu bytes",
             (unsigned long long) job->job_id,
             (unsigned long long) job->firmware_id,
             (unsigned long long) job->size);

    bmcloud_ws_job_report(ws, job->job_id, BmChannelJobFlashing, NULL);  // claims the job

    const char* error = "firmware transfer failed";
    bool        ok    = flash_from_transfer(ws, job, &error);

    if (ok)
        ESP_LOGI(TAG, "Job %llu done", (unsigned long long) job->job_id);
    else
    {
        ESP_LOGE(TAG, "Job %llu failed: %s", (unsigned long long) job->job_id, error);
        // resync in place: the failure report ships on the live socket
        bmcloud_ws_fw_transfer_reset(ws);
    }

    bmcloud_ws_job_report(ws, job->job_id, ok ? BmChannelJobDone : BmChannelJobFailed, ok ? NULL : error);
    return ok;
}

/* Self-update job: stage the image into the spare slot, report DONE, reboot
 * into it. At-least-once delivery may replay the job after that reboot; the
 * replay is the server's to reconcile — the device announces its running
 * version in Capabilities on every connect. */
static bool run_selfupdate(bmcloud_ws_t* ws, const BmChannelJobType* job)
{
    ESP_LOGI(TAG,
             "Running self-update %llu: firmware %llu, %llu bytes",
             (unsigned long long) job->job_id,
             (unsigned long long) job->firmware_id,
             (unsigned long long) job->size);

    bmcloud_ws_job_report(ws, job->job_id, BmChannelJobFlashing, NULL);  // claims the job

    const char* error = "firmware transfer failed";
    bool        ok    = selfupdate_from_transfer(ws, job, &error);

    if (ok)
        ESP_LOGI(TAG, "Self-update %llu staged, rebooting", (unsigned long long) job->job_id);
    else
    {
        ESP_LOGE(TAG, "Self-update %llu failed: %s", (unsigned long long) job->job_id, error);
        // resync in place: the failure report ships on the live socket
        bmcloud_ws_fw_transfer_reset(ws);
    }

    bmcloud_ws_job_report(ws, job->job_id, ok ? BmChannelJobDone : BmChannelJobFailed, ok ? NULL : error);

    if (ok)
    {
        // let the DONE report leave the queue before the reboot kills the socket
        bmcloud_ws_reports_flush(ws, FW_REPORT_FLUSH_MS);
        // 500 ms is enough to send last message (ESP cannot controle success sending)
        platform_delay(500);
        esp_restart();
    }
    return ok;
}

static void network_bmcloud_task(void* pvParameters)
{
    (void) pvParameters;

    vTaskDelay(pdMS_TO_TICKS(CLOUD_STARTUP_DELAY_MS));

    bmcloud_ws_t* ws = bmcloud_ws_start();
    if (ws == NULL)
    {
        // no heap for the ~22 KB instance: keep the device alive (an AP-mode
        // web session must not die), retry instead of asserting on NULL
        ESP_LOGE(TAG, "bmcloud_ws_start failed, retrying");
        do
        {
            vTaskDelay(pdMS_TO_TICKS(CLOUD_UNCONFIGURED_MS));
            ws = bmcloud_ws_start();
        } while (ws == NULL);
    }

    RttSubCallbacks cb = {bmcloud_rtt_connected, bmcloud_rtt_send, ws};
    rtt_subscribe(&cb);

    LpUartSubCallbacks uart_cb = {bmcloud_uart_connected, bmcloud_uart_send, ws};
    lp_uart_subscribe(&uart_cb);

    // at-least-once delivery: the server replays pending jobs on reconnect,
    // so skip whatever already ran and re-report its outcome
    uint64_t last_job_id = 0;
    bool     last_job_ok = false;

    mstring_t* host  = mstring_alloc();
    mstring_t* token = mstring_alloc();

    while (1)
    {
        bool configured = nvs_config_get_cloud_host(host) == ESP_OK && nvs_config_get_cloud_token(token) == ESP_OK;

        if (!configured)
        {
            ESP_LOGW(TAG, "Cloud host/token are not set, waiting for configuration");
            bmcloud_ws_stop(ws);
            vTaskDelay(pdMS_TO_TICKS(CLOUD_UNCONFIGURED_MS));
            continue;
        }

        // Presence, job pushes and firmware transfers; the client reconnects on its own
        bmcloud_ws_ensure(ws, host, token);

        // stream polling lives in the gdb pump; the job loop just paces
        BmChannelJobType job;
        if (bmcloud_ws_job_pop(ws, &job, pdMS_TO_TICKS(CLOUD_POLL_PERIOD_MS)))
        {
            if (job.job_id == last_job_id)
            {
                ESP_LOGI(TAG, "Job %llu already ran, skipped", (unsigned long long) job.job_id);
                bmcloud_ws_fw_transfer_reset(ws);
                bmcloud_ws_job_report(ws,
                                      job.job_id,
                                      last_job_ok ? BmChannelJobDone : BmChannelJobFailed,
                                      last_job_ok ? NULL : "job already ran");
            }
            else
            {
                last_job_id = job.job_id;
                last_job_ok = job.self_update ? run_selfupdate(ws, &job) : run_job(ws, &job);
            }
        }
    }
    mstring_free(host);
    mstring_free(token);
}

void network_bmcloud_init(void)
{
    // Transfer digests ride PSA crypto; TLS may have initialized it already,
    // a second call is a harmless no-op
    psa_status_t status = psa_crypto_init();
    if (status != PSA_SUCCESS)
        ESP_LOGE(TAG, "psa_crypto_init failed: %ld", (long) status);

    // 6 KB stack: the drain path keeps a 1 KB chunk buffer; PSA digests and the
    // esp_ota erase/write chain add on top
    xTaskCreate(network_bmcloud_task, "network_bmcloud_task", 6144, NULL, 5, NULL);
}
