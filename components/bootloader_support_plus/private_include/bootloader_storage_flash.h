/*
 * SPDX-FileCopyrightText: 2022-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include "bootloader_custom_utility.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Initialize the parameters for writing decompressed data to the specified partition
 *
 * @param params Pointer to the ota params
 *
 * @return 0 on success, -1 on error.
 */
int bootloader_storage_flash_init(bootloader_custom_ota_params_t *params);

/**
 * @brief Store the received data to flash
 *
 * @param buf  Pointer to the data to be written
 * @param size The data size
 *
 * @return The length of the data written, 0 on error.
 */
int bootloader_storage_flash_input(void *buf, int size);

/**
 * @brief Flush any buffered trailing bytes to flash.
 *
 * Pads the final partial block with 0xFF up to a 32-byte boundary so that
 * both encrypted and unencrypted writes satisfy bootloader_flash_write()
 * alignment requirements without flash read-modify-write.
 *
 * @return ESP_OK on success, or an error code on failure.
 */
esp_err_t bootloader_storage_flash_flush(void);

#ifdef __cplusplus
}
#endif
