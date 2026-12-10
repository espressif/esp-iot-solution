/*
 * SPDX-FileCopyrightText: 2022-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <inttypes.h>
#include <stdbool.h>
#include <string.h>

#include "esp_log.h"
#include "bootloader_flash_priv.h"
#include "bootloader_storage_flash.h"
#include "bootloader_custom_malloc.h" // Note, this header is just used to provide malloc() and free() support.
#include "bootloader_custom_utility.h"

#ifdef CONFIG_BOOTLOADER_WDT_ENABLE
static wdt_hal_context_t rtc_wdt_ctx = RWDT_HAL_CONTEXT_DEFAULT();
static uint32_t s_write_count = 0;
#endif

#ifndef MIN
#define MIN(x, y) (((x) < (y)) ? (x) : (y))
#endif

/* Coalesce arbitrary-length OTA output (from XZ or ddelta) in RAM and only
 * program flash in 32-byte-aligned chunks. Under Flash Encryption, XTS-AES
 * encrypts in 32-byte blocks and bootloader_flash_write() rejects unaligned
 * addresses/sizes; flash read-modify-write without sector erase would corrupt
 * already-programmed ciphertext blocks. */
#define FLASH_WRITE_BUFFER_SIZE (4 * 1024)
#define FLASH_WRITE_ALIGN_SIZE  (32U)

static const char *TAG = "boot_flash";

static bootloader_custom_ota_config_t *custom_ota_config;
static uint8_t *s_write_buf;
static size_t s_buf_used;

static esp_err_t flash_write_aligned_chunk(size_t len)
{
    if (len == 0) {
        return ESP_OK;
    }

    if ((len % FLASH_WRITE_ALIGN_SIZE) != 0 ||
            len > custom_ota_config->dst_size - custom_ota_config->dst_offset) {
        ESP_LOGE(TAG, "invalid aligned flash write len=%u", (unsigned)len);
        return ESP_ERR_INVALID_SIZE;
    }

    uint32_t dest_addr = custom_ota_config->dst_addr + custom_ota_config->dst_offset;
    if ((dest_addr % FLASH_WRITE_ALIGN_SIZE) != 0) {
        ESP_LOGE(TAG, "unaligned flash write addr=0x%" PRIx32, dest_addr);
        return ESP_ERR_INVALID_ARG;
    }

    bool encryption = bootloader_custom_flash_encryption_enabled();
    ESP_LOGD(TAG, "write addr=0x%" PRIx32 ", len=%u, enc=%d", dest_addr, (unsigned)len, (int)encryption);

    /* Write back dirty L1 DCache lines (ESP32-P4) before ROM SPI flash write.
     * Note: when encryption == true, bootloader_flash_write() may encrypt
     * s_write_buf[0..len) in place; those bytes are discarded immediately after. */
    bootloader_custom_sync_int_cache();
    esp_err_t err = bootloader_flash_write(dest_addr, s_write_buf, len, encryption);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "flash write failed at 0x%" PRIx32 " len=%u err=0x%x",
                 dest_addr, (unsigned)len, (unsigned)err);
        return err;
    }

    custom_ota_config->dst_offset += (uint32_t)len;

#ifdef CONFIG_BOOTLOADER_WDT_ENABLE
    if ((s_write_count % 25U) == 0U) { // Each full flush writes 4 KB; feed the watchdog every 25 writes (~100 KB).
        if (wdt_hal_is_enabled(&rtc_wdt_ctx)) {
            wdt_hal_write_protect_disable(&rtc_wdt_ctx);
            wdt_hal_feed(&rtc_wdt_ctx);
            wdt_hal_write_protect_enable(&rtc_wdt_ctx);
        }
    }
    s_write_count++;
#endif

    return ESP_OK;
}

int bootloader_storage_flash_init(bootloader_custom_ota_params_t *params)
{
    if (params == NULL || params->config == NULL) {
        return -1;
    }

    if ((params->config->dst_addr % FLASH_WRITE_ALIGN_SIZE) != 0 ||
            (params->config->dst_size % FLASH_WRITE_ALIGN_SIZE) != 0 ||
            params->config->dst_size == 0) {
        ESP_LOGE(TAG, "OTA destination partition is not 32-byte aligned");
        return -1;
    }

    custom_ota_config = params->config;
    s_buf_used = 0;
#ifdef CONFIG_BOOTLOADER_WDT_ENABLE
    s_write_count = 0;
#endif

    if (s_write_buf == NULL) {
        s_write_buf = (uint8_t *)bootloader_custom_malloc(FLASH_WRITE_BUFFER_SIZE);
        if (s_write_buf == NULL) {
            ESP_LOGE(TAG, "alloc flash write buffer failed");
            return -1;
        }
    }

    return 0;
}

int bootloader_storage_flash_input(void *buf, int size)
{
    if (size <= 0 || buf == NULL) {
        return 0;
    }

    if (custom_ota_config == NULL || s_write_buf == NULL) {
        ESP_LOGE(TAG, "storage flash not initialized");
        return 0;
    }

    if (s_buf_used > custom_ota_config->dst_size ||
            custom_ota_config->dst_offset > custom_ota_config->dst_size - s_buf_used ||
            (size_t)size > (size_t)(custom_ota_config->dst_size - custom_ota_config->dst_offset) - s_buf_used) {
        ESP_LOGE(TAG, "write exceeds destination partition");
        return 0;
    }

    const uint8_t *src = (const uint8_t *)buf;
    size_t remaining = (size_t)size;

    while (remaining > 0) {
        size_t space = FLASH_WRITE_BUFFER_SIZE - s_buf_used;
        size_t chunk = MIN(space, remaining);

        memcpy(s_write_buf + s_buf_used, src, chunk);
        s_buf_used += chunk;
        src += chunk;
        remaining -= chunk;

        if (s_buf_used == FLASH_WRITE_BUFFER_SIZE) {
            if (flash_write_aligned_chunk(FLASH_WRITE_BUFFER_SIZE) != ESP_OK) {
                return 0;
            }
            s_buf_used = 0;
        }
    }

    return size;
}

esp_err_t bootloader_storage_flash_flush(void)
{
    if (custom_ota_config == NULL || s_write_buf == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    if (s_buf_used == 0) {
        return ESP_OK;
    }

    size_t aligned_len = (s_buf_used + (FLASH_WRITE_ALIGN_SIZE - 1U)) & ~(size_t)(FLASH_WRITE_ALIGN_SIZE - 1U);
    if (aligned_len > FLASH_WRITE_BUFFER_SIZE) {
        return ESP_ERR_INVALID_SIZE;
    }

    if (aligned_len > s_buf_used) {
        memset(s_write_buf + s_buf_used, 0xFF, aligned_len - s_buf_used);
    }

    esp_err_t err = flash_write_aligned_chunk(aligned_len);
    if (err != ESP_OK) {
        return err;
    }

    s_buf_used = 0;
    return ESP_OK;
}
