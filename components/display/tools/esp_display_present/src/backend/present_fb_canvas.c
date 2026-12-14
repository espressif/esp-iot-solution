/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 * SPDX-License-Identifier: Apache-2.0
 */
#include "backend/present_fb_internal.h"

static void canvas_coalesce_overlaps(esp_display_present_rect_t *areas, size_t *count)
{
    bool merged;
    do {
        merged = false;
        for (size_t i = 0; i < *count; ++i) {
            for (size_t j = i + 1; j < *count;) {
                if (!present_rect_overlap(areas[i], areas[j]) && !present_rect_merge_adjacent(&areas[i], areas[j])) {
                    ++j;
                    continue;
                }
                if (present_rect_overlap(areas[i], areas[j])) {
                    uint32_t x1 = areas[i].x < areas[j].x ? areas[i].x : areas[j].x;
                    uint32_t y1 = areas[i].y < areas[j].y ? areas[i].y : areas[j].y;
                    uint32_t x2 = (areas[i].x + areas[i].width) > (areas[j].x + areas[j].width) ?
                                  (areas[i].x + areas[i].width) : (areas[j].x + areas[j].width);
                    uint32_t y2 = (areas[i].y + areas[i].height) > (areas[j].y + areas[j].height) ?
                                  (areas[i].y + areas[i].height) : (areas[j].y + areas[j].height);
                    areas[i] = (esp_display_present_rect_t) {
                        x1, y1, x2 - x1, y2 - y1
                    };
                }
                areas[j] = areas[--(*count)];
                merged = true;
                j = i + 1;
            }
        }
    } while (merged);
}

static bool canvas_split_overlaps(esp_display_present_rect_t *areas, size_t *count, size_t max_areas)
{
    for (size_t i = 0; i < *count; ++i) {
        for (size_t j = i + 1; j < *count;) {
            if (!present_rect_overlap(areas[i], areas[j])) {
                ++j;
                continue;
            }
            esp_display_present_rect_t a = areas[i], b = areas[j];
            uint32_t ix1 = a.x > b.x ? a.x : b.x;
            uint32_t iy1 = a.y > b.y ? a.y : b.y;
            uint32_t ix2 = (a.x + a.width) < (b.x + b.width) ? (a.x + a.width) : (b.x + b.width);
            uint32_t iy2 = (a.y + a.height) < (b.y + b.height) ? (a.y + a.height) : (b.y + b.height);
            esp_display_present_rect_t parts[4];
            size_t n = 0;
            if (b.y < iy1) {
                parts[n++] = (esp_display_present_rect_t) {
                    b.x, b.y, b.width, iy1 - b.y
                };
            }
            if (b.y + b.height > iy2) {
                parts[n++] = (esp_display_present_rect_t) {
                    b.x, iy2, b.width, (b.y + b.height) - iy2
                };
            }
            if (b.x < ix1) {
                parts[n++] = (esp_display_present_rect_t) {
                    b.x, iy1, ix1 - b.x, iy2 - iy1
                };
            }
            if (b.x + b.width > ix2) {
                parts[n++] = (esp_display_present_rect_t) {
                    ix2, iy1, (b.x + b.width) - ix2, iy2 - iy1
                };
            }
            if (*count - 1 + n > max_areas) {
                return false;
            }
            areas[j] = areas[--(*count)];
            for (size_t k = 0; k < n; ++k) {
                areas[(*count)++] = parts[k];
            }
        }
    }
    return true;
}

esp_err_t present_fb_report_dirty(present_backend_t *backend, esp_display_present_frame_t frame,
                                  esp_display_present_lease_id_t lease, const esp_display_present_rect_t *area)
{
    if (backend) {
        present_fb_progress_copy(backend);
    }
    fb_tile_t *tile = NULL;
    esp_display_present_lease_t *draw = backend ? present_fb_find_draw_lease(backend, lease.value, &tile) : NULL;
    if (!present_fb_building(backend, frame) || !draw || tile || backend->tile_count ||
            backend->config.render_contract == ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_PARTITION ||
            !backend->canvas_areas || backend->canvas.handed_off) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!area || !present_fb_valid_area(backend, area)) {
        return ESP_ERR_INVALID_ARG;
    }
    present_lock_enter(&backend->lock, false);
    bool failed = backend->core.fault.result != ESP_OK;
    present_lock_exit(&backend->lock, false);
    if (failed) {
        return ESP_ERR_INVALID_STATE;
    }
    backend->canvas.active = true;
    esp_display_present_rect_t rect = *area;
    if (!rect.x && !rect.y && rect.width == backend->config.width && rect.height == backend->config.height) {
        backend->canvas.full = true;
        backend->canvas.overflow = false;
        backend->canvas.count = 0;
        return ESP_OK;
    }
    if (backend->canvas.full || backend->canvas.overflow) {
        return ESP_OK;
    }
    for (size_t i = 0; i < backend->canvas.count; ++i) {
        if (present_rect_contains(backend->canvas_areas[i], rect)) {
            return ESP_OK;
        }
        if (present_rect_contains(rect, backend->canvas_areas[i])) {
            backend->canvas_areas[i] = rect;
            for (size_t j = 0; j < backend->canvas.count;) {
                if (j != i && present_rect_contains(backend->canvas_areas[i], backend->canvas_areas[j])) {
                    backend->canvas_areas[j] = backend->canvas_areas[--backend->canvas.count];
                    if (i == backend->canvas.count) {
                        i = j;
                    }
                    j = 0;
                } else {
                    ++j;
                }
            }
            return ESP_OK;
        }
        if (present_rect_merge_adjacent(&backend->canvas_areas[i], rect)) {
            for (size_t j = 0; j < backend->canvas.count;) {
                if (j != i && (present_rect_contains(backend->canvas_areas[i], backend->canvas_areas[j]) ||
                               present_rect_merge_adjacent(&backend->canvas_areas[i], backend->canvas_areas[j]))) {
                    backend->canvas_areas[j] = backend->canvas_areas[--backend->canvas.count];
                    if (i == backend->canvas.count) {
                        i = j;
                    }
                    j = 0;
                } else {
                    ++j;
                }
            }
            return ESP_OK;
        }
    }
    if (backend->canvas.count < PRESENT_MAX_DAMAGE_AREAS) {
        backend->canvas_areas[backend->canvas.count++] = rect;
    } else {
        backend->canvas.overflow = true;
        backend->canvas.count = 0;
    }
    return ESP_OK;
}

esp_err_t present_fb_submit_canvas(present_backend_t *backend, esp_display_present_frame_t frame,
                                   esp_display_present_lease_id_t lease, const esp_display_present_canvas_submit_t *submit)
{
    if (backend) {
        present_fb_progress_copy(backend);
    }
    fb_tile_t *tile = NULL;
    esp_display_present_lease_t *draw = backend ? present_fb_find_draw_lease(backend, lease.value, &tile) : NULL;
    if (!present_fb_building(backend, frame) || !draw || tile || backend->tile_count ||
            backend->config.render_contract == ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_PARTITION ||
            !backend->canvas_areas || backend->canvas.handed_off) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!submit) {
        return ESP_ERR_INVALID_ARG;
    }
    present_lock_enter(&backend->lock, false);
    bool failed = backend->core.fault.result != ESP_OK;
    present_lock_exit(&backend->lock, false);
    if (failed) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!backend->canvas.active) {
        if (!submit->source_valid) {
            return ESP_ERR_INVALID_STATE;
        }
        backend->canvas.full = true;
        backend->canvas.count = 0;
    } else if (backend->canvas.overflow) {
        /* Only a globally valid canvas may degrade dirty-list overflow to full. */
        if (!submit->source_valid) {
            return ESP_ERR_NOT_SUPPORTED;
        }
        backend->canvas.full = true;
        backend->canvas.count = 0;
    } else if (!backend->canvas.full) {
        if (submit->source_valid) {
            if (backend->scan_storage && backend->baseline == SIZE_MAX) {
                backend->canvas.full = true;
                backend->canvas.count = 0;
            } else {
                canvas_coalesce_overlaps(backend->canvas_areas, &backend->canvas.count);
            }
        } else if (backend->scan_storage && backend->config.async_copy) {
            if (!canvas_split_overlaps(backend->canvas_areas, &backend->canvas.count, PRESENT_MAX_DAMAGE_AREAS)) {
                backend->canvas.overflow = true;
                backend->canvas.count = 0;
                return ESP_ERR_NOT_SUPPORTED;
            }
        }
    }
    if (backend->config.render_contract == ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_FULL &&
            !backend->canvas.full && submit->source_valid) {
        backend->canvas.full = true;
        backend->canvas.count = 0;
    }
    backend->canvas.source_valid = submit->source_valid;
    backend->canvas.handed_off = true;
    draw->id.value = 0;
    return ESP_OK;
}

esp_err_t present_fb_schedule_canvas(present_backend_t *backend)
{
    if (!backend->canvas.handed_off || backend->canvas.scheduled) {
        return ESP_OK;
    }
    backend->damage_declared = true;
    const esp_display_present_rect_t full = {0, 0, backend->config.width, backend->config.height};
    if (!backend->scan_storage || !backend->resolved_direct) {
        if (backend->canvas.full || backend->canvas.source_valid) {
            present_fb_cover(backend, full);
        } else {
            for (size_t i = 0; i < backend->canvas.count; ++i) {
                present_fb_cover(backend, backend->canvas_areas[i]);
            }
        }
        backend->submitted = true;
    } else if (backend->canvas.full) {
        esp_err_t error = present_fb_submit_resolved_region(backend, full);
        if (error != ESP_OK) {
            return error;
        }
    } else {
        for (size_t i = 0; i < backend->canvas.count; ++i) {
            esp_err_t error = present_fb_submit_resolved_region(backend, backend->canvas_areas[i]);
            if (error != ESP_OK) {
                return error;
            }
        }
    }
    backend->canvas.scheduled = true;
    return ESP_OK;
}
