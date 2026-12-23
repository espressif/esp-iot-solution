/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "backend/present_image_repair.h"
#include "backend/present_coverage.h"
#include "backend/present_rect.h"
#include <string.h>
#include <assert.h>

/* Overflow leaves the exact rectangles intact for bitmap promotion. */
static bool damage_try_add(present_damage_set_t *damage, esp_display_present_rect_t a)
{
    if (damage->full) {
        return true;
    }
    for (size_t i = 0; i < damage->count; i++) {
        if (present_rect_contains(damage->areas[i], a)) {
            return true;
        }
        if (present_rect_contains(a, damage->areas[i])) {
            damage->areas[i] = a;
            return true;
        }
        if (present_rect_merge_adjacent(&damage->areas[i], a)) {
            for (size_t j = 0; j < damage->count;) {
                if (j != i && (present_rect_contains(damage->areas[i], damage->areas[j]) ||
                               present_rect_merge_adjacent(&damage->areas[i], damage->areas[j]))) {
                    damage->areas[j] = damage->areas[--damage->count];
                    if (i == damage->count) {
                        i = j;
                    }
                    j = 0;
                } else {
                    j++;
                }
            }
            return true;
        }
    }
    if (damage->count == PRESENT_MAX_DAMAGE_AREAS) {
        return false;
    }
    damage->areas[damage->count++] = a;
    return true;
}

static void damage_add(present_damage_set_t *damage, esp_display_present_rect_t a)
{
    if (!damage_try_add(damage, a)) {
        damage->full = true;
        damage->count = 0;
    }
}
esp_err_t present_image_init(present_image_builder_t *builder, uint32_t w, uint32_t h, size_t history_slots)
{
    if (!builder || !w || !h || (size_t)w > SIZE_MAX / h || history_slots > PRESENT_IMAGE_SLOTS) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(builder, 0, sizeof(*builder));
    present_image_workspace_t *workspace = present_alloc(sizeof(*workspace));
    if (!workspace) {
        return ESP_ERR_NO_MEM;
    }
    esp_err_t error = present_image_init_in(builder, w, h, history_slots, workspace);
    if (error != ESP_OK) {
        present_free(workspace);
        builder->workspace = NULL;
    } else {
        builder->owns_workspace = true;
    }
    return error;
}
esp_err_t present_image_init_in(present_image_builder_t *builder, uint32_t w, uint32_t h, size_t history_slots,
                                present_image_workspace_t *workspace)
{
    if (!builder || !w || !h || (size_t)w > SIZE_MAX / h || history_slots > PRESENT_IMAGE_SLOTS || (!workspace && history_slots)) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(builder, 0, sizeof(*builder));
    builder->workspace = workspace;
    if (workspace) {
        memset(workspace, 0, sizeof(*workspace));
    }
    size_t pixels = (size_t)w * h;
    builder->coverage_bytes = pixels / 8 + (pixels % 8 != 0);
    /* Common rectangle path has no resident full-screen bitmap. */
    builder->width = w;
    builder->height = h;
    builder->candidate = builder->baseline = builder->published_baseline = SIZE_MAX;
    if (history_slots > 1) {
        builder->stale = present_alloc(present_image_history_memory(history_slots));
        if (!builder->stale) {
            return ESP_ERR_NO_MEM;
        }
        builder->history_slots = history_slots;
    }
    return ESP_OK;
}
size_t present_image_history_memory(size_t history_slots)
{
    return history_slots > 1 ? history_slots * sizeof(present_image_stale_t) : 0;
}
void present_image_deinit(present_image_builder_t *builder)
{
    present_free(builder->coverage);
    builder->coverage = NULL;
    present_free(builder->stale);
    builder->stale = NULL;
    builder->history_slots = 0;
    if (builder->owns_workspace) {
        present_free(builder->workspace);
    }
    builder->workspace = NULL;
    builder->owns_workspace = false;
}
void present_image_reset(present_image_builder_t *builder, uint32_t w, uint32_t h)
{
    assert((size_t)w * h == (size_t)builder->width * builder->height);
    if (builder->published_baseline != SIZE_MAX) {
        present_allocation_drop(&builder->allocations[builder->published_baseline], PRESENT_REF_BASELINE);
    }
    builder->published_baseline = SIZE_MAX;
    builder->width = w;
    builder->height = h;
    builder->latest = 0;
    memset(builder->versions, 0, sizeof(builder->versions));
    if (builder->stale) {
        memset(builder->stale, 0, present_image_history_memory(builder->history_slots));
    }
}
esp_err_t present_image_begin(present_image_builder_t *builder, size_t candidate, size_t baseline)
{
    assert(candidate < PRESENT_IMAGE_SLOTS && (baseline == SIZE_MAX || baseline < PRESENT_IMAGE_SLOTS));
    if (!present_allocation_write(&builder->allocations[candidate], candidate == baseline, builder->allow_scanout_writes)) {
        return ESP_ERR_INVALID_STATE;
    }
    builder->candidate = candidate;
    builder->baseline = baseline;
    builder->baseline_borrow = baseline != SIZE_MAX && baseline != candidate;
    if (builder->baseline_borrow) {
        present_allocation_hold(&builder->allocations[baseline], PRESENT_REF_COPY);
    }
    present_free(builder->coverage);
    builder->coverage = NULL;
    builder->coverage_error = ESP_OK;
    builder->full_covered = false;
    if (builder->workspace) {
        memset(builder->workspace, 0, sizeof(*builder->workspace));
    }
    builder->rect = builder->offset = builder->repaired_pixels = 0;
    builder->repair_ready = false;
    builder->repair_mode = PRESENT_REPAIR_TRACK;
    return ESP_OK;
}
static void bitmap_cover(present_image_builder_t *builder, esp_display_present_rect_t area)
{
    for (uint32_t y = area.y; y < area.y + area.height; ++y) {
        present_coverage_set(builder->coverage, (size_t)y * builder->width + area.x, area.width);
    }
}
/* Exact union may never widen. On fragmentation overflow preserve every
 * existing rectangle in a lazy bitmap. Allocation failure invalidates this
 * build explicitly; it never authorizes baseline repair over new pixels. */
static esp_err_t cover_exact(present_image_builder_t *builder, esp_display_present_rect_t area)
{
    if (builder->coverage_error != ESP_OK) {
        return builder->coverage_error;
    }
    if (builder->full_covered) {
        return ESP_OK;
    }
    if (area.x == 0 && area.y == 0 && area.width == builder->width && area.height == builder->height) {
        builder->full_covered = true;
        return ESP_OK;
    }
    if (builder->coverage) {
        bitmap_cover(builder, area);
        return ESP_OK;
    }
    present_damage_set_t *exact = &builder->workspace->exact;
    if (!damage_try_add(exact, area)) {
        builder->coverage = present_alloc_large(builder->coverage_bytes);
        if (!builder->coverage) {
            return builder->coverage_error = ESP_ERR_NO_MEM;
        }
        for (size_t i = 0; i < exact->count; ++i) {
            bitmap_cover(builder, exact->areas[i]);
        }
        bitmap_cover(builder, area);
        exact->full = true;
        exact->count = 0;
    } else if (!exact->full && exact->count == 1 && exact->areas[0].x == 0 && exact->areas[0].y == 0 &&
               exact->areas[0].width == builder->width && exact->areas[0].height == builder->height) {
        builder->full_covered = true;
    }
    return ESP_OK;
}
static void transpose_exact(present_damage_set_t *exact);

/* A rejected seal can reopen the frame. Keep accepted writes and seeds in
 * physical coordinates, but rebuild the repair plan after any new input. */
static void invalidate_repair(present_image_builder_t *builder)
{
    if (!builder->repair_ready) {
        return;
    }
    if (builder->repair_mode == PRESENT_REPAIR_COLUMNS) {
        transpose_exact(&builder->workspace->exact);
    }
    builder->repair_ready = false;
    builder->repair_mode = PRESENT_REPAIR_TRACK;
    builder->rect = builder->offset = 0;
    builder->workspace->repair.count = 0;
    builder->workspace->repair.full = false;
}

esp_err_t present_image_cover(present_image_builder_t *builder, esp_display_present_rect_t area)
{
    assert(present_valid_rect(builder->width, builder->height, &area));
    if (!builder->workspace) {
        if (area.x || area.y || area.width != builder->width || area.height != builder->height) {
            return ESP_ERR_INVALID_ARG;
        }
        builder->full_covered = true;
        return ESP_OK;
    }
    invalidate_repair(builder);
    esp_err_t error = cover_exact(builder, area);
    if (error != ESP_OK) {
        return error;
    }
    damage_add(&builder->workspace->writes, area);
    if (builder->full_covered) {
        builder->workspace->writes.full = true;
        builder->workspace->writes.count = 0;
    }
    return ESP_OK;
}
esp_err_t present_image_seed(present_image_builder_t *builder, esp_display_present_rect_t area)
{
    assert(present_valid_rect(builder->width, builder->height, &area));
    if (!builder->workspace) {
        return ESP_ERR_INVALID_STATE;
    }
    invalidate_repair(builder);
    damage_add(&builder->workspace->seeded, area);
    return ESP_OK;
}
static uint32_t rect_run_end(const esp_display_present_rect_t *areas, size_t count, uint32_t x, uint32_t y)
{
    uint32_t end = x;
    for (size_t pass = 0; pass < count; ++pass) {
        uint32_t before = end;
        for (size_t i = 0; i < count; ++i) {
            esp_display_present_rect_t a = areas[i];
            if (y >= a.y && y - a.y < a.height && a.x <= end && a.x + a.width > end) {
                end = a.x + a.width;
            }
        }
        if (before == end) {
            break;
        }
    }
    return end;
}
static uint32_t exact_run_end(const present_image_builder_t *builder, uint32_t x, uint32_t y)
{
    const present_damage_set_t *exact = &builder->workspace->exact;
    return rect_run_end(exact->areas, exact->count, x, y);
}
static uint32_t seeded_run_end(const present_image_builder_t *builder, uint32_t x, uint32_t y)
{
    const present_damage_set_t *seeded = &builder->workspace->seeded;
    return seeded->full ? builder->width : rect_run_end(seeded->areas, seeded->count, x, y);
}
static bool seeded_contains(const present_image_builder_t *builder, uint32_t x, uint32_t y)
{
    if (builder->workspace->seeded.full) {
        return true;
    }
    for (size_t i = 0; i < builder->workspace->seeded.count; ++i) {
        esp_display_present_rect_t a = builder->workspace->seeded.areas[i];
        if (x >= a.x && y >= a.y && x - a.x < a.width && y - a.y < a.height) {
            return true;
        }
    }
    return false;
}
bool present_image_full(const present_image_builder_t *builder)
{
    if (builder->coverage_error != ESP_OK) {
        return false;
    }
    if (builder->full_covered) {
        return true;
    }
    if (!builder->workspace) {
        return false;
    }
    if (builder->coverage) {
        return present_coverage_full(builder->coverage, (size_t)builder->width * builder->height);
    }
    uint32_t width = builder->repair_mode == PRESENT_REPAIR_COLUMNS ? builder->height : builder->width;
    uint32_t height = builder->repair_mode == PRESENT_REPAIR_COLUMNS ? builder->width : builder->height;
    for (uint32_t y = 0; y < height; ++y) {
        uint32_t end = exact_run_end(builder, 0, y);
        /* Whole repairs are recorded by advancing the cursor. Only accepted
         * rectangles can contribute to the effective coverage. */
        while (end < width && builder->repair_mode == PRESENT_REPAIR_RECTS) {
            uint32_t next = rect_run_end(builder->workspace->repair.areas, builder->rect, end, y);
            if (next == end) {
                break;
            }
            end = exact_run_end(builder, next, y);
        }
        if (end != width) {
            return false;
        }
    }
    return true;
}

/* A horizontal band has at most one gap per active rectangle plus one.
 * Disjoint rows need at most 2N+1 bands and N active rectangles in total.
 * Avoid quadratic splitting of staggered tall rectangles beyond that budget. */
static bool bounded_bands(const present_damage_set_t *exact, uint32_t height)
{
    size_t spans = 0;
    for (uint32_t y = 0; y < height;) {
        uint32_t next = height;
        ++spans;
        for (size_t i = 0; i < exact->count; ++i) {
            esp_display_present_rect_t a = exact->areas[i];
            uint32_t end = a.y + a.height;
            if (end <= y) {
                continue;
            }
            spans += a.y <= y;
            uint32_t edge = a.y > y ? a.y : end;
            if (edge < next) {
                next = edge;
            }
        }
        if (spans > 3 * exact->count + 1) {
            return false;
        }
        y = next;
    }
    return true;
}

static esp_display_present_rect_t transpose(esp_display_present_rect_t r)
{
    return (esp_display_present_rect_t) {
        r.y, r.x, r.height, r.width
    };
}

static void transpose_exact(present_damage_set_t *exact)
{
    for (size_t i = 0; i < exact->count; ++i) {
        exact->areas[i] = transpose(exact->areas[i]);
    }
}

/* On overflow the previous baseline still records the latest writes. Its
 * history is sufficient only if new writes replace the entire older prefix. */
static const present_image_stale_t *recover_history(const present_image_builder_t *builder,
                                                    const present_image_stale_t *prefix)
{
    const present_damage_set_t *exact = &builder->workspace->exact;
    if (!prefix->count || builder->versions[builder->baseline] != builder->latest) {
        return NULL;
    }
    for (size_t i = 0; i < prefix->count; ++i) {
        size_t j = 0;
        while (j < exact->count && !present_rect_contains(exact->areas[j], prefix->areas[i])) {
            ++j;
        }
        if (j == exact->count) {
            return NULL;
        }
    }
    for (size_t i = 0; i < builder->history_slots; ++i) {
        if (builder->versions[i] && builder->versions[i] == builder->latest - 1 && !builder->stale[i].full) {
            return &builder->stale[i];
        }
    }
    return NULL;
}

/* Avoid a full repair or a coverage bitmap only when every copy is
 * independent of both the new writes and the other missing regions. */
static bool prepare_whole_rects(present_image_builder_t *builder, const present_image_stale_t *stale)
{
    present_image_workspace_t *ws = builder->workspace;
    if (builder->coverage || ws->seeded.count || ws->seeded.full) {
        return false;
    }
    if (stale->full) {
        stale = recover_history(builder, stale);
        if (!stale) {
            return false;
        }
    }
    size_t count = 0;
    for (size_t i = 0; i < stale->count; ++i) {
        esp_display_present_rect_t area = stale->areas[i];
        size_t j = 0;
        while (j < ws->exact.count && !present_rect_overlap(area, ws->exact.areas[j])) {
            ++j;
        }
        if (j < ws->exact.count) {
            if (present_rect_contains(ws->exact.areas[j], area)) {
                continue; /* Already redrawn. A partial overlap still needs the sweep. */
            }
            return false;
        }
        for (j = 0; j < count; ++j) {
            if (present_rect_overlap(area, ws->repair.areas[j])) {
                return false;
            }
        }
        ws->repair.areas[count++] = area;
    }
    ws->repair.count = count;
    builder->repair_mode = PRESENT_REPAIR_RECTS;
    return true;
}

void present_image_prepare_repair(present_image_builder_t *builder, bool direct)
{
    if (!builder->workspace || builder->repair_ready) {
        return;
    }
    builder->repair_ready = true;
    if (builder->coverage_error != ESP_OK || builder->full_covered || builder->baseline == SIZE_MAX || builder->baseline == builder->candidate) {
        return;
    }
    uint64_t from = builder->versions[builder->candidate], to = builder->versions[builder->baseline];
    if (direct || !from || !to || from > to || !builder->stale || builder->candidate >= builder->history_slots) {
        builder->workspace->repair.full = true;
    } else {
        const present_image_stale_t *stale = &builder->stale[builder->candidate];
        if ((stale->full || stale->count + builder->workspace->exact.count > PRESENT_MAX_DAMAGE_AREAS) &&
                prepare_whole_rects(builder, stale)) {
            return;
        }
        if (stale->full) {
            builder->workspace->repair.full = true;
        } else {
            for (size_t i = 0; i < stale->count; ++i) {
                damage_add(&builder->workspace->repair, stale->areas[i]);
            }
        }
    }
    if (builder->workspace->repair.full) {
        /* A single full repair has no overlapping history to revisit. Keep
         * write rectangles immutable and track accepted gaps by cursor alone
         * so repairs cannot force a coverage bitmap. */
        present_image_workspace_t *ws = builder->workspace;
        ws->repair.count = 1;
        ws->repair.areas[0] = (esp_display_present_rect_t) {
            0, 0, builder->width, builder->height
        };
        if (!builder->coverage && !ws->seeded.count && !ws->seeded.full) {
            if (bounded_bands(&ws->exact, builder->height)) {
                builder->repair_mode = PRESENT_REPAIR_ROWS;
                return;
            }
            /* Staggered columns can split a horizontal sweep quadratically.
             * Reuse the same bounded sweep on the other axis. Only private
             * repair state changes axes, never the write history or pixels. */
            transpose_exact(&ws->exact);
            if (bounded_bands(&ws->exact, builder->width)) {
                ws->repair.areas[0] = transpose(ws->repair.areas[0]);
                builder->repair_mode = PRESENT_REPAIR_COLUMNS;
            } else {
                transpose_exact(&ws->exact);
            }
        }
    }
}
static bool covered(const present_image_builder_t *builder, size_t i)
{
    if (builder->full_covered || seeded_contains(builder, (uint32_t)(i % builder->width), (uint32_t)(i / builder->width))) {
        return true;
    }
    if (builder->coverage) {
        return (builder->coverage[i / 8] & (1u << (i % 8))) != 0;
    }
    uint32_t x = i % builder->width, y = i / builder->width;
    return exact_run_end(builder, x, y) > x;
}
static bool row_uncovered(const present_image_builder_t *builder, uint32_t y, uint32_t x, uint32_t width)
{
    if (builder->full_covered || builder->workspace->seeded.full) {
        return false;
    }
    if (builder->coverage && !present_coverage_all_zero(builder->coverage, (size_t)y * builder->width + x, width)) {
        return false;
    }
    for (size_t i = 0; !builder->coverage && i < builder->workspace->exact.count; ++i) {
        esp_display_present_rect_t a = builder->workspace->exact.areas[i];
        if (y >= a.y && y - a.y < a.height && a.x < x + width && x < a.x + a.width) {
            return false;
        }
    }
    for (size_t i = 0; i < builder->workspace->seeded.count; ++i) {
        esp_display_present_rect_t a = builder->workspace->seeded.areas[i];
        if (y >= a.y && y - a.y < a.height && a.x < x + width && x < a.x + a.width) {
            return false;
        }
    }
    return true;
}
/* A historical rectangle fully initialized by one exact write/seed needs no
 * row scan. A bounding box or bitmap fallback is not proof of coverage. */
static bool rectangle_initialized(const present_image_builder_t *builder, esp_display_present_rect_t area)
{
    if (builder->full_covered || builder->workspace->seeded.full) {
        return true;
    }
    if (!builder->coverage) {
        for (size_t i = 0; i < builder->workspace->exact.count; ++i) {
            if (present_rect_contains(builder->workspace->exact.areas[i], area)) {
                return true;
            }
        }
    }
    for (size_t i = 0; i < builder->workspace->seeded.count; ++i) {
        if (present_rect_contains(builder->workspace->seeded.areas[i], area)) {
            return true;
        }
    }
    return false;
}
/* Rectangle coverage is constant between successive vertical edges. Recompute
 * after each accepted repair, since mark_repaired may add an edge or switch to
 * the bitmap representation. This helper is only used without a bitmap. */
static uint32_t coverage_band_end(const present_image_builder_t *builder, uint32_t y, uint32_t limit)
{
    const present_damage_set_t *sets[] = { &builder->workspace->exact, &builder->workspace->seeded };
    for (size_t set = 0; set < sizeof(sets) / sizeof(sets[0]); ++set) {
        for (size_t i = 0; i < sets[set]->count; ++i) {
            esp_display_present_rect_t area = sets[set]->areas[i];
            uint32_t bottom = area.y + area.height;
            if (area.y > y && area.y < limit) {
                limit = area.y;
            }
            if (bottom > y && bottom < limit) {
                limit = bottom;
            }
        }
    }
    return limit;
}
bool present_image_next_repair(present_image_builder_t *builder, esp_display_present_rect_t *out)
{
    if (!builder->workspace) {
        return false;
    }
    assert(builder->repair_ready);
    if (builder->coverage_error != ESP_OK) {
        return false;
    }
    /* Every span is independent. Do not split a tall
     * column at unrelated writes elsewhere on the same rows. */
    if (builder->repair_mode == PRESENT_REPAIR_RECTS) {
        if (builder->rect == builder->workspace->repair.count) {
            return false;
        }
        *out = builder->workspace->repair.areas[builder->rect];
        return true;
    }
    while (builder->rect < builder->workspace->repair.count) {
        esp_display_present_rect_t a = builder->workspace->repair.areas[builder->rect];
        if (rectangle_initialized(builder, a)) {
            builder->rect++;
            builder->offset = 0;
            continue;
        }
        size_t count = (size_t)a.width * a.height;
        uint32_t ry = (uint32_t)(builder->offset / a.width);
        uint32_t rx = (uint32_t)(builder->offset % a.width);
        while (ry < a.height) {
            uint32_t y = a.y + ry;
            size_t row_base = (size_t)y * builder->width;
            /* Fast skip over covered pixels on this row, 8 pixels at a time when byte-aligned. */
            while (rx < a.width) {
                size_t bit = row_base + a.x + rx;
                if (builder->coverage && bit % 8 == 0 && rx + 8 <= a.width && builder->coverage[bit / 8] == 0xff) {
                    rx += 8;
                    continue;
                }
                if (!builder->coverage) {
                    uint32_t end = builder->full_covered ? a.x + a.width : exact_run_end(builder, a.x + rx, y);
                    uint32_t seeded_end = seeded_run_end(builder, a.x + rx, y);
                    if (seeded_end > end) {
                        end = seeded_end;
                    }
                    if (end == a.x + rx) {
                        break;
                    }
                    rx = end < a.x + a.width ? end - a.x : a.width;
                    continue;
                }
                if (!covered(builder, bit)) {
                    break;
                }
                rx++;
            }
            if (rx >= a.width) {
                ry = builder->coverage ? ry + 1 : coverage_band_end(builder, y, a.y + a.height) - a.y;
                rx = 0;
                continue;
            }
            uint32_t x = a.x + rx;
            uint32_t end = x + 1;
            uint32_t limit = a.x + a.width;
            if (!builder->coverage) {
                /* Find the next covered interval from rectangle boundaries. */
                end = limit;
                for (size_t i = 0; i < builder->workspace->exact.count; ++i) {
                    esp_display_present_rect_t covered_area = builder->workspace->exact.areas[i];
                    if (y >= covered_area.y && y - covered_area.y < covered_area.height &&
                            covered_area.x > x && covered_area.x < end) {
                        end = covered_area.x;
                    }
                }
                for (size_t i = 0; i < builder->workspace->seeded.count; ++i) {
                    esp_display_present_rect_t covered_area = builder->workspace->seeded.areas[i];
                    if (y >= covered_area.y && y - covered_area.y < covered_area.height &&
                            covered_area.x > x && covered_area.x < end) {
                        end = covered_area.x;
                    }
                }
            }
            while (builder->coverage && end < limit) {
                size_t bit = row_base + end;
                if (builder->coverage && bit % 8 == 0 && end + 8 <= limit && builder->coverage[bit / 8] == 0x00) {
                    end += 8;
                    continue;
                }
                if (covered(builder, bit)) {
                    break;
                }
                end++;
            }
            uint32_t span_w = end - x;
            uint32_t rows = builder->coverage ? 1 : coverage_band_end(builder, y, a.y + a.height) - y;
            while (builder->repair_mode == PRESENT_REPAIR_TRACK && ry + rows < a.height &&
                    row_uncovered(builder, y + rows, x, span_w)) {
                rows = builder->coverage ? rows + 1 : coverage_band_end(builder, y + rows, a.y + a.height) - y;
            }
            /* Peek only: an executor rejection must leave this span retryable.
             * mark_repaired advances the cursor only after acceptance. */
            *out = (esp_display_present_rect_t) {
                x, y, span_w, rows
            };
            if (builder->repair_mode == PRESENT_REPAIR_COLUMNS) {
                *out = transpose(*out);
            }
            return true;
        }
        builder->offset = count;
        builder->rect++;
        builder->offset = 0;
    }
    if (builder->repair_mode != PRESENT_REPAIR_TRACK) {
        builder->full_covered = true;
    }
    return false;
}
esp_err_t present_image_mark_repaired(present_image_builder_t *builder, const esp_display_present_rect_t *area)
{
    if (!builder->workspace) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t error = builder->repair_mode != PRESENT_REPAIR_TRACK ? ESP_OK : cover_exact(builder, *area);
    if (error == ESP_OK) {
        builder->repaired_pixels += (size_t)area->width * area->height;
        if (builder->repair_mode == PRESENT_REPAIR_RECTS) {
            builder->rect++;
            return ESP_OK;
        }
        esp_display_present_rect_t repair = builder->workspace->repair.areas[builder->rect];
        esp_display_present_rect_t span = builder->repair_mode == PRESENT_REPAIR_COLUMNS ? transpose(*area) : *area;
        uint32_t rx = span.x - repair.x, ry = span.y - repair.y;
        uint32_t next_rx = rx + span.width, next_ry = ry;
        if (next_rx >= repair.width) {
            next_rx = 0;
            next_ry = (builder->repair_mode != PRESENT_REPAIR_TRACK || rx == 0) ? ry + span.height : ry + 1;
        }
        builder->offset = (size_t)next_ry * repair.width + next_rx;
    }
    return error;
}

esp_err_t present_image_commit(present_image_builder_t *builder)
{
    if (builder->coverage_error != ESP_OK) {
        return builder->coverage_error;
    }
    if (builder->latest == UINT64_MAX) {
        return ESP_ERR_NO_MEM;
    }
    present_allocation_written(&builder->allocations[builder->candidate]);
    if (builder->baseline_borrow) {
        present_allocation_drop(&builder->allocations[builder->baseline], PRESENT_REF_COPY);
        builder->baseline_borrow = false;
    }
    if (builder->published_baseline != SIZE_MAX) {
        present_allocation_drop(&builder->allocations[builder->published_baseline], PRESENT_REF_BASELINE);
    }
    present_allocation_hold(&builder->allocations[builder->candidate], PRESENT_REF_BASELINE);
    builder->published_baseline = builder->candidate;
    uint64_t v = ++builder->latest;
    builder->versions[builder->candidate] = v;
    for (size_t i = 0; i < builder->history_slots; ++i) {
        present_image_stale_t *stale = &builder->stale[i];
        if (i == builder->candidate) {
            memset(stale, 0, sizeof(*stale));
            continue;
        }
        if (stale->full) {
            stale->count = 0; /* The previous overflow prefix is now too old. */
            continue;
        }
        if (!builder->versions[i] || builder->workspace->writes.full) {
            stale->full = true;
            stale->count = 0;
            continue;
        }
        /* Reuse the conservative merge algorithm without widening current
         * frame coverage. Overflow affects this image only. */
        present_damage_set_t merged = {0};
        for (size_t j = 0; j < stale->count; ++j) {
            damage_add(&merged, stale->areas[j]);
        }
        for (size_t j = 0; j < builder->workspace->writes.count; ++j) {
            damage_add(&merged, builder->workspace->writes.areas[j]);
        }
        stale->full = merged.full || merged.count > PRESENT_IMAGE_STALE_AREAS;
        if (stale->full) {
            /* Keep the previous prefix for exactly one generation. */
            continue;
        }
        stale->count = merged.count;
        if (stale->count) {
            memcpy(stale->areas, merged.areas, stale->count * sizeof(*stale->areas));
        }
    }
    return ESP_OK;
}
void present_image_cancel(present_image_builder_t *builder)
{
    if (builder->candidate < PRESENT_IMAGE_SLOTS) {
        if (builder->allocations[builder->candidate].writer) {
            present_allocation_written(&builder->allocations[builder->candidate]);
        }
        if (builder->published_baseline == builder->candidate) {
            present_allocation_drop(&builder->allocations[builder->candidate], PRESENT_REF_BASELINE);
            builder->published_baseline = SIZE_MAX;
        }
        builder->versions[builder->candidate] = 0;
        if (builder->candidate < builder->history_slots) {
            builder->stale[builder->candidate].full = true;
            builder->stale[builder->candidate].count = 0;
        }
    }
    if (builder->baseline_borrow) {
        present_allocation_drop(&builder->allocations[builder->baseline], PRESENT_REF_COPY);
        builder->baseline_borrow = false;
    }
}
