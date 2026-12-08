/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */

#pragma once

#include "esp_err.h"
#include "esp_lcd_panel_rgb.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct rgb_parlio_vsync *rgb_parlio_vsync_handle_t;

typedef struct {
    const esp_lcd_rgb_panel_config_t *rgb_panel; ///< RGB configuration, read only during start.
    gpio_num_t vsync_gpio_num;                  ///< Dedicated PARLIO output connected to the LCD VSYNC input.
    uint32_t active_pclk_cycles;                ///< PCLK cycles per active line. Use h_res for one PCLK per pixel.
} rgb_parlio_vsync_config_t;

/**
 * @brief Arm HSYNC-clocked VSYNC on ESP32-S31.
 *
 * Call after creating the RGB panel and before starting its continuous scan.
 * HSYNC must be active low. Initialize *handle to NULL before calling.
 * The component owns its PARLIO TX unit and DMA buffer until stopped.
 *
 * @return ESP_OK on success, or an ESP-IDF error code.
 *         If cleanup fails, retain the returned handle for rgb_parlio_vsync_stop().
 */
esp_err_t rgb_parlio_vsync_start(const rgb_parlio_vsync_config_t *config, rgb_parlio_vsync_handle_t *handle);

/**
 * @brief Stop the loop, release its resources, and clear *handle on success.
 *
 * Call before resetting or deleting the RGB panel. Serialize start and stop
 * calls for each handle. A NULL *handle is allowed.
 */
esp_err_t rgb_parlio_vsync_stop(rgb_parlio_vsync_handle_t *handle);

#ifdef __cplusplus
}
#endif
