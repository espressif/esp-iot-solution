/*
 * SPDX-FileCopyrightText: 2025-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_io.h"
#include "driver/gpio.h"
#include "lvgl.h"

#ifndef LVGL_VERSION_MAJOR
#ifdef LV_VERSION_MAJOR
#define LVGL_VERSION_MAJOR LV_VERSION_MAJOR
#else
#error "LVGL_VERSION_MAJOR not provided by LVGL headers"
#endif
#endif

#if LVGL_VERSION_MAJOR < 9
typedef lv_disp_t lv_display_t;
#endif

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief LCD panel interface type enumeration
 */
typedef enum {
    ESP_LV_ADAPTER_PANEL_IF_RGB       = 0,    /*!< RGB interface */
    ESP_LV_ADAPTER_PANEL_IF_MIPI_DSI  = 1,    /*!< MIPI DSI interface */
    ESP_LV_ADAPTER_PANEL_IF_OTHER     = 2,    /*!< Other interface (SPI, I2C, etc.) */
} esp_lv_adapter_panel_interface_t;

/**
 * @brief Monochrome buffer layout
 */
typedef enum {
    ESP_LV_ADAPTER_MONO_LAYOUT_NONE = 0,  /*!< Not monochrome */
    ESP_LV_ADAPTER_MONO_LAYOUT_HTILED,    /*!< I1 horizontal tiled layout (LVGL native) */
    ESP_LV_ADAPTER_MONO_LAYOUT_VTILED,    /*!< I1 vertical tiled layout (page mode) */
} esp_lv_adapter_mono_layout_t;

/**
 * @brief Display rotation angle enumeration
 */
typedef enum {
    ESP_LV_ADAPTER_ROTATE_0   = 0,        /*!< No rotation */
    ESP_LV_ADAPTER_ROTATE_90  = 90,       /*!< Rotate 90 degrees clockwise */
    ESP_LV_ADAPTER_ROTATE_180 = 180,      /*!< Rotate 180 degrees */
    ESP_LV_ADAPTER_ROTATE_270 = 270,      /*!< Rotate 270 degrees clockwise */
} esp_lv_adapter_rotation_t;

/**
 * @brief Display tearing effect avoidance mode enumeration
 */
typedef enum {
    ESP_LV_ADAPTER_TEAR_AVOID_MODE_NONE           = 0,    /*!< No tearing avoidance (single buffer) */
    ESP_LV_ADAPTER_TEAR_AVOID_MODE_DOUBLE_FULL    = 1,    /*!< Double buffering with full frame buffers */
    ESP_LV_ADAPTER_TEAR_AVOID_MODE_TRIPLE_FULL    = 2,    /*!< Triple buffering with full frame buffers */
    ESP_LV_ADAPTER_TEAR_AVOID_MODE_DOUBLE_DIRECT  = 3,    /*!< Double buffering with direct mode */
    ESP_LV_ADAPTER_TEAR_AVOID_MODE_TRIPLE_PARTIAL = 4,    /*!< Triple buffering with partial refresh */
    ESP_LV_ADAPTER_TEAR_AVOID_MODE_TE_SYNC        = 5,    /*!< TE GPIO based tear avoidance for SPI/I80/QSPI */
    ESP_LV_ADAPTER_TEAR_AVOID_MODE_DOUBLE_PARTIAL = 6,    /*!< Double buffering with partial refresh */
} esp_lv_adapter_tear_avoid_mode_t;

#define ESP_LV_ADAPTER_TEAR_AVOID_MODE_DEFAULT_MIPI_DSI     ESP_LV_ADAPTER_TEAR_AVOID_MODE_TRIPLE_PARTIAL
#define ESP_LV_ADAPTER_TEAR_AVOID_MODE_DEFAULT_RGB          ESP_LV_ADAPTER_TEAR_AVOID_MODE_TRIPLE_PARTIAL
#define ESP_LV_ADAPTER_TEAR_AVOID_MODE_DEFAULT              ESP_LV_ADAPTER_TEAR_AVOID_MODE_NONE

/**
 * @brief TE (Tearing Effect) timing defaults for 60Hz panels
 */
#define ESP_LV_ADAPTER_TE_TVDL_DEFAULT_MS            13  /*!< Default panel refresh window (Tvdl) for 60Hz */
#define ESP_LV_ADAPTER_TE_TVDH_DEFAULT_MS            1   /*!< Default panel idle window (Tvdh) for 60Hz */
#define ESP_LV_ADAPTER_TE_WINDOW_PERCENT_DEFAULT     66  /*!< Default TE transmission window percentage */
#define ESP_LV_ADAPTER_TE_WINDOW_MARGIN_PERCENT       5  /*!< Extra window percentage used when expanding TE timing */
#define ESP_LV_ADAPTER_TE_DATA_LINES_DEFAULT          1  /*!< Default data lines when TE config omits it */
#define ESP_LV_ADAPTER_TE_BITS_PER_PIXEL_DEFAULT     16  /*!< Default bits-per-pixel when TE config omits it */
#define ESP_LV_ADAPTER_TE_BOUNCE_BUFFER_ROWS_DEFAULT 16  /*!< Default async TE bounce buffer height */

/**
 * @brief TE rendering and transfer pipeline
 */
typedef enum {
    ESP_LV_ADAPTER_TE_PIPELINE_SYNC_FULL = 0, /*!< Wait for TE and transfer a full LVGL frame synchronously */
    ESP_LV_ADAPTER_TE_PIPELINE_ASYNC_FULL,    /*!< Merge dirty rendering into a staging frame and transfer it fully after TE */
} esp_lv_adapter_te_pipeline_t;

/**
 * @brief TE (Tearing Effect) synchronization configuration
 *
 * This structure configures GPIO-based TE synchronization for SPI/I2C/I80 panels.
 * The synchronous pipeline uses an ISR and semaphore. The asynchronous pipeline
 * also creates a worker task and uses a full-screen staging buffer. ASYNC_FULL
 * is the recommended high-performance mode: LVGL rendering may continue while
 * the worker transfers a coherent frame after TE.
 *
 * @note TE_SYNC requires a valid GPIO. For panels without TE, use a non-TE display configuration.
 * @note Set time_tvdl_ms/time_tvdh_ms to 0 to use defaults
 * @note Set refresh_window_percent to 0 to use default (66%)
 * @note Disabling bounce_buffer_enabled submits the complete staging frame in one
 *       panel draw call. SPI panel IO splits it according to the bus transaction
 *       limit, keeping CS active between internal segments and notifying completion
 *       after the final segment. Configure the SPI bus max_transfer_sz and panel IO
 *       trans_queue_depth to bound segment size and allow queued transfers.
 *       PSRAM DMA support depends on the target and panel IO configuration; the
 *       driver may allocate temporary DMA buffers when direct transfer is unavailable.
 *       Custom panel drivers must notify completion only after the entire draw call.
 *       Draw errors drain the configured panel IO; custom drivers must use that IO.
 */
typedef struct {
    int gpio_num;                   /*!< TE GPIO number (-1 when TE is not used) */
    uint32_t time_tvdl_ms;          /*!< Panel refresh window (Tvdl), 0 for default (13ms) */
    uint32_t time_tvdh_ms;          /*!< Panel idle window (Tvdh), 0 for default (1ms) */
    uint32_t bus_freq_hz;           /*!< LCD bus frequency (Hz) for auto-calculation */
    uint8_t data_lines;             /*!< Bus data lines (e.g., 4 for QSPI) for auto-calculation */
    uint8_t bits_per_pixel;         /*!< Bits per pixel for auto-calculation */
    gpio_int_type_t intr_type;      /*!< TE interrupt edge (GPIO_INTR_DISABLE for auto-detect) */
    uint8_t refresh_window_percent; /*!< TE period percentage for transmission, 0 for default (66%) */
    esp_lv_adapter_te_pipeline_t pipeline; /*!< TE rendering and transfer pipeline */
    bool bounce_buffer_enabled;     /*!< Use adapter-owned async TE bounce buffers; false submits the staging frame in one draw */
    uint16_t bounce_buffer_rows;    /*!< Bounce buffer height, 0 for default */
} esp_lv_adapter_te_sync_config_t;

/**
 * @brief TE synchronization disabled configuration
 */
#define ESP_LV_ADAPTER_TE_SYNC_DISABLED()  \
    (esp_lv_adapter_te_sync_config_t){ .gpio_num = -1 }

/**
 * @brief Display profile configuration structure
 *
 * Contains display characteristics and buffer configuration
 */
typedef struct {
    esp_lv_adapter_panel_interface_t interface;   /*!< Panel interface type */
    esp_lv_adapter_rotation_t rotation;           /*!< Display rotation angle */
    uint16_t hor_res;                       /*!< Horizontal resolution in pixels */
    uint16_t ver_res;                       /*!< Vertical resolution in pixels */
    uint16_t buffer_height;                 /*!< Draw buffer height in logical rows */
    bool use_psram;                         /*!< Use PSRAM for adapter draw/conversion buffers where applicable.
                                               RGB/MIPI DOUBLE_PARTIAL/TRIPLE_PARTIAL draw buffers always use internal SRAM.
                                               Panel frame buffers and TE bounce buffers are not controlled by this flag. */
    bool enable_ppa_accel;                  /*!< Enable PPA drawing for this display; rotation is independent */
    bool require_double_buffer;             /*!< Require double buffering */
    esp_lv_adapter_mono_layout_t mono_layout;      /*!< Monochrome layout selection */
    bool disable_rgb565_swap;              /*!< LVGL 9 OTHER panels: send RGB565 in native byte order instead of swapping bytes */
} esp_lv_adapter_display_profile_t;

/**
 * @brief Default display profile configuration macro
 *
 * @param _hor_res Horizontal resolution in pixels
 * @param _ver_res Vertical resolution in pixels
 * @param _rotation Display rotation angle
 */

/* Base macro with common default values */
#define ESP_LV_ADAPTER_DISPLAY_PROFILE_BASE_CONFIG(_hor_res, _ver_res, _rotation)         \
    .rotation              = (_rotation),                                                 \
    .hor_res               = (_hor_res),                                                  \
    .ver_res               = (_ver_res),

/* Common helpers to build display profiles */
#define ESP_LV_ADAPTER_DISPLAY_PROFILE_MIPI_DEFAULT_CONFIG(_hor_res, _ver_res, _rotation) \
    .interface             = ESP_LV_ADAPTER_PANEL_IF_MIPI_DSI,                            \
    ESP_LV_ADAPTER_DISPLAY_PROFILE_BASE_CONFIG(_hor_res, _ver_res, _rotation)             \
    .buffer_height         = 50,                                                          \
    .use_psram             = false,                                                       \
    .enable_ppa_accel      = false,                                                       \
    .require_double_buffer = false,                                                       \
    .mono_layout           = ESP_LV_ADAPTER_MONO_LAYOUT_NONE,                             \
    .disable_rgb565_swap   = false

/* RGB interface default configuration */
#define ESP_LV_ADAPTER_DISPLAY_PROFILE_RGB_DEFAULT_CONFIG(_hor_res, _ver_res, _rotation)  \
    .interface             = ESP_LV_ADAPTER_PANEL_IF_RGB,                                 \
    ESP_LV_ADAPTER_DISPLAY_PROFILE_BASE_CONFIG(_hor_res, _ver_res, _rotation)             \
    .buffer_height         = 50,                                                          \
    .use_psram             = false,                                                       \
    .enable_ppa_accel      = false,                                                       \
    .require_double_buffer = false,                                                       \
    .mono_layout           = ESP_LV_ADAPTER_MONO_LAYOUT_NONE,                             \
    .disable_rgb565_swap   = false

/* SPI/I2C and other interfaces default configuration with PSRAM*/
#define ESP_LV_ADAPTER_DISPLAY_PROFILE_SPI_WITH_PSRAM_BASE_CONFIG(_hor_res, _ver_res, _rotation)     \
    .interface             = ESP_LV_ADAPTER_PANEL_IF_OTHER,                                          \
    ESP_LV_ADAPTER_DISPLAY_PROFILE_BASE_CONFIG(_hor_res, _ver_res, _rotation)                        \
    .buffer_height         = ((_rotation) == ESP_LV_ADAPTER_ROTATE_90 ||                              \
                              (_rotation) == ESP_LV_ADAPTER_ROTATE_270) ? (_hor_res) : (_ver_res),    \
    .use_psram             = true,                                                                   \
    .enable_ppa_accel      = false

#define ESP_LV_ADAPTER_DISPLAY_PROFILE_SPI_WITH_PSRAM_DEFAULT_CONFIG(_hor_res, _ver_res, _rotation)    \
    ESP_LV_ADAPTER_DISPLAY_PROFILE_SPI_WITH_PSRAM_BASE_CONFIG(_hor_res, _ver_res, _rotation),          \
    .require_double_buffer = true,                                                                     \
    .mono_layout           = ESP_LV_ADAPTER_MONO_LAYOUT_NONE,                                          \
    .disable_rgb565_swap   = false

#define ESP_LV_ADAPTER_DISPLAY_PROFILE_SPI_WITH_PSRAM_TE_DEFAULT_CONFIG(_hor_res, _ver_res, _rotation) \
    ESP_LV_ADAPTER_DISPLAY_PROFILE_SPI_WITH_PSRAM_BASE_CONFIG(_hor_res, _ver_res, _rotation),          \
    .require_double_buffer = false,                                                                    \
    .mono_layout           = ESP_LV_ADAPTER_MONO_LAYOUT_NONE,                                          \
    .disable_rgb565_swap   = false

/* SPI/I2C and other interfaces default configuration without PSRAM*/
#define ESP_LV_ADAPTER_DISPLAY_PROFILE_SPI_WITHOUT_PSRAM_DEFAULT_CONFIG(_hor_res, _ver_res, _rotation) \
    .interface             = ESP_LV_ADAPTER_PANEL_IF_OTHER,                                            \
    ESP_LV_ADAPTER_DISPLAY_PROFILE_BASE_CONFIG(_hor_res, _ver_res, _rotation)                          \
    .buffer_height         = 10,                                                                       \
    .use_psram             = false,                                                                    \
    .enable_ppa_accel      = false,                                                                    \
    .require_double_buffer = false,                                                                    \
    .mono_layout           = ESP_LV_ADAPTER_MONO_LAYOUT_NONE,                                          \
    .disable_rgb565_swap   = false

#define ESP_LV_ADAPTER_DISPLAY_PROFILE_MONO_DEFAULT_CONFIG(_hor_res, _ver_res, _rotation, _mono_layout) \
    .interface             = ESP_LV_ADAPTER_PANEL_IF_OTHER,                                            \
    ESP_LV_ADAPTER_DISPLAY_PROFILE_BASE_CONFIG(_hor_res, _ver_res, _rotation)                          \
    .buffer_height         = (_ver_res),                                                               \
    .use_psram             = false,                                                                    \
    .enable_ppa_accel      = false,                                                                    \
    .require_double_buffer = false,                                                                    \
    .mono_layout           = (_mono_layout),                                                           \
    .disable_rgb565_swap   = false

/**
 * @brief Display configuration structure
 *
 * Complete configuration for registering a display with the LVGL adapter
 */
typedef struct {
    esp_lcd_panel_handle_t panel;           /*!< ESP LCD panel handle */
    esp_lcd_panel_io_handle_t panel_io;     /*!< ESP LCD panel IO handle (can be NULL) */
    esp_lv_adapter_display_profile_t profile;     /*!< Display profile configuration */
    esp_lv_adapter_tear_avoid_mode_t tear_avoid_mode;      /*!< Tearing effect avoidance mode */
    esp_lv_adapter_te_sync_config_t te_sync;               /*!< TE synchronization configuration */
} esp_lv_adapter_display_config_t;

#define ESP_LV_ADAPTER_DISPLAY_CONFIG(_panel, _panel_io, _profile_cfg, _tear_mode, _te_sync_cfg) \
    ((esp_lv_adapter_display_config_t){                                                          \
        .panel           = (_panel),                                                             \
        .panel_io        = (_panel_io),                                                          \
        .profile         = { _profile_cfg },                                                     \
        .tear_avoid_mode = (_tear_mode),                                                         \
        .te_sync         = (_te_sync_cfg),                                                       \
    })

#define ESP_LV_ADAPTER_DISPLAY_MIPI_DEFAULT_CONFIG(_panel, _panel_io, _hor_res, _ver_res, _rotation)                 \
    ESP_LV_ADAPTER_DISPLAY_CONFIG(_panel, _panel_io,                                                                 \
                                  ESP_LV_ADAPTER_DISPLAY_PROFILE_MIPI_DEFAULT_CONFIG(_hor_res, _ver_res, _rotation), \
                                  ESP_LV_ADAPTER_TEAR_AVOID_MODE_DEFAULT_MIPI_DSI,                                   \
                                  ESP_LV_ADAPTER_TE_SYNC_DISABLED())

#define ESP_LV_ADAPTER_DISPLAY_RGB_DEFAULT_CONFIG(_panel, _panel_io, _hor_res, _ver_res, _rotation)                  \
    ESP_LV_ADAPTER_DISPLAY_CONFIG(_panel, _panel_io,                                                                 \
                                  ESP_LV_ADAPTER_DISPLAY_PROFILE_RGB_DEFAULT_CONFIG(_hor_res, _ver_res, _rotation),  \
                                  ESP_LV_ADAPTER_TEAR_AVOID_MODE_DEFAULT_RGB,                                        \
                                  ESP_LV_ADAPTER_TE_SYNC_DISABLED())

#define ESP_LV_ADAPTER_DISPLAY_SPI_WITH_PSRAM_DEFAULT_CONFIG(_panel, _panel_io, _hor_res, _ver_res, _rotation)                 \
    ESP_LV_ADAPTER_DISPLAY_CONFIG(_panel, _panel_io,                                                                           \
                                  ESP_LV_ADAPTER_DISPLAY_PROFILE_SPI_WITH_PSRAM_DEFAULT_CONFIG(_hor_res, _ver_res, _rotation), \
                                  ESP_LV_ADAPTER_TEAR_AVOID_MODE_DEFAULT,                                                      \
                                  ESP_LV_ADAPTER_TE_SYNC_DISABLED())

#define ESP_LV_ADAPTER_DISPLAY_SPI_WITHOUT_PSRAM_DEFAULT_CONFIG(_panel, _panel_io, _hor_res, _ver_res, _rotation)                 \
    ESP_LV_ADAPTER_DISPLAY_CONFIG(_panel, _panel_io,                                                                              \
                                  ESP_LV_ADAPTER_DISPLAY_PROFILE_SPI_WITHOUT_PSRAM_DEFAULT_CONFIG(_hor_res, _ver_res, _rotation), \
                                  ESP_LV_ADAPTER_TEAR_AVOID_MODE_DEFAULT,                                                         \
                                  ESP_LV_ADAPTER_TE_SYNC_DISABLED())

#define ESP_LV_ADAPTER_DISPLAY_SPI_MONO_DEFAULT_CONFIG(_panel, _panel_io, _hor_res, _ver_res, _rotation, _mono_layout)                 \
    ESP_LV_ADAPTER_DISPLAY_CONFIG(_panel, _panel_io,                                                                                 \
                                  ESP_LV_ADAPTER_DISPLAY_PROFILE_MONO_DEFAULT_CONFIG(_hor_res, _ver_res, _rotation, _mono_layout),    \
                                  ESP_LV_ADAPTER_TEAR_AVOID_MODE_DEFAULT,                                                            \
                                  ESP_LV_ADAPTER_TE_SYNC_DISABLED())

#define ESP_LV_ADAPTER_PRIVATE_DISPLAY_SPI_WITH_PSRAM_TE_CONFIG(_panel, _panel_io, _hor_res, _ver_res, _rotation, _te_gpio, _bus_freq, _data_lines, _bpp, _pipeline) \
    ESP_LV_ADAPTER_DISPLAY_CONFIG(_panel, _panel_io,                                                                             \
                                  ESP_LV_ADAPTER_DISPLAY_PROFILE_SPI_WITH_PSRAM_TE_DEFAULT_CONFIG(_hor_res, _ver_res, _rotation),\
                                  ESP_LV_ADAPTER_TEAR_AVOID_MODE_TE_SYNC,                                                        \
                                  ((esp_lv_adapter_te_sync_config_t){                                                            \
                                      .gpio_num = (_te_gpio),                                                                    \
                                      .time_tvdl_ms = ESP_LV_ADAPTER_TE_TVDL_DEFAULT_MS,                                         \
                                      .time_tvdh_ms = ESP_LV_ADAPTER_TE_TVDH_DEFAULT_MS,                                         \
                                      .bus_freq_hz = (_bus_freq),                                                                \
                                      .data_lines = (_data_lines),                                                               \
                                      .bits_per_pixel = (_bpp),                                                                  \
                                      .intr_type = GPIO_INTR_DISABLE,                                                            \
                                      .refresh_window_percent = ESP_LV_ADAPTER_TE_WINDOW_PERCENT_DEFAULT,                        \
                                      .pipeline = (_pipeline),                                                                  \
                                      .bounce_buffer_enabled = ((_pipeline) == ESP_LV_ADAPTER_TE_PIPELINE_ASYNC_FULL),           \
                                      .bounce_buffer_rows = ((_pipeline) == ESP_LV_ADAPTER_TE_PIPELINE_ASYNC_FULL ?              \
                                                             ESP_LV_ADAPTER_TE_BOUNCE_BUFFER_ROWS_DEFAULT : 0),                  \
                                  }))

/**
 * @brief SPI with PSRAM and synchronous full-frame TE configuration
 */
#define ESP_LV_ADAPTER_DISPLAY_SPI_WITH_PSRAM_TE_DEFAULT_CONFIG(_panel, _panel_io, _hor_res, _ver_res, _rotation, _te_gpio, _bus_freq, _data_lines, _bpp) \
    ESP_LV_ADAPTER_PRIVATE_DISPLAY_SPI_WITH_PSRAM_TE_CONFIG(_panel, _panel_io, _hor_res, _ver_res, _rotation, _te_gpio, _bus_freq, _data_lines, _bpp, ESP_LV_ADAPTER_TE_PIPELINE_SYNC_FULL)

/**
 * @brief Recommended high-performance SPI/QSPI TE configuration
 *
 * Keeps the default configuration backward compatible while enabling an
 * asynchronous coherent-frame pipeline for applications that explicitly opt in.
 * Rotation is applied by the adapter; keep the panel in its native orientation.
 */
#define ESP_LV_ADAPTER_DISPLAY_SPI_WITH_PSRAM_TE_HIGH_PERFORMANCE_CONFIG(_panel, _panel_io, _hor_res, _ver_res, _rotation, _te_gpio, _bus_freq, _data_lines, _bpp) \
    ESP_LV_ADAPTER_PRIVATE_DISPLAY_SPI_WITH_PSRAM_TE_CONFIG(_panel, _panel_io, _hor_res, _ver_res, _rotation, _te_gpio, _bus_freq, _data_lines, _bpp, ESP_LV_ADAPTER_TE_PIPELINE_ASYNC_FULL)

/**
 * @brief Calculate required frame buffer count based on rotation and tearing mode
 *
 * This function calculates how many frame buffers are needed for the LCD panel
 * based on the rotation angle and tearing avoidance mode. This is useful when
 * initializing hardware (RGB/MIPI DSI) that requires specifying the number of
 * frame buffers before registering the display.
 *
 * Buffer count logic:
 * - TE_SYNC: Returns 1; panel frame buffers are not used
 * - Any non-zero rotation except DOUBLE_PARTIAL: Requires 3 buffers
 * - Triple buffering modes: Requires 3 buffers
 * - Double buffering modes without rotation, and DOUBLE_PARTIAL: Require 2 buffers
 * - Unrotated TEAR_AVOID_MODE_NONE: Returns 1 (minimum required by RGB/MIPI DSI hardware)
 *
 * @param[in] tear_avoid_mode Tearing effect avoidance mode
 * @param[in] rotation Display rotation angle
 *
 * @return Required frame buffer count (1, 2, or 3)
 *
 */
uint8_t esp_lv_adapter_get_required_frame_buffer_count(esp_lv_adapter_tear_avoid_mode_t tear_avoid_mode,
                                                       esp_lv_adapter_rotation_t rotation);

/**
 * @brief Register a display with the LVGL adapter
 *
 * Creates and configures a new LVGL display object using the provided ESP LCD panel.
 * Allocates necessary buffers and sets up rendering callbacks.
 *
 * @param[in] config Pointer to display configuration structure
 *
 * @return
 *      - Pointer to LVGL display object on success
 *      - NULL on failure (adapter not initialized or invalid config)
 */
lv_display_t *esp_lv_adapter_register_display(const esp_lv_adapter_display_config_t *config);

/**
 * @brief Unregister a display from the LVGL adapter
 *
 * Removes a previously registered display and releases associated resources.
 * Only frees resources that were allocated by the adapter. Frame buffers
 * obtained from hardware (RGB/MIPI DSI panels) are not freed.
 *
 * @note This function must be called after all UI objects associated with
 *       the display have been deleted to avoid accessing freed memory.
 *
 * @param[in] disp Pointer to LVGL display object
 *
 * @return
 *      - ESP_OK: Success
 *      - ESP_ERR_INVALID_ARG: Invalid display pointer
 *      - ESP_ERR_INVALID_STATE: Adapter not initialized
 *      - ESP_ERR_NOT_FOUND: Display not found in registered list
 */
esp_err_t esp_lv_adapter_unregister_display(lv_display_t *disp);

/**
 * @brief Log the current display configuration at INFO level
 *
 * Reports panel geometry, logical resolution, render mode, bound panel buffers
 * and current LVGL draw-buffer capacities and memory locations. This is not a
 * total heap-usage report. Buffer details are omitted while the panel is detached.
 * Call from task context; this function acquires the adapter's recursive lock.
 *
 * @param[in] disp Registered LVGL display (must not be NULL)
 * @return ESP_OK on success, ESP_ERR_INVALID_STATE if not initialized,
 *         ESP_ERR_INVALID_ARG for NULL, or ESP_ERR_NOT_FOUND if not registered
 */
esp_err_t esp_lv_adapter_dump_display_config(lv_display_t *disp);

/**
 * @brief Set area rounding callback for display
 *
 * Some displays require specific alignment for drawing areas (e.g., width/height must be
 * multiple of 8). This callback allows rounding the area before flushing to hardware.
 *
 * @param[in] disp Pointer to LVGL display object
 * @param[in] rounder_cb Callback function to round the area (NULL to disable)
 * @param[in] user_data User data passed to callback
 *
 * @return
 *      - ESP_OK: Success
 *      - ESP_ERR_INVALID_ARG: Invalid display pointer
 *      - ESP_ERR_INVALID_STATE: Adapter not initialized
 *      - ESP_ERR_NOT_FOUND: Display not found in registered list
 */
esp_err_t esp_lv_adapter_set_area_rounder_cb(lv_display_t *disp,
                                             void (*rounder_cb)(lv_area_t *area, void *user_data),
                                             void *user_data);

/**
 * @brief Draw bitmap callback collection
 *
 * When @c custom_draw_bitmap is non-NULL it replaces the @c esp_lcd_panel_draw_bitmap call made
 * by the adapter during normal LVGL flush (TEAR_AVOID_MODE_NONE only) and during dummy-draw blit.
 * All surrounding flush-ready / ISR / task-notify logic remains unchanged.
 *
 * On success (ESP_OK) the callback must ensure the completion signal is triggered (e.g. by calling
 * @c esp_lcd_panel_draw_bitmap internally so its done-ISR fires). On failure the adapter
 * calls @c lv_display_flush_ready / task-notify itself as a fallback, so the flush handshake
 * always completes.
 *
 * Not supported for TE-sync flush (TEAR_AVOID_MODE_TE_SYNC): the TE path always calls
 * @c esp_lcd_panel_draw_bitmap directly and will not invoke this callback.
 * RGB / MIPI-DSI frame-buffer modes do not call @c esp_lcd_panel_draw_bitmap either and will not
 * invoke this callback.
 *
 * All members are optional; set to NULL to use default behaviour.
 */
typedef struct {
    /**
     * @brief Replace the default @c esp_lcd_panel_draw_bitmap call.
     *
     * Return ESP_OK to indicate the blit was successfully initiated (completion signal will arrive
     * asynchronously). Return any other value to tell the adapter that the blit failed and no
     * completion signal will come; the adapter will then unblock the flush handshake immediately.
     *
     * @param disp       LVGL display handle
     * @param panel      LCD panel handle (pass to esp_lcd_panel_draw_bitmap if needed)
     * @param x_start    Left boundary (inclusive)
     * @param y_start    Top boundary (inclusive)
     * @param x_end      Right boundary (exclusive)
     * @param y_end      Bottom boundary (exclusive)
     * @param color_map  Pixel data buffer
     * @param user_ctx   User context passed to @c esp_lv_adapter_set_draw_bitmap_callbacks
     * @return ESP_OK on success, any other value on failure
     */
    esp_err_t (*custom_draw_bitmap)(lv_display_t *disp,
                                    esp_lcd_panel_handle_t panel,
                                    int x_start, int y_start, int x_end, int y_end,
                                    const void *color_map, void *user_ctx);
} esp_lv_adapter_draw_bitmap_callbacks_t;

/**
 * @brief Register draw bitmap callbacks for a display
 *
 * Replaces any previously registered callbacks. Pass NULL to clear all callbacks.
 *
 * @param[in] disp     LVGL display handle
 * @param[in] cbs      Callback collection (NULL to clear)
 * @param[in] user_ctx User context pointer passed back to each callback
 *
 * @return
 *      - ESP_OK: Success
 *      - ESP_ERR_INVALID_ARG: Invalid display handle
 *      - ESP_ERR_INVALID_STATE: Adapter not initialized
 *      - ESP_ERR_NOT_FOUND: Display not found
 */
esp_err_t esp_lv_adapter_set_draw_bitmap_callbacks(lv_display_t *disp,
                                                   const esp_lv_adapter_draw_bitmap_callbacks_t *cbs,
                                                   void *user_ctx);

/**
 * @brief Set the default adapter-managed ESP-IDF LCD callback registration mode for new displays.
 *
 * This affects displays registered after the call. The default is enabled.
 *
 * @param[in] enable Whether newly registered displays should let the adapter register ESP-IDF LCD callbacks.
 * @return
 *      - ESP_OK: Success
 *      - ESP_ERR_INVALID_STATE: Adapter not initialized
 */
esp_err_t esp_lv_adapter_set_default_display_idf_callback_registration_enabled(bool enable);

/**
 * @brief Notify adapter-side display logic that LCD color transfer completed from an ISR.
 *
 * This is useful when an external owner registers LCD panel callbacks and wants to reuse the adapter's default
 * color-transfer-done handling without letting the adapter register the ESP-IDF callbacks itself.
 *
 * @param[in] disp LVGL display handle.
 * @return Whether a high-priority task should yield.
 */
bool esp_lv_adapter_display_notify_color_trans_done_from_isr(lv_display_t *disp);

/**
 * @brief Notify adapter-side display logic that LCD frame refresh completed from an ISR.
 *
 * @param[in] disp LVGL display handle.
 * @return Whether a high-priority task should yield.
 */
bool esp_lv_adapter_display_notify_frame_done_from_isr(lv_display_t *disp);

/**
 * @brief Notify adapter-side display logic that an LCD frame-buffer transfer completed from an ISR.
 *
 * Releases pipeline buffers for buffer-switch tear-avoid modes and dummy-draw. Required when an
 * external owner registers the LCD panel callbacks (after
 * esp_lv_adapter_set_default_display_idf_callback_registration_enabled(false)); otherwise the
 * flush path can block forever waiting for a free buffer. For RGB, also forward
 * on_color_trans_done so completion during draw_bitmap can be associated with
 * the current submission rather than an idle frame event.
 *
 * @param[in] disp LVGL display handle.
 * @return Whether a high-priority task should yield.
 */
bool esp_lv_adapter_display_notify_frame_buf_complete_from_isr(lv_display_t *disp);

#ifdef __cplusplus
}
#endif
