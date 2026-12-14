/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 * SPDX-License-Identifier: Apache-2.0
 */
#include "backend/present_backend_validate.h"
#include "platform/present_limits.h"

esp_err_t present_backend_config_validate_shared(const esp_display_present_backend_config_t *config)
{
    if (!config) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!config->width || !config->height ||
            config->rotation < ESP_DISPLAY_PRESENT_ENGINE_ROTATE_0 || config->rotation > ESP_DISPLAY_PRESENT_ENGINE_ROTATE_270 ||
            (config->format != ESP_DISPLAY_PRESENT_FORMAT_RGB565 && config->format != ESP_DISPLAY_PRESENT_FORMAT_RGB888) ||
            (config->draw_order != ESP_DISPLAY_PRESENT_ORDER_NATIVE && config->draw_order != ESP_DISPLAY_PRESENT_ORDER_SWAPPED) ||
            (config->panel_order != ESP_DISPLAY_PRESENT_ORDER_NATIVE && config->panel_order != ESP_DISPLAY_PRESENT_ORDER_SWAPPED) ||
            (config->format == ESP_DISPLAY_PRESENT_FORMAT_RGB888 &&
             config->draw_order != ESP_DISPLAY_PRESENT_ORDER_NATIVE) ||
            config->render_contract < ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_PARTITION ||
            config->render_contract > ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_DIRECT ||
            !config->max_frames || config->max_frames > PRESENT_MAX_FRAMES) {
        return ESP_ERR_INVALID_ARG;
    }
    if (config->width > UINT16_MAX || config->height > UINT16_MAX) {
        return ESP_ERR_INVALID_SIZE;
    }
    return ESP_OK;
}

esp_err_t present_backend_rotated_geometry(const esp_display_present_backend_config_t *config,
                                           size_t tile_bytes,
                                           esp_display_present_engine_rotation_t rotation,
                                           uint32_t *out_width, uint32_t *out_height,
                                           uint32_t *out_tile_rows)
{
    if (!config || !out_width || !out_height || !out_tile_rows ||
            rotation < ESP_DISPLAY_PRESENT_ENGINE_ROTATE_0 || rotation > ESP_DISPLAY_PRESENT_ENGINE_ROTATE_270) {
        return ESP_ERR_INVALID_ARG;
    }
    bool axes = !config->fixed_rotation && (((unsigned)rotation ^ (unsigned)config->rotation) & 1);
    uint32_t width = axes ? config->height : config->width;
    uint32_t height = axes ? config->width : config->height;
    size_t bpp = config->format == ESP_DISPLAY_PRESENT_FORMAT_RGB565 ? 2 : 3;
    size_t rows = tile_bytes / ((size_t)width * bpp);
    if (!rows) {
        return ESP_ERR_INVALID_SIZE;
    }
    *out_width = width;
    *out_height = height;
    *out_tile_rows = (uint32_t)(rows > height ? height : rows);
    return ESP_OK;
}
