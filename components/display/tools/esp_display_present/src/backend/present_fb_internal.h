/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once
#include "pixel/present_copy_queue.h"
#include "pixel/present_pixel_ops.h"
#include "backend/present_backend_config.h"
#include "backend/present_backend_validate.h"
#include "backend/present_rect.h"
#include "backend/present_backend.h"
#include "resources/present_memory.h"
#include "platform/present_os.h"
#include "platform/present_limits.h"
#include "backend/present_frame_core.h"
#include "backend/present_transaction.h"
#include "backend/present_image_repair.h"
#include <stdatomic.h>

enum {
    FB_LIMIT = 3,
};

typedef enum {
    FB_SLOT_FREE,
    FB_SLOT_PREFILL,
    FB_SLOT_DRAWING,
    FB_SLOT_CANCELING,
    FB_SLOT_DRAIN_TILE,
    FB_SLOT_REPAIR,
    FB_SLOT_CONVERT,
    FB_SLOT_READY,
    FB_SLOT_SUBMITTING,
    FB_SLOT_PENDING,
    FB_SLOT_SCANNING,
} fb_state_t;

typedef struct {
    esp_display_present_surface_t surface;
    esp_display_present_surface_t scan;
    bool draw_owned;
    bool scan_owned;
    _Atomic fb_state_t state;
    size_t record;
    uint64_t sequence;
    uint64_t cookie;
    bool confirmed;
    bool require_full_redraw;
    present_transaction_t transaction;
} fb_slot_t;

typedef present_core_frame_t fb_record_t;

typedef struct {
    void *pixels;
    esp_display_present_lease_t lease;
    present_copy_handle_t copy;
    esp_display_present_rect_t area;
} fb_tile_t;

struct present_backend {
    present_lock_t lock;
    esp_display_present_backend_config_t config;
    present_copy_queue_t *copy_queue;
    unsigned copy_priority;
    bool copy_priority_set;
    fb_slot_t slots[FB_LIMIT];
    void *logical_pixels; /* Shared draw canvas pointer (owned when logical_owned is true, never by a slot). */
    esp_display_present_rect_t *canvas_areas; /* Non-PARTITION damage list, trailing on backend allocation. */
    present_frame_core_t core;
    size_t active;
    size_t pending;
    size_t scanning;
    size_t baseline;
    size_t bytes;
    size_t tile_bytes;
    present_image_builder_t image;
    fb_tile_t *tiles;
    uint8_t *tile_pool;
    size_t tile_count;
    size_t next_tile;
    esp_display_present_lease_t lease;
    present_copy_handle_t copy;
    size_t repair_end; /* Exclusive RECTS cursor. Worker borrows it from submit through take. */
    size_t resolved_jobs;
    struct {
        bool active;
        bool source_valid;
        bool full;
        bool overflow;
        bool handed_off;
        bool scheduled;
        size_t count;
    } canvas;
    bool logical_owned;
    bool scan_storage;
    bool converted;
    bool damage_declared;
    bool resolved_direct;
    bool image_physical;
    uint64_t sequence;
    bool submitted;
};

bool present_fb_valid_area(present_backend_t *backend, const esp_display_present_rect_t *area);
esp_display_present_lease_t *present_fb_find_draw_lease(present_backend_t *backend, uint64_t token, fb_tile_t **tile);
void present_fb_progress_copy(present_backend_t *backend);
bool present_fb_building(present_backend_t *backend, esp_display_present_frame_t frame);
void present_fb_cover(present_backend_t *backend, esp_display_present_rect_t area);
esp_err_t present_fb_submit_resolved_region(present_backend_t *backend, esp_display_present_rect_t area);

esp_err_t present_fb_report_dirty(present_backend_t *backend, esp_display_present_frame_t frame,
                                  esp_display_present_lease_id_t lease, const esp_display_present_rect_t *area);
esp_err_t present_fb_submit_canvas(present_backend_t *backend, esp_display_present_frame_t frame,
                                   esp_display_present_lease_id_t lease,
                                   const esp_display_present_canvas_submit_t *submit);
esp_err_t present_fb_schedule_canvas(present_backend_t *backend);
