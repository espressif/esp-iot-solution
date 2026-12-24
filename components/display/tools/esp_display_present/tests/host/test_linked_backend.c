/* SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 * SPDX-License-Identifier: Apache-2.0 */
#include "config/present_mode.h"
#include "resources/present_resources.h"
#include "support/legacy_panel.h"
#include <assert.h>

int main(void)
{
    for (int i = ESP_DISPLAY_PRESENT_ENGINE_REGION; i <= ESP_DISPLAY_PRESENT_ENGINE_FB; ++i) {
        bool fb = i == ESP_DISPLAY_PRESENT_ENGINE_FB;
        bool te = i == ESP_DISPLAY_PRESENT_ENGINE_TE;
#ifdef PRESENT_HOST_IO_ONLY
        /* The static count query remains independent of peripheral support. */
        esp_err_t expected = fb ? ESP_ERR_NOT_SUPPORTED : ESP_OK;
        esp_err_t query = ESP_OK;
#else
        esp_err_t expected = i == EXPECTED_BACKEND ? ESP_OK : ESP_ERR_NOT_SUPPORTED;
        esp_err_t query = expected;
#endif
        esp_display_present_target_config_t target = {
            .hw = {.panel_type = fb ? ESP_DISPLAY_PRESENT_PANEL_RGB : ESP_DISPLAY_PRESENT_PANEL_IO, .te_enabled = te},
            .fb.mode = ESP_DISPLAY_PRESENT_MODE_AUTO,
        };
        present_mode_resolution_t mode;
        assert(present_mode_resolve_target(&target, &mode) == query);
        if (fb && expected == ESP_ERR_NOT_SUPPORTED) {
            esp_display_presenter_config_t config = {
                .target = target, .width = 32, .height = 16,
                .pixel_format = ESP_DISPLAY_PRESENT_PIXEL_FORMAT_RGB565,
            };
            config.target.hw.input_pixel_format = config.pixel_format;
            esp_display_present_plan_config_t plan;
            assert(present_resources_plan(&config, false, &plan) == ESP_ERR_NOT_SUPPORTED);
        }
        esp_display_present_engine_config_t input = {
            .backend_kind = i, .mode = ESP_DISPLAY_PRESENT_MODE_DEFAULT, .backend.buffer_count = 2,
        };
        esp_display_present_engine_config_t resolved;
        assert(present_mode_resolve_engine(&input, ESP_DISPLAY_PRESENT_PLAN_CURRENT_DEFAULTS, false, &resolved) == expected);
        /* Explicit Panel IO modes override the input kind before filtering. */
        if (!fb) {
            input.backend_kind = te ? ESP_DISPLAY_PRESENT_ENGINE_REGION : ESP_DISPLAY_PRESENT_ENGINE_TE;
            input.mode = te ? ESP_DISPLAY_PRESENT_ENGINE_MODE_TE_SYNC : ESP_DISPLAY_PRESENT_ENGINE_MODE_NONE;
            assert(present_mode_resolve_engine(&input, ESP_DISPLAY_PRESENT_PLAN_CURRENT_DEFAULTS, false, &resolved) == expected);
        }
    }
    return 0;
}
