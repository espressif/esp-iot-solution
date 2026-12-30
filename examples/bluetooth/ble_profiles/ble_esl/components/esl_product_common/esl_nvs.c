/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "esl_nvs.h"

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include "sdkconfig.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "esp_log.h"
#include "esp_rom_crc.h"

static const char *TAG = "esl_nvs";

#define ESL_NVS_NAMESPACE       "esl_prod"
#define ESL_NVS_KEY_INVENTORY   "inventory"

#define TAGS_PER_BLOCK 8
#define BLOCK_COUNT (ESL_PRODUCT_MAX_TAGS / TAGS_PER_BLOCK)
typedef esl_product_tag_wire_t inventory_block_t[TAGS_PER_BLOCK];
_Static_assert(ESL_PRODUCT_MAX_TAGS % TAGS_PER_BLOCK == 0 && BLOCK_COUNT <= 16,
               "Inventory blocks must fit the manifest bitmap");
static atomic_flag s_saving = ATOMIC_FLAG_INIT;

uint32_t esl_nvs_crc32(const void *buf, size_t len)
{
    /* CRC-32/ISO-HDLC via ESP ROM LE helper. esp_rom_crc32_le(0, ...) already
     * applies the ISO-HDLC init/final XOR internally (see esp_rom_crc.h), so
     * no additional inversion is needed here -- doing so would return the
     * bitwise-inverted value, contradicting the documented algorithm below. */
    return esp_rom_crc32_le(0, (const uint8_t *)buf, (uint32_t)len);
}

static uint32_t blob_compute_checksum(const esl_inventory_blob_t *blob)
{
    esl_inventory_header_t header = blob->header;
    header.checksum_le = 0;
    return esp_rom_crc32_le(esl_nvs_crc32(&header, sizeof(header)),
                            (const uint8_t *)blob->tags, sizeof(blob->tags));
}

void esl_nvs_blob_prepare_header(esl_inventory_blob_t *blob, uint32_t generation)
{
    uint8_t count = 0;

    if (blob == NULL) {
        return;
    }

    for (uint8_t i = 0; i < ESL_PRODUCT_MAX_TAGS; i++) {
        if (blob->tags[i].valid == 1) {
            count++;
        }
    }

    blob->header.magic_le = esl_product_wr_le32(ESL_INVENTORY_MAGIC);
    blob->header.schema_version_le = esl_product_wr_le16(ESL_INVENTORY_SCHEMA_VER);
    blob->header.header_length_le = esl_product_wr_le16((uint16_t)sizeof(esl_inventory_header_t));
    blob->header.record_length_le = esl_product_wr_le16((uint16_t)sizeof(esl_product_tag_wire_t));
    blob->header.max_records_le = esl_product_wr_le16(ESL_PRODUCT_MAX_TAGS);
    blob->header.count = count;
    blob->header.reserved = 0;
    blob->header.active_blocks_le = 0;
    blob->header.generation_le = esl_product_wr_le32(generation);
    blob->header.checksum_le = 0;
    blob->header.checksum_le = esl_product_wr_le32(blob_compute_checksum(blob));
}

static bool wire_enum_ok(const esl_product_tag_wire_t *w)
{
    if (w->valid != 0 && w->valid != 1) {
        return false;
    }
    if (w->valid == 0) {
        return true;
    }
    if (w->associated != 0 && w->associated != 1) {
        return false;
    }
    if (w->image_known != 0 && w->image_known != 1) {
        return false;
    }
    if (esl_product_rd_le32(w->record_generation_le) == 0) {
        return false;
    }
    if (w->desired_state > ESL_PRODUCT_DESIRED_RETIRED) {
        return false;
    }
    if (w->provision_phase > ESL_PRODUCT_PHASE_ACTIVE) {
        return false;
    }
    if (w->quarantine_reason > ESL_PRODUCT_QUARANTINE_TAG_UNASSOCIATED) {
        return false;
    }
    if (w->last_failure_reason > ESL_AP_FAIL_RECORD_CORRUPT) {
        return false;
    }
    return true;
}

esp_err_t esl_nvs_blob_validate(const esl_inventory_blob_t *blob)
{
    if (blob == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    if (esl_product_rd_le32(blob->header.magic_le) != ESL_INVENTORY_MAGIC) {
        return ESP_ERR_INVALID_STATE;
    }
    if (esl_product_rd_le16(blob->header.schema_version_le) != ESL_INVENTORY_SCHEMA_VER) {
        return ESP_ERR_INVALID_STATE;
    }
    if (esl_product_rd_le16(blob->header.header_length_le) != sizeof(esl_inventory_header_t) ||
            esl_product_rd_le16(blob->header.record_length_le) != sizeof(esl_product_tag_wire_t) ||
            esl_product_rd_le16(blob->header.max_records_le) != ESL_PRODUCT_MAX_TAGS) {
        return ESP_ERR_INVALID_STATE;
    }

    uint32_t expect = blob_compute_checksum(blob);
    if (esl_product_rd_le32(blob->header.checksum_le) != expect) {
        return ESP_ERR_INVALID_CRC;
    }

    uint8_t valid_count = 0;
    for (uint8_t i = 0; i < ESL_PRODUCT_MAX_TAGS; i++) {
        if (!wire_enum_ok(&blob->tags[i])) {
            return ESP_ERR_INVALID_STATE;
        }
        if (blob->tags[i].valid == 1) {
            valid_count++;
        }
    }
    if (blob->header.count != valid_count) {
        return ESP_ERR_INVALID_STATE;
    }
    return ESP_OK;
}

static void block_key(char key[16], unsigned index, uint16_t banks)
{
    snprintf(key, 16, "inv%02u%c", index, (banks & (1u << index)) ? 'b' : 'a');
}

static esp_err_t read_block(nvs_handle_t handle, const char *key, void *data)
{
    size_t len = sizeof(inventory_block_t);
    esp_err_t ret = nvs_get_blob(handle, key, data, &len);
    if (ret == ESP_ERR_NVS_NOT_FOUND || (ret == ESP_OK && len != sizeof(inventory_block_t))) {
        return ESP_ERR_INVALID_SIZE;
    }
    return ret;
}

/* The old manifest stays readable until all changed blocks are durable.
 * Never overwrite the active bank, even when retrying an interrupted save. */
static esp_err_t stage_blocks(nvs_handle_t handle, esl_inventory_blob_t *blob,
                              const esl_inventory_header_t *old)
{
    inventory_block_t block;
    uint16_t banks = old ? esl_product_rd_le16(old->active_blocks_le) : 0;
    uint32_t staged_crc = 0;
    for (unsigned i = 0; i < BLOCK_COUNT; ++i) {
        const void *src = &blob->tags[i * TAGS_PER_BLOCK];
        char key[16];
        block_key(key, i, banks);
        if (old) {
            esp_err_t ret = read_block(handle, key, block);
            if (ret != ESP_OK) {
                return ret;
            }
        }
        if (!old || memcmp(block, src, sizeof(block)) != 0) {
            memcpy(block, src, sizeof(block));
            banks ^= 1u << i;
            block_key(key, i, banks);
            esp_err_t ret = nvs_set_blob(handle, key, block, sizeof(block));
            if (ret != ESP_OK) {
                return ret;
            }
        }
        staged_crc = esp_rom_crc32_le(staged_crc, (const uint8_t *)block, sizeof(block));
    }
    esp_err_t ret = nvs_commit(handle);
    if (ret != ESP_OK) {
        return ret;
    }
    blob->header.active_blocks_le = esl_product_wr_le16(banks);
    blob->header.checksum_le = esl_product_wr_le32(blob_compute_checksum(blob));
    if (staged_crc != esl_nvs_crc32(blob->tags, sizeof(blob->tags)) ||
            esl_nvs_blob_validate(blob) != ESP_OK) {
        return ESP_ERR_INVALID_STATE;
    }
    ret = nvs_set_blob(handle, ESL_NVS_KEY_INVENTORY, &blob->header, sizeof(blob->header));
    return ret == ESP_OK ? nvs_commit(handle) : ret;
}

static esp_err_t commit_blob(esl_inventory_blob_t *blob, const esl_inventory_header_t *old)
{
    nvs_handle_t handle;
    esp_err_t ret = nvs_open(ESL_NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (ret != ESP_OK) {
        return ret;
    }

    /* A failed commit may already have published the new header. Require a
     * reload in that case rather than staging into the wrong bank. */
    esl_inventory_header_t current;
    size_t len = sizeof(current);
    ret = nvs_get_blob(handle, ESL_NVS_KEY_INVENTORY, &current, &len);
    if (ret == ESP_ERR_NVS_NOT_FOUND && !old->generation_le) {
        old = NULL;
        ret = ESP_OK;
    } else if (ret == ESP_OK && (len != sizeof(current) ||
                                 current.generation_le != old->generation_le ||
                                 current.active_blocks_le != old->active_blocks_le ||
                                 current.checksum_le != old->checksum_le)) {
        ret = ESP_ERR_INVALID_STATE;
    }
    if (ret == ESP_OK) {
        ret = stage_blocks(handle, blob, old);
    }
    nvs_close(handle);
    return ret;
}

esp_err_t esl_nvs_init(void)
{
    esp_err_t ret = nvs_flash_init();
#if !CONFIG_BLE_ESL_PROFILE_AP
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
#endif
    return ret;
}

esp_err_t esl_nvs_load_inventory(esl_inventory_blob_t *blob)
{
    if (blob == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    memset(blob, 0, sizeof(*blob));

    nvs_handle_t handle;
    esp_err_t ret = nvs_open(ESL_NVS_NAMESPACE, NVS_READONLY, &handle);
    if (ret == ESP_ERR_NVS_NOT_FOUND) {
        /* Namespace missing: treat as empty inventory. */
        esl_nvs_blob_prepare_header(blob, 0);
        return ESP_OK;
    }
    if (ret != ESP_OK) {
        return ret;
    }

    size_t required = 0;
    ret = nvs_get_blob(handle, ESL_NVS_KEY_INVENTORY, NULL, &required);
    if (ret == ESP_ERR_NVS_NOT_FOUND) {
        nvs_close(handle);
        esl_nvs_blob_prepare_header(blob, 0);
        return ESP_OK;
    }
    if (ret != ESP_OK) {
        nvs_close(handle);
        return ret;
    }

    if (required == sizeof(blob->header)) {
        size_t len = sizeof(blob->header);
        ret = nvs_get_blob(handle, ESL_NVS_KEY_INVENTORY, &blob->header, &len);
        uint16_t banks = esl_product_rd_le16(blob->header.active_blocks_le);
        for (unsigned i = 0; ret == ESP_OK && i < BLOCK_COUNT; ++i) {
            char key[16];
            block_key(key, i, banks);
            ret = read_block(handle, key, &blob->tags[i * TAGS_PER_BLOCK]);
        }
        nvs_close(handle);
        if (ret != ESP_OK) {
            memset(blob, 0, sizeof(*blob));
            return ret;
        }
        ret = esl_nvs_blob_validate(blob);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Inventory blob validation failed: %s (NVS not wiped)",
                     esp_err_to_name(ret));
            memset(blob, 0, sizeof(*blob));
        }
        return ret;
    }

    /* Prior inventories belong to the previous partition and bonding policy. */
    nvs_close(handle);
    ESP_LOGE(TAG, "Unexpected inventory blob size %u (NVS not wiped)", (unsigned)required);
    return ESP_ERR_INVALID_SIZE;
}

esp_err_t esl_nvs_save_inventory(esl_inventory_blob_t *blob)
{
    if (blob == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    if (atomic_flag_test_and_set(&s_saving)) {
        return ESP_ERR_INVALID_STATE;
    }
    esl_inventory_header_t old = blob->header;
    uint32_t generation = esl_product_rd_le32(old.generation_le) + 1;
    esl_nvs_blob_prepare_header(blob, generation);

    esp_err_t ret = esl_nvs_blob_validate(blob);
    if (ret == ESP_OK) {
        ret = commit_blob(blob, &old);
    }
    if (ret != ESP_OK) {
        blob->header = old;
    }
    atomic_flag_clear(&s_saving);
    return ret;
}
