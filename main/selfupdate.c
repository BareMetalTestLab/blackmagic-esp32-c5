#include "selfupdate.h"
#include <esp_log.h>
#include <esp_ota_ops.h>
#include <freertos/FreeRTOS.h>
#include <stdlib.h>

#define TAG "selfupdate"

struct selfupdate
{
    esp_ota_handle_t       ota;
    const esp_partition_t* part;
    size_t                 size;
    size_t                 written;
    int                    last_progress;
};

static volatile bool s_busy = false;

selfupdate_t* selfupdate_begin(size_t image_size, const char** error)
{
    // test-and-set claim: the web and cloud paths fence each other here
    static portMUX_TYPE claim_lock = portMUX_INITIALIZER_UNLOCKED;
    portENTER_CRITICAL(&claim_lock);
    bool claimed = !s_busy;
    s_busy       = true;
    portEXIT_CRITICAL(&claim_lock);

    if (!claimed)
    {
        *error = "update already in progress";
        return NULL;
    }

    const esp_partition_t* part = esp_ota_get_next_update_partition(NULL);
    if (part == NULL || image_size == 0 || image_size > part->size)
    {
        *error = part == NULL ? "no spare OTA slot" : "bad image size";
        s_busy = false;
        return NULL;
    }

    selfupdate_t* su = calloc(1, sizeof(*su));
    if (su == NULL)
    {
        *error = "out of memory";
        s_busy = false;
        return NULL;
    }

    if (esp_ota_begin(part, OTA_SIZE_UNKNOWN, &su->ota) != ESP_OK)
    {
        *error = "ota begin failed";
        free(su);
        s_busy = false;
        return NULL;
    }

    su->part         = part;
    su->size         = image_size;
    su->last_progress = -1;

    ESP_LOGI(TAG, "Stand update: %zu bytes into %s", image_size, part->label);
    return su;
}

bool selfupdate_write(selfupdate_t* su, const void* data, size_t len, const char** error)
{
    if (su == NULL)
    {
        *error = "no update session";
        return false;
    }

    if (esp_ota_write(su->ota, data, len) != ESP_OK)
    {
        *error = "flash write failed";
        return false;
    }
    su->written += len;

    int progress = (int) (su->written * 100 / su->size);
    if (progress / 10 > su->last_progress / 10)
    {
        ESP_LOGI(TAG, "Stand update progress: %zu / %zu bytes (%d%%)", su->written, su->size, progress);
        su->last_progress = progress;
    }
    return true;
}

bool selfupdate_end(selfupdate_t* su, const char** error)
{
    if (su == NULL)
    {
        *error = "no update session";
        return false;
    }

    // esp_ota_end validates the image header and checksum: a bad image
    // never reaches the boot order
    if (esp_ota_end(su->ota) != ESP_OK)
    {
        *error = "invalid app image";
        esp_ota_abort(su->ota);
        goto fail;
    }
    if (esp_ota_set_boot_partition(su->part) != ESP_OK)
    {
        *error = "boot partition select failed";
        goto fail;
    }

    ESP_LOGI(TAG, "Stand update staged, ready to reboot");
    free(su);
    s_busy = false;
    return true;

fail:
    free(su);
    s_busy = false;
    return false;
}

void selfupdate_abort(selfupdate_t* su)
{
    if (su == NULL)
        return;
    esp_ota_abort(su->ota);
    free(su);
    s_busy = false;
}
