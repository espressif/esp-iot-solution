/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 * SPDX-License-Identifier: Apache-2.0
 */
#include "core/present_engine_internal.h"
#include <string.h>

static esp_err_t copy_rect_to_surface(const esp_display_present_surface_t *dst,
                                      uint32_t dst_x, uint32_t dst_y, size_t dst_stride,
                                      const uint8_t *src, size_t src_stride,
                                      uint32_t width, uint32_t height, size_t bpp)
{
    size_t row = (size_t)width * bpp;
    if (!dst->pixels || !dst_stride || dst_stride < row) {
        return ESP_ERR_INVALID_SIZE;
    }
    for (uint32_t y = 0; y < height; ++y) {
        size_t dst_off = ((size_t)dst_y + y) * dst_stride + (size_t)dst_x * bpp;
        if (dst_off > dst->capacity_bytes || row > dst->capacity_bytes - dst_off) {
            return ESP_ERR_INVALID_SIZE;
        }
        memcpy((uint8_t *)dst->pixels + dst_off, src + (size_t)y * src_stride, row);
    }
    return ESP_OK;
}

static esp_err_t submit_copy_impl(esp_display_present_engine_t *presenter,
                                  const esp_display_present_copy_submit_t *submit,
                                  uint64_t start, bool *gate_held)
{
    if (!submit || !submit->pixels || !submit->stride_bytes ||
            submit->area.x1 < 0 || submit->area.y1 < 0 ||
            submit->area.x2 < submit->area.x1 || submit->area.y2 < submit->area.y1) {
        return ESP_ERR_INVALID_ARG;
    }
    if (presenter->state != ESP_DISPLAY_PRESENT_ENGINE_RUNNING || !presenter->frame.value || presenter->canceling) {
        return ESP_ERR_INVALID_STATE;
    }
    uint32_t screen_w = presenter->caps.draw_layout.width;
    uint32_t screen_h = presenter->caps.draw_layout.height;
    if ((uint32_t)submit->area.x2 >= screen_w || (uint32_t)submit->area.y2 >= screen_h) {
        return ESP_ERR_INVALID_ARG;
    }
    bool full_surface = presenter->caps.contract != ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_PARTITION;
    if (presenter->caps.contract == ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_FULL &&
            (!submit->full_canvas || submit->area.x1 || submit->area.y1 ||
             (uint32_t)submit->area.x2 != screen_w - 1 || (uint32_t)submit->area.y2 != screen_h - 1 ||
             !submit->is_last)) {
        return ESP_ERR_INVALID_ARG;
    }
    if ((!full_surface && submit->full_canvas) || (!submit->full_canvas && submit->source_valid)) {
        return ESP_ERR_INVALID_ARG;
    }
    size_t bpp = presenter->caps.draw_layout.format == ESP_DISPLAY_PRESENT_FORMAT_RGB565 ? 2 : 3;
    uint32_t width = (uint32_t)(submit->area.x2 - submit->area.x1) + 1;
    uint32_t height = (uint32_t)(submit->area.y2 - submit->area.y1) + 1;
    if (width > SIZE_MAX / bpp) {
        return ESP_ERR_INVALID_SIZE;
    }
    size_t row = width * bpp;
    if (submit->stride_bytes < row || height - 1 > (SIZE_MAX - row) / submit->stride_bytes) {
        return ESP_ERR_INVALID_SIZE;
    }
    const uint8_t *src = submit->pixels;
    if (submit->full_canvas) {
        if ((size_t)submit->area.y1 > SIZE_MAX / submit->stride_bytes) {
            return ESP_ERR_INVALID_SIZE;
        }
        size_t offset = (size_t)submit->area.y1 * submit->stride_bytes;
        size_t col = (size_t)submit->area.x1 * bpp;
        if (offset > submit->capacity_bytes || col > submit->capacity_bytes - offset) {
            return ESP_ERR_INVALID_SIZE;
        }
        size_t start_off = offset + col;
        if ((height - 1) * submit->stride_bytes + row > submit->capacity_bytes - start_off) {
            return ESP_ERR_INVALID_SIZE;
        }
        if (submit->source_valid) {
            size_t full_row = (size_t)screen_w * bpp;
            if (submit->stride_bytes < full_row || screen_h - 1 > (SIZE_MAX - full_row) / submit->stride_bytes ||
                    (size_t)(screen_h - 1) * submit->stride_bytes + full_row > submit->capacity_bytes) {
                return ESP_ERR_INVALID_SIZE;
            }
        }
        src += start_off;
    } else if ((height - 1) * submit->stride_bytes + row > submit->capacity_bytes) {
        return ESP_ERR_INVALID_SIZE;
    }

    esp_err_t ret = present_engine_refresh_fault(presenter);
    if (ret != ESP_OK || presenter->completion.first_error != ESP_OK) {
        return ret != ESP_OK ? ret : presenter->completion.first_error;
    }
    if (!full_surface) {
        if (presenter->held.id.value) {
            return ESP_ERR_INVALID_STATE;
        }
        for (uint32_t offset = 0; offset < height;) {
            esp_display_present_lease_t lease;
            uint64_t buffer_wait = 0;
            ret = present_engine_acquire_buffer_impl(presenter, &lease, NULL,
                                                     present_engine_remaining(start, presenter->timeout),
                                                     false, gate_held, &buffer_wait);
            present_metrics_on_buffer_wait_record(presenter, buffer_wait, ret);
            if (ret != ESP_OK) {
                return ret;
            }
            uint32_t rows = height - offset;
            ret = present_engine_resolve_rows_impl(presenter, &lease, row, height - offset, &rows);
            if (ret == ESP_OK && !rows) {
                ret = ESP_ERR_INVALID_SIZE;
            }
            if (ret == ESP_OK) {
                ret = copy_rect_to_surface(&lease.surface, 0, 0, row,
                                           src + (size_t)offset * submit->stride_bytes,
                                           submit->stride_bytes, width, rows, bpp);
            }
            if (ret != ESP_OK) {
                if (presenter->ops->cancel_region) {
                    (void)presenter->ops->cancel_region(presenter->backend, presenter->frame, presenter->held.id);
                }
                presenter->held = (esp_display_present_lease_t) {
                    0
                };
                return ret;
            }
            esp_display_present_engine_area_t band = {
                submit->area.x1, submit->area.y1 + (int32_t)offset,
                            submit->area.x2, submit->area.y1 + (int32_t)(offset + rows - 1),
            };
            ret = present_engine_submit_buffer_impl(presenter, &lease, &band, row, start, gate_held);
            if (ret != ESP_OK) {
                if (presenter->held.id.value == lease.id.value) {
                    if (presenter->ops->cancel_region) {
                        (void)presenter->ops->cancel_region(presenter->backend, presenter->frame, presenter->held.id);
                    }
                    presenter->held = (esp_display_present_lease_t) {
                        0
                    };
                }
                return ret;
            }
            offset += rows;
        }
        return ESP_OK;
    }

    if (presenter->held.id.value && !presenter->copy_held) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!presenter->ops->report_dirty || !presenter->ops->submit_canvas) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (!presenter->held.id.value) {
        uint64_t buffer_wait = 0;
        ret = present_engine_acquire_buffer_impl(presenter, &presenter->held, NULL,
                                                 present_engine_remaining(start, presenter->timeout),
                                                 false, gate_held, &buffer_wait);
        present_metrics_on_buffer_wait_record(presenter, buffer_wait, ret);
        if (ret != ESP_OK) {
            return ret;
        }
        presenter->copy_held = true;
    }
    ret = copy_rect_to_surface(&presenter->held.surface, (uint32_t)submit->area.x1, (uint32_t)submit->area.y1,
                               presenter->held.surface.layout.stride_bytes,
                               src, submit->stride_bytes, width, height, bpp);
    if (ret != ESP_OK) {
        return ret;
    }
    const esp_display_present_rect_t rect = {
        (uint32_t)submit->area.x1, (uint32_t)submit->area.y1, width, height,
    };
    ret = presenter->ops->report_dirty(presenter->backend, presenter->frame, presenter->held.id, &rect);
    if (ret != ESP_OK || !submit->is_last) {
        return ret;
    }
    esp_display_present_canvas_submit_t canvas_submit = { .source_valid = false };
    for (;;) {
        if (presenter->state != ESP_DISPLAY_PRESENT_ENGINE_RUNNING || presenter->canceling || !presenter->held.id.value) {
            return ESP_ERR_INVALID_STATE;
        }
        ret = present_engine_refresh_fault(presenter);
        if (ret != ESP_OK || presenter->completion.first_error != ESP_OK) {
            return ret != ESP_OK ? ret : presenter->completion.first_error;
        }
        ret = presenter->ops->submit_canvas(presenter->backend, presenter->frame, presenter->held.id, &canvas_submit);
        if (ret == ESP_ERR_NOT_SUPPORTED && !canvas_submit.source_valid &&
                submit->full_canvas && submit->source_valid &&
                presenter->caps.contract == ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_DIRECT) {
            size_t full_row = (size_t)screen_w * bpp;
            if (submit->stride_bytes < full_row || screen_h - 1 > (SIZE_MAX - full_row) / submit->stride_bytes ||
                    (size_t)(screen_h - 1) * submit->stride_bytes + full_row > submit->capacity_bytes) {
                return ESP_ERR_INVALID_SIZE;
            }
            ret = copy_rect_to_surface(&presenter->held.surface, 0, 0,
                                       presenter->held.surface.layout.stride_bytes,
                                       (const uint8_t *)submit->pixels, submit->stride_bytes,
                                       screen_w, screen_h, bpp);
            if (ret != ESP_OK) {
                return ret;
            }
            const esp_display_present_rect_t full = {0, 0, screen_w, screen_h};
            ret = presenter->ops->report_dirty(presenter->backend, presenter->frame, presenter->held.id, &full);
            if (ret != ESP_OK) {
                return ret;
            }
            canvas_submit.source_valid = true;
            continue;
        }
        if (ret != ESP_ERR_NO_MEM && ret != ESP_ERR_TIMEOUT) {
            break;
        }
        ret = present_engine_wait_change(presenter, start, presenter->timeout, gate_held);
        if (ret != ESP_OK) {
            return ret;
        }
    }
    if (ret == ESP_OK) {
        presenter->held = (esp_display_present_lease_t) {
            0
        };
        presenter->copy_held = false;
    }
    return ret;
}

esp_err_t esp_display_present_engine_submit_copy(esp_display_present_engine_t *presenter,
                                                 const esp_display_present_copy_submit_t *submit)
{
    esp_err_t ret = present_engine_check_owner(presenter);
    if (ret != ESP_OK) {
        return ret;
    }
    uint64_t start = present_now_ms();
    if (!present_mutex_take(presenter->gate, presenter->timeout)) {
        return ESP_ERR_TIMEOUT;
    }
    bool gate_held = true;
    ret = submit_copy_impl(presenter, submit, start, &gate_held);
    if (gate_held) {
        present_engine_give_gate(presenter);
    }
    return ret;
}

esp_err_t esp_display_present_engine_submit_buffer(esp_display_present_engine_t *presenter, const esp_display_present_lease_t *lease, const esp_display_present_engine_area_t *area, size_t stride)
{
    esp_err_t ret = present_engine_check_owner(presenter);
    if (ret != ESP_OK) {
        return ret;
    }
    uint64_t start = present_now_ms();
    if (!present_mutex_take(presenter->gate, presenter->timeout)) {
        return ESP_ERR_TIMEOUT;
    }
    bool gate_held = true;
    ret = present_engine_submit_buffer_impl(presenter, lease, area, stride, start, &gate_held);
    if (gate_held) {
        present_engine_give_gate(presenter);
    }
    return ret;
}

esp_err_t esp_display_present_engine_report_dirty(esp_display_present_engine_t *presenter,
                                                  const esp_display_present_lease_t *lease,
                                                  const esp_display_present_engine_area_t *area)
{
    esp_err_t ret = present_engine_check_owner(presenter);
    if (ret != ESP_OK) {
        return ret;
    }
    if (!area || area->x1 < 0 || area->y1 < 0 || area->x2 < area->x1 || area->y2 < area->y1) {
        return ESP_ERR_INVALID_ARG;
    }
    (void)present_mutex_take(presenter->gate, UINT32_MAX);
    if ((uint32_t)area->x2 >= presenter->caps.draw_layout.width ||
            (uint32_t)area->y2 >= presenter->caps.draw_layout.height) {
        present_engine_give_gate(presenter);
        return ESP_ERR_INVALID_ARG;
    }
    if (presenter->state != ESP_DISPLAY_PRESENT_ENGINE_RUNNING || presenter->canceling ||
            presenter->copy_held || !present_engine_valid_lease(presenter, lease)) {
        present_engine_give_gate(presenter);
        return ESP_ERR_INVALID_STATE;
    }
    ret = present_engine_refresh_fault(presenter);
    if (ret != ESP_OK || presenter->completion.first_error != ESP_OK) {
        present_engine_give_gate(presenter);
        return ret != ESP_OK ? ret : presenter->completion.first_error;
    }
    if (!presenter->ops->report_dirty) {
        present_engine_give_gate(presenter);
        return ESP_ERR_NOT_SUPPORTED;
    }
    const esp_display_present_rect_t rect = {
        (uint32_t)area->x1,
        (uint32_t)area->y1,
        (uint32_t)(area->x2 - area->x1) + 1,
        (uint32_t)(area->y2 - area->y1) + 1,
    };
    ret = presenter->ops->report_dirty(presenter->backend, presenter->frame, presenter->held.id, &rect);
    present_engine_give_gate(presenter);
    return ret;
}

esp_err_t esp_display_present_engine_submit_canvas(esp_display_present_engine_t *presenter,
                                                   const esp_display_present_lease_t *lease,
                                                   const esp_display_present_canvas_submit_t *submit)
{
    esp_err_t ret = present_engine_check_owner(presenter);
    if (ret != ESP_OK) {
        return ret;
    }
    if (!submit) {
        return ESP_ERR_INVALID_ARG;
    }
    uint64_t start = present_now_ms();
    if (!present_mutex_take(presenter->gate, presenter->timeout)) {
        return ESP_ERR_TIMEOUT;
    }
    bool gate_held = true;
    for (;;) {
        if (presenter->state != ESP_DISPLAY_PRESENT_ENGINE_RUNNING || presenter->canceling ||
                presenter->copy_held || !present_engine_valid_lease(presenter, lease)) {
            ret = ESP_ERR_INVALID_STATE;
            break;
        }
        ret = present_engine_refresh_fault(presenter);
        if (ret != ESP_OK || presenter->completion.first_error != ESP_OK) {
            ret = ret != ESP_OK ? ret : presenter->completion.first_error;
            break;
        }
        if (!presenter->ops->submit_canvas) {
            ret = ESP_ERR_NOT_SUPPORTED;
            break;
        }
        ret = presenter->ops->submit_canvas(presenter->backend, presenter->frame, presenter->held.id, submit);
        if (ret != ESP_ERR_NO_MEM && ret != ESP_ERR_TIMEOUT) {
            break;
        }
        ret = present_engine_wait_change(presenter, start, presenter->timeout, &gate_held);
        if (ret != ESP_OK) {
            break;
        }
    }
    if (ret == ESP_OK) {
        presenter->held = (esp_display_present_lease_t) {
            0
        };
    }
    if (gate_held) {
        present_engine_give_gate(presenter);
    }
    return ret;
}

esp_err_t present_presenter_submit_lease(esp_display_present_engine_t *presenter, esp_display_present_lease_id_t id, void *pixels,
                                         const esp_display_present_engine_area_t *area, size_t stride)
{
    esp_err_t ret = present_engine_check_owner(presenter);
    if (ret != ESP_OK) {
        return ret;
    }
    uint64_t start = present_now_ms();
    if (!present_mutex_take(presenter->gate, presenter->timeout)) {
        return ESP_ERR_TIMEOUT;
    }
    const esp_display_present_lease_t lease = {
        .id = id,
        .surface = {.pixels = pixels, .capacity_bytes = presenter->held.surface.capacity_bytes}
    };
    bool gate_held = true;
    ret = present_engine_submit_buffer_impl(presenter, &lease, area, stride, start, &gate_held);
    if (gate_held) {
        present_engine_give_gate(presenter);
    }
    return ret;
}
