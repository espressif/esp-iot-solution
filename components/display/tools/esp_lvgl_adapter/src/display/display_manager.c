/*
 * SPDX-FileCopyrightText: 2025-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Display Manager - Manages LVGL display lifecycle and configuration
 */

/*********************
 *      INCLUDES
 *********************/
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>
#include "esp_log.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_memory_utils.h"
#include "esp_psram.h"
#include "esp_timer.h"
#include "esp_cache.h"
#include "esp_private/esp_cache_private.h"
#include "soc/soc_caps.h"
#if SOC_LCDCAM_RGB_LCD_SUPPORTED
#include "esp_lcd_panel_rgb.h"
#endif
#if SOC_MIPI_DSI_SUPPORTED
#include "esp_lcd_mipi_dsi.h"
#endif
#include "lvgl_port_private.h"
#include "adapter_internal.h"
#include "display_bridge.h"
#include "bridge/common/display_bridge_common.h"
#include "lvgl_port_alignment.h"
#include "lvgl_port_ppa.h"
#include "display_te_sync.h"
#include "display_manager.h"

/* A rotated DOUBLE_DIRECT display drawn in the panel's orientation (see the
 * ESP_LVGL_ADAPTER_ROTATE_IN_DRAW Kconfig option). */
#if CONFIG_ESP_LVGL_ADAPTER_ROTATE_IN_DRAW && LVGL_VERSION_MAJOR >= 9
#define ESP_LV_ADAPTER_ROTATE_IN_DRAW 1
#include "lv_draw_ortho.h"
#if SOC_PPA_SUPPORTED
#include "lv_draw_ortho_ppa.h"
#endif
#else
#define ESP_LV_ADAPTER_ROTATE_IN_DRAW 0
#endif

/*********************
 *      TYPEDEFS
 *********************/

/**
 * @brief Internal render mode for LVGL display
 */
typedef enum {
    ESP_LV_ADAPTER_DISPLAY_RENDER_MODE_PARTIAL,    /*!< Partial screen refresh */
    ESP_LV_ADAPTER_DISPLAY_RENDER_MODE_FULL,       /*!< Full screen refresh */
    ESP_LV_ADAPTER_DISPLAY_RENDER_MODE_DIRECT,     /*!< Direct mode (no internal buffer management) */
} esp_lv_adapter_display_render_mode_t;

/**********************
 *  STATIC VARIABLES
 **********************/
static const char *TAG = "esp_lvgl:disp";

/**********************
 *  FORWARD DECLARATIONS
 **********************/

/* Configuration validation and selection */
static bool display_manager_validate_tearing_mode(const esp_lv_adapter_display_config_t *cfg);
static esp_lv_adapter_display_render_mode_t display_manager_pick_render_mode(const esp_lv_adapter_display_runtime_config_t *cfg);

/* Display node lifecycle */
static void display_manager_destroy_node(esp_lv_adapter_display_node_t *node);
static esp_lv_adapter_display_node_t *display_manager_find_node(lv_display_t *disp);

#if CONFIG_ESP_LVGL_ADAPTER_ENABLE_FPS_STATS
/* FPS statistics */
static void display_manager_fps_frame_done(esp_lv_adapter_display_node_t *node);
#endif

#if LVGL_VERSION_MAJOR >= 9
void display_manager_flush_ready(lv_display_t *disp)
{
#if CONFIG_ESP_LVGL_ADAPTER_ENABLE_FPS_STATS
    esp_lv_adapter_display_node_t *node = lv_display_get_user_data(disp);
    if (node && lv_display_flush_is_last(disp)) {
        display_manager_fps_frame_done(node);
    }
#endif
    lv_display_flush_ready(disp);
}
#else
void display_manager_flush_ready(lv_disp_drv_t *drv)
{
#if CONFIG_ESP_LVGL_ADAPTER_ENABLE_FPS_STATS
    esp_lv_adapter_display_node_t *node = (esp_lv_adapter_display_node_t *)drv->user_data;
    if (node && lv_disp_flush_is_last(drv)) {
        display_manager_fps_frame_done(node);
    }
#endif
    lv_disp_flush_ready(drv);
}
#endif

bool IRAM_ATTR display_manager_notify_color_trans_done_from_isr(lv_display_t *disp)
{
    if (!disp) {
        return false;
    }

    esp_lv_adapter_display_node_t *node = display_manager_find_node(disp);
    if (!node || !node->bridge || !node->bridge->notify_color_trans_done_from_isr) {
        return false;
    }

    return node->bridge->notify_color_trans_done_from_isr(node->bridge);
}

bool IRAM_ATTR display_manager_notify_frame_done_from_isr(lv_display_t *disp)
{
    if (!disp) {
        return false;
    }

    esp_lv_adapter_display_node_t *node = display_manager_find_node(disp);
    if (!node || !node->bridge || !node->bridge->notify_frame_done_from_isr) {
        return false;
    }

    return node->bridge->notify_frame_done_from_isr(node->bridge);
}

bool IRAM_ATTR display_manager_notify_frame_buf_complete_from_isr(lv_display_t *disp)
{
    if (!disp) {
        return false;
    }

    esp_lv_adapter_display_node_t *node = display_manager_find_node(disp);
    if (!node || !node->bridge || !node->bridge->notify_frame_buf_complete_from_isr) {
        return false;
    }

    return node->bridge->notify_frame_buf_complete_from_isr(node->bridge);
}

/* Buffer management */
#if LVGL_VERSION_MAJOR >= 9
static bool display_manager_prepare_buffers(esp_lv_adapter_display_node_t *node,
                                            esp_lv_adapter_display_render_mode_t mode,
                                            lv_color_format_t color_format);
#else
static bool display_manager_prepare_buffers(esp_lv_adapter_display_node_t *node,
                                            esp_lv_adapter_display_render_mode_t mode,
                                            size_t color_size);
#endif
static void *display_manager_alloc_draw_buffer(size_t size, bool use_psram, bool dma_capable);
static bool display_manager_alloc_mono_buffer(esp_lv_adapter_display_runtime_config_t *cfg,
                                              const esp_lv_adapter_display_profile_t *profile);
static size_t display_manager_ppa_alignment(void);
#if LVGL_VERSION_MAJOR >= 9
static size_t display_manager_calc_draw_buf_bytes(const esp_lv_adapter_display_profile_t *profile,
                                                  size_t draw_buf_pixels,
                                                  lv_color_format_t color_format,
                                                  esp_lv_adapter_display_render_mode_t mode);
static bool display_manager_set_buffers_v9(esp_lv_adapter_display_node_t *node,
                                           lv_display_t *disp,
                                           esp_lv_adapter_display_render_mode_t mode);
#endif
static bool display_manager_rebind_panel_draw_buffers(esp_lv_adapter_display_node_t *node);

static size_t display_manager_align_up(size_t value, size_t align)
{
    return (value + align - 1) & ~(align - 1);
}

/* Dummy draw buffer redirect helpers */
static esp_err_t display_manager_redirect_dummy_draw_buffer(esp_lv_adapter_display_node_t *node);
static void display_manager_dummy_draw_mark_all_framebuffers_dirty(esp_lv_adapter_display_node_t *node);
static void display_manager_dummy_draw_clear_if_dirty(esp_lv_adapter_display_node_t *node, void *buf);
static bool display_manager_draw_buffers_use_panel_framebuffers(const esp_lv_adapter_display_node_t *node);
static esp_err_t display_manager_clear_panel_framebuffers(esp_lv_adapter_display_node_t *node);

/* Frame buffer helpers */
static bool display_manager_fetch_panel_frame_buffers(esp_lv_adapter_display_node_t *node,
                                                      uint8_t required,
                                                      size_t color_size);
static uint8_t display_manager_required_buffer_count(const esp_lv_adapter_display_runtime_config_t *cfg,
                                                     esp_lv_adapter_display_render_mode_t mode);
static size_t display_manager_default_buffer_pixels(const esp_lv_adapter_display_runtime_config_t *cfg,
                                                    esp_lv_adapter_display_render_mode_t mode);
static uint16_t display_manager_effective_buffer_height(const esp_lv_adapter_display_runtime_config_t *cfg);

static bool display_manager_rotation_swaps_axes(const esp_lv_adapter_display_profile_t *profile)
{
    return profile->rotation == ESP_LV_ADAPTER_ROTATE_90 || profile->rotation == ESP_LV_ADAPTER_ROTATE_270;
}
static void display_manager_configure_te_timing(esp_lv_adapter_display_runtime_config_t *cfg);

/* Internal node management */
static bool display_manager_init_node(esp_lv_adapter_display_node_t *node);

/* LVGL callbacks */
#if LVGL_VERSION_MAJOR >= 9
static void display_manager_flush_cb_v9(lv_display_t *disp,
                                        const lv_area_t *area,
                                        uint8_t *color_map);
#else
static void display_manager_flush_cb_v8(lv_disp_drv_t *drv,
                                        const lv_area_t *area,
                                        lv_color_t *color_map);
#endif

/**********************
 *   PUBLIC API
 **********************/

/**
 * @brief Register a new display with the adapter
 */
lv_display_t *display_manager_register(const esp_lv_adapter_display_config_t *cfg)
{
    if (!cfg) {
        return NULL;
    }

    esp_lv_adapter_context_t *ctx = esp_lv_adapter_get_context();
    if (!ctx || !ctx->inited) {
        ESP_LOGE(TAG, "Adapter not initialized");
        return NULL;
    }

    if (!display_manager_validate_tearing_mode(cfg)) {
        return NULL;
    }

    esp_lv_adapter_rotation_t rot = cfg->profile.rotation;
    if (rot != ESP_LV_ADAPTER_ROTATE_0 && rot != ESP_LV_ADAPTER_ROTATE_90 &&
            rot != ESP_LV_ADAPTER_ROTATE_180 && rot != ESP_LV_ADAPTER_ROTATE_270) {
        ESP_LOGE(TAG, "Invalid rotation value %d, must be 0/90/180/270", (int)rot);
        return NULL;
    }

    esp_lv_adapter_display_node_t *node = calloc(1, sizeof(*node));
    if (!node) {
        ESP_LOGE(TAG, "no memory for display node");
        return NULL;
    }

    node->cfg.base = *cfg;
    node->cfg.idf_callback_registration_enabled = ctx->default_display_idf_callback_registration_enabled;

    if (!display_manager_init_node(node)) {
        display_manager_destroy_node(node);
        return NULL;
    }

    /* Initialize sleep management state */
    node->sleep.input_count = 0;

    /* Route rounder setup through the version bridge so user rounders and any
     * encryption alignment pass share a single, ordered callback path. */
    if (node->bridge && node->bridge->set_area_rounder) {
        node->bridge->set_area_rounder(node->bridge,
                                       node->cfg.rounder_cb,
                                       node->cfg.rounder_user_data);
    }

    node->next = ctx->display_list;
    ctx->display_list = node;

    return node->lv_disp;
}

/**
 * @brief Enable or disable dummy draw mode for a display
 */
esp_err_t display_manager_set_dummy_draw(lv_display_t *disp, bool enable)
{
    ESP_RETURN_ON_FALSE(disp, ESP_ERR_INVALID_ARG, TAG, "Display handle cannot be NULL");

    esp_lv_adapter_display_node_t *node = display_manager_find_node(disp);
    ESP_RETURN_ON_FALSE(node, ESP_ERR_INVALID_ARG, TAG, "Display not registered");

    if (node->cfg.dummy_draw_enabled == enable) {
        return ESP_OK;
    }

    node->cfg.dummy_draw_enabled = enable;
    if (node->bridge && node->bridge->set_dummy_draw) {
        node->bridge->set_dummy_draw(node->bridge, enable);
    }

    if (enable) {
        if (node->cfg.dummy_draw_cbs.on_enable) {
            node->cfg.dummy_draw_cbs.on_enable(node->lv_disp, node->cfg.dummy_draw_user_ctx);
        }
    } else {
        if (node->cfg.dummy_draw_cbs.on_disable) {
            node->cfg.dummy_draw_cbs.on_disable(node->lv_disp, node->cfg.dummy_draw_user_ctx);
        }
    }

    return ESP_OK;
}

esp_err_t display_manager_set_dummy_draw_callbacks(lv_display_t *disp,
                                                   const esp_lv_adapter_dummy_draw_callbacks_t *cbs,
                                                   void *user_ctx)
{
    ESP_RETURN_ON_FALSE(disp, ESP_ERR_INVALID_ARG, TAG, "Display handle cannot be NULL");

    esp_lv_adapter_display_node_t *node = display_manager_find_node(disp);
    ESP_RETURN_ON_FALSE(node, ESP_ERR_INVALID_ARG, TAG, "Display not registered");

    if (cbs) {
        node->cfg.dummy_draw_cbs = *cbs;
        node->cfg.dummy_draw_user_ctx = user_ctx;
    } else {
        memset(&node->cfg.dummy_draw_cbs, 0, sizeof(node->cfg.dummy_draw_cbs));
        node->cfg.dummy_draw_user_ctx = NULL;
    }

    if (node->bridge && node->bridge->set_dummy_draw_callbacks) {
        node->bridge->set_dummy_draw_callbacks(node->bridge, cbs, user_ctx);
    }

    return ESP_OK;
}

esp_err_t display_manager_set_draw_bitmap_callbacks(lv_display_t *disp,
                                                    const esp_lv_adapter_draw_bitmap_callbacks_t *cbs,
                                                    void *user_ctx)
{
    ESP_RETURN_ON_FALSE(disp, ESP_ERR_INVALID_ARG, TAG, "Display handle cannot be NULL");

    esp_lv_adapter_display_node_t *node = display_manager_find_node(disp);
    ESP_RETURN_ON_FALSE(node, ESP_ERR_INVALID_ARG, TAG, "Display not registered");

    if (cbs) {
        node->cfg.draw_bitmap_cbs = *cbs;
        node->cfg.draw_bitmap_user_ctx = user_ctx;
    } else {
        memset(&node->cfg.draw_bitmap_cbs, 0, sizeof(node->cfg.draw_bitmap_cbs));
        node->cfg.draw_bitmap_user_ctx = NULL;
    }

    if (node->bridge && node->bridge->set_draw_bitmap_callbacks) {
        node->bridge->set_draw_bitmap_callbacks(node->bridge, cbs, user_ctx);
    }

    return ESP_OK;
}

esp_err_t display_manager_dummy_draw_blit(lv_display_t *disp,
                                          int x_start,
                                          int y_start,
                                          int x_end,
                                          int y_end,
                                          const void *frame_buffer,
                                          bool wait)
{
    ESP_RETURN_ON_FALSE(disp, ESP_ERR_INVALID_ARG, TAG, "Display handle cannot be NULL");
    ESP_RETURN_ON_FALSE(frame_buffer, ESP_ERR_INVALID_ARG, TAG, "Frame buffer cannot be NULL");
    ESP_RETURN_ON_FALSE(x_start < x_end && y_start < y_end, ESP_ERR_INVALID_ARG, TAG,
                        "Invalid coordinates: start must be less than end");

    esp_lv_adapter_display_node_t *node = display_manager_find_node(disp);
    ESP_RETURN_ON_FALSE(node, ESP_ERR_INVALID_ARG, TAG, "Display not registered");
    ESP_RETURN_ON_FALSE(node->cfg.dummy_draw_enabled, ESP_ERR_INVALID_STATE, TAG, "Dummy draw not enabled");
    ESP_RETURN_ON_FALSE(node->bridge && node->bridge->dummy_draw_blit,
                        ESP_ERR_NOT_SUPPORTED, TAG, "Bridge does not support dummy draw blit");

    return node->bridge->dummy_draw_blit(node->bridge, x_start, y_start, x_end, y_end, frame_buffer, wait);
}

void *display_manager_dummy_draw_get_free_buf(lv_display_t *disp)
{
    if (!disp) {
        return NULL;
    }

    esp_lv_adapter_display_node_t *node = display_manager_find_node(disp);
    if (!node || !node->cfg.dummy_draw_enabled) {
        return NULL;
    }

    if (!node->bridge || !node->bridge->dummy_draw_get_free_buf) {
        ESP_LOGE(TAG, "Bridge does not support dummy draw get free buf");
        return NULL;
    }

    void *buf = node->bridge->dummy_draw_get_free_buf(node->bridge);
    if (buf) {
        display_manager_dummy_draw_clear_if_dirty(node, buf);
    }
    return buf;
}

esp_err_t display_manager_dummy_draw_flush_buf(lv_display_t *disp, void *frame_buffer)
{
    ESP_RETURN_ON_FALSE(disp, ESP_ERR_INVALID_ARG, TAG, "Display handle cannot be NULL");
    ESP_RETURN_ON_FALSE(frame_buffer, ESP_ERR_INVALID_ARG, TAG, "Frame buffer cannot be NULL");

    esp_lv_adapter_display_node_t *node = display_manager_find_node(disp);
    ESP_RETURN_ON_FALSE(node, ESP_ERR_INVALID_ARG, TAG, "Display not registered");
    ESP_RETURN_ON_FALSE(node->cfg.dummy_draw_enabled, ESP_ERR_INVALID_STATE, TAG, "Dummy draw not enabled");
    ESP_RETURN_ON_FALSE(node->bridge && node->bridge->dummy_draw_flush_buf,
                        ESP_ERR_NOT_SUPPORTED, TAG, "Bridge does not support dummy draw flush buf");

    return node->bridge->dummy_draw_flush_buf(node->bridge, frame_buffer);
}

void display_manager_request_full_refresh(lv_display_t *disp)
{
    if (!disp) {
        return;
    }

#if LVGL_VERSION_MAJOR >= 9
    lv_obj_t *scr = lv_display_get_screen_active(disp);
    if (scr) {
        lv_obj_invalidate(scr);
    }
#else
    lv_disp_t *disp_v8 = (lv_disp_t *)disp;
    lv_obj_t *scr = lv_disp_get_scr_act(disp_v8);
    if (scr) {
        lv_obj_invalidate(scr);
    }
#endif
}

esp_err_t display_manager_get_dummy_draw_state(lv_display_t *disp, bool *enabled)
{
    ESP_RETURN_ON_FALSE(disp && enabled, ESP_ERR_INVALID_ARG, TAG, "Invalid arguments");

    esp_lv_adapter_display_node_t *node = display_manager_find_node(disp);
    ESP_RETURN_ON_FALSE(node, ESP_ERR_INVALID_ARG, TAG, "Display not registered");

    *enabled = node->cfg.dummy_draw_enabled;
    return ESP_OK;
}

esp_lv_adapter_display_node_t *display_manager_get_node(lv_display_t *disp)
{
    esp_lv_adapter_context_t *ctx = esp_lv_adapter_get_context();
    if (!ctx) {
        return NULL;
    }

    /* If disp is NULL, return the first registered display */
    if (!disp) {
        return ctx->display_list;
    }

    /* Otherwise, find the matching display */
    return display_manager_find_node(disp);
}

/**
 * @brief Check if a pointer is a panel frame buffer
 *
 * Panel frame buffers are obtained from RGB or MIPI DSI hardware and
 * should not be freed by the display manager.
 *
 * @param node Display node
 * @param ptr Pointer to check
 * @return true if ptr points to a panel frame buffer, false otherwise
 */
static bool display_manager_is_panel_frame_buffer(const esp_lv_adapter_display_node_t *node,
                                                  const void *ptr)
{
    if (!ptr || !node) {
        return false;
    }

    /* Check if ptr matches any of the panel frame buffers */
    for (uint8_t i = 0; i < node->cfg.frame_buffer_count; i++) {
        if (node->cfg.frame_buffers[i] == ptr) {
            return true;
        }
    }

    return false;
}

static const char *display_manager_interface_name(esp_lv_adapter_panel_interface_t interface)
{
    switch (interface) {
    case ESP_LV_ADAPTER_PANEL_IF_MIPI_DSI: return "MIPI_DSI";
    case ESP_LV_ADAPTER_PANEL_IF_RGB: return "RGB";
    case ESP_LV_ADAPTER_PANEL_IF_OTHER: return "OTHER";
    default: return "UNKNOWN";
    }
}

static const char *display_manager_tear_mode_name(esp_lv_adapter_tear_avoid_mode_t mode)
{
    switch (mode) {
    case ESP_LV_ADAPTER_TEAR_AVOID_MODE_NONE: return "NONE";
    case ESP_LV_ADAPTER_TEAR_AVOID_MODE_DOUBLE_FULL: return "DOUBLE_FULL";
    case ESP_LV_ADAPTER_TEAR_AVOID_MODE_TRIPLE_FULL: return "TRIPLE_FULL";
    case ESP_LV_ADAPTER_TEAR_AVOID_MODE_DOUBLE_DIRECT: return "DOUBLE_DIRECT";
    case ESP_LV_ADAPTER_TEAR_AVOID_MODE_TRIPLE_PARTIAL: return "TRIPLE_PARTIAL";
    case ESP_LV_ADAPTER_TEAR_AVOID_MODE_TE_SYNC: return "TE_SYNC";
    case ESP_LV_ADAPTER_TEAR_AVOID_MODE_DOUBLE_PARTIAL: return "DOUBLE_PARTIAL";
    default: return "UNKNOWN";
    }
}

static const char *display_manager_buffer_location(const void *buffer)
{
    if (!buffer) {
        return "none";
    }
    return esp_ptr_external_ram(buffer) ? "PSRAM" :
           esp_ptr_internal(buffer) ? "internal" : "other";
}

esp_err_t display_manager_dump_config(lv_display_t *disp)
{
    esp_lv_adapter_display_node_t *node = display_manager_find_node(disp);
    ESP_RETURN_ON_FALSE(node, ESP_ERR_NOT_FOUND, TAG, "Display not registered");
    const esp_lv_adapter_display_runtime_config_t *cfg = &node->cfg;
    const esp_lv_adapter_display_profile_t *profile = &cfg->base.profile;
#if LVGL_VERSION_MAJOR >= 9
    unsigned color_bits = lv_color_format_get_bpp(lv_display_get_color_format(disp));
    const char *render = disp->render_mode == LV_DISPLAY_RENDER_MODE_FULL ? "FULL" :
                         disp->render_mode == LV_DISPLAY_RENDER_MODE_DIRECT ? "DIRECT" : "PARTIAL";
    int32_t width = lv_display_get_horizontal_resolution(disp);
    int32_t height = lv_display_get_vertical_resolution(disp);
#else
    unsigned color_bits = LV_COLOR_DEPTH;
    const char *render = disp->driver->full_refresh ? "FULL" : disp->driver->direct_mode ? "DIRECT" : "PARTIAL";
    int32_t width = lv_disp_get_hor_res(disp);
    int32_t height = lv_disp_get_ver_res(disp);
#endif
    ESP_LOGI(TAG, "display %p: %s, panel_config=%ux%u, logical=%" PRId32 "x%" PRId32
             ", rotation=%d, color=%u bpp", disp, display_manager_interface_name(profile->interface),
             profile->hor_res, profile->ver_res, width, height, profile->rotation, color_bits);
    ESP_LOGI(TAG, "tear=%s, render=%s, panel_detached=%u, dummy_draw=%u",
             display_manager_tear_mode_name(cfg->base.tear_avoid_mode), render,
             cfg->panel_detached, cfg->dummy_draw_enabled);
    if (cfg->panel_detached) {
        ESP_LOGI(TAG, "Buffer details unavailable while panel is detached");
        return ESP_OK;
    }

    ESP_LOGI(TAG, "bound_panel_fbs=%u, payload_bytes_each=%zu",
             cfg->frame_buffer_count, cfg->frame_buffer_count ? cfg->frame_buffer_size : 0);
    for (uint8_t i = 0; i < cfg->frame_buffer_count; ++i) {
        ESP_LOGI(TAG, "panel_fb[%u]: %p (%s)", i, cfg->frame_buffers[i],
                 display_manager_buffer_location(cfg->frame_buffers[i]));
    }
    for (unsigned i = 0; i < 2; ++i) {
#if LVGL_VERSION_MAJOR >= 9
        const lv_draw_buf_t *buffer = i == 0 ? disp->buf_1 : disp->buf_2;
        if (buffer) {
            ESP_LOGI(TAG, "lvgl_draw[%u]: %p (%s), capacity_bytes=%" PRIu32
                     ", stride=%u, panel_shared=%u", i, buffer->data,
                     display_manager_buffer_location(buffer->data), buffer->data_size,
                     (unsigned)buffer->header.stride, display_manager_is_panel_frame_buffer(node, buffer->data));
        }
#else
        const lv_disp_draw_buf_t *draw = disp->driver->draw_buf;
        const void *buffer = i == 0 ? draw->buf1 : draw->buf2;
        if (buffer) {
            ESP_LOGI(TAG, "lvgl_draw[%u]: %p (%s), capacity_bytes=%zu, panel_shared=%u",
                     i, buffer, display_manager_buffer_location(buffer),
                     (size_t)draw->size * sizeof(lv_color_t), display_manager_is_panel_frame_buffer(node, buffer));
        }
#endif
    }
    if (cfg->base.tear_avoid_mode == ESP_LV_ADAPTER_TEAR_AVOID_MODE_TE_SYNC &&
            cfg->base.te_sync.pipeline == ESP_LV_ADAPTER_TE_PIPELINE_ASYNC_FULL) {
        ESP_LOGI(TAG, "TE async staging: %p (%s)", cfg->draw_buf_secondary,
                 display_manager_buffer_location(cfg->draw_buf_secondary));
    }
    return ESP_OK;
}

/**
 * @brief Free draw buffers if they were allocated by display manager
 *
 * Only frees buffers that were allocated via heap_caps_malloc or
 * heap_caps_aligned_alloc. Buffers obtained from panel frame buffers
 * (RGB/MIPI DSI) are not freed.
 *
 * @param node Display node
 */
static void display_manager_free_draw_buffers(esp_lv_adapter_display_node_t *node)
{
    if (!node) {
        return;
    }

    esp_lv_adapter_display_runtime_config_t *cfg = &node->cfg;

    /* Skip panel frame buffers and the private dummy buffer (freed in destroy_node). */
    if (cfg->draw_buf_primary &&
            cfg->draw_buf_primary != cfg->dummy_draw_buf_primary &&
            !display_manager_is_panel_frame_buffer(node, cfg->draw_buf_primary)) {
        free(cfg->draw_buf_primary);
        cfg->draw_buf_primary = NULL;
    }

    if (cfg->draw_buf_secondary &&
            cfg->draw_buf_secondary != cfg->dummy_draw_buf_primary &&
            !display_manager_is_panel_frame_buffer(node, cfg->draw_buf_secondary)) {
        free(cfg->draw_buf_secondary);
        cfg->draw_buf_secondary = NULL;
    }

}

/**
 * @brief Mark every panel frame buffer as needing a clear before reuse in dummy draw
 */
static void display_manager_dummy_draw_mark_all_framebuffers_dirty(esp_lv_adapter_display_node_t *node)
{
    if (!node || node->cfg.frame_buffer_count == 0) {
        return;
    }
    uint8_t mask = 0;
    for (uint8_t i = 0; i < node->cfg.frame_buffer_count && i < ESP_LV_ADAPTER_MAX_FRAME_BUFFERS; i++) {
        if (node->cfg.frame_buffers[i]) {
            mask |= (uint8_t)(1U << i);
        }
    }
    node->cfg.dummy_draw_fb_dirty_mask = mask;
}

/**
 * @brief Clear a panel frame buffer on its first acquisition in dummy draw mode
 */
static void display_manager_dummy_draw_clear_if_dirty(esp_lv_adapter_display_node_t *node, void *buf)
{
    if (!node || !buf || node->cfg.frame_buffer_size == 0) {
        return;
    }
    for (uint8_t i = 0; i < node->cfg.frame_buffer_count && i < ESP_LV_ADAPTER_MAX_FRAME_BUFFERS; i++) {
        if (node->cfg.frame_buffers[i] != buf) {
            continue;
        }
        if ((node->cfg.dummy_draw_fb_dirty_mask & (uint8_t)(1U << i)) == 0) {
            return;
        }
        memset(buf, 0, node->cfg.frame_buffer_size);
        display_cache_msync_framebuffer(buf, node->cfg.frame_buffer_size);
        node->cfg.dummy_draw_fb_dirty_mask &= (uint8_t)~(uint8_t)(1U << i);
        return;
    }
}

/**
 * @brief Check whether the LVGL draw buffers currently point at panel frame buffers
 */
static bool display_manager_draw_buffers_use_panel_framebuffers(const esp_lv_adapter_display_node_t *node)
{
    if (!node) {
        return false;
    }

    return display_manager_is_panel_frame_buffer(node, node->cfg.draw_buf_primary) ||
           display_manager_is_panel_frame_buffer(node, node->cfg.draw_buf_secondary);
}

/**
 * @brief Mark panel frame buffers for lazy clearing when entering dummy draw
 */
static esp_err_t display_manager_clear_panel_framebuffers(esp_lv_adapter_display_node_t *node)
{
    ESP_RETURN_ON_FALSE(node, ESP_ERR_INVALID_ARG, TAG, "Display node cannot be NULL");

    if (node->cfg.frame_buffer_count == 0 || node->cfg.frame_buffer_size == 0) {
        return ESP_OK;
    }

    /* Defer the memset to first acquisition so the scanned-out buffer is untouched. */
    display_manager_dummy_draw_mark_all_framebuffers_dirty(node);
    return ESP_OK;
}

/**
 * @brief Redirect LVGL rendering to a private buffer while dummy draw owns the panel FBs
 */
static esp_err_t display_manager_redirect_dummy_draw_buffer(esp_lv_adapter_display_node_t *node)
{
    ESP_RETURN_ON_FALSE(node && node->lv_disp, ESP_ERR_INVALID_ARG, TAG, "Invalid display node");

    esp_lv_adapter_display_runtime_config_t *cfg = &node->cfg;
    if (!display_manager_draw_buffers_use_panel_framebuffers(node)) {
        cfg->dummy_draw_redirected = false;
        return ESP_OK;
    }

    if (cfg->dummy_draw_redirected) {
        return ESP_OK;
    }

    if (!cfg->dummy_draw_buf_primary) {
#if LVGL_VERSION_MAJOR >= 9
        lv_color_format_t color_format = lv_display_get_color_format(node->lv_disp);
        /* LVGL binds buffers in the original orientation, even when matrix
         * rotation swaps the logical resolution reported to applications. */
        size_t draw_buf_pixels = node->lv_disp->hor_res;
        size_t draw_buf_bytes = lv_draw_buf_width_to_stride(draw_buf_pixels, color_format);
#else
        size_t draw_buf_pixels = lv_disp_get_hor_res(node->lv_disp);
        size_t draw_buf_bytes = draw_buf_pixels * sizeof(lv_color_t);
#endif
        ESP_RETURN_ON_FALSE(draw_buf_bytes > 0, ESP_ERR_INVALID_STATE, TAG, "Dummy draw buffer size invalid");

        void *buf = display_manager_alloc_draw_buffer(draw_buf_bytes, cfg->base.profile.use_psram, false);
        ESP_RETURN_ON_FALSE(buf, ESP_ERR_NO_MEM, TAG, "Failed to allocate dummy draw buffer");

        memset(buf, 0, draw_buf_bytes);
        cfg->dummy_draw_buf_primary = buf;
        cfg->dummy_draw_buf_pixels = draw_buf_pixels;
        cfg->dummy_draw_buf_bytes = draw_buf_bytes;
    }

    cfg->draw_buf_primary = cfg->dummy_draw_buf_primary;
    cfg->draw_buf_secondary = NULL;
    cfg->draw_buf_pixels = cfg->dummy_draw_buf_pixels;
    cfg->dummy_draw_redirected = true;

#if LVGL_VERSION_MAJOR >= 9
    lv_display_set_buffers(node->lv_disp,
                           cfg->draw_buf_primary,
                           NULL,
                           cfg->dummy_draw_buf_bytes,
                           LV_DISPLAY_RENDER_MODE_PARTIAL);
#else
    lv_disp_draw_buf_init(&node->draw_buf,
                          (lv_color_t *)cfg->draw_buf_primary,
                          NULL,
                          cfg->dummy_draw_buf_pixels);
    /* Match partial mode to the one-line buffer (active driver = disp->driver). */
    node->lv_disp->driver->full_refresh = 0;
    node->lv_disp->driver->direct_mode = 0;
#endif

    return ESP_OK;
}

esp_err_t display_manager_prepare_dummy_draw(lv_display_t *disp)
{
    ESP_RETURN_ON_FALSE(disp, ESP_ERR_INVALID_ARG, TAG, "Display handle cannot be NULL");

    esp_lv_adapter_display_node_t *node = display_manager_find_node(disp);
    ESP_RETURN_ON_FALSE(node, ESP_ERR_INVALID_ARG, TAG, "Display not registered");

    esp_err_t ret = display_manager_clear_panel_framebuffers(node);
    ESP_RETURN_ON_ERROR(ret, TAG, "Failed to clear panel framebuffers");

    ret = display_manager_redirect_dummy_draw_buffer(node);
    ESP_RETURN_ON_ERROR(ret, TAG, "Failed to redirect dummy draw buffer");

    return ESP_OK;
}

esp_err_t display_manager_restore_dummy_draw(lv_display_t *disp)
{
    ESP_RETURN_ON_FALSE(disp, ESP_ERR_INVALID_ARG, TAG, "Display handle cannot be NULL");

    esp_lv_adapter_display_node_t *node = display_manager_find_node(disp);
    ESP_RETURN_ON_FALSE(node, ESP_ERR_INVALID_ARG, TAG, "Display not registered");

    if (!node->cfg.dummy_draw_redirected) {
        return ESP_OK;
    }

    esp_err_t ret = display_manager_rebind_draw_buffers(disp);
    if (ret == ESP_OK) {
        node->cfg.dummy_draw_redirected = false;
    }
    return ret;
}

/**
 * @brief Destroy a single display node and free resources
 *
 * @param node Display node to destroy
 */
static void display_manager_destroy_node(esp_lv_adapter_display_node_t *node)
{
    if (!node) {
        return;
    }

    if (node->cfg.te_ctx) {
        esp_lv_adapter_te_sync_destroy(node->cfg.te_ctx);
        node->cfg.te_ctx = NULL;
    }

    if (node->cfg.mono_buf) {
        free(node->cfg.mono_buf);
        node->cfg.mono_buf = NULL;
    }

    /* Free the private dummy draw buffer (used while LVGL is redirected) */
    if (node->cfg.dummy_draw_buf_primary) {
        if (node->cfg.draw_buf_primary == node->cfg.dummy_draw_buf_primary) {
            node->cfg.draw_buf_primary = NULL;
        }
        if (node->cfg.draw_buf_secondary == node->cfg.dummy_draw_buf_primary) {
            node->cfg.draw_buf_secondary = NULL;
        }
        free(node->cfg.dummy_draw_buf_primary);
        node->cfg.dummy_draw_buf_primary = NULL;
        node->cfg.dummy_draw_buf_pixels = 0;
        node->cfg.dummy_draw_buf_bytes = 0;
        node->cfg.dummy_draw_redirected = false;
    }

    /* Destroy the bridge (hardware interface) */
    if (node->bridge && node->bridge->destroy) {
        node->bridge->destroy(node->bridge);
        node->bridge = NULL;
    }

    /* Delete the LVGL display object */
#if LVGL_VERSION_MAJOR >= 9
    if (node->lv_disp) {
        lv_display_set_user_data(node->lv_disp, NULL);
        lv_display_delete(node->lv_disp);
        node->lv_disp = NULL;
    }
#else
    if (node->lv_disp) {
        lv_disp_remove(node->lv_disp);
        node->lv_disp = NULL;
    }
    /* LVGL v8 removes the display but leaves its driver-owned draw context. */
    if (node->disp_drv.draw_ctx) {
        node->disp_drv.draw_ctx_deinit(&node->disp_drv, node->disp_drv.draw_ctx);
        lv_mem_free(node->disp_drv.draw_ctx);
        node->disp_drv.draw_ctx = NULL;
    }
#endif

    /* Free draw buffers if they were allocated by us */
    display_manager_free_draw_buffers(node);

    /* Free the node itself */
    free(node);
}

/**
 * @brief Unregister and destroy a single display
 */
esp_err_t display_manager_unregister(lv_display_t *disp)
{
    ESP_RETURN_ON_FALSE(disp, ESP_ERR_INVALID_ARG, TAG, "Display handle cannot be NULL");

    esp_lv_adapter_context_t *ctx = esp_lv_adapter_get_context();
    ESP_RETURN_ON_FALSE(ctx, ESP_ERR_INVALID_STATE, TAG, "Adapter context not available");
    ESP_RETURN_ON_FALSE(ctx->inited, ESP_ERR_INVALID_STATE, TAG, "Adapter not initialized");

    /* Find the node in the linked list */
    esp_lv_adapter_display_node_t **cursor = &ctx->display_list;
    esp_lv_adapter_display_node_t *node = NULL;

    while (*cursor) {
        if ((*cursor)->lv_disp == disp) {
            /* Found the node, remove it from the list */
            node = *cursor;
            *cursor = node->next;
            break;
        }
        cursor = &(*cursor)->next;
    }

    ESP_RETURN_ON_FALSE(node, ESP_ERR_NOT_FOUND, TAG, "Display not found in registered list");

    /* Destroy the node and free all resources */
    display_manager_destroy_node(node);

    ESP_LOGI(TAG, "Display unregistered successfully");
    return ESP_OK;
}

esp_err_t display_manager_set_area_rounder_cb(lv_display_t *disp,
                                              void (*rounder_cb)(lv_area_t *, void *),
                                              void *user_data)
{
    esp_lv_adapter_display_node_t *node = display_manager_find_node(disp);
    ESP_RETURN_ON_FALSE(node, ESP_ERR_NOT_FOUND, TAG, "Display not found");

    node->cfg.rounder_cb = rounder_cb;
    node->cfg.rounder_user_data = user_data;

    if (node->bridge && node->bridge->set_area_rounder) {
        node->bridge->set_area_rounder(node->bridge, rounder_cb, user_data);
    }

    return ESP_OK;
}

/**
 * @brief Clear and destroy all registered displays
 */
void display_manager_clear(void)
{
    esp_lv_adapter_context_t *ctx = esp_lv_adapter_get_context();
    if (!ctx) {
        return;
    }

    esp_lv_adapter_display_node_t *node = ctx->display_list;
    ctx->display_list = NULL;

    while (node) {
        esp_lv_adapter_display_node_t *next = node->next;
        display_manager_destroy_node(node);
        node = next;
    }
}

/**********************
 *   LVGL CALLBACKS
 **********************/

#if LVGL_VERSION_MAJOR >= 9

static void display_manager_invalidate_wake_cb(lv_event_t *e)
{
    (void)e;
    esp_lv_adapter_context_t *ctx = esp_lv_adapter_get_context();
    if (ctx && ctx->task && ctx->task != xTaskGetCurrentTaskHandle()) {
        xTaskNotifyGive(ctx->task);
    }
}

/**
 * @brief LVGL v9 flush callback
 */
static void display_manager_flush_cb_v9(lv_display_t *disp,
                                        const lv_area_t *area,
                                        uint8_t *color_map)
{
    esp_lv_adapter_display_node_t *node = lv_display_get_user_data(disp);
    if (!node) {
        display_manager_flush_ready(disp);
        return;
    }

    esp_lv_adapter_display_bridge_t *bridge = node->bridge;
    if (!bridge || !bridge->flush) {
        display_manager_flush_ready(disp);
        return;
    }

    bridge->flush(bridge, disp, area, color_map);
}
#else
/**
 * @brief LVGL v8 flush callback
 */
static void display_manager_flush_cb_v8(lv_disp_drv_t *drv,
                                        const lv_area_t *area,
                                        lv_color_t *color_map)
{
    esp_lv_adapter_display_node_t *node = (esp_lv_adapter_display_node_t *)drv->user_data;
    if (!node) {
        display_manager_flush_ready(drv);
        return;
    }

    esp_lv_adapter_display_bridge_t *bridge = node->bridge;
    if (!bridge || !bridge->flush) {
        display_manager_flush_ready(drv);
        return;
    }

    bridge->flush(bridge, drv, area, (uint8_t *)color_map);
}
#endif

/**********************
 *   INTERNAL NODE MANAGEMENT
 **********************/

#if ESP_LV_ADAPTER_ROTATE_IN_DRAW
static bool display_manager_rotates_in_draw(const esp_lv_adapter_display_config_t *pub)
{
    return pub->tear_avoid_mode == ESP_LV_ADAPTER_TEAR_AVOID_MODE_DOUBLE_DIRECT &&
           pub->profile.rotation != ESP_LV_ADAPTER_ROTATE_0 &&
           pub->profile.mono_layout == ESP_LV_ADAPTER_MONO_LAYOUT_NONE &&
           (pub->profile.interface == ESP_LV_ADAPTER_PANEL_IF_RGB ||
            pub->profile.interface == ESP_LV_ADAPTER_PANEL_IF_MIPI_DSI);
}

/* The adapter turns clockwise and LVGL counter-clockwise: the adapter's 90 is
 * LVGL's 270, as the PPA angles of the rotating flush paths already show. */
static lv_display_rotation_t display_manager_lvgl_rotation(esp_lv_adapter_rotation_t rotation)
{
    switch (rotation) {
    case ESP_LV_ADAPTER_ROTATE_90:
        return LV_DISPLAY_ROTATION_270;
    case ESP_LV_ADAPTER_ROTATE_180:
        return LV_DISPLAY_ROTATION_180;
    case ESP_LV_ADAPTER_ROTATE_270:
        return LV_DISPLAY_ROTATION_90;
    default:
        return LV_DISPLAY_ROTATION_0;
    }
}

/**
 * @brief Let LVGL draw the display in the panel's orientation
 *
 * LVGL hands each draw task a matrix for the rotation, and lv_draw_ortho draws
 * through it: widgets go through LVGL's software renderer into an upright tile
 * in internal RAM, and the tile is turned into the frame buffer (by the PPA
 * where there is one). The display itself keeps the panel's size; LVGL swaps
 * the logical resolution, and syncs the two buffers in the panel's
 * orientation (refr_sync_areas).
 */
#if CONFIG_ESP_LVGL_ADAPTER_ROTATE_IMAGE_CACHE_SIZE_KB > 0 || \
    (LV_DRAW_SW_DRAW_UNIT_CNT > 1 && LV_USE_OS != LV_OS_NONE && CONFIG_FREERTOS_NUMBER_OF_CORES > 1)
/* Cache state and the helper belong to LVGL's task. In particular, changing
 * the cache budget must not evict a buffer while another task draws it. */
static void display_manager_ortho_options_cb(void *arg)
{
    LV_UNUSED(arg);
#if CONFIG_ESP_LVGL_ADAPTER_ROTATE_IMAGE_CACHE_SIZE_KB > 0
    lv_draw_ortho_set_image_cache((size_t)CONFIG_ESP_LVGL_ADAPTER_ROTATE_IMAGE_CACHE_SIZE_KB * 1024);
    ESP_LOGI(TAG, "rotate in draw: %u KiB budget for immutable rotated images",
             CONFIG_ESP_LVGL_ADAPTER_ROTATE_IMAGE_CACHE_SIZE_KB);
#endif
#if LV_DRAW_SW_DRAW_UNIT_CNT > 1 && LV_USE_OS != LV_OS_NONE && CONFIG_FREERTOS_NUMBER_OF_CORES > 1
    if (lv_draw_ortho_set_cores(2)) {
        ESP_LOGI(TAG, "rotate in draw: tiles painted on both cores");
    } else {
        ESP_LOGW(TAG, "rotate in draw: the second core's task could not be started, one core paints");
    }
#endif
}
#endif

/**
 * @brief Take the third panel buffer of a display rotated in draw
 *
 * A rotated display is given three panel buffers
 * (esp_lv_adapter_get_required_frame_buffer_count()), and drawn in the panel's
 * orientation it uses all three: LVGL draws the next frame into the third
 * while the panel waits for its refresh to show this one. The rest of the
 * DOUBLE_DIRECT setup asks for two, and finds them among these. A panel made
 * with two still works, and each frame then waits for that refresh.
 */
static void display_manager_fetch_third_buffer(esp_lv_adapter_display_node_t *node, lv_color_format_t color_format)
{
    if (display_manager_fetch_panel_frame_buffers(node, 3, lv_color_format_get_size(color_format))) {
        return;
    }
    ESP_LOGW(TAG, "rotate in draw: the panel has two frame buffers, so each frame waits for its refresh;"
             " made with esp_lv_adapter_get_required_frame_buffer_count() it has three");
}

static void display_manager_setup_rotate_in_draw(lv_display_t *disp, esp_lv_adapter_rotation_t rotation)
{
    /* lv_deinit() deletes every draw unit, lv_draw_ortho's included, so the
     * unit is asked for again with each display: both calls do nothing while
     * it exists, and create it again after LVGL has been restarted. */
    lv_draw_ortho_init();
#if SOC_PPA_SUPPORTED
    esp_err_t err = lv_draw_ortho_ppa_init();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "rotate in draw: no PPA client (%s), the CPU turns the tiles", esp_err_to_name(err));
    }
#endif
#if CONFIG_ESP_LVGL_ADAPTER_ROTATE_IMAGE_CACHE_SIZE_KB > 0 || \
    (LV_DRAW_SW_DRAW_UNIT_CNT > 1 && LV_USE_OS != LV_OS_NONE && CONFIG_FREERTOS_NUMBER_OF_CORES > 1)
    /* LVGL was given more than one draw thread, which lv_draw_ortho replaces
     * on this display: it paints every other tile on the second core instead. */
    lv_async_call(display_manager_ortho_options_cb, NULL);
#endif
    lv_display_set_rotation(disp, display_manager_lvgl_rotation(rotation));
    lv_display_set_matrix_rotation(disp, true);
    ESP_LOGI(TAG, "rotation %d drawn in the panel's orientation", (int)rotation);
}
#endif

/**
 * @brief Initialize a display node with LVGL and bridge setup
 */
static bool display_manager_init_node(esp_lv_adapter_display_node_t *node)
{
    esp_lv_adapter_display_runtime_config_t *cfg = &node->cfg;
    const esp_lv_adapter_display_config_t *pub = &cfg->base;
    esp_lv_adapter_display_render_mode_t render_mode = display_manager_pick_render_mode(cfg);
    const bool mono_enabled = (pub->profile.mono_layout != ESP_LV_ADAPTER_MONO_LAYOUT_NONE);

    cfg->mono_layout = pub->profile.mono_layout;
    cfg->mono_buf = NULL;

#if ESP_LV_ADAPTER_ROTATE_IN_DRAW
    /* The panel pipeline below is then the unrotated DOUBLE_DIRECT one; LVGL is
     * given the rotation once the display exists. */
    const esp_lv_adapter_rotation_t draw_rotation =
        display_manager_rotates_in_draw(pub) ? pub->profile.rotation : ESP_LV_ADAPTER_ROTATE_0;
    if (draw_rotation != ESP_LV_ADAPTER_ROTATE_0) {
        cfg->base.profile.rotation = ESP_LV_ADAPTER_ROTATE_0;
    }
#endif

#if CONFIG_ESP_LVGL_ADAPTER_ENABLE_FPS_STATS
    /* Initialize FPS statistics */
    node->fps_stats.frame_count = 0;
    node->fps_stats.window_start_time = esp_timer_get_time();
    node->fps_stats.current_fps = 0;  /* Use integer to avoid FPU in ISR */
    node->fps_stats.enabled = false;  /* Disabled by default */
#endif

    if (pub->tear_avoid_mode == ESP_LV_ADAPTER_TEAR_AVOID_MODE_NONE && pub->profile.rotation != ESP_LV_ADAPTER_ROTATE_0 && pub->profile.interface != ESP_LV_ADAPTER_PANEL_IF_OTHER) {
        ESP_LOGE(TAG, "rotation not supported under TEAR_AVOID_MODE_NONE");
        return false;
    }

    const bool async_te_rotation = pub->tear_avoid_mode == ESP_LV_ADAPTER_TEAR_AVOID_MODE_TE_SYNC &&
                                   pub->te_sync.pipeline == ESP_LV_ADAPTER_TE_PIPELINE_ASYNC_FULL;
    if ((pub->tear_avoid_mode == ESP_LV_ADAPTER_TEAR_AVOID_MODE_NONE ||
            pub->tear_avoid_mode == ESP_LV_ADAPTER_TEAR_AVOID_MODE_TE_SYNC) &&
            pub->profile.rotation != ESP_LV_ADAPTER_ROTATE_0 &&
            pub->profile.interface == ESP_LV_ADAPTER_PANEL_IF_OTHER &&
            pub->profile.mono_layout == ESP_LV_ADAPTER_MONO_LAYOUT_NONE &&
            !async_te_rotation) {
        ESP_LOGW(TAG, "SPI rotation is not handled by adapter; use esp_lcd_panel_swap_xy/esp_lcd_panel_mirror in panel init");
    }

    if (async_te_rotation && pub->profile.rotation != ESP_LV_ADAPTER_ROTATE_0) {
        ESP_LOGI(TAG, "Async TE software rotation enabled: %d degrees", pub->profile.rotation);
    }

    if (pub->tear_avoid_mode == ESP_LV_ADAPTER_TEAR_AVOID_MODE_TE_SYNC) {
        if (pub->profile.interface != ESP_LV_ADAPTER_PANEL_IF_OTHER) {
            ESP_LOGE(TAG, "GPIO TE mode only supports panel interface OTHER");
            return false;
        }

        display_manager_configure_te_timing(cfg);
        if (esp_lv_adapter_te_sync_create(&pub->te_sync, cfg->te_intr_type, cfg->te_prefer_refresh_end, &cfg->te_ctx) != ESP_OK) {
            ESP_LOGE(TAG, "failed to initialize GPIO TE sync");
            return false;
        }
    }

    const bool swap_axes = display_manager_rotation_swaps_axes(&pub->profile);
    const uint16_t hor_res = swap_axes ? pub->profile.ver_res : pub->profile.hor_res;
    const uint16_t ver_res = swap_axes ? pub->profile.hor_res : pub->profile.ver_res;
#if LVGL_VERSION_MAJOR >= 9
    lv_display_t *disp = lv_display_create(hor_res, ver_res);
    if (!disp) {
        ESP_LOGE(TAG, "LVGL display creation failed");
        return false;
    }

    lv_color_format_t color_format = lv_display_get_color_format(disp);

    if (mono_enabled) {
        if (pub->profile.interface != ESP_LV_ADAPTER_PANEL_IF_OTHER) {
            ESP_LOGE(TAG, "monochrome requires panel interface OTHER");
            lv_display_delete(disp);
            return false;
        }
        if (color_format != LV_COLOR_FORMAT_I1) {
            ESP_LOGE(TAG, "monochrome requires LV_COLOR_FORMAT_I1 (current=%d)", (int)color_format);
            lv_display_delete(disp);
            return false;
        }
        if (pub->profile.mono_layout == ESP_LV_ADAPTER_MONO_LAYOUT_VTILED &&
                ((pub->profile.hor_res % 8U) != 0 || (pub->profile.ver_res % 8U) != 0)) {
            ESP_LOGW(TAG, "vtiled layout expects width/height multiple of 8");
        }
        cfg->draw_buf_pixels = (size_t)pub->profile.hor_res * pub->profile.ver_res;
        render_mode = ESP_LV_ADAPTER_DISPLAY_RENDER_MODE_FULL;
    } else if (color_format == LV_COLOR_FORMAT_I1) {
        ESP_LOGE(TAG, "LV_COLOR_FORMAT_I1 requires mono_layout configuration");
        lv_display_delete(disp);
        return false;
    }

#if ESP_LV_ADAPTER_ROTATE_IN_DRAW
    if (draw_rotation != ESP_LV_ADAPTER_ROTATE_0) {
        display_manager_fetch_third_buffer(node, color_format);
    }
#endif

    if (!display_manager_prepare_buffers(node, render_mode, color_format)) {
        lv_display_delete(disp);
        node->lv_disp = NULL;
        return false;
    }

    if (!display_manager_set_buffers_v9(node, disp, render_mode)) {
        lv_display_delete(disp);
        return false;
    }

    node->lv_disp = disp;
    cfg->lv_disp = disp;

#if ESP_LV_ADAPTER_ROTATE_IN_DRAW
    /* Object-style transforms need LVGL's bitmap-layer path: the ortho unit
     * only handles the display's signed-permutation matrix. Keep this local
     * to software DOUBLE_DIRECT RGB/DSI displays, including rotation zero;
     * other displays retain their matrix-capable backend's original path. */
    if (pub->tear_avoid_mode == ESP_LV_ADAPTER_TEAR_AVOID_MODE_DOUBLE_DIRECT &&
            pub->profile.mono_layout == ESP_LV_ADAPTER_MONO_LAYOUT_NONE &&
            (pub->profile.interface == ESP_LV_ADAPTER_PANEL_IF_RGB ||
             pub->profile.interface == ESP_LV_ADAPTER_PANEL_IF_MIPI_DSI)) {
        lv_display_set_software_object_transforms(disp, true);
    }
    if (draw_rotation != ESP_LV_ADAPTER_ROTATE_0) {
        display_manager_setup_rotate_in_draw(disp, draw_rotation);
    }
#endif

    if (mono_enabled && !display_manager_alloc_mono_buffer(cfg, &pub->profile)) {
        display_manager_free_draw_buffers(node);
        lv_display_delete(disp);
        node->lv_disp = NULL;
        return false;
    }

    /* Create display bridge based on LVGL version */
    esp_lv_adapter_display_bridge_t *bridge = esp_lv_adapter_display_bridge_v9_create(cfg);

    if (!bridge) {
        lv_display_delete(disp);
        node->lv_disp = NULL;
        return false;
    }

    node->bridge = bridge;
    if (node->bridge && node->bridge->set_dummy_draw) {
        node->bridge->set_dummy_draw(node->bridge, node->cfg.dummy_draw_enabled);
    }
    lv_display_set_user_data(disp, node);
    lv_display_set_flush_cb(disp, display_manager_flush_cb_v9);
    lv_display_add_event_cb(disp, display_manager_invalidate_wake_cb,
                            LV_EVENT_INVALIDATE_AREA, NULL);
#if ESP_LV_ADAPTER_ROTATE_IN_DRAW
    if (draw_rotation != ESP_LV_ADAPTER_ROTATE_0) {
        /* LVGL keeps its two draw buffers in step by copying, with the CPU, at
         * every refresh -- even one with nothing to draw, which then copies
         * what the next frame redraws anyway. lv_draw_ortho makes those copies
         * instead: only what the next frame does not draw, by the PPA. Taken
         * after the bridge, whose own LV_EVENT_RENDER_START handler brings
         * the third panel buffer up to date first. */
        if (lv_draw_ortho_take_sync(disp)) {
            ESP_LOGI(TAG, "rotate in draw: frame buffers kept in step by lv_draw_ortho");
        }
    }
#endif

#if CONFIG_SOC_PPA_SUPPORTED
    bool ppa_accel = pub->profile.enable_ppa_accel;
#if ESP_LV_ADAPTER_ROTATE_IN_DRAW
    if (ppa_accel && draw_rotation != ESP_LV_ADAPTER_ROTATE_0) {
        /* lv_draw_ortho already drives the PPA on this display: it turns every
         * tile and fills plain rectangles. The PPA blend handlers would run on
         * those same tiles, through LVGL's software renderer, and put two
         * drivers of the PPA under one refresh -- never run on a board, and an
         * LVGL PPA draw unit beside lv_draw_ortho was seen to stall the PPA on
         * an ESP32-P4. Not registering the display keeps the handlers off its
         * tasks; other displays keep their setting. */
        ESP_LOGW(TAG, "enable_ppa_accel is ignored on a display rotated in draw: lv_draw_ortho drives the PPA there");
        ppa_accel = false;
    }
#endif
    if (ppa_accel) {
        /* PPA acceleration assumes draw unit count is forced to 1 via configuration. */
        lvgl_port_ppa_v9_init(disp);
#if defined(LV_DRAW_SW_DRAW_UNIT_CNT) && (LV_DRAW_SW_DRAW_UNIT_CNT > 1)
        ESP_LOGW(TAG, "PPA acceleration requires LV_DRAW_SW_DRAW_UNIT_CNT == 1 (current=%d)",
                 LV_DRAW_SW_DRAW_UNIT_CNT);
#endif
    }
#endif
#else /* LVGL v8 */
    if (mono_enabled) {
        if (pub->profile.interface != ESP_LV_ADAPTER_PANEL_IF_OTHER) {
            ESP_LOGE(TAG, "monochrome requires panel interface OTHER");
            return false;
        }
        if (LV_COLOR_DEPTH != 1) {
            ESP_LOGE(TAG, "monochrome requires LV_COLOR_DEPTH=1");
            return false;
        }
        if (pub->profile.mono_layout == ESP_LV_ADAPTER_MONO_LAYOUT_VTILED &&
                ((pub->profile.hor_res % 8U) != 0 || (pub->profile.ver_res % 8U) != 0)) {
            ESP_LOGW(TAG, "vtiled layout expects width/height multiple of 8");
        }
        cfg->draw_buf_pixels = (size_t)hor_res * ver_res;
        render_mode = ESP_LV_ADAPTER_DISPLAY_RENDER_MODE_FULL;
    } else if (LV_COLOR_DEPTH == 1) {
        ESP_LOGE(TAG, "LV_COLOR_DEPTH=1 requires mono_layout configuration");
        return false;
    }

    size_t color_size = sizeof(lv_color_t);
    if (!display_manager_prepare_buffers(node, render_mode, color_size)) {
        return false;
    }

    lv_color_t *lvgl_secondary = (pub->tear_avoid_mode == ESP_LV_ADAPTER_TEAR_AVOID_MODE_TE_SYNC &&
                                  pub->te_sync.pipeline != ESP_LV_ADAPTER_TE_PIPELINE_SYNC_FULL) ?
                                 NULL : (lv_color_t *)cfg->draw_buf_secondary;
    lv_disp_draw_buf_init(&node->draw_buf,
                          (lv_color_t *)cfg->draw_buf_primary,
                          lvgl_secondary,
                          cfg->draw_buf_pixels);

    lv_disp_drv_init(&node->disp_drv);
    node->disp_drv.hor_res = hor_res;
    node->disp_drv.ver_res = ver_res;
    node->disp_drv.flush_cb = display_manager_flush_cb_v8;
    node->disp_drv.draw_buf = &node->draw_buf;
    node->disp_drv.user_data = node;

    if (render_mode == ESP_LV_ADAPTER_DISPLAY_RENDER_MODE_FULL) {
        node->disp_drv.full_refresh = 1;
    } else if (render_mode == ESP_LV_ADAPTER_DISPLAY_RENDER_MODE_DIRECT) {
        node->disp_drv.direct_mode = 1;
    }

    /* LVGL creates the draw context during registration, so install its PPA
     * callbacks before registering the driver. */
#if CONFIG_SOC_PPA_SUPPORTED
    if (pub->profile.enable_ppa_accel) {
        lvgl_port_ppa_v8_init(&node->disp_drv);
    }
#endif

    lv_disp_t *disp = lv_disp_drv_register(&node->disp_drv);
    if (!disp) {
        ESP_LOGE(TAG, "LVGL display registration failed");
        return false;
    }

    node->lv_disp = disp;
    cfg->lv_disp = disp;
    if (mono_enabled && !display_manager_alloc_mono_buffer(cfg, &pub->profile)) {
        return false;
    }
    if (node->bridge && node->bridge->set_dummy_draw) {
        node->bridge->set_dummy_draw(node->bridge, node->cfg.dummy_draw_enabled);
    }

    /* Create display bridge for LVGL v8 */
    esp_lv_adapter_display_bridge_t *bridge = esp_lv_adapter_display_bridge_v8_create(cfg);
    if (!bridge) {
        return false;
    }

    node->bridge = bridge;
#endif

    return true;
}

/**
 * @brief Find display node by LVGL display handle
 */
static IRAM_ATTR esp_lv_adapter_display_node_t *display_manager_find_node(lv_display_t *disp)
{
    esp_lv_adapter_context_t *ctx = esp_lv_adapter_get_context();
    esp_lv_adapter_display_node_t *node = ctx->display_list;
    while (node) {
        if (node->lv_disp == disp) {
            return node;
        }
        node = node->next;
    }
    return NULL;
}

/**********************
 *   BUFFER MANAGEMENT
 **********************/

/**
 * @brief Get PPA alignment requirement
 */
static size_t display_manager_ppa_alignment(void)
{
    /* Default PPA alignment requirement */
#define DEFAULT_PPA_ALIGNMENT  (128)  /* 128 bytes for cache line optimization */

    static size_t s_align = 0;
    if (s_align) {
        return s_align;
    }

#if CONFIG_SOC_PPA_SUPPORTED
    size_t align = 0;
    if (esp_cache_get_alignment(MALLOC_CAP_SPIRAM, &align) != ESP_OK || align == 0) {
        align = DEFAULT_PPA_ALIGNMENT;
    }
#else
    size_t align = DEFAULT_PPA_ALIGNMENT;
#endif

    s_align = align;
    return s_align;
}

/**
 * @brief Allocate a draw buffer with optional PPA alignment
 */
static void *display_manager_alloc_draw_buffer(size_t size, bool use_psram, bool dma_capable)
{
#if !SOC_PSRAM_DMA_CAPABLE
    (void)dma_capable;
#endif
    const bool enc_active = display_bridge_flash_encryption_active();
    size_t align = display_manager_ppa_alignment();
    size_t alloc_size = size;

    if (use_psram && enc_active) {
        size_t enc_align = display_bridge_dma2d_ext_mem_alignment();
        if (align < enc_align) {
            align = enc_align;
        }
        alloc_size = display_manager_align_up(size, align);
#if CONFIG_SPIRAM_ENC_EXEMPT
        uint32_t caps = MALLOC_CAP_SPIRAM_NO_ENC;
#if SOC_PSRAM_DMA_CAPABLE
        caps |= dma_capable ? MALLOC_CAP_DMA : 0;
#endif
        void *buf = heap_caps_aligned_alloc(align, alloc_size, caps);
        if (buf && esp_psram_ptr_is_no_enc(buf)) {
            return buf;
        }
        if (buf) {
            free(buf);
        }
#endif
    }

    uint32_t caps = use_psram ? MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT : MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
#if SOC_PSRAM_DMA_CAPABLE
    caps |= dma_capable ? MALLOC_CAP_DMA : 0;
#endif

    void *buf = NULL;
    if (align > 0) {
        buf = heap_caps_aligned_alloc(align, alloc_size, caps);
    }
    /* Encrypted PSRAM must not fall back after an aligned allocation fails. */
    if (!buf && (align == 0 || !use_psram || !enc_active)) {
        buf = heap_caps_malloc(size, caps);
    }
    if (!buf) {
        ESP_LOGE(TAG, "Draw buffer allocation failed: bytes=%zu, alignment=%zu, memory=%s, "
                 "caps=0x%" PRIx32 ", largest_free=%zu", alloc_size, align,
                 use_psram ? "PSRAM" : "internal", caps, heap_caps_get_largest_free_block(caps));
    }
    return buf;
}

static size_t display_manager_i1_stride_bytes(uint16_t hor_res)
{
    uint16_t aligned = (hor_res + 7U) & ~7U;
    return (size_t)aligned / 8U;
}

static size_t display_manager_i1_buffer_bytes(uint16_t hor_res, uint16_t ver_res, bool include_palette)
{
    size_t bytes = display_manager_i1_stride_bytes(hor_res) * (size_t)ver_res;
    if (include_palette) {
        bytes += 8U;
    }
    return bytes;
}

/**
 * @brief Allocate monochrome conversion buffer if needed
 *
 * @param cfg Configuration to update with allocated buffer
 * @param profile Display profile containing layout and resolution
 * @return true if allocation successful or not needed, false on failure
 */
static bool display_manager_alloc_mono_buffer(esp_lv_adapter_display_runtime_config_t *cfg,
                                              const esp_lv_adapter_display_profile_t *profile)
{
    /* Only allocate for VTILED or when rotation is enabled with HTILED */
    bool need_buffer = (profile->mono_layout == ESP_LV_ADAPTER_MONO_LAYOUT_VTILED ||
                        (profile->mono_layout == ESP_LV_ADAPTER_MONO_LAYOUT_HTILED &&
                         profile->rotation != ESP_LV_ADAPTER_ROTATE_0));

    if (!need_buffer) {
        cfg->mono_buf = NULL;
        return true;
    }

    size_t mono_bytes = display_manager_i1_buffer_bytes(profile->hor_res,
                                                        profile->ver_res,
                                                        false);
    cfg->mono_buf = display_manager_alloc_draw_buffer(mono_bytes, profile->use_psram, false);
    if (!cfg->mono_buf) {
        ESP_LOGE(TAG, "alloc monochrome buffer %zu bytes failed", mono_bytes);
        return false;
    }
    return true;
}

/**
 * @brief Prepare all required buffers for display operation
 */
static bool display_manager_use_panel_buffers(esp_lv_adapter_display_node_t *node,
                                              size_t full_pixels,
                                              uint8_t primary_idx,
                                              int secondary_idx)
{
    esp_lv_adapter_display_runtime_config_t *cfg = &node->cfg;

    if (cfg->frame_buffer_count <= primary_idx ||
            !cfg->frame_buffers[primary_idx]) {
        return false;
    }

    if (secondary_idx >= 0) {
        if (cfg->frame_buffer_count <= (uint8_t)secondary_idx ||
                !cfg->frame_buffers[secondary_idx]) {
            return false;
        }
    }

    cfg->draw_buf_pixels = full_pixels;

    if (cfg->base.profile.rotation != ESP_LV_ADAPTER_ROTATE_0) {
        if (cfg->frame_buffer_count <= 2 || !cfg->frame_buffers[0]) {
            return false;
        }
        cfg->draw_buf_primary = cfg->frame_buffers[0];
        cfg->draw_buf_secondary = NULL;
        return true;
    }

    cfg->draw_buf_primary = cfg->frame_buffers[primary_idx];
    cfg->draw_buf_secondary = (secondary_idx >= 0) ? cfg->frame_buffers[secondary_idx] : NULL;
    return true;
}

static bool display_manager_rebind_panel_draw_buffers(esp_lv_adapter_display_node_t *node)
{
    esp_lv_adapter_display_runtime_config_t *cfg = &node->cfg;
    esp_lv_adapter_display_profile_t *profile = &cfg->base.profile;

    if (!cfg->frame_buffer_count ||
            profile->interface == ESP_LV_ADAPTER_PANEL_IF_OTHER) {
        return true;
    }

    size_t full_pixels = (size_t)profile->hor_res * profile->ver_res;
    bool rebound = false;

    switch (cfg->base.tear_avoid_mode) {
    case ESP_LV_ADAPTER_TEAR_AVOID_MODE_DOUBLE_DIRECT:
    case ESP_LV_ADAPTER_TEAR_AVOID_MODE_DOUBLE_FULL:
        rebound = display_manager_use_panel_buffers(node, full_pixels, 1, 0);
        break;
    case ESP_LV_ADAPTER_TEAR_AVOID_MODE_TRIPLE_FULL:
        rebound = display_manager_use_panel_buffers(node, full_pixels, 1, 2);
        break;
    default:
        rebound = true; /* Modes that do not rely on panel buffers keep existing draw buffers */
        break;
    }

    return rebound;
}

/**
 * @brief Set up draw buffers and pipeline for tear-avoidance modes
 *
 * Handles the complete setup for all tear-avoidance modes in one place:
 * - DOUBLE_DIRECT/DOUBLE_FULL/TRIPLE_FULL: use panel frame buffers as draw buffers
 * - DOUBLE_PARTIAL/TRIPLE_PARTIAL: allocate a separate partial draw buffer
 * - All modes: allocate pipeline elements, populate empty_list, set disp_fb/draw_fb
 *
 * @param node     Display node (must have frame_buffers populated)
 * @param partial_stride Bytes per logical draw row in partial mode
 * @return true on success, false on failure
 */
static bool display_manager_setup_tear_buffers(esp_lv_adapter_display_node_t *node, size_t partial_stride)
{
    esp_lv_adapter_display_runtime_config_t *cfg = &node->cfg;
    esp_lv_adapter_display_config_t *pub = &cfg->base;
    esp_lv_adapter_display_profile_t *profile = &pub->profile;
    esp_lv_adapter_tear_avoid_mode_t mode = pub->tear_avoid_mode;

    switch (mode) {
    case ESP_LV_ADAPTER_TEAR_AVOID_MODE_DOUBLE_DIRECT:
    case ESP_LV_ADAPTER_TEAR_AVOID_MODE_DOUBLE_FULL: {
        size_t full_pixels = (size_t)profile->hor_res * profile->ver_res;
        if (!display_manager_use_panel_buffers(node, full_pixels, 1, 0)) {
            ESP_LOGW(TAG, "tear mode %s: panel buffers unavailable", display_manager_tear_mode_name(mode));
            return false;
        }
        break;
    }
    case ESP_LV_ADAPTER_TEAR_AVOID_MODE_TRIPLE_FULL: {
        size_t full_pixels = (size_t)profile->hor_res * profile->ver_res;
        if (!display_manager_use_panel_buffers(node, full_pixels, 1, 2)) {
            ESP_LOGW(TAG, "tear mode %s: panel buffers unavailable", display_manager_tear_mode_name(mode));
            return false;
        }
        break;
    }
    case ESP_LV_ADAPTER_TEAR_AVOID_MODE_DOUBLE_PARTIAL:
    case ESP_LV_ADAPTER_TEAR_AVOID_MODE_TRIPLE_PARTIAL: {
        int needed = (mode == ESP_LV_ADAPTER_TEAR_AVOID_MODE_TRIPLE_PARTIAL) ? 3 : 2;
        if (cfg->frame_buffer_count < needed) {
            ESP_LOGW(TAG, "%d frames needed, but only %d available", needed, cfg->frame_buffer_count);
            return false;
        }
        uint16_t effective_height = display_manager_effective_buffer_height(cfg);
        uint16_t width = display_manager_rotation_swaps_axes(profile) ? profile->ver_res : profile->hor_res;
        cfg->draw_buf_pixels = (size_t)width * effective_height;
        size_t buf_bytes = partial_stride * effective_height;
        void *buf = display_manager_alloc_draw_buffer(buf_bytes, false, false);
        if (!buf) {
            ESP_LOGE(TAG, "alloc partial draw buffer %zu bytes failed", buf_bytes);
            return false;
        }
        cfg->draw_buf_primary = buf;
        cfg->draw_buf_secondary = NULL;
        break;
    }
    default:
        return false;
    }

    ESP_LOGD(TAG, "tear buffers ready: fb_count=%d", cfg->frame_buffer_count);
    /* Pipeline and disp_fb/draw_fb are initialized in bridge create (v8/v9) */
    return true;
}

#if LVGL_VERSION_MAJOR >= 9
static bool display_manager_set_buffers_v9(esp_lv_adapter_display_node_t *node,
                                           lv_display_t *disp,
                                           esp_lv_adapter_display_render_mode_t mode)
{
    esp_lv_adapter_display_runtime_config_t *cfg = &node->cfg;
    lv_color_format_t color_format = lv_display_get_color_format(disp);
    size_t buf_bytes = display_manager_calc_draw_buf_bytes(&cfg->base.profile,
                                                           cfg->draw_buf_pixels,
                                                           color_format, mode);
    lv_display_render_mode_t lv_mode = mode == ESP_LV_ADAPTER_DISPLAY_RENDER_MODE_FULL ? LV_DISPLAY_RENDER_MODE_FULL :
                                       mode == ESP_LV_ADAPTER_DISPLAY_RENDER_MODE_DIRECT ? LV_DISPLAY_RENDER_MODE_DIRECT :
                                       LV_DISPLAY_RENDER_MODE_PARTIAL;
    void *secondary = (cfg->base.tear_avoid_mode == ESP_LV_ADAPTER_TEAR_AVOID_MODE_TE_SYNC &&
                       cfg->base.te_sync.pipeline != ESP_LV_ADAPTER_TE_PIPELINE_SYNC_FULL) ?
                      NULL : cfg->draw_buf_secondary;

    /* Panel framebuffers are packed, including the buffer used as a rotation source. */
    if (lv_mode != LV_DISPLAY_RENDER_MODE_PARTIAL &&
            display_manager_is_panel_frame_buffer(node, cfg->draw_buf_primary)) {
        /* The packed panel layout stays native after matrix rotation. This
         * helper is also called when buffers are rebound after dummy draw. */
        uint32_t width = disp->hor_res;
        uint32_t stride = width * lv_color_format_get_size(color_format);
#if LV_VERSION_CHECK(9, 3, 0)
        lv_display_set_buffers_with_stride(disp, cfg->draw_buf_primary, secondary,
                                           buf_bytes, stride, lv_mode);
#elif LV_VERSION_CHECK(9, 2, 0)
        /* LVGL 9.2 preserves an explicit stride, but has no raw-buffer helper yet. */
        if (lv_draw_buf_init(&disp->_static_buf1, width, disp->ver_res,
                             color_format, stride, cfg->draw_buf_primary, buf_bytes) != LV_RESULT_OK ||
                (secondary && lv_draw_buf_init(&disp->_static_buf2, width, disp->ver_res,
                                               color_format, stride, secondary, buf_bytes) != LV_RESULT_OK)) {
            ESP_LOGE(TAG, "Failed to initialize packed draw buffers");
            return false;
        }
        lv_display_set_draw_buffers(disp, &disp->_static_buf1, secondary ? &disp->_static_buf2 : NULL);
        lv_display_set_render_mode(disp, lv_mode);
#else
        /* LVGL 9.0/9.1 recomputes the stride while rendering FULL/DIRECT buffers. */
        if (stride != lv_draw_buf_width_to_stride(width, color_format)) {
            ESP_LOGE(TAG, "Packed panel buffers with stride padding require LVGL >= 9.2");
            return false;
        }
        lv_display_set_buffers(disp, cfg->draw_buf_primary, secondary, buf_bytes, lv_mode);
#endif
    } else {
        lv_display_set_buffers(disp, cfg->draw_buf_primary, secondary, buf_bytes, lv_mode);
    }
    return true;
}

static size_t display_manager_calc_draw_buf_bytes(const esp_lv_adapter_display_profile_t *profile,
                                                  size_t draw_buf_pixels,
                                                  lv_color_format_t color_format,
                                                  esp_lv_adapter_display_render_mode_t mode)
{
    if (color_format == LV_COLOR_FORMAT_I1) {
        size_t height = 0;
        if (profile->hor_res) {
            height = draw_buf_pixels / profile->hor_res;
            if (draw_buf_pixels % profile->hor_res) {
                ESP_LOGW(TAG, "I1 buffer pixels not aligned to width, rounding height");
                height += 1;
            }
        }
        if (height == 0) {
            height = profile->ver_res;
        }
        return display_manager_i1_buffer_bytes(profile->hor_res, (uint16_t)height, true);
    }

    if (mode == ESP_LV_ADAPTER_DISPLAY_RENDER_MODE_PARTIAL) {
        uint16_t width = display_manager_rotation_swaps_axes(profile) ? profile->ver_res : profile->hor_res;
        return lv_draw_buf_width_to_stride(width, color_format) * (draw_buf_pixels / width);
    }

    size_t bpp = lv_color_format_get_bpp(color_format);
    return (draw_buf_pixels * bpp + 7U) / 8U;
}

static bool display_manager_prepare_buffers(esp_lv_adapter_display_node_t *node,
                                            esp_lv_adapter_display_render_mode_t mode,
                                            lv_color_format_t color_format)
{
    esp_lv_adapter_display_runtime_config_t *cfg = &node->cfg;
    esp_lv_adapter_display_config_t *pub = &cfg->base;
    esp_lv_adapter_display_profile_t *profile = &pub->profile;

    if (!profile->hor_res || !profile->ver_res) {
        ESP_LOGE(TAG, "invalid resolution %ux%u", profile->hor_res, profile->ver_res);
        return false;
    }

    size_t color_size = lv_color_format_get_size(color_format); /* Used for panel FB fetch */
    uint8_t required_frames = display_manager_required_frame_buffer_count(pub->tear_avoid_mode, pub->profile.rotation);
    /* For interfaces that manage their own frame timing (SPI/I2C) or GPIO TE mode, skip panel FB fetch */
    if ((pub->profile.interface == ESP_LV_ADAPTER_PANEL_IF_OTHER && pub->tear_avoid_mode == ESP_LV_ADAPTER_TEAR_AVOID_MODE_NONE) ||
            pub->tear_avoid_mode == ESP_LV_ADAPTER_TEAR_AVOID_MODE_TE_SYNC) {
        required_frames = 0;
    }
    bool have_panel_fb = false;
    if (required_frames) {
        have_panel_fb = display_manager_fetch_panel_frame_buffers(node, required_frames, color_size);
    }

    /* Scanout tear avoidance cannot fall back to an uninitialized pipeline. */
    if ((profile->interface == ESP_LV_ADAPTER_PANEL_IF_RGB ||
            profile->interface == ESP_LV_ADAPTER_PANEL_IF_MIPI_DSI) &&
            pub->tear_avoid_mode != ESP_LV_ADAPTER_TEAR_AVOID_MODE_NONE &&
            pub->tear_avoid_mode != ESP_LV_ADAPTER_TEAR_AVOID_MODE_TE_SYNC) {
        uint16_t width = display_manager_rotation_swaps_axes(profile) ? profile->ver_res : profile->hor_res;
        if (have_panel_fb && display_manager_setup_tear_buffers(node, lv_draw_buf_width_to_stride(width, color_format))) {
            return true;
        }
        ESP_LOGE(TAG, "panel framebuffer setup failed for tear mode %s",
                 display_manager_tear_mode_name(pub->tear_avoid_mode));
        return false;
    }

    /* Allocate buffers manually */
    uint8_t buffer_count = display_manager_required_buffer_count(cfg, mode);

    if (cfg->base.tear_avoid_mode == ESP_LV_ADAPTER_TEAR_AVOID_MODE_NONE && profile->require_double_buffer) {
        if (buffer_count < 2) {
            buffer_count = 2;
        }
    }

    if (!cfg->draw_buf_pixels) {
        cfg->draw_buf_pixels = display_manager_default_buffer_pixels(cfg, mode);
    }

    size_t buf_bytes = display_manager_calc_draw_buf_bytes(profile, cfg->draw_buf_pixels, color_format, mode);
    if (!buf_bytes) {
        ESP_LOGE(TAG, "draw buffer size invalid (pixels=%zu format=%d)", cfg->draw_buf_pixels, (int)color_format);
        return false;
    }

    bool need_secondary = buffer_count >= 2;
    bool use_psram = profile->use_psram;

    if (!cfg->draw_buf_primary) {
        void *buf = display_manager_alloc_draw_buffer(buf_bytes, use_psram, false);
        if (!buf) {
            ESP_LOGE(TAG, "alloc primary buffer %zu bytes failed", buf_bytes);
            return false;
        }
        cfg->draw_buf_primary = buf;
    }

    if (need_secondary && !cfg->draw_buf_secondary) {
        const bool dma_shadow = pub->tear_avoid_mode == ESP_LV_ADAPTER_TEAR_AVOID_MODE_TE_SYNC &&
                                pub->te_sync.pipeline == ESP_LV_ADAPTER_TE_PIPELINE_ASYNC_FULL;
        void *buf = display_manager_alloc_draw_buffer(buf_bytes, use_psram, dma_shadow);
        if (!buf) {
            ESP_LOGE(TAG, "alloc secondary buffer %zu bytes failed", buf_bytes);
            cfg->draw_buf_secondary = NULL;
            return false;
        }
        cfg->draw_buf_secondary = buf;
    } else {
        if (!need_secondary && cfg->draw_buf_secondary) {
            ESP_LOGW(TAG, "secondary buffer provided but not required by mode");
        }
        cfg->draw_buf_secondary = NULL;
    }

    return true;
}
#else

static bool display_manager_prepare_buffers(esp_lv_adapter_display_node_t *node,
                                            esp_lv_adapter_display_render_mode_t mode,
                                            size_t color_size)
{
    esp_lv_adapter_display_runtime_config_t *cfg = &node->cfg;
    esp_lv_adapter_display_config_t *pub = &cfg->base;
    esp_lv_adapter_display_profile_t *profile = &pub->profile;

    if (!profile->hor_res || !profile->ver_res) {
        ESP_LOGE(TAG, "invalid resolution %ux%u", profile->hor_res, profile->ver_res);
        return false;
    }

    uint8_t required_frames = display_manager_required_frame_buffer_count(pub->tear_avoid_mode, pub->profile.rotation);
    /* For interfaces that manage their own frame timing (SPI/I2C) or GPIO TE mode, skip panel FB fetch */
    if ((pub->profile.interface == ESP_LV_ADAPTER_PANEL_IF_OTHER && pub->tear_avoid_mode == ESP_LV_ADAPTER_TEAR_AVOID_MODE_NONE) ||
            pub->tear_avoid_mode == ESP_LV_ADAPTER_TEAR_AVOID_MODE_TE_SYNC) {
        required_frames = 0;
    }
    bool have_panel_fb = false;
    if (required_frames) {
        have_panel_fb = display_manager_fetch_panel_frame_buffers(node, required_frames, color_size);
    }

    /* Scanout tear avoidance cannot fall back to an uninitialized pipeline. */
    if ((profile->interface == ESP_LV_ADAPTER_PANEL_IF_RGB ||
            profile->interface == ESP_LV_ADAPTER_PANEL_IF_MIPI_DSI) &&
            pub->tear_avoid_mode != ESP_LV_ADAPTER_TEAR_AVOID_MODE_NONE &&
            pub->tear_avoid_mode != ESP_LV_ADAPTER_TEAR_AVOID_MODE_TE_SYNC) {
        uint16_t width = display_manager_rotation_swaps_axes(profile) ? profile->ver_res : profile->hor_res;
        if (have_panel_fb && display_manager_setup_tear_buffers(node, (size_t)width * color_size)) {
            return true;
        }
        ESP_LOGE(TAG, "panel framebuffer setup failed for tear mode %s",
                 display_manager_tear_mode_name(pub->tear_avoid_mode));
        return false;
    }

    /* Allocate buffers manually */
    uint8_t buffer_count = display_manager_required_buffer_count(cfg, mode);

    if (cfg->base.tear_avoid_mode == ESP_LV_ADAPTER_TEAR_AVOID_MODE_NONE && profile->require_double_buffer) {
        if (buffer_count < 2) {
            buffer_count = 2;
        }
    }

    if (!cfg->draw_buf_pixels) {
        cfg->draw_buf_pixels = display_manager_default_buffer_pixels(cfg, mode);
    }

    size_t buf_bytes = cfg->draw_buf_pixels * color_size;
    if (!buf_bytes) {
        ESP_LOGE(TAG, "draw buffer size invalid (pixels=%zu color_size=%zu)", cfg->draw_buf_pixels, color_size);
        return false;
    }

    bool need_secondary = buffer_count >= 2;

    bool use_psram = profile->use_psram;

    if (!cfg->draw_buf_primary) {
        void *buf = display_manager_alloc_draw_buffer(buf_bytes, use_psram, false);
        if (!buf) {
            ESP_LOGE(TAG, "alloc primary buffer %zu bytes failed", buf_bytes);
            return false;
        }
        cfg->draw_buf_primary = buf;
    }

    if (need_secondary && !cfg->draw_buf_secondary) {
        const bool dma_shadow = pub->tear_avoid_mode == ESP_LV_ADAPTER_TEAR_AVOID_MODE_TE_SYNC &&
                                pub->te_sync.pipeline == ESP_LV_ADAPTER_TE_PIPELINE_ASYNC_FULL;
        void *buf = display_manager_alloc_draw_buffer(buf_bytes, use_psram, dma_shadow);
        if (!buf) {
            ESP_LOGE(TAG, "alloc secondary buffer %zu bytes failed", buf_bytes);
            cfg->draw_buf_secondary = NULL;
            return false;
        }
        cfg->draw_buf_secondary = buf;
    } else {
        if (!need_secondary && cfg->draw_buf_secondary) {
            ESP_LOGW(TAG, "secondary buffer provided but not required by mode");
        }
        cfg->draw_buf_secondary = NULL;
    }

    return true;
}
#endif

/**********************
 *   FRAME BUFFER HELPERS
 **********************/

/**
 * @brief Fetch frame buffers from LCD panel driver
 */
static bool display_manager_fetch_panel_frame_buffers(esp_lv_adapter_display_node_t *node,
                                                      uint8_t required,
                                                      size_t color_size)
{
    if (!node || !node->cfg.base.panel || !required) {
        return false;
    }

    if (node->cfg.frame_buffer_count >= required && node->cfg.frame_buffers[0]) {
        return true;
    }

    void *fb0 = NULL;
    void *fb1 = NULL;
    void *fb2 = NULL;
    esp_err_t err = ESP_ERR_NOT_SUPPORTED;

    esp_lv_adapter_panel_interface_t panel_if = node->cfg.base.profile.interface;

    switch (panel_if) {
    case ESP_LV_ADAPTER_PANEL_IF_RGB:
#if SOC_LCDCAM_RGB_LCD_SUPPORTED
        if (required == 1) {
            err = esp_lcd_rgb_panel_get_frame_buffer(node->cfg.base.panel, 1, &fb0);
        } else if (required == 2) {
            err = esp_lcd_rgb_panel_get_frame_buffer(node->cfg.base.panel, 2, &fb0, &fb1);
        } else if (required >= 3) {
            err = esp_lcd_rgb_panel_get_frame_buffer(node->cfg.base.panel, 3, &fb0, &fb1, &fb2);
        }
#endif
        break;
    case ESP_LV_ADAPTER_PANEL_IF_MIPI_DSI:
#if SOC_MIPI_DSI_SUPPORTED
        if (required == 1) {
            err = esp_lcd_dpi_panel_get_frame_buffer(node->cfg.base.panel, 1, &fb0);
        } else if (required == 2) {
            err = esp_lcd_dpi_panel_get_frame_buffer(node->cfg.base.panel, 2, &fb0, &fb1);
        } else if (required >= 3) {
            err = esp_lcd_dpi_panel_get_frame_buffer(node->cfg.base.panel, 3, &fb0, &fb1, &fb2);
        }
#endif
        break;
    case ESP_LV_ADAPTER_PANEL_IF_OTHER:
    default:
        /* Interfaces like SPI/QSPI/I80 keep their frame buffers inside the panel.
         * Skip the request silently to avoid confusing warnings. */
        return false;
    }

    if (err != ESP_OK) {
        ESP_LOGW(TAG, "%s panel frame buffer request failed: %s; requested=%u, check panel num_fbs",
                 display_manager_interface_name(panel_if), esp_err_to_name(err), required);
        return false;
    }

    node->cfg.frame_buffers[0] = fb0;
    node->cfg.frame_buffers[1] = fb1;
    node->cfg.frame_buffers[2] = fb2;
    node->cfg.frame_buffer_count = required;
    node->cfg.frame_buffer_size = (size_t)node->cfg.base.profile.hor_res * node->cfg.base.profile.ver_res * color_size;
    return true;
}

/**
 * @brief Calculate number of draw buffers required
 */
static uint8_t display_manager_required_buffer_count(const esp_lv_adapter_display_runtime_config_t *cfg,
                                                     esp_lv_adapter_display_render_mode_t mode)
{
    switch (cfg->base.tear_avoid_mode) {
    case ESP_LV_ADAPTER_TEAR_AVOID_MODE_TRIPLE_FULL:
        return 2;
    case ESP_LV_ADAPTER_TEAR_AVOID_MODE_TRIPLE_PARTIAL:
    case ESP_LV_ADAPTER_TEAR_AVOID_MODE_DOUBLE_PARTIAL:
        return 1;
    case ESP_LV_ADAPTER_TEAR_AVOID_MODE_DOUBLE_FULL:
    case ESP_LV_ADAPTER_TEAR_AVOID_MODE_DOUBLE_DIRECT:
        return 2;
    case ESP_LV_ADAPTER_TEAR_AVOID_MODE_TE_SYNC:
        return cfg->base.te_sync.pipeline != ESP_LV_ADAPTER_TE_PIPELINE_SYNC_FULL ? 2 : 1;
    default:
        break;
    }

    if (mode == ESP_LV_ADAPTER_DISPLAY_RENDER_MODE_FULL || mode == ESP_LV_ADAPTER_DISPLAY_RENDER_MODE_DIRECT) {
        return 2;
    }
    return 1;
}

/**
 * @brief Calculate number of panel frame buffers required
 *
 * This function is also exposed as a public API (esp_lv_adapter_get_required_frame_buffer_count)
 * for users to query the required buffer count before hardware initialization.
 *
 */
uint8_t display_manager_required_frame_buffer_count(esp_lv_adapter_tear_avoid_mode_t tear_avoid_mode,
                                                    esp_lv_adapter_rotation_t rotation)
{
    if (tear_avoid_mode == ESP_LV_ADAPTER_TEAR_AVOID_MODE_TE_SYNC) {
        return 1;
    }

    /* Any non-zero rotation requires 3 buffers for rotation processing.
     * DOUBLE_PARTIAL has its own drawing buffers and is out of scope here.
     */
    if (rotation != ESP_LV_ADAPTER_ROTATE_0
            && tear_avoid_mode != ESP_LV_ADAPTER_TEAR_AVOID_MODE_DOUBLE_PARTIAL) {
        return 3;
    }

    /* Determine buffer count based on tearing mode */
    switch (tear_avoid_mode) {
    case ESP_LV_ADAPTER_TEAR_AVOID_MODE_TRIPLE_FULL:
    case ESP_LV_ADAPTER_TEAR_AVOID_MODE_TRIPLE_PARTIAL:
        return 3;
    case ESP_LV_ADAPTER_TEAR_AVOID_MODE_DOUBLE_FULL:
    case ESP_LV_ADAPTER_TEAR_AVOID_MODE_DOUBLE_DIRECT:
    case ESP_LV_ADAPTER_TEAR_AVOID_MODE_DOUBLE_PARTIAL:
        return 2;
    case ESP_LV_ADAPTER_TEAR_AVOID_MODE_NONE:
        /* Return 1 for RGB/MIPI DSI hardware minimum requirement */
        return 1;
    default:
        return 1;
    }
}

/**
 * @brief Calculate default buffer size in pixels
 */
static size_t display_manager_default_buffer_pixels(const esp_lv_adapter_display_runtime_config_t *cfg,
                                                    esp_lv_adapter_display_render_mode_t mode)
{
    const esp_lv_adapter_display_profile_t *profile = &cfg->base.profile;

    size_t full_pixels = (size_t)profile->hor_res * profile->ver_res;
    if (mode == ESP_LV_ADAPTER_DISPLAY_RENDER_MODE_FULL ||
            mode == ESP_LV_ADAPTER_DISPLAY_RENDER_MODE_DIRECT) {
        return full_pixels;
    }

    uint16_t effective_height = display_manager_effective_buffer_height(cfg);

    uint16_t width = display_manager_rotation_swaps_axes(profile) ? profile->ver_res : profile->hor_res;
    size_t line_pixels = (size_t)width * effective_height;
    if (!line_pixels) {
        line_pixels = full_pixels ? full_pixels : 1;
    }
    return line_pixels;
}

/**
 * @brief Calculate effective buffer height for partial mode
 */
static uint16_t display_manager_effective_buffer_height(const esp_lv_adapter_display_runtime_config_t *cfg)
{
    /* Default buffer height divisor: 10% of screen height for partial updates */
#define DEFAULT_BUFFER_HEIGHT_DIVISOR  (10)  /* Use 1/10 of vertical resolution */
#define MINIMUM_BUFFER_HEIGHT          (1)   /* Minimum buffer height in pixels */

    const esp_lv_adapter_display_profile_t *profile = &cfg->base.profile;

    uint16_t logical_height = display_manager_rotation_swaps_axes(profile) ? profile->hor_res : profile->ver_res;
    uint16_t height = profile->buffer_height;
    if (!height || height > logical_height) {
        /* Default to 10% of screen height for reasonable memory/performance balance */
        height = logical_height / DEFAULT_BUFFER_HEIGHT_DIVISOR;
        if (!height) {
            height = logical_height ? logical_height : MINIMUM_BUFFER_HEIGHT;
        }
    }
    return height;
}

static void display_manager_configure_te_timing(esp_lv_adapter_display_runtime_config_t *cfg)
{
    if (!cfg) {
        return;
    }

    esp_lv_adapter_te_sync_config_t *te_cfg = &cfg->base.te_sync;

    if (te_cfg->bounce_buffer_enabled && !te_cfg->bounce_buffer_rows) {
        te_cfg->bounce_buffer_rows = ESP_LV_ADAPTER_TE_BOUNCE_BUFFER_ROWS_DEFAULT;
    }

    cfg->te_intr_type = GPIO_INTR_DISABLE;
    cfg->te_prefer_refresh_end = false;

    /* Check if TE is enabled (gpio_num >= 0) */
    if (!esp_lv_adapter_te_sync_is_enabled(te_cfg)) {
        return;
    }

    bool manual_intr = (te_cfg->intr_type == GPIO_INTR_POSEDGE || te_cfg->intr_type == GPIO_INTR_NEGEDGE);
    if (manual_intr) {
        cfg->te_intr_type = te_cfg->intr_type;
        ESP_LOGI(TAG, "GPIO TE: manual config gpio=%d, edge=%d",
                 te_cfg->gpio_num, cfg->te_intr_type);
        return;
    }

    if (te_cfg->time_tvdl_ms == 0) {
        te_cfg->time_tvdl_ms = ESP_LV_ADAPTER_TE_TVDL_DEFAULT_MS;
    }
    if (te_cfg->time_tvdh_ms == 0) {
        te_cfg->time_tvdh_ms = ESP_LV_ADAPTER_TE_TVDH_DEFAULT_MS;
    }

    if (te_cfg->bus_freq_hz == 0 || cfg->base.profile.hor_res == 0 || cfg->base.profile.ver_res == 0) {
        ESP_LOGW(TAG, "TE timing parameters incomplete (bus=%" PRIu32 ", res=%ux%u, bpp=%u, data_lines=%u)",
                 te_cfg->bus_freq_hz, cfg->base.profile.hor_res, cfg->base.profile.ver_res,
                 te_cfg->bits_per_pixel, te_cfg->data_lines);
        return;
    }

    uint32_t data_lines = te_cfg->data_lines ? te_cfg->data_lines : ESP_LV_ADAPTER_TE_DATA_LINES_DEFAULT;
    uint32_t bits_per_pixel = te_cfg->bits_per_pixel ? te_cfg->bits_per_pixel : ESP_LV_ADAPTER_TE_BITS_PER_PIXEL_DEFAULT;

    uint64_t pixels = (uint64_t)cfg->base.profile.hor_res * cfg->base.profile.ver_res;
    uint64_t transfer_bits = pixels * bits_per_pixel;
    uint64_t bus_bits_per_sec = (uint64_t)te_cfg->bus_freq_hz * data_lines;

    if (bus_bits_per_sec == 0) {
        ESP_LOGW(TAG, "TE auto timing bus bits per second is zero");
        return;
    }

    uint64_t transfer_us = (transfer_bits * 1000000ULL + bus_bits_per_sec - 1ULL) / bus_bits_per_sec;
    /* Datasheet Tvdl defines how long the panel reads from frame memory. Use it as the safe window. */
    uint64_t window_us = (uint64_t)te_cfg->time_tvdl_ms * 1000ULL;
    if (window_us == 0) {
        window_us = (uint64_t)ESP_LV_ADAPTER_TE_TVDL_DEFAULT_MS * 1000ULL;
    }

    /* Calculate how many TE periods needed for transmission */
    uint32_t periods_needed = (uint32_t)((transfer_us + window_us - 1ULL) / window_us);
    if (periods_needed == 0) {
        periods_needed = 1;
    }

    cfg->te_prefer_refresh_end = (periods_needed > 1);

    ESP_LOGI(TAG, "GPIO TE: transfer=%llu us, Tvdl=%u ms, periods=%u, prefer %s of VBlank (auto detect)",
             transfer_us, te_cfg->time_tvdl_ms, periods_needed,
             cfg->te_prefer_refresh_end ? "end" : "start");
}

/**********************
 *   VALIDATION & CONFIGURATION
 **********************/

/**
 * @brief Validate tearing mode is compatible with panel interface
 */
static bool display_manager_validate_tearing_mode(const esp_lv_adapter_display_config_t *cfg)
{
    if (!cfg) {
        return false;
    }

    esp_lv_adapter_tear_avoid_mode_t mode = cfg->tear_avoid_mode;
    bool te_gpio_enabled = esp_lv_adapter_te_sync_is_enabled(&cfg->te_sync);
    bool mono_enabled = (cfg->profile.mono_layout != ESP_LV_ADAPTER_MONO_LAYOUT_NONE);

    if (cfg->te_sync.pipeline != ESP_LV_ADAPTER_TE_PIPELINE_SYNC_FULL &&
            cfg->te_sync.pipeline != ESP_LV_ADAPTER_TE_PIPELINE_ASYNC_FULL) {
        ESP_LOGE(TAG, "invalid TE pipeline %d", cfg->te_sync.pipeline);
        return false;
    }

    if (cfg->te_sync.pipeline != ESP_LV_ADAPTER_TE_PIPELINE_SYNC_FULL &&
            mode != ESP_LV_ADAPTER_TEAR_AVOID_MODE_TE_SYNC) {
        ESP_LOGE(TAG, "asynchronous TE pipeline requires TE_SYNC mode");
        return false;
    }

    if (cfg->te_sync.pipeline != ESP_LV_ADAPTER_TE_PIPELINE_SYNC_FULL && mono_enabled) {
        ESP_LOGE(TAG, "asynchronous TE pipeline does not support monochrome displays");
        return false;
    }

    if (mono_enabled) {
        if (cfg->profile.interface != ESP_LV_ADAPTER_PANEL_IF_OTHER) {
            ESP_LOGE(TAG, "monochrome requires panel interface OTHER");
            return false;
        }
        if (mode != ESP_LV_ADAPTER_TEAR_AVOID_MODE_NONE &&
                mode != ESP_LV_ADAPTER_TEAR_AVOID_MODE_TE_SYNC) {
            ESP_LOGE(TAG, "monochrome supports tear mode NONE or TE_SYNC only");
            return false;
        }
    }

    switch (cfg->profile.interface) {
    case ESP_LV_ADAPTER_PANEL_IF_RGB:
    case ESP_LV_ADAPTER_PANEL_IF_MIPI_DSI:
        if (mode == ESP_LV_ADAPTER_TEAR_AVOID_MODE_NONE ||
                mode == ESP_LV_ADAPTER_TEAR_AVOID_MODE_DOUBLE_FULL ||
                mode == ESP_LV_ADAPTER_TEAR_AVOID_MODE_TRIPLE_FULL ||
                mode == ESP_LV_ADAPTER_TEAR_AVOID_MODE_DOUBLE_DIRECT ||
                mode == ESP_LV_ADAPTER_TEAR_AVOID_MODE_TRIPLE_PARTIAL ||
                mode == ESP_LV_ADAPTER_TEAR_AVOID_MODE_DOUBLE_PARTIAL) {
            return true;
        }
        ESP_LOGE(TAG, "tear mode %s unsupported on %s; use a framebuffer mode or NONE",
                 display_manager_tear_mode_name(mode), display_manager_interface_name(cfg->profile.interface));
        return false;
    case ESP_LV_ADAPTER_PANEL_IF_OTHER:
    default:
        if (mode == ESP_LV_ADAPTER_TEAR_AVOID_MODE_NONE) {
            return true;
        }
        if (mode == ESP_LV_ADAPTER_TEAR_AVOID_MODE_TE_SYNC) {
            if (!te_gpio_enabled) {
                ESP_LOGE(TAG, "GPIO TE mode selected but te_sync not configured/enabled");
                return false;
            }
            return true;
        }
        ESP_LOGE(TAG, "tear mode %s unsupported on %s; use NONE or TE_SYNC",
                 display_manager_tear_mode_name(mode), display_manager_interface_name(cfg->profile.interface));
        return false;
    }
}

/**
 * @brief Select appropriate render mode based on tearing mode
 */
static esp_lv_adapter_display_render_mode_t display_manager_pick_render_mode(const esp_lv_adapter_display_runtime_config_t *cfg)
{
    switch (cfg->base.tear_avoid_mode) {
    case ESP_LV_ADAPTER_TEAR_AVOID_MODE_DOUBLE_FULL:
    case ESP_LV_ADAPTER_TEAR_AVOID_MODE_TRIPLE_FULL:
        return ESP_LV_ADAPTER_DISPLAY_RENDER_MODE_FULL;
    case ESP_LV_ADAPTER_TEAR_AVOID_MODE_TE_SYNC:
        return cfg->base.te_sync.pipeline != ESP_LV_ADAPTER_TE_PIPELINE_SYNC_FULL ?
               ESP_LV_ADAPTER_DISPLAY_RENDER_MODE_DIRECT : ESP_LV_ADAPTER_DISPLAY_RENDER_MODE_FULL;
    case ESP_LV_ADAPTER_TEAR_AVOID_MODE_DOUBLE_DIRECT:
        return ESP_LV_ADAPTER_DISPLAY_RENDER_MODE_DIRECT;
    default:
        return ESP_LV_ADAPTER_DISPLAY_RENDER_MODE_PARTIAL;
    }
}

/**********************
 *   FPS STATISTICS
 **********************/

#if CONFIG_ESP_LVGL_ADAPTER_ENABLE_FPS_STATS
/**
 * @brief Update FPS statistics when a frame is fully rendered
 *
 * Called exactly once per LVGL frame (after the last flush completes).
 * Implements a 1-second sliding window with minimal overhead.
 *
 * @param node Display node containing FPS statistics
 */
static void display_manager_fps_frame_done(esp_lv_adapter_display_node_t *node)
{
    /* FPS calculation time window */
#define FPS_UPDATE_INTERVAL_US  (1000000)  /* 1 second in microseconds */

    if (!node || !node->fps_stats.enabled) {
        return;
    }

    int64_t now = esp_timer_get_time();  /* Get current time in microseconds */

    /* Increment frame counter */
    node->fps_stats.frame_count++;

    /* Calculate FPS every 1 second */
    int64_t elapsed = now - node->fps_stats.window_start_time;
    if (elapsed >= FPS_UPDATE_INTERVAL_US) {
        /* Calculate FPS using integer arithmetic to avoid FPU in ISR
         * Formula: (frame_count * FPS_UPDATE_INTERVAL_US) / elapsed */
        node->fps_stats.current_fps = (uint32_t)((int64_t)node->fps_stats.frame_count * FPS_UPDATE_INTERVAL_US / elapsed);

        /* Reset for next window */
        node->fps_stats.frame_count = 0;
        node->fps_stats.window_start_time = now;
    }
}
#endif

/**********************
 *   PANEL DETACH/REBIND SUPPORT
 **********************/

/**
 * @brief Wait for any pending flush operations to complete
 */
esp_err_t display_manager_wait_flush_done(lv_display_t *disp, int32_t timeout_ms)
{
    ESP_RETURN_ON_FALSE(disp, ESP_ERR_INVALID_ARG, TAG, "Invalid display handle");

    esp_lv_adapter_display_node_t *node = display_manager_find_node(disp);
    ESP_RETURN_ON_FALSE(node, ESP_ERR_NOT_FOUND, TAG, "Display not found");

#if LVGL_VERSION_MAJOR >= 9
    /* For LVGL v9, check if display is flushing */
    int64_t start_time = esp_timer_get_time();
    int64_t timeout_us = (timeout_ms < 0) ? INT64_MAX : ((int64_t)timeout_ms * 1000);

    while (disp->rendering_in_progress || disp->flushing) {
        vTaskDelay(pdMS_TO_TICKS(1));

        if (esp_timer_get_time() - start_time > timeout_us) {
            ESP_LOGW(TAG, "Timeout waiting for flush completion");
            return ESP_ERR_TIMEOUT;
        }
    }
#else
    /* For LVGL v8, check driver flush state */
    lv_disp_drv_t *drv = disp->driver;
    ESP_RETURN_ON_FALSE(drv, ESP_ERR_INVALID_STATE, TAG, "Display driver not found");

    int64_t start_time = esp_timer_get_time();
    int64_t timeout_us = (timeout_ms < 0) ? INT64_MAX : ((int64_t)timeout_ms * 1000);

    while (drv->draw_buf->flushing) {
        vTaskDelay(pdMS_TO_TICKS(1));

        if (esp_timer_get_time() - start_time > timeout_us) {
            ESP_LOGW(TAG, "Timeout waiting for flush completion");
            return ESP_ERR_TIMEOUT;
        }
    }
#endif

    esp_err_t te_ret = esp_lv_adapter_te_sync_wait_idle(node->cfg.te_ctx, timeout_ms);
    if (te_ret != ESP_OK) {
        ESP_LOGW(TAG, "Timeout waiting for asynchronous TE transfer completion");
        return te_ret;
    }

    ESP_RETURN_ON_ERROR(display_manager_wait_dummy_draw_done(disp, timeout_ms), TAG,
                        "Timeout waiting for dummy draw transfer completion");

    /* Additional safety: wait one more frame for any hardware operations */
    vTaskDelay(pdMS_TO_TICKS(20));

    ESP_LOGD(TAG, "Flush completion confirmed");
    return ESP_OK;
}

esp_err_t display_manager_wait_dummy_draw_done(lv_display_t *disp, int32_t timeout_ms)
{
    ESP_RETURN_ON_FALSE(disp, ESP_ERR_INVALID_ARG, TAG, "Invalid display handle");
    esp_lv_adapter_display_node_t *node = display_manager_find_node(disp);
    ESP_RETURN_ON_FALSE(node, ESP_ERR_NOT_FOUND, TAG, "Display not found");
    if (!node->bridge || !node->bridge->wait_dummy_draw_done) {
        return ESP_OK;
    }
    return node->bridge->wait_dummy_draw_done(node->bridge, timeout_ms);
}

/**
 * @brief Refetch framebuffers from LCD panel and update all references
 */
esp_err_t display_manager_refetch_framebuffers(lv_display_t *disp)
{
    ESP_RETURN_ON_FALSE(disp, ESP_ERR_INVALID_ARG, TAG, "Invalid display handle");

    esp_lv_adapter_display_node_t *node = display_manager_find_node(disp);
    ESP_RETURN_ON_FALSE(node, ESP_ERR_NOT_FOUND, TAG, "Display not found");
    ESP_RETURN_ON_FALSE(node->cfg.base.panel, ESP_ERR_INVALID_STATE, TAG, "Panel not attached");

    /* Clear old framebuffer references */
    memset(node->cfg.frame_buffers, 0, sizeof(node->cfg.frame_buffers));
    node->cfg.frame_buffer_count = 0;

    if (node->cfg.base.profile.interface != ESP_LV_ADAPTER_PANEL_IF_OTHER &&
            node->cfg.base.tear_avoid_mode != ESP_LV_ADAPTER_TEAR_AVOID_MODE_TE_SYNC) {
        /* Determine required panel frame buffer count */
        uint8_t required = display_manager_required_frame_buffer_count(
                               node->cfg.base.tear_avoid_mode,
                               node->cfg.base.profile.rotation);

        /* Get color size */
#if LVGL_VERSION_MAJOR >= 9
        size_t color_size = (lv_color_format_get_bpp(lv_display_get_color_format(disp)) + 7) / 8;
#else
        size_t color_size = sizeof(lv_color_t);
#endif

        /* Refetch framebuffers from panel hardware */
        bool success = display_manager_fetch_panel_frame_buffers(node, required, color_size);
        ESP_RETURN_ON_FALSE(success, ESP_FAIL, TAG, "Failed to refetch framebuffers from panel");

        /* Clear all framebuffers after sleep recovery to prevent displaying stale data */
        for (uint8_t i = 0; i < node->cfg.frame_buffer_count; i++) {
            if (node->cfg.frame_buffers[i] && node->cfg.frame_buffer_size > 0) {
                memset(node->cfg.frame_buffers[i], 0, node->cfg.frame_buffer_size);

                /* Flush cache to ensure data is written to physical memory */
                display_cache_msync_framebuffer(node->cfg.frame_buffers[i],
                                                node->cfg.frame_buffer_size);
            }
        }
    }

    /* Update bridge internal references using proper interface */
    if (node->bridge && node->bridge->update_panel) {
        esp_err_t ret = node->bridge->update_panel(node->bridge, &node->cfg);
        ESP_RETURN_ON_ERROR(ret, TAG, "Failed to update bridge panel");
        ESP_LOGI(TAG, "Bridge panel handle and framebuffers updated");
    }

    ESP_LOGI(TAG, "Panel framebuffers refetched successfully (%d buffers)",
             node->cfg.frame_buffer_count);

    return ESP_OK;
}

esp_err_t display_manager_rebind_draw_buffers(lv_display_t *disp)
{
    ESP_RETURN_ON_FALSE(disp, ESP_ERR_INVALID_ARG, TAG, "Invalid display handle");

    esp_lv_adapter_display_node_t *node = display_manager_find_node(disp);
    ESP_RETURN_ON_FALSE(node, ESP_ERR_NOT_FOUND, TAG, "Display not found");

    esp_lv_adapter_display_runtime_config_t *cfg = &node->cfg;

    if (!display_manager_rebind_panel_draw_buffers(node)) {
        ESP_LOGE(TAG, "Failed to bind panel frame buffers for display");
        return ESP_ERR_INVALID_STATE;
    }

    ESP_RETURN_ON_FALSE(cfg->draw_buf_primary, ESP_ERR_INVALID_STATE, TAG, "Primary draw buffer missing");
    ESP_RETURN_ON_FALSE(cfg->draw_buf_pixels, ESP_ERR_INVALID_STATE, TAG, "Draw buffer size invalid");

#if LVGL_VERSION_MAJOR >= 9
    esp_lv_adapter_display_render_mode_t render_mode = display_manager_pick_render_mode(cfg);
    ESP_RETURN_ON_FALSE(display_manager_set_buffers_v9(node, disp, render_mode),
                        ESP_ERR_NOT_SUPPORTED, TAG, "Failed to bind LVGL draw buffers");
#else
    lv_color_t *lvgl_secondary = (cfg->base.tear_avoid_mode == ESP_LV_ADAPTER_TEAR_AVOID_MODE_TE_SYNC &&
                                  cfg->base.te_sync.pipeline != ESP_LV_ADAPTER_TE_PIPELINE_SYNC_FULL) ?
                                 NULL : (lv_color_t *)cfg->draw_buf_secondary;
    lv_disp_draw_buf_init(&node->draw_buf,
                          (lv_color_t *)cfg->draw_buf_primary,
                          lvgl_secondary,
                          cfg->draw_buf_pixels);
    /* Restore the render-mode flags redirect may have cleared (active driver). */
    esp_lv_adapter_display_render_mode_t render_mode = display_manager_pick_render_mode(cfg);
    disp->driver->full_refresh = (render_mode == ESP_LV_ADAPTER_DISPLAY_RENDER_MODE_FULL) ? 1 : 0;
    disp->driver->direct_mode = (render_mode == ESP_LV_ADAPTER_DISPLAY_RENDER_MODE_DIRECT) ? 1 : 0;
#endif

    ESP_LOGD(TAG, "LVGL draw buffers rebound successfully");
    return ESP_OK;
}
