#include <esp_log.h>
#include <esp_http_server.h>
#include <esp_system.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/param.h>
#include "selfupdate.h"

#define TAG "network-http-ota"

#define OTA_CHUNK_SIZE 4096

/* "Error: <selfupdate message>" for the HTTP response */
static const char* ota_web_error(const char* error)
{
    static char buffer[64];
    snprintf(buffer, sizeof(buffer), "Error: %s", error);
    return buffer;
}

/* Stand self-update from the browser: the raw body is the app image,
 * selfupdate.c streams it into the spare OTA slot. A boot that never
 * finishes init rolls back to the running image. */
esp_err_t ota_upload_post_handler(httpd_req_t* req)
{
    size_t      content_length = req->content_len;
    const char* error          = NULL;

    selfupdate_t* su = selfupdate_begin(content_length, &error);
    if (su == NULL)
    {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, ota_web_error(error));
        return ESP_FAIL;
    }

    uint8_t* buffer = malloc(OTA_CHUNK_SIZE);
    if (buffer == NULL)
    {
        error = "out of memory";
        goto cleanup;
    }

    size_t received = 0;
    while (received < content_length)
    {
        int recv_len = httpd_req_recv(req, (char*) buffer, MIN(content_length - received, (size_t) OTA_CHUNK_SIZE));
        if (recv_len <= 0)
        {
            if (recv_len == HTTPD_SOCK_ERR_TIMEOUT)
                continue;
            error = "upload interrupted";
            goto cleanup;
        }
        if (!selfupdate_write(su, buffer, recv_len, &error))
            goto cleanup;
        received += recv_len;
    }

    if (!selfupdate_end(su, &error))
        goto cleanup;
    su = NULL;  // consumed by a successful end

    const char* resp = "Update staged, the probe is rebooting";
    httpd_resp_send(req, resp, HTTPD_RESP_USE_STRLEN);
    // the socket dies with the reboot: let the response reach the browser first
    vTaskDelay(pdMS_TO_TICKS(500));
    esp_restart();

cleanup:
    selfupdate_abort(su);
    free(buffer);
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, ota_web_error(error));
    return ESP_FAIL;
}
