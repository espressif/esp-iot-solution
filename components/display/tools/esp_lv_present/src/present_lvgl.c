/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 * SPDX-License-Identifier: Apache-2.0
 */
#include "present_lvgl.h"
#include <limits.h>
#include <string.h>

#if LVGL_VERSION_MAJOR != 9 || LVGL_VERSION_MINOR < 5
#error "Binding requires LVGL 9.5 or newer"
#endif

/* Maximum present draw pool size, including PARTITION tile pools. */
enum { DRAW_BUFFER_POOL_CAPACITY = 16 };

/* Draw storage ownership modes. */
typedef enum {
    DRAW_BUFFER_OWNED,
    DRAW_BUFFER_TILE_LEASE,
    DRAW_BUFFER_CANVAS_LEASE,
} draw_buffer_mode_t;

struct esp_lv_present_native {
    esp_display_present_engine_t *engine;
    lv_display_t *display;
    lv_draw_buf_t *owned_draw_buffer;
    struct {
        void *buffer_pixels[2];
        size_t buffer_count;
        lv_draw_buf_t sync_draw_buffer;
    } direct;
    esp_display_present_backend_caps_t backend_caps;
    size_t bytes_per_pixel;
    lv_color_format_t color_format;
    uint32_t tile_row_capacity;
    draw_buffer_mode_t buffer_mode;
    /* An engine frame is open until commit/cancel succeeds, independently of LVGL refresh. */
    bool frame_open;
    bool canvas_lease_ready;
    bool canvas_content_valid;
    struct {
        lv_timer_t *retry_timer;
        uint32_t started_ms;
        uint32_t timeout_ms;
        bool pending;
    } canvas_wait;
    struct {
        bool refresh_active;
        bool closing;
    } lifecycle;
    bool tile_lease_needed;
    lv_draw_buf_t leased_draw_buffer;
    esp_display_present_lease_t draw_lease;
    esp_err_t first_error;
};

/* Storage strategy, independent of whether a lease is currently held. */
static bool uses_leased_draw_storage(const esp_lv_present_native_t *binding)
{
    return binding->buffer_mode != DRAW_BUFFER_OWNED;
}

static bool uses_canvas_lease(const esp_lv_present_native_t *binding)
{
    return binding->buffer_mode == DRAW_BUFFER_CANVAS_LEASE;
}

static bool uses_direct_canvas_lease(const esp_lv_present_native_t *binding)
{
    return uses_canvas_lease(binding) && binding->backend_caps.contract == ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_DIRECT;
}

static bool needs_owned_draw_storage(draw_buffer_mode_t buffer_mode)
{
    return buffer_mode == DRAW_BUFFER_OWNED;
}

static esp_err_t compute_tile_lease_geometry(size_t capacity_bytes, uint32_t stride_bytes, uint32_t max_rows,
                                             size_t *out_usable_bytes, uint32_t *out_draw_rows)
{
    if (!stride_bytes || !max_rows) {
        return ESP_ERR_INVALID_SIZE;
    }
    /* LVGL 9.6+ rounds reshape sizes up to LV_DRAW_BUF_ALIGN. Keep usable_bytes
     * aligned down so LV_ROUND_UP(stride * rows, LV_DRAW_BUF_ALIGN) <= usable_bytes. */
    size_t usable_bytes = capacity_bytes - (capacity_bytes % LV_DRAW_BUF_ALIGN);
    if (usable_bytes > UINT32_MAX) {
        usable_bytes = UINT32_MAX - (UINT32_MAX % LV_DRAW_BUF_ALIGN);
    }
    uint32_t available_rows = (uint32_t)(usable_bytes / stride_bytes);
    if (!available_rows) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    *out_usable_bytes = usable_bytes;
    *out_draw_rows = max_rows < available_rows ? max_rows : available_rows;
    return ESP_OK;
}

static esp_err_t init_tile_lease_descriptor(esp_lv_present_native_t *binding, uint32_t width, uint32_t draw_rows,
                                            uint32_t stride_bytes, size_t usable_bytes)
{
    if (lv_draw_buf_init(&binding->leased_draw_buffer, width, 0, binding->color_format,
                         stride_bytes, NULL, (uint32_t)usable_bytes) != LV_RESULT_OK) {
        return ESP_ERR_INVALID_SIZE;
    }
    binding->leased_draw_buffer.header.h = draw_rows;
    return ESP_OK;
}

static esp_err_t copy_and_submit_region(esp_lv_present_native_t *binding, const lv_area_t *flush_area, uint8_t *rendered_pixels, bool is_last)
{
    if (!flush_area || !rendered_pixels || flush_area->x1 < 0 || flush_area->y1 < 0 || flush_area->x2 < flush_area->x1 || flush_area->y2 < flush_area->y1 ||
            (uint32_t)flush_area->x2 >= binding->backend_caps.draw_layout.width || (uint32_t)flush_area->y2 >= binding->backend_caps.draw_layout.height) {
        return ESP_ERR_INVALID_ARG;
    }
    lv_draw_buf_t *source_draw_buffer = lv_display_get_buf_active(binding->display);
    if (!source_draw_buffer || !source_draw_buffer->data) {
        return ESP_ERR_INVALID_STATE;
    }
    size_t stride_bytes = source_draw_buffer->header.stride;
    bool full_canvas = binding->backend_caps.contract != ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_PARTITION;
    uintptr_t buffer_address = (uintptr_t)source_draw_buffer->data, source_address = (uintptr_t)rendered_pixels;
    if (!stride_bytes || source_address < buffer_address || source_address - buffer_address > source_draw_buffer->data_size || (full_canvas && source_address != buffer_address)) {
        return ESP_ERR_INVALID_SIZE;
    }
    if (!binding->frame_open) {
        /* submit_copy() consumes the LVGL-owned source synchronously. */
        const esp_display_present_frame_request_t frame_request = {
            .resolved_pixels = binding->backend_caps.contract == ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_DIRECT &&
            !binding->backend_caps.writes_active_scanout
        };
        esp_err_t error = esp_display_present_engine_begin_next_frame(binding->engine, &frame_request);
        if (error != ESP_OK) {
            return error;
        }
        binding->frame_open = true;
    }
    const esp_display_present_copy_submit_t copy_request = {
        .pixels = rendered_pixels,
        .capacity_bytes = source_draw_buffer->data_size - (size_t)(source_address - buffer_address),
        .stride_bytes = stride_bytes,
        .area = {flush_area->x1, flush_area->y1, flush_area->x2, flush_area->y2},
        .full_canvas = full_canvas,
        .source_valid = full_canvas &&
        binding->backend_caps.contract == ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_DIRECT &&
        binding->canvas_content_valid,
        .is_last = is_last,
    };
    return esp_display_present_engine_submit_copy(binding->engine, &copy_request);
}

static void unbind_leased_pixels(esp_lv_present_native_t *binding)
{
    binding->canvas_lease_ready = false;
    if (binding->owned_draw_buffer) {
        /* A failed rotation can retain the old owned descriptor while paused. */
        lv_display_set_draw_buffers(binding->display, binding->owned_draw_buffer, NULL);
    } else {
        /* Keep descriptors/sync history, revoke every borrowed pixel address. */
        binding->leased_draw_buffer.data = NULL;
        binding->leased_draw_buffer.unaligned_data = NULL;
        binding->direct.sync_draw_buffer.data = NULL;
        binding->direct.sync_draw_buffer.unaligned_data = NULL;
    }
}

static void pause_refresh_on_error(esp_lv_present_native_t *binding, esp_err_t error)
{
    if (binding->first_error == ESP_OK) {
        binding->first_error = error;
    }
    lv_timer_pause(lv_display_get_refr_timer(binding->display));
    if (binding->canvas_wait.retry_timer) {
        lv_timer_pause(binding->canvas_wait.retry_timer);
        binding->canvas_wait.pending = false;
    }
    if (uses_leased_draw_storage(binding)) {
        binding->tile_lease_needed = false;
        unbind_leased_pixels(binding);
    }
    if (esp_display_present_engine_cancel_frame(binding->engine) == ESP_OK) {
        binding->frame_open = false;
    }
}

static void on_invalidate_area(lv_event_t *event)
{
    esp_lv_present_native_t *binding = lv_event_get_user_data(event);
    lv_area_t *invalidated_area = lv_event_get_param(event);
    if (!invalidated_area || invalidated_area->x1 < 0 || invalidated_area->y1 < 0 || invalidated_area->x2 < invalidated_area->x1 || invalidated_area->y2 < invalidated_area->y1) {
        return;
    }
    esp_display_present_rect_t dirty_rect = {invalidated_area->x1, invalidated_area->y1, invalidated_area->x2 - invalidated_area->x1 + 1, invalidated_area->y2 - invalidated_area->y1 + 1}, render_rect;
    esp_err_t error = esp_display_present_engine_resolve_render_area(binding->engine, &dirty_rect, &render_rect);
    if (error != ESP_OK) {
        pause_refresh_on_error(binding, error);
        return;
    }
    invalidated_area->x1 = render_rect.x;
    invalidated_area->y1 = render_rect.y;
    invalidated_area->x2 = render_rect.x + render_rect.width - 1;
    invalidated_area->y2 = render_rect.y + render_rect.height - 1;
}

/* A single LVGL descriptor is rebound only after all drawing for the previous
 * band has drained. Presenter remains the authority for tile availability. */
/* LVGL calls this after shaping the next single-buffer band and preparing
 * its layer, but before adding draw tasks. Preserve that shape: only exchange
 * storage, never reset the header or layer clip coordinates here. */
static void on_flush_wait_start(lv_event_t *event)
{
    esp_lv_present_native_t *binding = lv_event_get_user_data(event);
    if (!binding->tile_lease_needed || binding->first_error != ESP_OK) {
        return;
    }
    binding->tile_lease_needed = false;
    if (!binding->frame_open) {
        const esp_display_present_frame_request_t frame_request = {0};
        esp_err_t error = esp_display_present_engine_begin_next_frame(binding->engine, &frame_request);
        if (error != ESP_OK) {
            pause_refresh_on_error(binding, error);
            return;
        }
        binding->frame_open = true;
    }
    esp_err_t error = esp_display_present_engine_acquire_buffer(binding->engine, &binding->draw_lease);
    if (error != ESP_OK) {
        unbind_leased_pixels(binding);
        pause_refresh_on_error(binding, error);
        return;
    }
    binding->leased_draw_buffer.data = binding->draw_lease.surface.pixels;
    binding->leased_draw_buffer.unaligned_data = binding->draw_lease.surface.pixels;
}

/* Borrow after layout has established damage, before DIRECT synchronization.
 * No owned pixel canvas is needed for FULL, physical two-buffer DIRECT, or
 * single logical-canvas DIRECT (rotated / byte-swapped). */
static esp_err_t acquire_canvas_lease(esp_lv_present_native_t *binding, bool nonblocking)
{
    if (binding->frame_open && binding->canvas_lease_ready) {
        return ESP_OK;
    }
    const esp_display_present_frame_request_t frame_request = {
        .resolved_pixels = binding->backend_caps.contract == ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_DIRECT
    };
    esp_err_t error;
    if (!binding->frame_open) {
        error = nonblocking ? esp_display_present_engine_try_begin_next_frame(binding->engine, &frame_request) :
                esp_display_present_engine_begin_next_frame(binding->engine, &frame_request);
        if (error != ESP_OK) {
            return error;
        }
        binding->frame_open = true;
    }
    error = nonblocking ? esp_display_present_engine_try_acquire_buffer(binding->engine, &binding->draw_lease) :
            esp_display_present_engine_acquire_buffer(binding->engine, &binding->draw_lease);
    if (error != ESP_OK) {
        return error;
    }
    if (uses_direct_canvas_lease(binding)) {
        bool buffer_in_pool = false;
        for (size_t buffer_index = 0; buffer_index < binding->direct.buffer_count; ++buffer_index) {
            buffer_in_pool |= binding->draw_lease.surface.pixels == binding->direct.buffer_pixels[buffer_index];
        }
        if (!buffer_in_pool) {
            return ESP_ERR_INVALID_STATE;
        }
    }
    if (lv_draw_buf_align(binding->draw_lease.surface.pixels, binding->color_format) != binding->draw_lease.surface.pixels) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    size_t usable_bytes = binding->draw_lease.surface.capacity_bytes -
                          (binding->draw_lease.surface.capacity_bytes % LV_DRAW_BUF_ALIGN);
    if (usable_bytes > UINT32_MAX) {
        usable_bytes = UINT32_MAX - (UINT32_MAX % LV_DRAW_BUF_ALIGN);
    }
    const size_t required_bytes = LV_ROUND_UP((size_t)binding->backend_caps.draw_layout.stride_bytes *
                                              binding->backend_caps.draw_layout.height, LV_DRAW_BUF_ALIGN);
    if (usable_bytes < required_bytes ||
            lv_draw_buf_init(&binding->leased_draw_buffer, binding->backend_caps.draw_layout.width, binding->backend_caps.draw_layout.height,
                             binding->color_format, binding->backend_caps.draw_layout.stride_bytes, binding->draw_lease.surface.pixels,
                             (uint32_t)usable_bytes) != LV_RESULT_OK) {
        return ESP_ERR_INVALID_SIZE;
    }
    lv_draw_buf_t *sync_draw_buffer = NULL;
    if (uses_direct_canvas_lease(binding) && binding->direct.buffer_count == 2) {
        void *sync_pixels = binding->draw_lease.surface.pixels == binding->direct.buffer_pixels[0] ?
                            binding->direct.buffer_pixels[1] : binding->direct.buffer_pixels[0];
        if (lv_draw_buf_align(sync_pixels, binding->color_format) != sync_pixels) {
            return ESP_ERR_NOT_SUPPORTED;
        }
        if (lv_draw_buf_init(&binding->direct.sync_draw_buffer, binding->backend_caps.draw_layout.width, binding->backend_caps.draw_layout.height,
                             binding->color_format, binding->backend_caps.draw_layout.stride_bytes, sync_pixels,
                             (uint32_t)usable_bytes) != LV_RESULT_OK) {
            return ESP_ERR_INVALID_SIZE;
        }
        sync_draw_buffer = &binding->direct.sync_draw_buffer;
    }
    binding->canvas_lease_ready = true;
    if (binding->display) {
        lv_display_set_draw_buffers(binding->display, &binding->leased_draw_buffer, sync_draw_buffer);
    }
    return ESP_OK;
}

/* Deferred DIRECT admission runs only on the LVGL owner task. Invalidation
 * records damage synchronously; waiting here would stall all animation timers.
 * Keep the refresh timer paused until the borrowed address carries a lease. */
static void try_prepare_direct_refresh(esp_lv_present_native_t *binding, bool from_refresh_callback)
{
    if (binding->canvas_wait.pending && binding->canvas_wait.timeout_ms != UINT32_MAX &&
            lv_tick_elaps(binding->canvas_wait.started_ms) >= binding->canvas_wait.timeout_ms) {
        pause_refresh_on_error(binding, ESP_ERR_TIMEOUT);
        return;
    }
    esp_err_t error = acquire_canvas_lease(binding, true);
    if (error == ESP_ERR_NOT_FINISHED) {
        if (!binding->canvas_wait.pending) {
            binding->canvas_wait.pending = true;
            binding->canvas_wait.started_ms = lv_tick_get();
            lv_timer_reset(binding->canvas_wait.retry_timer);
        }
        lv_timer_pause(lv_display_get_refr_timer(binding->display));
        if (!binding->canvas_wait.timeout_ms) {
            pause_refresh_on_error(binding, ESP_ERR_TIMEOUT);
        } else {
            lv_timer_resume(binding->canvas_wait.retry_timer);
        }
        return;
    }
    if (error != ESP_OK) {
        pause_refresh_on_error(binding, error);
        return;
    }
    bool was_waiting = binding->canvas_wait.pending;
    binding->canvas_wait.pending = false;
    lv_timer_pause(binding->canvas_wait.retry_timer);
    if (was_waiting) {
        lv_timer_t *refresh_timer = lv_display_get_refr_timer(binding->display);
        if (!from_refresh_callback) {
            /* The retry/control path has admitted work that still needs drawing. */
            lv_timer_resume(refresh_timer);
            lv_timer_ready(refresh_timer);
        }
#if LV_USE_PERF_MONITOR
        else {
            /* A manual refresh can enter while admission has paused the timer.
             * Restore periodic sampling, but do not schedule this frame twice. */
            lv_timer_reset(refresh_timer);
            lv_timer_resume(refresh_timer);
        }
#endif
    }
}

static void on_canvas_retry_timer(lv_timer_t *timer)
{
    esp_lv_present_native_t *binding = lv_timer_get_user_data(timer);
    if (!binding->canvas_wait.pending || binding->lifecycle.closing || binding->first_error != ESP_OK ||
            !uses_direct_canvas_lease(binding)) {
        lv_timer_pause(timer);
        return;
    }
    try_prepare_direct_refresh(binding, false);
}

static void on_display_refresh_event(lv_event_t *event)
{
    esp_lv_present_native_t *binding = lv_event_get_user_data(event);
    if (binding->lifecycle.closing) {
        return;
    }
    lv_event_code_t event_code = lv_event_get_code(event);
    if (event_code == LV_EVENT_REFR_START) {
        binding->lifecycle.refresh_active = true;
        return;
    }
    if (event_code == LV_EVENT_REFR_READY) {
        binding->lifecycle.refresh_active = false;
        if (uses_leased_draw_storage(binding)) {
            binding->tile_lease_needed = false;
            unbind_leased_pixels(binding);
        }
        if (binding->frame_open) {
            esp_err_t error = esp_display_present_engine_cancel_frame(binding->engine);
            if (error == ESP_OK) {
                binding->frame_open = false;
            } else {
                pause_refresh_on_error(binding, error);
            }
        }
        return;
    }
    if (event_code == LV_EVENT_RENDER_START && (binding->buffer_mode == DRAW_BUFFER_TILE_LEASE) && binding->first_error == ESP_OK) {
        /* LVGL shapes the descriptor before FLUSH_WAIT_START acquires a lease.
         * Keep data == NULL until FLUSH_WAIT_START binds the leased tile. */
        const uint32_t stride_bytes = lv_draw_buf_width_to_stride(binding->backend_caps.draw_layout.width, binding->color_format);
        size_t usable_bytes = 0;
        uint32_t draw_rows = 0;
        esp_err_t error = compute_tile_lease_geometry(binding->backend_caps.drawbuf_capacity_bytes, stride_bytes,
                                                      binding->tile_row_capacity, &usable_bytes, &draw_rows);
        if (error == ESP_OK) {
            error = init_tile_lease_descriptor(binding, binding->backend_caps.draw_layout.width,
                                               draw_rows, stride_bytes, usable_bytes);
        }
        if (error != ESP_OK) {
            pause_refresh_on_error(binding, error);
            return;
        }
        lv_display_set_draw_buffers(binding->display, &binding->leased_draw_buffer, NULL);
        binding->tile_lease_needed = true;
    }
}

/* Private bridge from the generated LVGL refresh entry. Locate our binding
 * through its registered callback, without claiming application user_data or
 * allocating a custom event ID that could outlive lv_deinit(). */
static esp_lv_present_native_t *find_display_binding(lv_display_t *display)
{
    uint32_t event_count = lv_display_get_event_count(display);
    for (uint32_t event_index = 0; event_index < event_count; ++event_index) {
        lv_event_dsc_t *event_descriptor = lv_display_get_event_dsc(display, event_index);
        if (lv_event_dsc_get_cb(event_descriptor) == on_display_refresh_event) {
            return lv_event_dsc_get_user_data(event_descriptor);
        }
    }
    return NULL;
}

bool esp_lv_present_uses_refresh_lease(lv_display_t *display)
{
    esp_lv_present_native_t *binding = find_display_binding(display);
    return binding && uses_leased_draw_storage(binding);
}

bool esp_lv_present_prepare_refresh(lv_display_t *display, bool has_damage)
{
    esp_lv_present_native_t *binding = find_display_binding(display);
    if (!binding || !uses_leased_draw_storage(binding)) {
        return true;
    }
    if (!has_damage || binding->lifecycle.closing || binding->first_error != ESP_OK) {
        return false;
    }
    if (binding->buffer_mode == DRAW_BUFFER_TILE_LEASE) {
        return true;
    }
    if (uses_direct_canvas_lease(binding) && binding->canvas_wait.retry_timer) {
        try_prepare_direct_refresh(binding, true);
    } else {
        esp_err_t error = acquire_canvas_lease(binding, false);
        if (error != ESP_OK) {
            pause_refresh_on_error(binding, error);
        }
    }
    return binding->first_error == ESP_OK && binding->canvas_lease_ready;
}

static esp_err_t submit_tile_lease(esp_lv_present_native_t *binding, const lv_area_t *flush_area, uint8_t *rendered_pixels)
{
    if (!binding->frame_open || !flush_area || rendered_pixels != binding->draw_lease.surface.pixels || !binding->leased_draw_buffer.header.stride) {
        return ESP_ERR_INVALID_STATE;
    }
    const esp_display_present_engine_area_t tile_area = {flush_area->x1, flush_area->y1, flush_area->x2, flush_area->y2};
    return esp_display_present_engine_submit_buffer(binding->engine, &binding->draw_lease, &tile_area,
                                                    binding->leased_draw_buffer.header.stride);
}

/* Validate every canvas flush and report its damage without submitting pixels. */
static esp_err_t report_canvas_damage(esp_lv_present_native_t *binding, const lv_area_t *flush_area, uint8_t *rendered_pixels, bool is_last)
{
    if (!binding->frame_open || !flush_area || rendered_pixels != binding->leased_draw_buffer.data || rendered_pixels != binding->draw_lease.surface.pixels ||
            flush_area->x1 < 0 || flush_area->y1 < 0 || flush_area->x2 < flush_area->x1 || flush_area->y2 < flush_area->y1 ||
            (uint32_t)flush_area->x2 >= binding->backend_caps.draw_layout.width || (uint32_t)flush_area->y2 >= binding->backend_caps.draw_layout.height) {
        return ESP_ERR_INVALID_STATE;
    }
    if (binding->backend_caps.contract == ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_FULL &&
            (flush_area->x1 || flush_area->y1 || flush_area->x2 != (int32_t)binding->backend_caps.draw_layout.width - 1 ||
             flush_area->y2 != (int32_t)binding->backend_caps.draw_layout.height - 1 || !is_last)) {
        return ESP_ERR_INVALID_STATE;
    }
    const esp_display_present_engine_area_t damage_area = {flush_area->x1, flush_area->y1, flush_area->x2, flush_area->y2};
    return esp_display_present_engine_report_dirty(binding->engine, &binding->draw_lease, &damage_area);
}

static esp_err_t submit_canvas_lease(esp_lv_present_native_t *binding)
{
    unbind_leased_pixels(binding);
    const esp_display_present_canvas_submit_t canvas_submit = {
        .source_valid = uses_direct_canvas_lease(binding) && binding->canvas_content_valid
    };
    return esp_display_present_engine_submit_canvas(binding->engine, &binding->draw_lease, &canvas_submit);
}

static void on_display_flush(lv_display_t *display, const lv_area_t *flush_area, uint8_t *rendered_pixels)
{
    esp_lv_present_native_t *binding = lv_display_get_user_data(display);
    if (binding->first_error == ESP_OK) {
        const bool is_last = lv_display_flush_is_last(display);
        esp_err_t error;
        switch (binding->buffer_mode) {
        case DRAW_BUFFER_OWNED:
            error = copy_and_submit_region(binding, flush_area, rendered_pixels, is_last);
            break;
        case DRAW_BUFFER_TILE_LEASE:
            error = submit_tile_lease(binding, flush_area, rendered_pixels);
            break;
        case DRAW_BUFFER_CANVAS_LEASE:
            error = report_canvas_damage(binding, flush_area, rendered_pixels, is_last);
            if (error == ESP_OK && is_last) {
                error = submit_canvas_lease(binding);
            }
            break;
        default:
            error = ESP_ERR_INVALID_STATE;
            break;
        }
        if (error == ESP_OK && is_last) {
            error = esp_display_present_engine_commit_frame(binding->engine, NULL);
            if (error == ESP_OK) {
                binding->frame_open = false;
                if (binding->backend_caps.contract == ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_DIRECT) {
                    binding->canvas_content_valid = true;
                }
                (void)esp_display_present_engine_service(binding->engine);
            }
        }
        if (error == ESP_OK && (binding->buffer_mode == DRAW_BUFFER_TILE_LEASE) && binding->frame_open) {
            unbind_leased_pixels(binding);
            binding->tile_lease_needed = true;
        }
        if (error != ESP_OK) {
            pause_refresh_on_error(binding, error);
        }
    }
    if ((uses_canvas_lease(binding) && binding->backend_caps.contract == ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_FULL) ||
            (binding->buffer_mode == DRAW_BUFFER_TILE_LEASE && !binding->frame_open)) {
        unbind_leased_pixels(binding);
    }
    /* Pooled PARTIAL defers acquisition until FLUSH_WAIT_START just before
     * the next band draws; no draw task may use the old source in between. */
    lv_display_flush_ready(display);
}

typedef struct {
    esp_display_present_backend_caps_t backend_caps;
    draw_buffer_mode_t buffer_mode;
    uint32_t draw_rows;
    size_t usable_bytes;
    size_t bytes_per_pixel;
    uint32_t stride_bytes;
    lv_color_format_t color_format;
    lv_display_render_mode_t render_mode;
    void *direct_buffer_pixels[2];
    size_t direct_buffer_count;
} draw_buffer_plan_t;

/* Resolve compatibility and layout without acquiring a frame or LVGL storage. */
static esp_err_t query_draw_buffer_pool(esp_display_present_engine_t *engine, esp_display_present_render_contract_t contract,
                                        lv_color_format_t color_format, size_t required_capacity_bytes,
                                        void *direct_buffer_pixels[2], size_t *direct_buffer_count)
{
    void *buffer_pixels[DRAW_BUFFER_POOL_CAPACITY] = {0};
    size_t buffer_count = 0, buffer_capacity_bytes = 0;
    esp_err_t error = esp_display_present_engine_get_draw_buffers(engine, buffer_pixels,
                                                                  sizeof(buffer_pixels) / sizeof(buffer_pixels[0]),
                                                                  &buffer_count, &buffer_capacity_bytes);
    if (error != ESP_OK) {
        return error;
    }
    /* DIRECT supports either two physical FBs or one logical conversion canvas. */
    if (!buffer_count || buffer_capacity_bytes < required_capacity_bytes || (contract == ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_DIRECT && buffer_count != 1 && buffer_count != 2)) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    for (size_t buffer_index = 0; buffer_index < buffer_count; ++buffer_index) {
        if (!buffer_pixels[buffer_index] || lv_draw_buf_align(buffer_pixels[buffer_index], color_format) != buffer_pixels[buffer_index]) {
            return ESP_ERR_NOT_SUPPORTED;
        }
    }
    if (contract == ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_DIRECT) {
        direct_buffer_pixels[0] = buffer_pixels[0];
        direct_buffer_pixels[1] = buffer_count == 2 ? buffer_pixels[1] : NULL;
        *direct_buffer_count = buffer_count;
    }
    return ESP_OK;
}

static esp_err_t resolve_draw_buffer_plan(esp_display_present_engine_t *engine, uint32_t draw_rows, draw_buffer_mode_t buffer_mode,
                                          const esp_display_present_backend_caps_t *known_backend_caps, draw_buffer_plan_t *out_plan)
{
    esp_display_present_backend_caps_t backend_caps;
    esp_err_t error;
    if (known_backend_caps) {
        backend_caps = *known_backend_caps;
    } else {
        error = esp_display_present_engine_get_caps(engine, &backend_caps);
        if (error != ESP_OK) {
            return error;
        }
    }
    if (backend_caps.contract > ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_DIRECT ||
            backend_caps.draw_layout.byte_order != ESP_DISPLAY_PRESENT_ORDER_NATIVE ||
            (backend_caps.draw_layout.format != ESP_DISPLAY_PRESENT_FORMAT_RGB565 &&
             backend_caps.draw_layout.format != ESP_DISPLAY_PRESENT_FORMAT_RGB888)) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    esp_display_present_engine_status_t engine_status;
    error = esp_display_present_engine_get_status(engine, &engine_status);
    if (error != ESP_OK) {
        return error;
    }
    if (engine_status.state != ESP_DISPLAY_PRESENT_ENGINE_RUNNING || engine_status.frame_active ||
            engine_status.pending_frames || engine_status.first_error != ESP_OK) {
        return ESP_ERR_INVALID_STATE;
    }
    if (backend_caps.contract != ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_PARTITION || draw_rows > backend_caps.draw_layout.height) {
        draw_rows = backend_caps.draw_layout.height;
    }
    const size_t bytes_per_pixel = backend_caps.draw_layout.format == ESP_DISPLAY_PRESENT_FORMAT_RGB565 ? 2 : 3;
    if (backend_caps.draw_layout.width > INT_MAX || backend_caps.draw_layout.height > INT_MAX ||
            backend_caps.draw_layout.width > UINT32_MAX / bytes_per_pixel) {
        return ESP_ERR_INVALID_SIZE;
    }
    const lv_color_format_t color_format = bytes_per_pixel == 2 ? LV_COLOR_FORMAT_RGB565 : LV_COLOR_FORMAT_RGB888;
    const uint32_t stride_bytes = lv_draw_buf_width_to_stride(backend_caps.draw_layout.width, color_format);
    if (!stride_bytes || draw_rows > UINT32_MAX / stride_bytes) {
        return ESP_ERR_INVALID_SIZE;
    }
    const bool uses_leased_storage = buffer_mode != DRAW_BUFFER_OWNED;
    if (uses_leased_storage && (backend_caps.draw_layout.stride_bytes != stride_bytes ||
                                (backend_caps.contract != ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_PARTITION && backend_caps.writes_active_scanout))) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    size_t usable_bytes = 0;
    if (buffer_mode == DRAW_BUFFER_TILE_LEASE) {
        const uint32_t minimum_stride_bytes = lv_draw_buf_width_to_stride(1, color_format);
        if (!minimum_stride_bytes || (minimum_stride_bytes % bytes_per_pixel) != 0) {
            return ESP_ERR_NOT_SUPPORTED;
        }
        error = compute_tile_lease_geometry(backend_caps.drawbuf_capacity_bytes, stride_bytes,
                                            draw_rows, &usable_bytes, &draw_rows);
        if (error != ESP_OK) {
            return error;
        }
    }
    *out_plan = (draw_buffer_plan_t) {
        .backend_caps = backend_caps,
        .buffer_mode = buffer_mode,
        .draw_rows = draw_rows,
        .usable_bytes = usable_bytes,
        .bytes_per_pixel = bytes_per_pixel,
        .stride_bytes = stride_bytes,
        .color_format = color_format,
        .render_mode = LV_DISPLAY_RENDER_MODE_PARTIAL,
    };
    if (backend_caps.contract == ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_FULL) {
        out_plan->render_mode = LV_DISPLAY_RENDER_MODE_FULL;
    } else if (backend_caps.contract == ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_DIRECT) {
        out_plan->render_mode = LV_DISPLAY_RENDER_MODE_DIRECT;
    }
    if (uses_leased_storage) {
        const size_t required_bytes = LV_ROUND_UP((size_t)stride_bytes * draw_rows, LV_DRAW_BUF_ALIGN);
        error = query_draw_buffer_pool(engine, backend_caps.contract, color_format, required_bytes,
                                       out_plan->direct_buffer_pixels, &out_plan->direct_buffer_count);
        if (error != ESP_OK) {
            return error;
        }
    }
    return ESP_OK;
}

static void register_display_event_callbacks(esp_lv_present_native_t *binding)
{
    lv_display_t *display = binding->display;
    lv_display_add_event_cb(display, on_invalidate_area, LV_EVENT_INVALIDATE_AREA, binding);
    /* All storage modes reject control transitions from refresh callbacks. */
    lv_display_add_event_cb(display, on_display_refresh_event, LV_EVENT_REFR_START, binding);
    lv_display_add_event_cb(display, on_display_refresh_event, LV_EVENT_REFR_READY, binding);
    if (binding->buffer_mode == DRAW_BUFFER_TILE_LEASE) {
        lv_display_add_event_cb(display, on_flush_wait_start, LV_EVENT_FLUSH_WAIT_START, binding);
        lv_display_add_event_cb(display, on_display_refresh_event, LV_EVENT_RENDER_START, binding);
    }
}

static esp_err_t create_binding(esp_display_present_engine_t *engine, uint32_t draw_rows, draw_buffer_mode_t buffer_mode,
                                const esp_display_present_backend_caps_t *known_backend_caps, esp_lv_present_native_t **out_binding)
{
    if (!out_binding) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_binding = NULL;
    if (!engine || !draw_rows) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!lv_is_initialized()) {
        return ESP_ERR_INVALID_STATE;
    }
    draw_buffer_plan_t plan;
    esp_err_t error = resolve_draw_buffer_plan(engine, draw_rows, buffer_mode, known_backend_caps, &plan);
    if (error != ESP_OK) {
        return error;
    }
    esp_lv_present_native_t *binding = lv_malloc_zeroed(sizeof(*binding));
    if (!binding) {
        return ESP_ERR_NO_MEM;
    }
    binding->engine = engine;
    binding->buffer_mode = plan.buffer_mode;
    binding->backend_caps = plan.backend_caps;
    binding->bytes_per_pixel = plan.bytes_per_pixel;
    binding->color_format = plan.color_format;
    binding->tile_row_capacity = plan.draw_rows;
    binding->direct.buffer_count = plan.direct_buffer_count;
    memcpy(binding->direct.buffer_pixels, plan.direct_buffer_pixels, sizeof(binding->direct.buffer_pixels));

    /* Pooled PARTIAL defers pixel acquisition until FLUSH_WAIT_START and keeps
     * no fallback tile. FULL/DIRECT retain their startup lease policy. */
    if (needs_owned_draw_storage(plan.buffer_mode)) {
        binding->owned_draw_buffer = lv_draw_buf_create(plan.backend_caps.draw_layout.width, plan.draw_rows, plan.color_format, plan.stride_bytes);
        if (!binding->owned_draw_buffer) {
            error = ESP_ERR_NO_MEM;
            goto create_failed;
        }
    } else if (plan.buffer_mode == DRAW_BUFFER_TILE_LEASE) {
        error = init_tile_lease_descriptor(binding, plan.backend_caps.draw_layout.width,
                                           plan.draw_rows, plan.stride_bytes, plan.usable_bytes);
        if (error != ESP_OK) {
            goto create_failed;
        }
    } else {
        error = acquire_canvas_lease(binding, false);
        if (error != ESP_OK) {
            goto create_failed;
        }
    }
    binding->display = lv_display_create((int32_t)plan.backend_caps.draw_layout.width, (int32_t)plan.backend_caps.draw_layout.height);
    if (!binding->display) {
        error = ESP_ERR_NO_MEM;
        goto create_failed;
    }
    if (uses_direct_canvas_lease(binding)) {
        error = esp_display_present_engine_get_frame_timeout(engine, &binding->canvas_wait.timeout_ms);
        if (error != ESP_OK) {
            goto create_failed;
        }
        binding->canvas_wait.retry_timer = lv_timer_create(on_canvas_retry_timer, 1, binding);
        if (!binding->canvas_wait.retry_timer) {
            error = ESP_ERR_NO_MEM;
            goto create_failed;
        }
        lv_timer_pause(binding->canvas_wait.retry_timer);
    }
    lv_display_set_color_format(binding->display, plan.color_format);
    lv_display_set_user_data(binding->display, binding);
    lv_display_set_draw_buffers(binding->display, binding->owned_draw_buffer ? binding->owned_draw_buffer : &binding->leased_draw_buffer,
                                (uses_direct_canvas_lease(binding) && binding->direct.buffer_count == 2) ? &binding->direct.sync_draw_buffer : NULL);
    lv_display_set_render_mode(binding->display, plan.render_mode);
    lv_display_set_flush_cb(binding->display, on_display_flush);
    register_display_event_callbacks(binding);
    /* The first frame must establish a complete baseline for every drawing mode. */
    lv_obj_invalidate(lv_display_get_screen_active(binding->display));
    *out_binding = binding;
    return ESP_OK;

create_failed:
    if (binding->canvas_wait.retry_timer) {
        lv_timer_delete(binding->canvas_wait.retry_timer);
    }
    if (binding->display) {
        lv_timer_pause(lv_display_get_refr_timer(binding->display));
        unbind_leased_pixels(binding);
    }
    /* Construction has not drawn/submitted pixels; cancel the provisional frame. */
    if (binding->frame_open) {
        (void)esp_display_present_engine_cancel_frame(engine);
    }
    if (binding->display) {
        lv_display_delete(binding->display);
    }
    if (binding->owned_draw_buffer) {
        lv_draw_buf_destroy(binding->owned_draw_buffer);
    }
    lv_free(binding);
    return error;
}

esp_err_t esp_lv_present_native_create(esp_display_present_engine_t *engine, uint32_t draw_rows, esp_lv_present_native_t **out_binding)
{
    return create_binding(engine, draw_rows, DRAW_BUFFER_OWNED, NULL, out_binding);
}

esp_err_t esp_lv_present_native_create_zero_copy(esp_display_present_engine_t *engine, esp_lv_present_native_t **out_binding)
{
    if (!out_binding) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_binding = NULL;
    esp_display_present_backend_caps_t backend_caps;
    esp_err_t error = esp_display_present_engine_get_caps(engine, &backend_caps);
    if (error != ESP_OK) {
        return error;
    }
    if (backend_caps.contract != ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_FULL && backend_caps.contract != ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_DIRECT) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    return create_binding(engine, 1, DRAW_BUFFER_CANVAS_LEASE, &backend_caps, out_binding);
}
esp_err_t esp_lv_present_native_create_pooled(esp_display_present_engine_t *engine, uint32_t draw_rows, esp_lv_present_native_t **out_binding)
{
    if (!out_binding) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_binding = NULL;
    esp_display_present_backend_caps_t backend_caps;
    esp_err_t error = esp_display_present_engine_get_caps(engine, &backend_caps);
    if (error != ESP_OK) {
        return error;
    }
    if (backend_caps.contract != ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_PARTITION) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    return create_binding(engine, draw_rows, DRAW_BUFFER_TILE_LEASE, &backend_caps, out_binding);
}

lv_display_t *esp_lv_present_native_get_display(esp_lv_present_native_t *binding)
{
    return binding ? binding->display : NULL;
}

esp_err_t esp_lv_present_native_get_error(esp_lv_present_native_t *binding)
{
    if (!binding) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_display_present_engine_status_t engine_status;
    esp_err_t error = esp_display_present_engine_get_status(binding->engine, &engine_status);
    if (error != ESP_OK) {
        return error;
    }
    if (binding->first_error == ESP_OK && engine_status.first_error != ESP_OK) {
        pause_refresh_on_error(binding, engine_status.first_error);
    }
    return binding->first_error;
}

esp_err_t esp_lv_present_native_destroy(esp_lv_present_native_t *binding)
{
    if (!binding) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_display_present_engine_status_t engine_status;
    esp_err_t error = esp_display_present_engine_get_status(binding->engine, &engine_status);
    if (error != ESP_OK) {
        return error;
    }
    binding->lifecycle.closing = true;
    if (binding->canvas_wait.retry_timer) {
        lv_timer_pause(binding->canvas_wait.retry_timer);
        binding->canvas_wait.pending = false;
    }
    lv_timer_pause(lv_display_get_refr_timer(binding->display));
    unbind_leased_pixels(binding);
    error = esp_display_present_engine_cancel_frame(binding->engine);
    if (error != ESP_OK) {
        return error;
    }
    if (binding->canvas_wait.retry_timer) {
        lv_timer_delete(binding->canvas_wait.retry_timer);
    }
    lv_display_delete(binding->display);
    if (binding->owned_draw_buffer) {
        lv_draw_buf_destroy(binding->owned_draw_buffer);
    }
    lv_free(binding);
    return ESP_OK;
}

static esp_err_t set_engine_rotation(void *rotation_context, esp_display_present_engine_rotation_t target_rotation, uint32_t timeout_ms)
{
    return esp_display_present_engine_set_rotation(rotation_context, target_rotation, timeout_ms);
}

esp_err_t esp_lv_present_native_set_rotation(esp_lv_present_native_t *binding, esp_display_present_engine_rotation_t target_rotation, uint32_t timeout_ms)
{
    return esp_lv_present_native_rotate(binding, target_rotation, timeout_ms, set_engine_rotation, binding ? binding->engine : NULL);
}

esp_err_t esp_lv_present_native_rotate(esp_lv_present_native_t *binding, esp_display_present_engine_rotation_t target_rotation,
                                       uint32_t timeout_ms, esp_lv_present_rotate_fn apply_rotation, void *rotation_context)
{
    if (!binding || !apply_rotation || target_rotation < ESP_DISPLAY_PRESENT_ENGINE_ROTATE_0 || target_rotation > ESP_DISPLAY_PRESENT_ENGINE_ROTATE_270) {
        return ESP_ERR_INVALID_ARG;
    }
    if (binding->lifecycle.refresh_active || binding->lifecycle.closing || binding->first_error != ESP_OK ||
            (binding->frame_open && !uses_canvas_lease(binding))) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_display_present_engine_rotation_t previous_rotation;
    esp_err_t error = esp_display_present_engine_get_rotation(binding->engine, &previous_rotation);
    if (error != ESP_OK) {
        return error;
    }
    if (previous_rotation == target_rotation) {
        return ESP_OK;
    }
    esp_display_present_backend_caps_t target_backend_caps;
    error = esp_display_present_engine_preview_rotation(binding->engine, target_rotation, &target_backend_caps);
    if (error != ESP_OK) {
        return error;
    }
    uint32_t width = target_backend_caps.draw_layout.width;
    uint32_t height = target_backend_caps.draw_layout.height;
    lv_color_format_t color_format = binding->color_format;
    uint32_t draw_rows = height;
    if (target_backend_caps.contract == ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_PARTITION) {
        draw_rows = binding->tile_row_capacity;
        if (draw_rows > height) {
            draw_rows = height;
        }
        if (draw_rows > target_backend_caps.max_tile_rows) {
            draw_rows = target_backend_caps.max_tile_rows;
        }
    }
    uint32_t stride_bytes = lv_draw_buf_width_to_stride(width, color_format);
    if (uses_leased_draw_storage(binding) && stride_bytes != (size_t)width * binding->bytes_per_pixel) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    size_t usable_bytes = 0;
    if (binding->buffer_mode == DRAW_BUFFER_TILE_LEASE) {
        /* A quarter-turn changes the full-width tile stride; the backing pool
         * retains its original byte capacity. Reduce the rows before rebinding. */
        error = compute_tile_lease_geometry(target_backend_caps.drawbuf_capacity_bytes, stride_bytes,
                                            draw_rows, &usable_bytes, &draw_rows);
        if (error != ESP_OK) {
            return error;
        }
    }
    bool needs_owned_storage = needs_owned_draw_storage(binding->buffer_mode);
    /* Allocate only when the owned tile/canvas layout actually changes. The
     * current descriptor stays attached until the new layout is ready. */
    bool needs_replacement = needs_owned_storage && (!binding->owned_draw_buffer || binding->backend_caps.draw_layout.width != width ||
                                                     binding->backend_caps.draw_layout.height != height ||
                                                     (uint64_t)stride_bytes * draw_rows > binding->owned_draw_buffer->data_size);
    lv_draw_buf_t *replacement_draw_buffer = needs_replacement ? lv_draw_buf_create(width, draw_rows, color_format, stride_bytes) : NULL;
    if (needs_replacement && !replacement_draw_buffer) {
        return ESP_ERR_NO_MEM;
    }
    if (binding->canvas_wait.retry_timer) {
        lv_timer_pause(binding->canvas_wait.retry_timer);
    }
    if (binding->frame_open) {
        unbind_leased_pixels(binding);
        error = esp_display_present_engine_cancel_frame(binding->engine);
        if (error != ESP_OK) {
            if (binding->canvas_wait.pending) {
                lv_timer_resume(binding->canvas_wait.retry_timer);
            }
            goto discard_replacement;
        }
        binding->frame_open = false;
    }
    error = apply_rotation(rotation_context, target_rotation, timeout_ms);
    if (error != ESP_OK) {
        esp_display_present_engine_rotation_t actual_rotation;
        if (esp_display_present_engine_get_rotation(binding->engine, &actual_rotation) != ESP_OK || actual_rotation != previous_rotation) {
            goto rotation_failed;
        }
        if (binding->canvas_wait.pending) {
            lv_timer_resume(binding->canvas_wait.retry_timer);
        }
        lv_obj_invalidate(lv_display_get_screen_active(binding->display));
        /* A full invalidation may already be recorded: LVGL then emits no
         * REFR_REQUEST. Restore admission explicitly after revoking a lease. */
        if (uses_direct_canvas_lease(binding) && !binding->canvas_lease_ready && binding->first_error == ESP_OK) {
            try_prepare_direct_refresh(binding, false);
        }
        goto discard_replacement;
    }
    binding->canvas_wait.pending = false;
    error = esp_display_present_engine_get_caps(binding->engine, &binding->backend_caps);
    if (error != ESP_OK) {
        goto rotation_failed;
    }
    width = binding->backend_caps.draw_layout.width;
    height = binding->backend_caps.draw_layout.height;
    stride_bytes = lv_draw_buf_width_to_stride(width, color_format);
    if (uses_direct_canvas_lease(binding)) {
        if (binding->backend_caps.writes_active_scanout) {
            error = ESP_ERR_NOT_SUPPORTED;
            goto rotation_failed;
        }
        error = query_draw_buffer_pool(binding->engine, binding->backend_caps.contract, color_format, (size_t)stride_bytes * draw_rows,
                                       binding->direct.buffer_pixels, &binding->direct.buffer_count);
        if (error != ESP_OK) {
            goto rotation_failed;
        }
    }
    binding->canvas_content_valid = false;
    if (needs_owned_storage) {
        lv_draw_buf_t *target_draw_buffer = replacement_draw_buffer ? replacement_draw_buffer : binding->owned_draw_buffer;
        if (!lv_draw_buf_reshape(target_draw_buffer, color_format, width, draw_rows, stride_bytes)) {
            error = ESP_ERR_INVALID_SIZE;
            goto rotation_failed;
        }
        lv_display_set_draw_buffers(binding->display, target_draw_buffer, NULL);
    } else if (binding->buffer_mode == DRAW_BUFFER_TILE_LEASE) {
        error = compute_tile_lease_geometry(binding->backend_caps.drawbuf_capacity_bytes, stride_bytes,
                                            draw_rows, &usable_bytes, &draw_rows);
        if (error == ESP_OK) {
            error = init_tile_lease_descriptor(binding, width, draw_rows, stride_bytes, usable_bytes);
        }
        if (error != ESP_OK) {
            goto rotation_failed;
        }
        lv_display_set_draw_buffers(binding->display, &binding->leased_draw_buffer, NULL);
    } else {
        error = acquire_canvas_lease(binding, false);
        if (error != ESP_OK) {
            goto rotation_failed;
        }
    }
    lv_draw_buf_t *previous_draw_buffer = binding->owned_draw_buffer;
    binding->owned_draw_buffer = needs_owned_storage ? (replacement_draw_buffer ? replacement_draw_buffer : previous_draw_buffer) : NULL;
    binding->tile_row_capacity = draw_rows;
    lv_display_set_resolution(binding->display, width, height);
    if (previous_draw_buffer && previous_draw_buffer != binding->owned_draw_buffer) {
        lv_draw_buf_destroy(previous_draw_buffer);
    }
    lv_obj_invalidate(lv_display_get_screen_active(binding->display));
    return ESP_OK;

rotation_failed:
    /* The engine may already have rotated. Keep the old descriptor alive for
     * LVGL until display teardown, and stop refresh instead of claiming rollback. */
    pause_refresh_on_error(binding, error);
discard_replacement:
    if (replacement_draw_buffer) {
        lv_draw_buf_destroy(replacement_draw_buffer);
    }
    return error;
}
