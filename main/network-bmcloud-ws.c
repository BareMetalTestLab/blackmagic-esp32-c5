#include "network-bmcloud-ws.h"
#include <sdkconfig.h>
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/stream_buffer.h"
#include "m-string.h"
#include <ctype.h>
#include <esp_app_desc.h>
#include <esp_crt_bundle.h>
#include <esp_timer.h>
#include <esp_websocket_client.h>
#include <reent.h>
#include <string.h>
#include <unistd.h>
#include "esp_log.h"
#include "gdb_main.h"
#include "probe.h"
#include "lp_uart.h"
#include "rtt.h"
#include "rtt_if_esp32.h"

#define TAG "cloud"

/* --- Device websocket: presence, job push and firmware transfer channel --- */

/* One server frame (TransferChunk, 8 KB payload + envelope) rides one TLS
 * record. mbedtls must hold: TLS header 5 + crypto overhead (IV 16 + MAC 48
 * worst case) + the record payload, so the frame space the config buys is
 * CONFIG minus the overhead. All receive sizing derives from it. */
#define WS_RX_FROM_SSL (CONFIG_MBEDTLS_SSL_IN_CONTENT_LEN - 5 - 16 - 48)
#define WS_RX_MAX      (WS_RX_FROM_SSL)

/* The server sends 8 KB chunks in single frames (device_ws.rs CHUNK); the
 * protobuf+WS envelope over the payload is at most 16 bytes */
_Static_assert(WS_RX_MAX >= 8 * 1024 + 16,
               "CONFIG_MBEDTLS_SSL_IN_CONTENT_LEN too small for a bmcloud TransferChunk");

#define WS_BUFFER_SIZE (1024)  // transport read granularity; frames reassemble regardless
#define WS_STREAM_SIZE (WS_RX_MAX)  // one chunk in flight; TCP backpressure holds the rest
#define WS_JOB_QUEUE_LEN    (4)               // the server replays pending jobs on reconnect
#define WS_REPORT_QUEUE_LEN (8)               // at-least-once; drops are tolerable, silence is not
#define WS_SEND_BLOCK_MS    (30 * 1000)       // stream write bound: the up-front image erase takes ~15 s
#define WS_TX_TIMEOUT_MS \
    (500)  // sends share only the tx lock with pings (SEPARATE_TX_LOCK); the bound just notices a dead peer
#define WS_ACK_TIMEOUT_MS (10 * 1000)  // a stalled receiver fails the transfer

#define WS_STREAM_DATA_MAX (1024)  // StreamData payload bound, frames ship at most this much
#define WS_UP_STREAM_SIZE  (1024)  // uplink backlog (rtt0, uart0); overflow drops, the lines are lossy-tolerant

/* Event bits: sender wakeups (hello, ack, report, stream) and a fresh
 * TransferBegin signal for the job loop */
#define WS_EVT_HELLO  (1 << 0)  // CONNECTED: capabilities due, the drains follow
#define WS_EVT_ACK    (1 << 1)  // a cumulative ack waits, or its send needs a retry
#define WS_EVT_REPORT (1 << 2)  // a job report waits, or its send needs a retry
#define WS_EVT_STREAM (1 << 3)  // stream uplink bytes wait for the sender task
#define WS_ALL_EVENTS (WS_EVT_HELLO | WS_EVT_ACK | WS_EVT_REPORT | WS_EVT_STREAM)

#define WS_EVT_FW_BEGIN (1 << 4)

typedef struct ws_peripheral_s ws_peripheral_t;

struct ws_peripheral_s
{
    const char*       name;
    volatile uint32_t stream_id;  // server-assigned id while open, 0 = closed

    /* Uplink backlog (target → server bytes): an entry that ships bytes
     * declares its size in the table, start() creates the buffer */
    size_t               up_stream_size;  // 0 = the peripheral has no uplink
    StreamBufferHandle_t up_stream;       // created in bmcloud_ws_start, NULL until then

    /* The server opened a stream: claim it (set stream_id) or refuse */
    void (*open)(ws_peripheral_t* p, bmcloud_ws_t* ws, uint32_t stream_id);
    /* Payload toward the peripheral on its open stream */
    void (*data)(ws_peripheral_t* p, const uint8_t* data, size_t len);
    /* The stream is gone (server frame, disconnect, stop): drop the id */
    void (*close)(ws_peripheral_t* p);
};

struct bmcloud_ws_t
{
    esp_websocket_client_handle_t handle;
    SemaphoreHandle_t             send_lock;  // serializes sends against stop/destroy
    StaticSemaphore_t             send_lock_mem;
    mstring_t*                    host;
    mstring_t*                    token;
    QueueHandle_t                 jobs;     // server pushes, the job loop consumes
    QueueHandle_t                 reports;  // job reports, the sender task ships them
    EventGroupHandle_t            events;
    uint8_t                       rx[WS_RX_MAX];
    size_t                        rx_len;
    bool                          rx_overflow;

    /* Firmware transfer receiver: one byte stream, transfers strictly
     * sequential on the wire (Begin → chunks → End → next Begin). */
    StreamBufferHandle_t fw_stream;  // chunk payloads, the job loop drains them into flash
    StaticStreamBuffer_t fw_stream_mem;
    uint8_t              fw_stream_buf[WS_STREAM_SIZE];
    volatile uint32_t    fw_seq;       // increments per Begin
    volatile uint32_t    fw_consumed;  // last seq the job loop waited for
    volatile uint32_t    fw_id;        // active transfer
    volatile uint64_t    fw_total;
    volatile uint64_t    fw_rx_bytes;  // bytes pushed into the stream this transfer
    volatile bool        fw_end;
    volatile const char* fw_error;

    /* Latest cumulative ack: the fields are the payload, WS_EVT_ACK is the
     * trigger; the sender task remembers what it already shipped */
    portMUX_TYPE ack_lock;
    uint32_t     ack_transfer_id;
    uint64_t     ack_received;

    /* Peripheral streams: the table starts from ws_peripheral_defs and the
     * entries own their id, uplink and attached target from there on */
    ws_peripheral_t peripherals[WS_PERIPHERALS_COUNT];
};

static bmcloud_ws_t* s_log_ws = NULL;  // the single instance, set once at start; the console tap finds it here

void bmcloud_ws_console_tap(const void* data, size_t size)
{
    bmcloud_ws_t* ws = s_log_ws;
    if (ws != NULL)
        bmcloud_ws_stream_feed(ws, WS_PER_SELF, (const uint8_t*) data, size);
}

static void self_stream_open(ws_peripheral_t* p, bmcloud_ws_t* ws, uint32_t stream_id)
{
    s_log_ws = ws;  // the console tap may mirror from this point on
    if (p->stream_id != 0)
    {
        ESP_LOGW(TAG,
                 "Stream %u: the log stream is already open as %u, ignored",
                 (unsigned) stream_id,
                 (unsigned) p->stream_id);
        return;
    }
    // a fresh open discards whatever the previous stream left buffered
    xStreamBufferReset(p->up_stream);
    p->stream_id = stream_id;
    ESP_LOGI(TAG, "Log stream %u open", (unsigned) stream_id);
}

static void self_stream_data(ws_peripheral_t* p, const uint8_t* data, size_t len)
{
    (void) data;
    // the log stream is uplink-only: nothing on the device consumes log input
    ESP_LOGD(TAG, "%s: %u downlink bytes dropped", p->name, (unsigned) len);
}

static void self_stream_close(ws_peripheral_t* p)
{
    p->stream_id = 0;  // the console tap drops lines on the floor until the next open
    s_log_ws = NULL;  // the console tap stops mirroring
}

/* --- rtt0: target console both ways while the stream is open --- */

static void rtt_stream_open(ws_peripheral_t* p, bmcloud_ws_t* ws, uint32_t stream_id)
{
    (void) ws;
    // the stream is junior to a gdb session: it must not steal its target
    if (cur_target != NULL)
    {
        ESP_LOGW(TAG, "Stream %u: a gdb session owns the target, ignored", (unsigned) stream_id);
        return;
    }
    if (p->stream_id != 0)
    {
        ESP_LOGW(TAG, "Stream %u: rtt0 is already open as %u, ignored", (unsigned) stream_id, (unsigned) p->stream_id);
        return;
    }

    // attach right here: the gdb pump thread picks the target up and polls it
    ProbeError err = probe_target_begin(true, false, 1000);
    if (err != ProbeOk)
    {
        ESP_LOGW(TAG,
                 "Stream %u: target not taken (%s), stream refused",
                 (unsigned) stream_id,
                 probe_target_err_str(err));
        return;
    }
    rtt_enabled = true;
    rtt_found   = false;
    memset(rtt_channel, 0, sizeof(rtt_channel));

    // a fresh open discards whatever the previous stream left buffered
    xStreamBufferReset(p->up_stream);
    p->stream_id = stream_id;
    ESP_LOGI(TAG, "RTT stream %u open", (unsigned) stream_id);
}

static void rtt_stream_data(ws_peripheral_t* p, const uint8_t* data, size_t len)
{
    (void) p;
    rtt_push_data(data, len);
}

static void rtt_stream_close(ws_peripheral_t* p)
{
    if (p->stream_id == 0)
        return;  // an open that never happened, or a duplicate close
    p->stream_id = 0;

    rtt_enabled = false;
    rtt_found   = false;
    probe_target_abort();  // the stream wrote nothing: detach and release is the whole ending
    ESP_LOGI(TAG, "RTT stream closed, the target is released");
}

/* --- uart0: the target serial line on the LP UART while the stream is open --- */
static void uart_stream_open(ws_peripheral_t* p, bmcloud_ws_t* ws, uint32_t stream_id)
{
    (void) ws;
    p->stream_id = stream_id;
    ESP_LOGI(TAG, "UART stream %u open", (unsigned) stream_id);
}

static void uart_stream_data(ws_peripheral_t* p, const uint8_t* data, size_t len)
{
    (void) p;
    // toward the target; write_lock serializes the transports pushing here
    lp_uart_write(data, len);
}

static void uart_stream_close(ws_peripheral_t* p)
{
    // the uplink gate drops with the id; the line itself stays shared
    p->stream_id = 0;
}

/* The initial state of the peripherals table, copied into the instance by
 * bmcloud_ws_start; const and stateless */
static const ws_peripheral_t ws_peripheral_defs[WS_PERIPHERALS_COUNT] = {
    [WS_PER_SELF] =
        {
            .name           = "self",
            .up_stream_size = WS_UP_STREAM_SIZE,
            .open           = self_stream_open,
            .data           = self_stream_data,
            .close          = self_stream_close,
        },
    [WS_PER_RTT] =
        {
            .name           = "rtt0",
            .up_stream_size = WS_UP_STREAM_SIZE,
            .open           = rtt_stream_open,
            .data           = rtt_stream_data,
            .close          = rtt_stream_close,
        },
    [WS_PER_UART] =
        {
            .name           = "uart0",
            .up_stream_size = WS_UP_STREAM_SIZE,
            .open           = uart_stream_open,
            .data           = uart_stream_data,
            .close          = uart_stream_close,
        },
};

static ws_peripheral_t* ws_peripheral_by_name(bmcloud_ws_t* ws, const char* name)
{
    for (size_t i = 0; i < WS_PERIPHERALS_COUNT; i++)
        if (strcmp(ws->peripherals[i].name, name) == 0)
            return &ws->peripherals[i];
    return NULL;
}

static ws_peripheral_t* ws_peripheral_by_stream(bmcloud_ws_t* ws, uint32_t stream_id)
{
    if (stream_id == 0)
        return NULL;
    for (size_t i = 0; i < WS_PERIPHERALS_COUNT; i++)
        if (ws->peripherals[i].stream_id == stream_id)
            return &ws->peripherals[i];
    return NULL;
}

/* Drop every open stream id; the server re-opens streams after reconnect */
static void ws_streams_drop_all(bmcloud_ws_t* ws)
{
    for (size_t i = 0; i < WS_PERIPHERALS_COUNT; i++)
        ws->peripherals[i].close(&ws->peripherals[i]);
}

typedef struct
{
    uint64_t               job_id;
    BmChannelJobStatusType status;
    char                   error[96];
} ws_report_t;

/* Send a frame unless the socket is being torn down. The job loop may stop
 * and destroy the client at any moment (a failed job, a config change):
 * without this lock the sender would race a send against destroy and touch
 * a freed client. */
static int ws_send(bmcloud_ws_t* ws, const uint8_t* frame, int len)
{
    xSemaphoreTake(ws->send_lock, portMAX_DELAY);
    int res = -1;
    if (ws->handle != NULL)
        res = esp_websocket_client_send_bin(ws->handle, (const char*) frame, len, pdMS_TO_TICKS(WS_TX_TIMEOUT_MS));
    xSemaphoreGive(ws->send_lock);
    return res;
}

/* ws(s) URL: explicit scheme wins, bare IP is plain ws for local testing,
 * domains go through TLS */
static void build_ws_url(char* dst, size_t dst_size, const char* host)
{
    if (strncmp(host, "http://", 7) == 0)
    {
        snprintf(dst, dst_size, "ws://%s/device/ws", host + 7);
        return;
    }
    if (strncmp(host, "https://", 8) == 0)
    {
        snprintf(dst, dst_size, "wss://%s/device/ws", host + 8);
        return;
    }

    bool is_ip = true;
    for (const char* p = host; *p != '\0'; p++)
    {
        if (!isdigit((unsigned char) *p) && *p != '.' && *p != ':')
        {
            is_ip = false;
            break;
        }
    }

    snprintf(dst, dst_size, "%s://%s/device/ws", is_ip ? "ws" : "wss", host);
}

static void fw_feed(bmcloud_ws_t* ws, const uint8_t* data, size_t len)
{
    TickType_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS(WS_SEND_BLOCK_MS);

    size_t done = 0;
    while (done < len)
    {
        if (ws->fw_error != NULL)
            break;  // the job loop gave up: drop the rest of the transfer

        TickType_t left = deadline - xTaskGetTickCount();
        if ((int32_t) left <= 0)
            break;

        size_t want = len - done;
        if (want > 1024)
            want = 1024;
        size_t n =
            xStreamBufferSend(ws->fw_stream, data + done, want, left < pdMS_TO_TICKS(250) ? left : pdMS_TO_TICKS(250));
        if (n == 0 && left <= pdMS_TO_TICKS(250))
            break;  // the budget is exhausted
        done += n;
    }

    ws->fw_rx_bytes += done;
    if (done < len && ws->fw_error == NULL)
    {
        ESP_LOGE(TAG, "Transfer %u receiver stalled, failing the transfer", ws->fw_id);
        ws->fw_error = "receive buffer stalled";
    }
}

static void ws_handle_frame(bmcloud_ws_t* ws, esp_websocket_event_data_t* data)
{
    if (data->payload_offset == 0)
    {
        ws->rx_len      = 0;
        ws->rx_overflow = false;
    }
    if (ws->rx_overflow)
        return;

    if (ws->rx_len + data->data_len > sizeof(ws->rx))
    {
        ESP_LOGW(TAG, "Server frame of %d bytes is too big, dropped", data->payload_len);
        ws->rx_overflow = true;
        return;
    }

    memcpy(ws->rx + ws->rx_len, data->data_ptr, data->data_len);
    ws->rx_len += data->data_len;
    if (ws->rx_len < (size_t) data->payload_len)
        return;  // the frame continues in the next event

    BmChannelServerMsgType msg;
    if (!bmchannel_decode(ws->rx, ws->rx_len, &msg))
    {
        ESP_LOGW(TAG, "Malformed server frame dropped: len=%u", (unsigned) ws->rx_len);
        ESP_LOG_BUFFER_HEX_LEVEL(TAG, ws->rx, ws->rx_len, ESP_LOG_WARN);
        return;
    }

    switch (msg.kind)
    {
    case BmChannelServerJob:
        ESP_LOGI(TAG,
                 "Job %llu pushed: firmware %llu, %llu bytes%s",
                 (unsigned long long) msg.as.job.job_id,
                 (unsigned long long) msg.as.job.firmware_id,
                 (unsigned long long) msg.as.job.size,
                 msg.as.job.self_update ? " (self-update)" : "");
        if (xQueueSend(ws->jobs, &msg.as.job, 0) != pdTRUE)
            ESP_LOGW(TAG, "Job queue full, the push is replayed on reconnect");
        break;
    case BmChannelServerTransferBegin:
        ESP_LOGI(TAG,
                 "Transfer %u begins: %llu bytes",
                 (unsigned) msg.as.begin.transfer_id,
                 (unsigned long long) msg.as.begin.total_size);
        // fw_id 0 means the previous transfer was abandoned by a reset;
        // whatever it left buffered is stale and would poison this drain.
        // Nobody can sit on the buffer here: fw_feed runs in this same task
        // and the job loop has not woken for this transfer yet.
        if (ws->fw_id == 0 && xStreamBufferBytesAvailable(ws->fw_stream) > 0)
        {
            ESP_LOGW(TAG,
                     "Transfer %u begins over %u stale bytes, dropped",
                     (unsigned) msg.as.begin.transfer_id,
                     (unsigned) xStreamBufferBytesAvailable(ws->fw_stream));
            xStreamBufferReset(ws->fw_stream);
        }
        ws->fw_id       = msg.as.begin.transfer_id;
        ws->fw_total    = msg.as.begin.total_size;
        ws->fw_rx_bytes = 0;
        ws->fw_end      = false;
        ws->fw_seq++;
        xEventGroupSetBits(ws->events, WS_EVT_FW_BEGIN);
        break;
    case BmChannelServerTransferChunk:
        // after a failure the rest of the transfer is drained and dropped;
        // the job loop forces a reconnect to resynchronize
        if (ws->fw_error != NULL)
            break;
        if (msg.as.chunk.transfer_id != ws->fw_id)
        {
            // id 0 follows an in-place reset: dropping the old transfer's
            // remainder is expected, not worth a warning per chunk
            if (ws->fw_id != 0)
                ESP_LOGW(TAG, "Chunk of unknown transfer %u dropped", (unsigned) msg.as.chunk.transfer_id);
            break;
        }
        if (msg.as.chunk.offset != ws->fw_rx_bytes)
        {
            ESP_LOGE(TAG,
                     "Transfer %u chunk offset %llu, expected %llu",
                     (unsigned) msg.as.chunk.transfer_id,
                     (unsigned long long) msg.as.chunk.offset,
                     (unsigned long long) ws->fw_rx_bytes);
            ws->fw_error = "chunk offset mismatch";
            break;
        }
        if (msg.as.chunk.offset + msg.as.chunk.data_len > ws->fw_total)
        {
            // a resent tail mis-tagged as this transfer would otherwise sail
            // through the offset check and corrupt the image
            ESP_LOGE(TAG,
                     "Transfer %u chunk overruns the declared size: %llu + %zu > %llu",
                     (unsigned) msg.as.chunk.transfer_id,
                     (unsigned long long) msg.as.chunk.offset,
                     msg.as.chunk.data_len,
                     (unsigned long long) ws->fw_total);
            ws->fw_error = "chunk overruns transfer";
            break;
        }
        fw_feed(ws, msg.as.chunk.data, msg.as.chunk.data_len);
        break;
    case BmChannelServerTransferEnd:
        ESP_LOGI(TAG, "Transfer %u complete on the wire", (unsigned) msg.as.end.transfer_id);
        if (msg.as.end.transfer_id == ws->fw_id)
            ws->fw_end = true;
        break;
    case BmChannelServerStreamOpen:
    {
        ws_peripheral_t* p = ws_peripheral_by_name(ws, msg.as.open.peripheral);
        if (p == NULL)
        {
            ESP_LOGW(TAG,
                     "Stream %u: peripheral '%s' not supported, ignored",
                     (unsigned) msg.as.open.stream_id,
                     msg.as.open.peripheral);
            break;
        }
        p->open(p, ws, msg.as.open.stream_id);
        break;
    }
    case BmChannelServerStreamData:
    {
        ws_peripheral_t* p = ws_peripheral_by_stream(ws, msg.as.stream.stream_id);
        if (p == NULL)
            break;
        p->data(p, msg.as.stream.data, msg.as.stream.data_len);
        break;
    }
    case BmChannelServerStreamClose:
    {
        ws_peripheral_t* p = ws_peripheral_by_stream(ws, msg.as.close.stream_id);
        if (p != NULL)
        {
            ESP_LOGI(TAG, "%s stream %u closed", p->name, (unsigned) msg.as.close.stream_id);
            p->close(p);
        }
        break;
    }
    case BmChannelServerError:
        ESP_LOGW(TAG, "Server error: %s", msg.as.error);
        break;
    case BmChannelServerAck:
        break;
    default:
        ESP_LOGD(TAG, "Unhandled server frame, skipped");
        break;
    }
}

static void ws_event_handler(void* arg, esp_event_base_t base, int32_t event_id, void* event_data)
{
    bmcloud_ws_t* ws = (bmcloud_ws_t*) arg;
    (void) base;

    esp_websocket_event_data_t* data = event_data;
    switch (event_id)
    {
    case WEBSOCKET_EVENT_CONNECTED:
        ESP_LOGI(TAG, "Websocket connected");
        // the sender task picks it up: single writer for the socket
        xEventGroupSetBits(ws->events, WS_EVT_HELLO);
        break;
    case WEBSOCKET_EVENT_DATA:
        if (data != NULL)
        {
            if (data->op_code == 0x02 || data->op_code == 0x00)
            {
                if (data->data_len > 0)
                    ws_handle_frame(ws, data);
            }
        }
        break;
    case WEBSOCKET_EVENT_DISCONNECTED:
        ESP_LOGW(TAG, "Websocket disconnected, the client reconnects on its own");
        // the server re-opens streams after reconnect; until then the target
        // must not stay held — flashing is blocked by an open stream
        ws_streams_drop_all(ws);
        // a dropped transfer cannot resume: the job loop restarts the socket
        if (ws->fw_error == NULL && !ws->fw_end)
            ws->fw_error = "connection reset";
        break;
    case WEBSOCKET_EVENT_ERROR:
        ESP_LOGE(TAG, "Websocket error");
        break;
    default:
        break;
    }
}

void bmcloud_ws_sender_task(void* pvParameters)
{
    bmcloud_ws_t* ws = (bmcloud_ws_t*) pvParameters;

    uint8_t frame[192];

    while (1)
    {
        EventBits_t flags = xEventGroupWaitBits(ws->events, WS_ALL_EVENTS, pdTRUE, pdFALSE, portMAX_DELAY);

        if (ws->handle == NULL || !esp_websocket_client_is_connected(ws->handle))
            continue;  // nothing to ship until (re)connected: CONNECTED re-arms the hello

        if (flags & WS_EVT_HELLO)
        {
            const esp_app_desc_t* app = esp_app_get_description();
            const char*           peripherals[WS_PERIPHERALS_COUNT];
            for (size_t i = 0; i < WS_PERIPHERALS_COUNT; i++)
                peripherals[i] = ws->peripherals[i].name;
            int len =
                bmchannel_encode_capabilities(app->version, peripherals, WS_PERIPHERALS_COUNT, frame, sizeof(frame));
            if (len > 0 && ws_send(ws, frame, len) >= 0)
                ESP_LOGI(TAG, "Capabilities sent (fw %s)", app->version);
            else
                xEventGroupSetBits(ws->events, WS_EVT_HELLO);  // not delivered: retry on the next round
        }

        if (flags & WS_EVT_ACK)
        {
            uint32_t transfer_id;
            uint64_t received;

            taskENTER_CRITICAL(&ws->ack_lock);
            transfer_id = ws->ack_transfer_id;
            received    = ws->ack_received;
            taskEXIT_CRITICAL(&ws->ack_lock);

            int len = bmchannel_encode_transfer_ack(transfer_id, received, frame, sizeof(frame));
            if (len <= 0 || ws_send(ws, frame, len) < 0)
            {
                ESP_LOGI(TAG, "Failed to send transfer ack");
                xEventGroupSetBits(ws->events, WS_EVT_ACK);  // not delivered: retry on the next round
            }
        }

        if (flags & WS_EVT_REPORT)
        {
            ws_report_t rep;
            while (xQueuePeek(ws->reports, &rep, 0) == pdTRUE)
            {
                int len = bmchannel_encode_job_report(rep.job_id, rep.status, rep.error, frame, sizeof(frame));
                if (len <= 0 || ws_send(ws, frame, len) < 0)
                {
                    ESP_LOGI(TAG, "Failed to send job report");
                    xEventGroupSetBits(ws->events, WS_EVT_REPORT);  // keep it queued, retry on the next round
                    break;
                }
                xQueueReceive(ws->reports, &rep, 0);  // pop what was peeked
            }
        }

        if (flags & WS_EVT_STREAM)
        {
            uint8_t payload[WS_STREAM_DATA_MAX];
            uint8_t sframe[WS_STREAM_DATA_MAX + 32];
            for (size_t i = 0; i < WS_PERIPHERALS_COUNT; i++)
            {
                ws_peripheral_t* p = &ws->peripherals[i];
                for (;;)
                {
                    uint32_t id = p->stream_id;
                    if (id == 0 || p->up_stream == NULL)  // a downlink-only entry ships nothing
                        break;
                    size_t n = xStreamBufferReceive(p->up_stream, payload, sizeof(payload), 0);
                    if (n == 0)
                        break;
                    int len = bmchannel_encode_stream_data(id,
                                                           (uint64_t) esp_timer_get_time(),
                                                           payload,
                                                           n,
                                                           sframe,
                                                           sizeof(sframe));
                    if (len <= 0 || ws_send(ws, sframe, len) < 0)
                    {
                        xEventGroupSetBits(ws->events, WS_EVT_STREAM);  // retry the rest on the next round
                        break;
                    }
                }
            }
        }
    }
}

bmcloud_ws_t* bmcloud_ws_start(void)
{
    bmcloud_ws_t* ws = malloc(sizeof(bmcloud_ws_t));
    if (ws == NULL)
    {
        ESP_LOGE(TAG, "Failed to allocate bmcloud_ws_t");
        return NULL;
    }
    memset(ws, 0, sizeof(bmcloud_ws_t));
    ws->send_lock = xSemaphoreCreateMutexStatic(&ws->send_lock_mem);

    ws->jobs      = xQueueCreate(WS_JOB_QUEUE_LEN, sizeof(BmChannelJobType));
    ws->reports   = xQueueCreate(WS_REPORT_QUEUE_LEN, sizeof(ws_report_t));
    ws->events    = xEventGroupCreate();
    ws->fw_stream = xStreamBufferCreateStatic(sizeof(ws->fw_stream_buf), 1, ws->fw_stream_buf, &ws->fw_stream_mem);

    memcpy(ws->peripherals, ws_peripheral_defs, sizeof(ws->peripherals));
    // uplink buffers come from the heap, sized by the table: only the
    // entries that ship target → server bytes pay the RAM
    bool up_ok = true;
    for (size_t i = 0; i < WS_PERIPHERALS_COUNT; i++)
    {
        ws_peripheral_t* p = &ws->peripherals[i];
        if (p->up_stream_size == 0)
            continue;
        p->up_stream = xStreamBufferCreate(p->up_stream_size, 1);
        if (p->up_stream == NULL)
            up_ok = false;
    }

    if (ws->jobs == NULL || ws->reports == NULL || ws->events == NULL || ws->fw_stream == NULL || !up_ok)
    {
        ESP_LOGE(TAG, "Failed to allocate the websocket queues");
        // unlike the static fw_stream, the uplink buffers own heap of their
        // own: give it back before the instance goes away
        for (size_t i = 0; i < WS_PERIPHERALS_COUNT; i++)
            if (ws->peripherals[i].up_stream != NULL)
                vStreamBufferDelete(ws->peripherals[i].up_stream);
        if (ws->jobs != NULL)
            vQueueDelete(ws->jobs);
        if (ws->reports != NULL)
            vQueueDelete(ws->reports);
        if (ws->events != NULL)
            vEventGroupDelete(ws->events);
        free(ws);
        return NULL;
    }

    ws->host  = mstring_alloc();
    ws->token = mstring_alloc();

    xTaskCreate(bmcloud_ws_sender_task, "bmcloud_ws", 6144, ws, 5, NULL);  // the stream branch keeps two 1 KB buffers on top of frames

    return ws;
}

/* Drop the websocket and reset the transfer receiver; the next ensure()
 * reconnects and the server replays what is still pending */
void bmcloud_ws_stop(bmcloud_ws_t* ws)
{
    assert(ws != NULL);

    // Under the send lock: the sender task may be inside a send on this very
    // client, destroy must not race it (use-after-free panic otherwise)
    if (ws->handle != NULL)
    {
        xSemaphoreTake(ws->send_lock, portMAX_DELAY);
        esp_websocket_client_handle_t handle = ws->handle;
        ws->handle                           = NULL;
        xSemaphoreGive(ws->send_lock);

        esp_websocket_client_stop(handle);
        esp_websocket_client_destroy(handle);
    }

    // the server re-opens streams after reconnect
    ws_streams_drop_all(ws);

    // receiver state gets the same in-place resync; the handler task is gone
    // with the client, so the stream reset cannot contend with a feed
    bmcloud_ws_fw_transfer_reset(ws);
}

bool bmcloud_ws_job_pop(bmcloud_ws_t* ws, BmChannelJobType* job, uint32_t timeout_ms)
{
    assert(ws);
    assert(job);
    if (ws->jobs == NULL)
        return false;
    if (xQueueReceive(ws->jobs, job, timeout_ms) != pdTRUE)
    {
        if (bmcloud_ws_fw_transfer_error(ws) != NULL)
            bmcloud_ws_fw_transfer_reset(ws);
        return false;
    }
    return true;
}

void bmcloud_ws_job_report(bmcloud_ws_t* ws, uint64_t job_id, BmChannelJobStatusType status, const char* error)
{
    assert(ws);
    assert(job_id);
    assert(status);
    if (ws->reports == NULL)
        return;

    ws_report_t rep = {
        .job_id = job_id,
        .status = status,
    };
    if (error != NULL)
        snprintf(rep.error, sizeof(rep.error), "%s", error);

    if (xQueueSend(ws->reports, &rep, 0) == pdTRUE)
        xEventGroupSetBits(ws->events, WS_EVT_REPORT);
    else
        ESP_LOGW(TAG, "Report queue full, a report was dropped");
}

bool bmcloud_ws_reports_flush(bmcloud_ws_t* ws, uint32_t timeout_ms)
{
    assert(ws);
    if (ws->reports == NULL)
        return true;

    TickType_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS(timeout_ms);
    while (uxQueueMessagesWaiting(ws->reports) > 0)
    {
        // a dead socket cannot drain the queue; the reconnect re-arms the sender
        if (ws->handle == NULL || !esp_websocket_client_is_connected(ws->handle))
            return false;
        if ((int32_t) (deadline - xTaskGetTickCount()) <= 0)
            return false;
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    return true;
}

bool bmcloud_ws_fw_transfer_wait_begin(bmcloud_ws_t* ws, uint32_t timeout_ms, BmChannelTransferInfoType* info)
{
    assert(ws);
    assert(info);
    if (ws->fw_stream == NULL)
        return false;

    uint32_t   seen     = ws->fw_consumed;
    TickType_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS(timeout_ms);
    while (ws->fw_seq == seen)
    {
        TickType_t left = deadline - xTaskGetTickCount();
        if ((int32_t) left <= 0)
            return false;
        xEventGroupWaitBits(ws->events, WS_EVT_FW_BEGIN, pdTRUE, pdFALSE, left);
        if (ws->fw_error != NULL)
            return false;
    }
    ws->fw_consumed = ws->fw_seq;

    if (ws->fw_error != NULL)
        return false;
    info->transfer_id = ws->fw_id;
    info->total_size  = ws->fw_total;
    return true;
}

size_t bmcloud_ws_fw_transfer_read(bmcloud_ws_t* ws, void* buf, size_t len, uint32_t timeout_ms)
{
    assert(ws);
    assert(buf);
    assert(len > 0);
    if (ws->fw_stream == NULL)
        return 0;
    return xStreamBufferReceive(ws->fw_stream, buf, len, pdMS_TO_TICKS(timeout_ms));
}

bool bmcloud_ws_fw_transfer_is_done(bmcloud_ws_t* ws)
{
    assert(ws);
    if (ws->fw_stream == NULL)
        return false;
    return ws->fw_end && xStreamBufferBytesAvailable(ws->fw_stream) == 0;
}

const char* bmcloud_ws_fw_transfer_error(bmcloud_ws_t* ws)
{
    assert(ws);
    return (const char*) ws->fw_error;
}

void bmcloud_ws_fw_transfer_reset(bmcloud_ws_t* ws)
{
    assert(ws);
    if (ws->fw_stream == NULL)
        return;

    // keep the failure set while resetting: it is what makes the handler
    // drop the rest of the old transfer instead of feeding it back in
    if (ws->fw_error == NULL)
        ws->fw_error = "receiver reset";

    if (ws->fw_id != 0)
        bmcloud_ws_fw_transfer_ack(ws, ws->fw_id, ws->fw_total);

    ws->fw_id = 0;  // matches no live transfer: the old one's late chunks are dropped

    // the handler may sit in a bounded stream send: retry until it lets go
    for (int i = 0; i < WS_ACK_TIMEOUT_MS / 100 && xStreamBufferReset(ws->fw_stream) != pdPASS; i++)
        vTaskDelay(pdMS_TO_TICKS(100));
    if (xStreamBufferBytesAvailable(ws->fw_stream) > 0)
        // the next TransferBegin drops the residue; this names the culprit
        ESP_LOGW(TAG,
                 "Transfer reset left %u bytes buffered",
                 (unsigned) xStreamBufferBytesAvailable(ws->fw_stream));

    ws->fw_error = NULL;
    ws->fw_end   = false;
}

void bmcloud_ws_fw_transfer_ack(bmcloud_ws_t* ws, uint32_t transfer_id, uint64_t received_bytes)
{
    assert(ws);

    taskENTER_CRITICAL(&ws->ack_lock);
    // cumulative: the latest value subsumes the older ones
    ws->ack_transfer_id = transfer_id;
    ws->ack_received    = received_bytes;
    taskEXIT_CRITICAL(&ws->ack_lock);

    xEventGroupSetBits(ws->events, WS_EVT_ACK);
}

bool bmcloud_ws_stream_active(bmcloud_ws_t* ws, ws_peripheral_id_t peripheral_id)
{
    assert(ws);
    ws_peripheral_t* p = &ws->peripherals[peripheral_id];
    return p->stream_id != 0;
}

void bmcloud_ws_stream_feed(bmcloud_ws_t* ws, ws_peripheral_id_t peripheral_id, const uint8_t* data, size_t len)
{
    assert(ws);
    ws_peripheral_t* p = &ws->peripherals[peripheral_id];

    if (p->stream_id == 0 || data == NULL || len == 0)
        return;
    xStreamBufferSend(p->up_stream, data, len, 0);
    xEventGroupSetBits(ws->events, WS_EVT_STREAM);
}

/* Start the websocket once host/token are known; restart when they change in the settings */
void bmcloud_ws_ensure(bmcloud_ws_t* ws, const mstring_t* host, const mstring_t* token)
{
    if (ws->handle != NULL && ws->host != NULL && ws->token != NULL &&
        mstring_cmp_cstr(ws->host, mstring_get_cstr(host)) == 0 &&
        mstring_cmp_cstr(ws->token, mstring_get_cstr(token)) == 0)
        return;  // already running with this config

    bmcloud_ws_stop(ws);

    char url[256];
    build_ws_url(url, sizeof(url), mstring_get_cstr(host));

    char headers[320];
    snprintf(headers, sizeof(headers), "Authorization: Bearer %s\r\n", mstring_get_cstr(token));

    esp_websocket_client_config_t config = {
        .uri                  = url,
        .headers              = headers,
        .buffer_size          = WS_BUFFER_SIZE,
        .reconnect_timeout_ms = 10 * 1000,  // the client reconnects on its own
    };
    if (strncmp(url, "wss://", 6) == 0)
        config.crt_bundle_attach = esp_crt_bundle_attach;

    ws->handle = esp_websocket_client_init(&config);
    if (ws->handle == NULL)
    {
        ESP_LOGE(TAG, "Failed to init the websocket client");
        return;
    }

    esp_websocket_register_events(ws->handle, WEBSOCKET_EVENT_ANY, ws_event_handler, ws);
    esp_websocket_client_start(ws->handle);

    mstring_set(ws->host, mstring_get_cstr(host));
    mstring_set(ws->token, mstring_get_cstr(token));
}
