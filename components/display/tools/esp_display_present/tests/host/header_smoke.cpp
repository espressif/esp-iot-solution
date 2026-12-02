/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 * SPDX-License-Identifier: Apache-2.0
 */
#include "backend/present_backend.h"
#include "pixel/present_copy_queue.h"
#include "platform/lcd/present_lcd_io.h"
#include "core/present_engine.h"
#include "pixel/present_executor.h"
#include "config/present_plan.h"
#include "config/present_mode.h"
#include "platform/lcd/present_lcd_fb_scanout.h"
#include "core/present_transfer_tracker.h"
#include "core/present_completion_tracker.h"
#include "esp_display_present_renderer.h"
#include "esp_display_present_session.h"
#include "core/present_control.h"
#include "core/present_producer.h"
#include "resources/present_memory.h"
int main()
{
    if (!present_event_memory()) {
        return 3;
    }
    present_copy_queue_t *queue = nullptr;
    present_copy_queue_config_t config{};
    config.max_jobs = 1;
    if (present_copy_queue_create(&config, &queue) != ESP_OK) {
        return 1;
    }
    if (present_copy_queue_stop(queue, 2000) != ESP_OK) {
        return 2;
    }
    return present_copy_queue_destroy(queue) != ESP_OK;
}
