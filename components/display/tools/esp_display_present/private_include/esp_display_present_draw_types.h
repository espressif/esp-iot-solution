/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief Internal engine pixel format. */
typedef enum {
    ESP_DISPLAY_PRESENT_FORMAT_RGB565, /**< 16-bit RGB565. */
    ESP_DISPLAY_PRESENT_FORMAT_RGB888, /**< 24-bit RGB888. */
} esp_display_present_engine_pixel_format_t;

/**
 * @brief Byte/wire order of a pixel (scalar byte order for RGB565, channel wire order for RGB888).
 *
 * RGB888 uses B,G,R byte sequence for NATIVE (matching LVGL lv_color_t and ESP-IDF)
 * and R,G,B wire byte sequence for SWAPPED (Panel-IO panels with RGB element order).
 */
typedef enum {
    ESP_DISPLAY_PRESENT_ORDER_NATIVE,  /**< Native host/panel byte order (RGB565 LE; RGB888 B,G,R). */
    ESP_DISPLAY_PRESENT_ORDER_SWAPPED, /**< Panel wire-swapped order (RGB565 BE; RGB888 R,G,B). */
} esp_display_present_byte_order_t;

/** @brief Clockwise logical-to-physical engine rotation. */
typedef enum {
    ESP_DISPLAY_PRESENT_ENGINE_ROTATE_0,   /**< No rotation. */
    ESP_DISPLAY_PRESENT_ENGINE_ROTATE_90,  /**< 90 degrees clockwise. */
    ESP_DISPLAY_PRESENT_ENGINE_ROTATE_180, /**< 180 degrees clockwise. */
    ESP_DISPLAY_PRESENT_ENGINE_ROTATE_270, /**< 270 degrees clockwise. */
} esp_display_present_engine_rotation_t;

/** @brief Half-open pixel rectangle (x/y are inclusive origins; width/height are extents). */
typedef struct {
    uint16_t x;      /**< Origin X coordinate in pixels. */
    uint16_t y;      /**< Origin Y coordinate in pixels. */
    uint16_t width;  /**< Width in pixels. */
    uint16_t height; /**< Height in pixels. */
} esp_display_present_rect_t;

/** @brief Surface memory layout descriptor. */
typedef struct {
    uint32_t width;  /**< Width in pixels. */
    uint32_t height; /**< Height in pixels. */
    size_t stride_bytes; /**< Row stride in bytes. */
    esp_display_present_engine_pixel_format_t format; /**< Pixel format. */
    esp_display_present_byte_order_t byte_order;      /**< Pixel scalar byte order. */
} esp_display_present_layout_t;

/** @brief Bounded pixel buffer surface. */
typedef struct {
    void *pixels;                        /**< Backing pixel memory pointer. */
    size_t capacity_bytes;               /**< Total writable/readable capacity in bytes. */
    esp_display_present_layout_t layout; /**< Surface dimensions, stride, format, and byte order. */
} esp_display_present_surface_t;

#ifdef __cplusplus
}
#endif
