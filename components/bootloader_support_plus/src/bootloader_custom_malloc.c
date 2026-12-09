/*
 * SPDX-FileCopyrightText: 2022-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdint.h>
#include <stdlib.h>
#include <esp_log.h>
#include <soc/soc.h>
#include <soc/soc_caps.h>
#include "bootloader_custom_malloc.h"

#ifdef BOOTLOADER_BUILD

/*
 * XZ allocates the LZMA2 dictionary and I/O buffers from a bump allocator
 * that uses the SRAM below the bootloader image.
 *
 * On all non-ESP32 targets, iram_seg is expanded downward to hold O-group
 * custom OTA/XZ code, so bootloader_iram_seg_start is the exact IRAM ceiling
 * below which SRAM is free during bootloader_custom_ota_main().
 *
 * On targets with separate IRAM/DRAM buses (ESP32-C2/C3/S3), subtract the
 * linear I/D bus offset (SOC_DIRAM_IRAM_LOW - SOC_DIRAM_DRAM_LOW) to obtain
 * the matching DRAM address. On unified-bus targets (C5/C6/C61/H2/P4/S31),
 * that offset is 0.
 *
 * ESP32-P4: the LZMA dictionary is remapped to the non-cacheable alias by
 * the decoder. Small buffers still grow up from the bottom; the dictionary
 * is taken from the top with a gap below iram_seg so flash I/O into the
 * input buffer cannot sit against dictionary history under L1.
 */
#ifdef CONFIG_IDF_TARGET_ESP32
#define XZ_BOOT_HEAP_START_ADDRESS  0x3FFB0000U
#define XZ_BOOT_HEAP_END_ADDRESS    0x3FFE0000U
#else
extern uint32_t bootloader_iram_seg_start;
#define XZ_BOOT_HEAP_START_ADDRESS  ((uint32_t)SOC_DRAM_LOW)
#define XZ_BOOT_HEAP_I_D_OFFSET     ((uint32_t)SOC_DIRAM_IRAM_LOW - (uint32_t)SOC_DIRAM_DRAM_LOW)
#define XZ_BOOT_HEAP_END_ADDRESS    ((uint32_t)&bootloader_iram_seg_start - XZ_BOOT_HEAP_I_D_OFFSET)
#endif

#if defined(CONFIG_IDF_TARGET_ESP32P4)
#define XZ_BOOT_HEAP_ALIGN 64U
#define XZ_BOOT_HEAP_TOP_DOWN 1
#define XZ_BOOT_HEAP_TOP_GAP 4096U
#else
#define XZ_BOOT_HEAP_ALIGN 4U
#define XZ_BOOT_HEAP_TOP_DOWN 0
#endif

static uint8_t *heap_pool = (uint8_t *)XZ_BOOT_HEAP_START_ADDRESS;
static uint32_t heap_low_off;
#if XZ_BOOT_HEAP_TOP_DOWN
static uint32_t heap_high_off;
#endif
static int heap_inited;
static int heap_sealed;

static uint32_t xz_boot_heap_span(void)
{
    uint32_t start = XZ_BOOT_HEAP_START_ADDRESS;
    uint32_t end = XZ_BOOT_HEAP_END_ADDRESS;

    return (end > start) ? (end - start) : 0U;
}

static void xz_boot_heap_init(void)
{
    heap_low_off = 0;
#if XZ_BOOT_HEAP_TOP_DOWN
    uint32_t span = xz_boot_heap_span();

    heap_high_off = span & ~(XZ_BOOT_HEAP_ALIGN - 1U);
    if (heap_high_off > XZ_BOOT_HEAP_TOP_GAP) {
        heap_high_off -= XZ_BOOT_HEAP_TOP_GAP;
    } else {
        heap_high_off = 0;
    }
#endif
    heap_inited = 1;
}

static void *xz_boot_heap_alloc(size_t size)
{
    void *p = NULL;
    size_t aligned;
    uint32_t off;
#if !XZ_BOOT_HEAP_TOP_DOWN
    uint32_t span = xz_boot_heap_span();
#endif

    if (heap_sealed || size == 0) {
        return NULL;
    }

    aligned = (size + (XZ_BOOT_HEAP_ALIGN - 1U)) & ~(size_t)(XZ_BOOT_HEAP_ALIGN - 1U);
    if (aligned < size || aligned > UINT32_MAX) {
        return NULL;
    }

    if (!heap_inited) {
        xz_boot_heap_init();
    }

#if XZ_BOOT_HEAP_TOP_DOWN
    if (aligned >= 32U * 1024U) {
        if ((uint32_t)aligned > heap_high_off || heap_low_off > heap_high_off - (uint32_t)aligned) {
            ESP_LOGE("c_malloc", "xz heap full: large %u low=%u high=%u",
                     (unsigned)aligned, (unsigned)heap_low_off, (unsigned)heap_high_off);
            return NULL;
        }
        heap_high_off -= (uint32_t)aligned;
        return &heap_pool[heap_high_off];
    }

    off = (heap_low_off + (XZ_BOOT_HEAP_ALIGN - 1U)) & ~(XZ_BOOT_HEAP_ALIGN - 1U);
    if (off < heap_low_off || (uint32_t)aligned > heap_high_off || off > heap_high_off - (uint32_t)aligned) {
        ESP_LOGE("c_malloc", "xz heap full: request %u low=%u high=%u",
                 (unsigned)aligned, (unsigned)heap_low_off, (unsigned)heap_high_off);
        return NULL;
    }
#else
    off = (heap_low_off + (XZ_BOOT_HEAP_ALIGN - 1U)) & ~(XZ_BOOT_HEAP_ALIGN - 1U);
    if (off < heap_low_off || (uint32_t)aligned > span || off > span - (uint32_t)aligned) {
        ESP_LOGE("c_malloc", "xz heap full: request %u used=%u span=%u",
                 (unsigned)aligned, (unsigned)heap_low_off, (unsigned)span);
        return NULL;
    }
#endif
    p = &heap_pool[off];
    heap_low_off = off + (uint32_t)aligned;
#ifdef CONFIG_BOOTLOADER_CUSTOM_DEBUG_ON
    ESP_LOGI("c_malloc", "size=%u low=%u ptr=%p",
             (unsigned)size, (unsigned)heap_low_off, p);
#endif
    return p;
}

void bootloader_custom_malloc_seal(void)
{
    heap_sealed = 1;
}

void *malloc(size_t size)
{
    return xz_boot_heap_alloc(size);
}

/* Bump allocator: free is intentionally a no-op in the bootloader. */
void free(void *ptr)
{
    (void)ptr;
}
#endif
