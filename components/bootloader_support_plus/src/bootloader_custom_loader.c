/*
 * SPDX-FileCopyrightText: 2022-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Loader-phase code for bootloader_support_plus (L-group).
 *
 * Everything compiled in this translation unit is placed in iram_loader_seg
 * during BOOTLOADER_BUILD because esp_image_verify() (wrapped here via
 * -Wl,--wrap=esp_image_verify) can be called AFTER the application's RAM
 * segments have already been copied into iram_seg (for example, during
 * Secure Boot V2 permanent enable or Flash Encryption first-boot partition
 * encryption).
 *
 * INVARIANT: Functions in this file (and every symbol transitively reachable
 * from them, verified by I2 in tools/check_bootloader_xz_iram.py) MUST NOT
 * reside in iram_seg (including O-group OTA/XZ/ddelta/malloc helpers and SDK
 * ECDSA verification patches, which patch_bootloader_ld.cmake also places in
 * iram_loader_seg). Keep this unit completely stateless and self-contained.
 */

#include <string.h>

#include "esp_err.h"
#include "esp_log.h"
#include "esp_flash_partitions.h"
#include "esp_image_format.h"
#include "esp_rom_md5.h"
#include "esp_rom_crc.h"

#include "bootloader_custom_utility.h"
#include "bootloader_flash_priv.h"
#include "bootloader_custom_image_format.h"

#ifdef CONFIG_SECURE_BOOT_V2_ENABLED
#include "esp_secure_boot.h"
#ifndef ALIGN_UP
#define ALIGN_UP(num, align) (((num) + ((align) - 1)) & ~((align) - 1))
#endif
#endif

static const char *TAG = "custom_image";

bootloader_custom_ota_image_type_t bootloader_custom_ota_get_header_type(const esp_partition_pos_t *part)
{
    uint8_t __attribute__((aligned(4))) buf[4];

    if (part == NULL) {
        return OTA_IMAGE_TYPE_MAX;
    }

    /* Read the first 4 bytes to check the image type:
     *  custom image with esp original image headers: 0xE9 0x00
     *  custom image with header: "ESP\0"
     */
    if (bootloader_flash_read(part->offset, buf, sizeof(buf), true) != ESP_OK) {
        ESP_LOGE(TAG, "get img type failed");
        return OTA_IMAGE_TYPE_MAX;
    }

    if (buf[0] == ESP_IMAGE_HEADER_MAGIC && buf[1] == 0x00) {
        return OTA_IMAGE_TYPE_2;
    } else if (memcmp(buf, BOOTLOADER_CUSTOM_OTA_HEADER_MAGIC, sizeof(buf)) == 0) {
        return OTA_IMAGE_TYPE_3;
    } else if (buf[0] == ESP_IMAGE_HEADER_MAGIC && buf[1] != 0x00) {
        return OTA_IMAGE_TYPE_1;
    } else {
        return OTA_IMAGE_TYPE_MAX;
    }
}

bool bootloader_custom_ota_read_and_verify_header(uint32_t src_addr, bootloader_custom_ota_header_t *header)
{
    const uint32_t header_len = sizeof(bootloader_custom_ota_header_t);

    if (header == NULL) {
        return false;
    }

    if (bootloader_flash_read(src_addr, header, header_len, true) != ESP_OK) {
        ESP_LOGE(TAG, "custom OTA header read error!");
        return false;
    }

    if (header->version > BOOTLOADER_CUSTOM_OTA_HEADER_VERSION) {
        ESP_LOGW(TAG, "custom OTA version check error!");
        return false;
    }

    if (esp_rom_crc32_le(0, (const uint8_t *)header, header_len - sizeof(header->crc32)) != header->crc32) {
        ESP_LOGW(TAG, "custom OTA CRC32 check error!");
        return false;
    }

    return true;
}

#if defined(BOOTLOADER_BUILD) && defined(CONFIG_SECURE_BOOT_V2_ENABLED) && \
    (defined(CONFIG_SECURE_SIGNED_APPS_RSA_SCHEME) || defined(CONFIG_SECURE_SIGNED_APPS_ECDSA_V2_SCHEME)) && \
    !defined(CONFIG_SKIP_VALIDATE_CUSTOM_COMPRESSED_DATA)
static bool bootloader_custom_ota_verify_signature(uint32_t src_addr, const bootloader_custom_ota_header_t *header)
{
    uint32_t header_len = sizeof(bootloader_custom_ota_header_t);
    uint32_t packed_image_len = ALIGN_UP((header->length + header_len), FLASH_SECTOR_SIZE);

#ifdef CONFIG_BOOTLOADER_CUSTOM_DEBUG_ON
    ESP_LOGI(TAG, "sign_length is %0xu, src_addr is %0xu, packed_image_len is %0xu",
             (unsigned)header->length, (unsigned)src_addr, (unsigned)packed_image_len);
#endif

    esp_err_t verify_err = esp_secure_boot_verify_signature(src_addr, packed_image_len);
    if (verify_err != ESP_OK) {
        ESP_LOGE(TAG, "verify signature fail, err:%0xu", (unsigned)verify_err);
        return false;
    }

    ESP_LOGI(TAG, "verify signature success when decompressor");
    return true;
}
#endif

#if defined(BOOTLOADER_BUILD) && !defined(CONFIG_SKIP_VALIDATE_CUSTOM_COMPRESSED_DATA)
static bool bootloader_custom_ota_md5_check(uint32_t src_addr, const bootloader_custom_ota_header_t *header)
{
    /* Keep the stack buffer modest (1 KB instead of 4 KB): during first-boot
     * flash encryption, esp_flash_encrypt_contents() already holds the full
     * partition table (~3 KB) on the bootloader stack. */
#define MD5_BUF_SIZE (1024)

    md5_context_t md5_context;
    uint8_t digest[16];
    uint8_t __attribute__((aligned(4))) data[MD5_BUF_SIZE];
    uint32_t len = 0;
    const uint32_t header_len = sizeof(bootloader_custom_ota_header_t);

    bool allow_decrypt = bootloader_custom_flash_encryption_enabled();
    esp_rom_md5_init(&md5_context);
    for (uint32_t loop = 0; loop < header->length;) {
        len = (header->length - loop > MD5_BUF_SIZE) ? MD5_BUF_SIZE : (header->length - loop);
        if ((len & 3U) != 0) {
            ESP_LOGE(TAG, "compressed length is not 4-byte aligned");
            return false;
        }
        if (bootloader_flash_read(src_addr + header_len + loop,
                                  data, len, allow_decrypt) != ESP_OK) {
            ESP_LOGE(TAG, "custom OTA MD5 read error!");
            return false;
        }
        esp_rom_md5_update(&md5_context, data, len);
        loop += len;
    }
    esp_rom_md5_final(digest, &md5_context);

    if (memcmp(header->md5, digest, sizeof(digest)) != 0) {
        ESP_LOGE(TAG, "custom OTA MD5 check error!");
        return false;
    }

    return true;
}
#endif

int __real_esp_image_verify(esp_image_load_mode_t mode, const esp_partition_pos_t *part, esp_image_metadata_t *data);
int __wrap_esp_image_verify(esp_image_load_mode_t mode, const esp_partition_pos_t *part, esp_image_metadata_t *data);

esp_err_t __wrap_esp_image_verify(esp_image_load_mode_t mode, const esp_partition_pos_t *part, esp_image_metadata_t *data)
{
    if (part == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    bootloader_custom_ota_image_type_t image_type = bootloader_custom_ota_get_header_type(part);

    if (image_type == OTA_IMAGE_TYPE_1) {
#ifndef BOOTLOADER_BUILD
        if (mode != ESP_IMAGE_VERIFY_SILENT) {
            ESP_LOGW(TAG, "OTA into standard image, even when custom bootloader is enabled");
        }
#endif
        return __real_esp_image_verify(mode, part, data);
    } else if (image_type == OTA_IMAGE_TYPE_2 || image_type == OTA_IMAGE_TYPE_3) {
        const uint32_t header_off = (image_type == OTA_IMAGE_TYPE_2) ? APP_IMAGE_HEADER_LEN_DEFAULT : 0U;
        const uint32_t data_off = header_off + sizeof(bootloader_custom_ota_header_t);
        const uint32_t src_addr = part->offset + header_off;
        bootloader_custom_ota_header_t __attribute__((aligned(4))) header;

        if (data_off > part->size) {
            ESP_LOGE(TAG, "partition too small for custom OTA header");
            return ESP_FAIL;
        }

#if defined(BOOTLOADER_BUILD)
        if (!bootloader_custom_ota_read_and_verify_header(src_addr, &header)) {
            return ESP_FAIL;
        }

        if (header.length > part->size - data_off) {
            ESP_LOGE(TAG, "compressed image length exceeds partition size");
            return ESP_FAIL;
        }

#ifndef CONFIG_SKIP_VALIDATE_CUSTOM_COMPRESSED_DATA
        if (!bootloader_custom_ota_md5_check(src_addr, &header)) {
            return ESP_FAIL;
        }

#if defined(CONFIG_SECURE_BOOT_V2_ENABLED) && \
    (defined(CONFIG_SECURE_SIGNED_APPS_RSA_SCHEME) || defined(CONFIG_SECURE_SIGNED_APPS_ECDSA_V2_SCHEME))
        if (!bootloader_custom_ota_verify_signature(src_addr, &header)) {
            return ESP_FAIL;
        }
#endif
#endif // !CONFIG_SKIP_VALIDATE_CUSTOM_COMPRESSED_DATA

        if (data != NULL) {
            uint32_t image_len = data_off + header.length;
#if defined(CONFIG_SECURE_BOOT_V2_ENABLED)
            uint32_t packed_len = ALIGN_UP(sizeof(bootloader_custom_ota_header_t) + header.length, FLASH_SECTOR_SIZE);
            /* Secure Boot V2 appends a single 4 KB signature sector (sizeof(ets_secure_boot_signature_t) == 4096
             * on all targets). Use FLASH_SECTOR_SIZE directly so IDF v5.2 (where esp_secure_boot.h does not
             * expose ets_secure_boot_signature_t) and IDF v6.2+ (which removed bootloader_signature.h) both build. */
            uint32_t signed_len = header_off + packed_len + FLASH_SECTOR_SIZE;
            if (signed_len > image_len) {
                image_len = signed_len;
            }
#endif
            if (image_len > part->size) {
                image_len = part->size;
            }
            data->start_addr = part->offset;
            data->image_len = image_len;
        }
#elif !defined(CONFIG_SKIP_VALIDATE_CUSTOM_COMPRESSED_HEADER) // !BOOTLOADER_BUILD
        if (!bootloader_custom_ota_read_and_verify_header(src_addr, &header)) {
            return ESP_FAIL;
        }
#else
        (void)src_addr;
        (void)header;
#endif
    } else {
        return CUSTOM_OTA_IMAGE_TYPE_INVALID;
    }

    return ESP_OK;
}
