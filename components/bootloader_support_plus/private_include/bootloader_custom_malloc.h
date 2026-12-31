/*
 * SPDX-FileCopyrightText: 2022-2023 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#define bootloader_custom_malloc(size) malloc(size)
#define bootloader_custom_free(ptr) free(ptr)

#ifdef BOOTLOADER_BUILD
/**
 * @brief Seal the bootloader bump allocator after custom OTA finishes so no
 *        later allocation can touch RAM used by loaded application segments.
 */
void bootloader_custom_malloc_seal(void);
#endif

#ifdef __cplusplus
}
#endif
