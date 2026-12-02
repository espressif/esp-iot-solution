/* SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 * SPDX-License-Identifier: Apache-2.0 */
#include "esp_lv_present.h"
#include "esp_display_present_session.h"
#include "present_lvgl.h"
#ifndef PRESENT_HOST
#include "esp_timer.h"
static uint32_t tick_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}
#endif
/* As in V1, caller serializes the singleton and all LVGL access on its UI task. */
static esp_lv_present_native_t *binding;
static esp_display_presenter_t *owner;
static uint64_t first_frame;

esp_err_t esp_lv_present_start(esp_display_presenter_t *presenter, lv_display_t **out)
{
    if (!out) {
        return ESP_ERR_INVALID_ARG;
    }
    *out = NULL;
    if (!presenter) {
        return ESP_ERR_INVALID_ARG;
    }
    if (binding) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_display_present_engine_t *core;
    esp_err_t error = present_session_bind(presenter, &core);
    if (error != ESP_OK) {
        return error;
    }
    if (!lv_is_initialized()) {
        lv_init();
    }
#ifndef PRESENT_HOST
    lv_tick_set_cb(tick_ms);
#endif
    esp_display_present_backend_caps_t caps;
    error = esp_display_present_engine_get_caps(core, &caps);
    if (error != ESP_OK) {
        goto fail;
    }
    esp_lv_present_native_t *created = NULL;
    const bool try_lease = caps.contract == ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_PARTITION ||
                           caps.contract == ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_FULL ||
                           caps.contract == ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_DIRECT;
    if (caps.contract == ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_PARTITION) {
        error = esp_lv_present_native_create_pooled(core, caps.max_tile_rows, &created);
    } else if (try_lease) {
        error = esp_lv_present_native_create_zero_copy(core, &created);
    } else {
        error = esp_lv_present_native_create(core, caps.max_tile_rows, &created);
    }
    if (error == ESP_ERR_NOT_SUPPORTED && try_lease) {
        /* Unsupported lease layouts fall back before any rendering starts. */
        error = esp_lv_present_native_create(core, caps.max_tile_rows, &created);
    }
    if (error != ESP_OK) {
        goto fail;
    }
    first_frame = present_session_committed(presenter);
    owner = presenter;
    binding = created;
    *out = esp_lv_present_native_get_display(binding);
    return ESP_OK;

fail:
    present_session_unbind(presenter);
    return error;
}

esp_err_t esp_lv_present_stop(void)
{
    if (!binding) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t error = esp_lv_present_native_destroy(binding);
    if (error != ESP_OK) {
        return error;
    }
    binding = NULL;
    present_session_unbind(owner);
    owner = NULL;
    return ESP_OK;
}
static esp_err_t rotate_session(void *context, esp_display_present_engine_rotation_t rotation, uint32_t timeout_ms)
{
    return present_session_set_rotation((esp_display_presenter_t *)context, rotation, timeout_ms);
}

esp_err_t esp_lv_present_set_rotation(esp_display_present_rotation_t rotation, uint32_t timeout_ms)
{
    if (rotation != 0 && rotation != 90 && rotation != 180 && rotation != 270) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!binding) {
        return ESP_ERR_INVALID_STATE;
    }
    return esp_lv_present_native_rotate(binding, (esp_display_present_engine_rotation_t)(rotation / 90),
                                        timeout_ms, rotate_session, owner);
}

esp_err_t esp_lv_present_get_error(void)
{
    return binding ? esp_lv_present_native_get_error(binding) : ESP_ERR_INVALID_STATE;
}

uint32_t esp_lv_present_get_frame_count(void)
{
    if (!binding) {
        return 0;
    }
    uint64_t frames = present_session_committed(owner) - first_frame;
    return frames > UINT32_MAX ? UINT32_MAX : (uint32_t)frames;
}
