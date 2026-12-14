/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 * SPDX-License-Identifier: Apache-2.0
 */
#include "core/present_engine_internal.h"
#include <string.h>

enum { FRAME_DURATION_BUCKETS = 128, FRAME_DURATION_BUCKET_US = 1000 };

struct present_metrics {
    esp_display_presenter_metrics_t summary;
    uint32_t frame_buckets[FRAME_DURATION_BUCKETS];
    uint64_t frame_started_us, frame_max_us, pending_scanout_frames, scanout_cookie;
    bool frame_started, backlog_at_vsync, switched_since_vsync;
};

void present_metrics_free(present_metrics_t *metrics)
{
    present_free(metrics);
}

void PRESENT_ISR_ATTR present_presenter_metrics_vsync(esp_display_present_engine_t *presenter, bool isr)
{
    present_lock_enter(&presenter->control, isr);
    present_metrics_t *metrics = presenter->metrics;
    if (metrics && metrics->summary.scanout_available) {
        ++metrics->summary.scanout_vsyncs;
        if (metrics->backlog_at_vsync && !metrics->switched_since_vsync) {
            ++metrics->summary.scanout_supply_misses;
        }
        metrics->backlog_at_vsync = metrics->pending_scanout_frames != 0;
        metrics->switched_since_vsync = false;
    }
    present_lock_exit(&presenter->control, isr);
}

void present_metrics_on_frame_start(esp_display_present_engine_t *presenter)
{
    if (!presenter->metrics) {
        return;
    }
    present_lock_enter(&presenter->control, false);
    presenter->metrics->frame_started_us = present_now_us();
    presenter->metrics->frame_started = true;
    present_lock_exit(&presenter->control, false);
}

void present_metrics_on_commit(esp_display_present_engine_t *presenter)
{
    if (!presenter->metrics) {
        return;
    }
    present_lock_enter(&presenter->control, false);
    present_metrics_t *metrics = presenter->metrics;
    if (metrics->frame_started) {
        uint64_t elapsed = present_now_us() - metrics->frame_started_us;
        uint64_t bucket = elapsed / FRAME_DURATION_BUCKET_US;
        if (bucket >= FRAME_DURATION_BUCKETS) {
            bucket = FRAME_DURATION_BUCKETS - 1;
        }
        if (metrics->frame_buckets[bucket] < UINT32_MAX) {
            ++metrics->frame_buckets[bucket];
        }
        ++metrics->summary.frame_samples;
        if (elapsed > metrics->frame_max_us) {
            metrics->frame_max_us = elapsed;
        }
        metrics->frame_started = false;
    }
    if (metrics->summary.scanout_available) {
        ++metrics->pending_scanout_frames;
    }
    present_lock_exit(&presenter->control, false);
}

void present_metrics_on_buffer_wait_mark(esp_display_present_engine_t *presenter, uint64_t *started)
{
    if (presenter->metrics && !*started) {
        *started = present_now_us() + 1;
    }
}

void present_metrics_on_buffer_wait_record(esp_display_present_engine_t *presenter, uint64_t started, esp_err_t result)
{
    if (!started) {
        return;
    }
    uint64_t elapsed = present_now_us() - (started - 1);
    present_lock_enter(&presenter->control, false);
    esp_display_presenter_metrics_t *summary = &presenter->metrics->summary;
    ++summary->buffer_waits;
    summary->buffer_wait_us += elapsed;
    if (elapsed > summary->buffer_wait_max_us) {
        summary->buffer_wait_max_us = elapsed;
    }
    if (result == ESP_ERR_TIMEOUT) {
        ++summary->buffer_wait_timeouts;
    }
    present_lock_exit(&presenter->control, false);
}

void present_metrics_on_panel_submit(esp_display_present_engine_t *presenter, uint64_t cookie)
{
    present_metrics_t *scanout_metrics = presenter->kind == ESP_DISPLAY_PRESENT_ENGINE_FB ? presenter->metrics : NULL;
    if (scanout_metrics) {
        present_lock_enter(&presenter->control, false);
        scanout_metrics->scanout_cookie = cookie;
        present_lock_exit(&presenter->control, false);
    }
}

void present_metrics_on_panel_rejected(esp_display_present_engine_t *presenter)
{
    present_metrics_t *scanout_metrics = presenter->kind == ESP_DISPLAY_PRESENT_ENGINE_FB ? presenter->metrics : NULL;
    if (scanout_metrics) {
        present_lock_enter(&presenter->control, false);
        scanout_metrics->scanout_cookie = 0;
        present_lock_exit(&presenter->control, false);
    }
}

void PRESENT_ISR_ATTR present_metrics_on_scanout_confirmed(esp_display_present_engine_t *presenter, uint64_t cookie, bool isr)
{
    present_lock_enter(&presenter->control, isr);
    present_metrics_t *metrics = presenter->metrics;
    if (metrics && metrics->pending_scanout_frames && cookie == metrics->scanout_cookie) {
        metrics->scanout_cookie = 0;
        --metrics->pending_scanout_frames;
        metrics->switched_since_vsync = true;
    }
    present_lock_exit(&presenter->control, isr);
}

esp_err_t present_presenter_control_reset_metrics(esp_display_present_engine_t *presenter)
{
    (void)present_mutex_take(presenter->gate, UINT32_MAX);
    esp_err_t error = present_engine_reap_ready(presenter, false);
    if (error != ESP_OK || presenter->completion.count || presenter->completion.first_error != ESP_OK) {
        present_engine_give_gate(presenter);
        return error != ESP_OK ? error : ESP_ERR_INVALID_STATE;
    }
    present_metrics_t *metrics = presenter->metrics;
    if (!metrics) {
        metrics = present_alloc(sizeof(*metrics));
        if (!metrics) {
            present_engine_give_gate(presenter);
            return ESP_ERR_NO_MEM;
        }
    }
    present_lock_enter(&presenter->control, false);
    memset(metrics, 0, sizeof(*metrics));
    metrics->summary.scanout_available = presenter->kind == ESP_DISPLAY_PRESENT_ENGINE_FB;
    presenter->metrics = metrics;
    present_lock_exit(&presenter->control, false);
    present_engine_give_gate(presenter);
    return ESP_OK;
}

esp_err_t present_presenter_control_get_metrics(esp_display_present_engine_t *presenter, esp_display_presenter_metrics_t *out)
{
    present_lock_enter(&presenter->control, false);
    const present_metrics_t *metrics = presenter->metrics;
    if (!metrics) {
        present_lock_exit(&presenter->control, false);
        return ESP_ERR_INVALID_STATE;
    }
    *out = metrics->summary;
    if (out->frame_samples) {
        uint64_t rank = out->frame_samples - out->frame_samples / 100;
        uint64_t count = 0;
        for (size_t i = 0; i < FRAME_DURATION_BUCKETS; ++i) {
            count += metrics->frame_buckets[i];
            if (count >= rank) {
                uint64_t upper = (i + 1) * FRAME_DURATION_BUCKET_US;
                out->frame_p99_us = i + 1 == FRAME_DURATION_BUCKETS || upper > metrics->frame_max_us ?
                                    metrics->frame_max_us : upper;
                break;
            }
        }
    }
    present_lock_exit(&presenter->control, false);
    return ESP_OK;
}
