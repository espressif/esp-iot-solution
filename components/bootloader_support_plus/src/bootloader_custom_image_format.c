/*
 * SPDX-FileCopyrightText: 2022-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef BOOTLOADER_BUILD

#include "esp_log.h"
#include "esp_partition.h"
#include "esp_ota_ops.h"

static const char *TAG = "custom_image";

const esp_partition_t *__real_esp_ota_get_next_update_partition(const esp_partition_t *start_from);
const esp_partition_t *__wrap_esp_ota_get_next_update_partition(const esp_partition_t *start_from);

const esp_partition_t *__wrap_esp_ota_get_next_update_partition(const esp_partition_t *start_from)
{
    const esp_partition_t *default_ota = NULL;

    /* We use the last OTA partition as the OTA partition, both for compressed and compressed + diff.

       This loop iterates subtypes instead of using esp_partition_find, so we
       get all OTA partitions in a known order (low slot to high slot).
    */
    for (esp_partition_subtype_t t = ESP_PARTITION_SUBTYPE_APP_OTA_0;
            t != ESP_PARTITION_SUBTYPE_APP_OTA_MAX;
            t++) {
        const esp_partition_t *p = esp_partition_find_first(ESP_PARTITION_TYPE_APP, t, NULL);
        if (p == NULL) {
            continue;
        }

        default_ota = p;
    }

    if (default_ota != NULL) {
        ESP_LOGI(TAG, "OTA to %s", default_ota->label);
    }

    return default_ota;
}

#endif // !BOOTLOADER_BUILD
