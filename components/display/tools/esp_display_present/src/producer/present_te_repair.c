/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "present_te_internal.h"
#include "present_mode_internal.h"

esp_err_t present_te_compose_repair_create(
    esp_display_present_te_compose_t *te)
{
    if (te == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    return present_buffer_repair_create(
               &te->repair, te->compose_buffer_count, te->max_damage_areas,
               true, true);
}

void present_te_compose_repair_destroy(
    esp_display_present_te_compose_t *te)
{
    if (te != NULL) {
        present_buffer_repair_destroy(&te->repair);
    }
}

void present_te_discard_writes(esp_display_present_te_compose_t *te)
{
    if (te->compose_written) {
        if (te->compose_buffer_count == 1) {
            te->needs_full_redraw = true;
        } else {
            present_buffer_repair_invalidate(&te->repair);
        }
        te->compose_written = false;
    }
}

/* An AREAS submit may cover the entire surface with overlapping or unordered
 * rectangles. Check only during single-buffer recovery, with no scratch RAM. */
static bool te_areas_cover_surface(const esp_display_present_te_compose_t *te,
                                   const esp_display_present_area_t *areas, size_t count)
{
    for (int y = 0; y < te->logical_height;) {
        int next_y = te->logical_height;
        for (int x = 0; x < te->logical_width;) {
            int next_x = x;
            for (size_t i = 0; i < count; ++i) {
                const esp_display_present_area_t *area = &areas[i];
                if (area->y1 <= y && area->y2 >= y && area->x1 <= x && area->x2 >= next_x) {
                    next_x = area->x2 + 1;
                    if (area->y2 + 1 < next_y) {
                        next_y = area->y2 + 1;
                    }
                }
            }
            if (next_x == x) {
                return false;
            }
            x = next_x;
        }
        y = next_y;
    }
    return true;
}

esp_err_t esp_display_present_te_compose_repair(
    present_frame_ctx_t *ctx, bool *out_repaired)
{
    esp_display_present_te_compose_t *te =
        ctx != NULL ? ctx->mode_ctx : NULL;
    if (out_repaired != NULL) {
        *out_repaired = false;
    }
    if (te == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t copy_ret = present_async_copy_drain(&te->async_copy);
    if (copy_ret != ESP_OK) {
        return copy_ret;
    }
    if (!te->compose_written || (te->needs_full_redraw && ctx->repair.rendered_area_count != 0 &&
                                 !te_areas_cover_surface(te, ctx->repair.rendered_areas, ctx->repair.rendered_area_count))) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!te->repair.enabled || !te->has_active_buffer || te->display_buffer == NULL) {
        return ESP_OK;
    }
    present_buffer_repair_view_t view = {
        .target = te->target,
        .buffer_count = te->compose_buffer_count,
        .display_buffer = te->display_buffer,
        .draw_buffer = te->draw.pixels,
        .logical_width = te->logical_width,
        .logical_height = te->logical_height,
        .physical_width = te->draw.width,
        .physical_height = te->draw.height,
        .physical_stride_bytes = te->draw.stride_bytes,
        .color_bytes = te->draw.color_bytes,
    };
    for (uint8_t index = 0; index < view.buffer_count; ++index) {
        view.buffers[index] = te->draw.buffers[index];
    }
    esp_err_t ret = present_buffer_repair_apply(
                        &te->repair, &view, ctx->repair.rendered_areas,
                        ctx->repair.rendered_area_count);
    if (ret == ESP_OK && out_repaired != NULL) {
        *out_repaired = true;
    }
    return ret;
}
