/*
 * SPDX-FileCopyrightText: 2024 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_flash_partitions.h"
#include "bootloader_custom_ota.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    OTA_IMAGE_TYPE_1,           // standard image compiled from IDF
    OTA_IMAGE_TYPE_2,           // image with standard image header and custom ota header
    OTA_IMAGE_TYPE_3,           // image with custom ota header
    OTA_IMAGE_TYPE_MAX
} bootloader_custom_ota_image_type_t;

/**
 * @brief Get the type of image according to the header for the given partition
 *
 * @param part Pointer to the partition
 *
 * @return Type of image
 */
bootloader_custom_ota_image_type_t bootloader_custom_ota_get_header_type(const esp_partition_pos_t *part);

/**
 * @brief Read and validate the custom OTA header at a given flash offset.
 *
 * @param src_addr Flash offset of the custom OTA header (4-byte aligned).
 * @param header   Output buffer (must be 4-byte aligned).
 *
 * @return true if header was read and version + CRC32 checks passed.
 */
bool bootloader_custom_ota_read_and_verify_header(uint32_t src_addr, bootloader_custom_ota_header_t *header);

#ifdef __cplusplus
}
#endif
