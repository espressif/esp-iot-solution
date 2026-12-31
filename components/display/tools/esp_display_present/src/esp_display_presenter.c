/* SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 * SPDX-License-Identifier: Apache-2.0 */
#include "core/present_producer.h"
#include "core/present_control.h"
#include "esp_display_present.h"
#include "esp_display_present_session.h"
#include "config/present_geometry.h"
#include "backend/present_records.h"
#include "backend/present_rect.h"
#include "resources/present_resources.h"
#include "config/present_mode.h"
#include "core/present_engine.h"
#include "platform/present_os.h"
#include <limits.h>
#include <string.h>
#ifndef PRESENT_HOST
#include "esp_log.h"
#endif

/* Public ID mapping only. The engine remains the authority for the held
 * native lease's capacity, layout and ownership. */
typedef struct {
    esp_display_present_lease_id_t native_id;
    void *pixels;
    uint32_t public_id;
} present_lease_identity_t;

/* Only runtime policy is retained. Driver handles, external buffer arrays,
 * allocation hints and creation dimensions belong to resources/engine. */
typedef struct {
    esp_display_present_panel_t panel_type;
    esp_display_present_mode_t mode;
    esp_display_present_pixel_format_t pixel_format;
    uint32_t acquire_timeout_ms;
    size_t max_damage_areas;
    bool swap_bytes;
} present_policy_t;

/* Cached observations, not ownership fences. Failed snapshots do not advance
 * successful completion watermarks. Completion kind and the mirrored present
 * watermark are projected at query time instead of being stored twice. */
typedef struct {
    uint32_t generation;
    uint64_t last_submitted_frame;
    uint64_t completed_transfer_frame;
    uint64_t confirmed_present_frame;
    esp_display_present_fault_reason_t fault_reason;
} present_observation_t;

struct esp_display_presenter {
    present_resources_t *resources;
    present_mutex_t *gate; /* Serializes all task-side state below. */
    present_policy_t policy; /* Immutable after creation. */
    struct {
        esp_display_present_backend_caps_t caps;
        esp_display_present_rotation_t rotation;
        esp_display_present_render_alignment_t alignment;
    } geometry; /* Last accepted engine layout; no duplicate width/height. */
    struct {
        present_task_t task;
        present_lease_identity_t lease;
        uint32_t last_lease;
        bool active, full_next, lvgl_bound, cancel_pending, released;
    } producer; /* Facade admission and public lease identity, not backend state. */
    struct {
        present_observation_t timeline;
        esp_display_present_engine_receipt_t receipt;
        uint64_t public_id, confirm_after;
        esp_err_t fault_error;
        bool accepting_callbacks; /* Cleared only by a successful stop. */
    } observer; /* Receipt / confirmation observation, never buffer ownership. */
    struct {
        present_lock_t lock;
        uint64_t count;
        esp_display_present_engine_t *metrics_engine;
    } vsync; /* ISR-shared; protected by its own lock, not gate. */
    esp_display_presenter_state_t state; /* Facade lifecycle, not engine life. */
};

static esp_display_present_engine_t *core(esp_display_presenter_t *presenter)
{
    return present_resources_presenter(presenter->resources);
}
static bool PRESENT_ISR_ATTR vsync(void *user, uint64_t timestamp, bool isr)
{
    (void)timestamp;
    esp_display_presenter_t *presenter = user;
    present_lock_enter(&presenter->vsync.lock, isr);
    if (presenter->vsync.count != UINT64_MAX) {
        ++presenter->vsync.count;
    }
    if (presenter->vsync.metrics_engine) {
        present_presenter_metrics_vsync(presenter->vsync.metrics_engine, isr);
    }
    present_lock_exit(&presenter->vsync.lock, isr);
    return false;
}
static uint64_t edges(esp_display_presenter_t *presenter)
{
    present_lock_enter(&presenter->vsync.lock, false);
    uint64_t n = presenter->vsync.count;
    present_lock_exit(&presenter->vsync.lock, false);
    return n;
}
/* Classification contract: TRANSFER_TIMEOUT is reserved for an original
 * ESP_ERR_TIMEOUT. Any other accepted-operation failure is TRANSFER_FAILED
 * and keeps its original error in fault_error for diagnosis. Producer
 * protocol is only latched by the facade's own protocol checks. */
static esp_display_present_fault_reason_t fault_reason_for(esp_err_t error)
{
    return error == ESP_ERR_TIMEOUT ? ESP_DISPLAY_PRESENT_FAULT_TRANSFER_TIMEOUT
           : ESP_DISPLAY_PRESENT_FAULT_TRANSFER_FAILED;
}

static void fault(esp_display_presenter_t *presenter, esp_display_present_fault_reason_t reason, esp_err_t error)
{
    if (presenter->observer.timeline.fault_reason == ESP_DISPLAY_PRESENT_FAULT_NONE) {
        presenter->observer.timeline.fault_reason = reason;
        presenter->observer.fault_error = error;
    }
    if (presenter->state == ESP_DISPLAY_PRESENTER_STATE_OPEN) {
        presenter->state = ESP_DISPLAY_PRESENTER_STATE_FAULTED;
    }
}
static uint32_t budget(esp_display_presenter_t *presenter)
{
    return presenter->policy.acquire_timeout_ms ? presenter->policy.acquire_timeout_ms : 1000;
}
static uint32_t remaining_budget(esp_display_presenter_t *presenter, uint64_t start)
{
    return present_remaining_ms(start, budget(presenter));
}
static esp_err_t producer(esp_display_presenter_t *presenter)
{
    if (presenter->producer.released || presenter->producer.lvgl_bound ||
            !present_same_task(presenter->producer.task, present_current_task())) {
        return ESP_ERR_INVALID_STATE;
    }
    return ESP_OK;
}
/* Logical cancellation is immediate. Only true backend drain releases pixels.
 * Called under the facade gate; a pending cancel prevents all new producers. */
static esp_err_t finish_cancel(esp_display_presenter_t *presenter, uint32_t timeout)
{
    if (!presenter->producer.cancel_pending) {
        return ESP_OK;
    }
    esp_err_t error = present_same_task(presenter->producer.task, present_current_task()) ?
                      present_presenter_cancel_budget(core(presenter), timeout) :
                      present_presenter_control_finish_cancel(core(presenter), timeout);
    if (error == ESP_OK) {
        presenter->producer.cancel_pending = false;
    } else if (error != ESP_ERR_TIMEOUT) {
        fault(presenter, ESP_DISPLAY_PRESENT_FAULT_PRODUCER_PROTOCOL, error);
    }
    return error;
}
static esp_err_t refresh_caps(esp_display_presenter_t *presenter)
{
    return esp_display_present_engine_get_caps(core(presenter), &presenter->geometry.caps);
}
/* Observation never grants buffer ownership. A failed frame cannot advance a
 * successful completion watermark. Untracked LVGL commits share core numbering. */
static esp_err_t observe_core_timeline(esp_display_presenter_t *presenter)
{
    esp_display_present_engine_status_t status = {0};
    bool valid = false;
    esp_err_t error = present_presenter_control_get_status_snapshot(core(presenter), &status, &valid);
    if (valid) {
        presenter->observer.timeline.last_submitted_frame = status.committed_frames;
    }
    if (error != ESP_OK || status.first_error != ESP_OK) {
        esp_err_t failure = status.first_error != ESP_OK ? status.first_error : error;
        fault(presenter, fault_reason_for(failure), failure);
    } else {
        presenter->observer.timeline.completed_transfer_frame = status.completed_frames;
    }
    return error;
}

static void observe_tracking_terminal(esp_display_presenter_t *presenter, const esp_display_present_frame_status_t *observed)
{
    if (observed->result == ESP_OK && observed->present_confirmed && presenter->observer.public_id && !presenter->observer.confirm_after &&
            presenter->observer.timeline.fault_reason == ESP_DISPLAY_PRESENT_FAULT_NONE) {
        uint64_t n = edges(presenter);
        presenter->observer.confirm_after = n <= UINT64_MAX - 2 ? n + 2 : UINT64_MAX;
    } else if (observed->result != ESP_OK) {
        fault(presenter, fault_reason_for(observed->result), observed->result);
        presenter->observer.public_id = presenter->observer.confirm_after = 0;
    }
}

static esp_err_t collect_tracking_receipt(esp_display_presenter_t *presenter)
{
    if (!presenter->observer.receipt.value) {
        return ESP_OK;
    }
    esp_display_present_frame_status_t observed;
    esp_err_t error = present_presenter_control_query_frame(core(presenter), presenter->observer.receipt, &observed);
    if (error != ESP_OK || !observed.terminal) {
        return error;
    }
    observe_tracking_terminal(presenter, &observed);
    error = present_presenter_control_release(core(presenter), presenter->observer.receipt);
    if (error == ESP_OK) {
        presenter->observer.receipt.value = 0;
    }
    return error;
}

static void publish_tracking_watermark(esp_display_presenter_t *presenter)
{
    if (presenter->observer.timeline.fault_reason == ESP_DISPLAY_PRESENT_FAULT_NONE && !presenter->observer.receipt.value &&
            presenter->observer.public_id && presenter->observer.confirm_after && edges(presenter) >= presenter->observer.confirm_after) {
        presenter->observer.timeline.confirmed_present_frame = presenter->observer.public_id;
        presenter->observer.public_id = presenter->observer.confirm_after = 0;
    }
}

static esp_err_t poll(esp_display_presenter_t *presenter)
{
    if (!core(presenter)) {
        return ESP_OK;
    }
    esp_err_t error = observe_core_timeline(presenter);
    esp_err_t receipt_error = collect_tracking_receipt(presenter);
    if (receipt_error != ESP_OK) {
        return receipt_error;
    }
    publish_tracking_watermark(presenter);
    return error;
}

esp_err_t esp_display_present_get_required_frame_buffer_count(const esp_display_present_target_config_t *t, uint8_t *out)
{
    if (!out) {
        return ESP_ERR_INVALID_ARG;
    }
    *out = 0;
    present_mode_resolution_t mode;
    esp_err_t error = present_mode_resolve_target(t, &mode);
    if (error == ESP_OK) {
        *out = mode.frame_buffers;
    }
    return error;
}

esp_err_t esp_display_presenter_open(const esp_display_presenter_panel_config_t *panel,
                                     esp_display_present_mode_t mode, esp_display_presenter_t **out)
{
    return esp_display_presenter_open_ex(panel, mode, NULL, out);
}

esp_err_t esp_display_presenter_open_ex(const esp_display_presenter_panel_config_t *panel,
                                        esp_display_present_mode_t mode,
                                        const esp_display_present_drawbuf_config_t *drawbuf,
                                        esp_display_presenter_t **out)
{
    if (!panel) {
        if (out) {
            *out = NULL;
        }
        return ESP_ERR_INVALID_ARG;
    }
    bool quarter_turn = panel->hw.rotation == ESP_DISPLAY_PRESENT_ROTATE_90 ||
                        panel->hw.rotation == ESP_DISPLAY_PRESENT_ROTATE_270;
    esp_display_presenter_config_t cfg = {
        .width = quarter_turn ? panel->height : panel->width,
        .height = quarter_turn ? panel->width : panel->height,
        .pixel_format = panel->hw.input_pixel_format,
        .target = {.hw = panel->hw, .fb = {.mode = mode}},
    };
    if (drawbuf) {
        cfg.target.drawbuf = *drawbuf;
    }
    return esp_display_presenter_create(&cfg, out);
}

esp_err_t esp_display_presenter_create(const esp_display_presenter_config_t *cfg, esp_display_presenter_t **out)
{
    if (!out) {
        return ESP_ERR_INVALID_ARG;
    }
    *out = NULL;
    if (!cfg) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_display_presenter_t *presenter = present_alloc(sizeof(*presenter));
    if (!presenter) {
        return ESP_ERR_NO_MEM;
    }
    if (!present_lock_init(&presenter->vsync.lock)) {
        present_free(presenter);
        return ESP_ERR_NO_MEM;
    }
    presenter->gate = present_mutex_create();
    if (!presenter->gate) {
        present_lock_destroy(&presenter->vsync.lock);
        present_free(presenter);
        return ESP_ERR_NO_MEM;
    }
    presenter->policy = (present_policy_t) {
        .panel_type = cfg->target.hw.panel_type,
        .mode = cfg->target.fb.mode,
        .pixel_format = cfg->pixel_format,
        .acquire_timeout_ms = cfg->pipeline_acquire_timeout_ms,
        .max_damage_areas = cfg->max_damage_areas,
        .swap_bytes = cfg->target.hw.swap_bytes,
    };
    presenter->geometry.rotation = cfg->target.hw.rotation;
    presenter->producer.task = present_current_task();
    presenter->producer.released = true;
    presenter->producer.full_next = true;
    presenter->observer.timeline.generation = 1;
    bool bounce = cfg->target.hw.rgb_bounce_buffer;
#ifdef CONFIG_ESP_DISPLAY_PRESENT_RGB_BOUNCE_CONFIRMED
    bounce = bounce || CONFIG_ESP_DISPLAY_PRESENT_RGB_BOUNCE_CONFIRMED;
#endif
    esp_err_t error = present_resources_create(cfg, bounce, vsync, presenter, &presenter->resources);
    if (error == ESP_OK) {
        /* These read-only queries cannot fail for a successfully created core. */
        error = refresh_caps(presenter);
    }
    if (error != ESP_OK) {
#ifndef PRESENT_HOST
        ESP_LOGE("present", "create failed=%s size=%ux%u format=%d input=%d damage=%u mode=%d rows=%u tiles=%u fb=%u",
                 esp_err_to_name(error), (unsigned)cfg->width, (unsigned)cfg->height,
                 cfg->pixel_format, cfg->target.hw.input_pixel_format, (unsigned)cfg->max_damage_areas,
                 cfg->target.fb.mode, (unsigned)cfg->target.drawbuf.lines,
                 (unsigned)cfg->target.drawbuf.buffers, (unsigned)cfg->target.fb.frame_buffer_count);
        const esp_display_present_panel_t panel = cfg->target.hw.panel_type;
        if (error == ESP_ERR_NOT_SUPPORTED &&
                PRESENT_LINKED_KIND(ESP_DISPLAY_PRESENT_ENGINE_FB) != ESP_DISPLAY_PRESENT_ENGINE_FB &&
                (panel == ESP_DISPLAY_PRESENT_PANEL_RGB || panel == ESP_DISPLAY_PRESENT_PANEL_MIPI_DSI)) {
            ESP_LOGE("present", "RGB/MIPI DSI requires a framebuffer backend. Check SoC support and "
                     "select CONFIG_ESP_DISPLAY_PRESENT_BACKENDS_FB or CONFIG_ESP_DISPLAY_PRESENT_BACKENDS_ALL");
        } else if (error == ESP_ERR_NOT_SUPPORTED && panel == ESP_DISPLAY_PRESENT_PANEL_RGB && !bounce) {
            ESP_LOGE("present",
                     "RGB panel requires bounce buffers or link-switch support; if bounce_buffer_size_px > 0 on an IDF without framebuffer info query, set hw.rgb_bounce_buffer=true or CONFIG_ESP_DISPLAY_PRESENT_RGB_BOUNCE_CONFIRMED=y");
        }
#endif
        if (presenter->resources) {
            (void)present_resources_destroy(presenter->resources, UINT32_MAX);
        }
        present_lock_destroy(&presenter->vsync.lock);
        present_mutex_destroy(presenter->gate);
        present_free(presenter);
        return error;
    }
    presenter->observer.accepting_callbacks = true;
    *out = presenter;
    return ESP_OK;
}

static bool legacy_framebuffer(const esp_display_presenter_t *presenter)
{
    return presenter->policy.panel_type == ESP_DISPLAY_PRESENT_PANEL_RGB ||
           presenter->policy.panel_type == ESP_DISPLAY_PRESENT_PANEL_MIPI_DSI;
}
static bool previous_readable(const esp_display_presenter_t *presenter)
{
    return legacy_framebuffer(presenter) && presenter->policy.mode == ESP_DISPLAY_PRESENT_MODE_DOUBLE_DIRECT &&
           !presenter->geometry.rotation && !presenter->policy.swap_bytes;
}
esp_err_t esp_display_presenter_get_caps(const esp_display_presenter_t *input, esp_display_presenter_caps_t *out)
{
    if (!input || !out) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_display_presenter_t *presenter = (esp_display_presenter_t *)input;
    (void)present_mutex_take(presenter->gate, UINT32_MAX);
    const esp_display_present_backend_caps_t *caps = &presenter->geometry.caps;
    *out = (esp_display_presenter_caps_t) {
        .contract = caps->contract == ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_PARTITION ? ESP_DISPLAY_PRESENT_CONTRACT_PARTITION : caps->contract == ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_DIRECT ? ESP_DISPLAY_PRESENT_CONTRACT_DIRECT : ESP_DISPLAY_PRESENT_CONTRACT_FULL,
        .supports_coverage_areas = legacy_framebuffer(presenter) && caps->contract != ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_FULL,
        .surface_retains_content = false, /* Scanout leases never retain a writable front surface. */
        .previous_surface_readable = previous_readable(presenter),
        .width = caps->draw_layout.width,
        .height = caps->draw_layout.height,
        .stride_bytes = caps->draw_layout.stride_bytes,
        .pixel_format = presenter->policy.pixel_format,
        .drawbuf_bytes = caps->contract == ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_PARTITION ? caps->drawbuf_capacity_bytes : 0,
        .max_damage_areas = presenter->policy.max_damage_areas ? presenter->policy.max_damage_areas : caps->max_damage_areas
    };
    present_mutex_give(presenter->gate);
    return ESP_OK;
}
esp_err_t esp_display_presenter_get_effective_config(const esp_display_presenter_t *input,
                                                     esp_display_presenter_effective_config_t *out)
{
    if (!input || !out) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_display_presenter_t *presenter = (esp_display_presenter_t *)input;
    (void)present_mutex_take(presenter->gate, UINT32_MAX);
    const esp_display_present_backend_caps_t *caps = &presenter->geometry.caps;
    bool quarter = presenter->geometry.rotation == ESP_DISPLAY_PRESENT_ROTATE_90 ||
                   presenter->geometry.rotation == ESP_DISPLAY_PRESENT_ROTATE_270;
    size_t bpp = presenter->policy.pixel_format == ESP_DISPLAY_PRESENT_PIXEL_FORMAT_RGB565 ? 2 : 3;
    *out = (esp_display_presenter_effective_config_t) {
        .requested_mode = presenter->policy.mode,
        .rotation = presenter->geometry.rotation,
        .width = caps->draw_layout.width,
        .height = caps->draw_layout.height,
        .draw_stride_bytes = caps->draw_layout.stride_bytes,
        .output_stride_bytes = (quarter ? caps->draw_layout.height : caps->draw_layout.width) * bpp,
        .draw_buffer_count = caps->draw_buffer_count,
        .tile_count = caps->tile_count,
        .image_count = caps->image_count,
        .draw_memory = caps->draw_memory,
        .image_memory = caps->image_memory,
    };
    present_resources_get_selection(presenter->resources, &out->effective_mode, &out->degradation_flags);
    if (out->effective_mode == ESP_DISPLAY_PRESENT_MODE_TE_SYNC && out->image_memory == ESP_DISPLAY_PRESENT_MEMORY_INTERNAL) {
        out->degradation_flags |= ESP_DISPLAY_PRESENT_DEGRADE_COMPOSE_PSRAM;
    }
    if (!out->tile_count && out->draw_buffer_count == 1 && out->draw_memory == ESP_DISPLAY_PRESENT_MEMORY_INTERNAL) {
        out->degradation_flags |= ESP_DISPLAY_PRESENT_DEGRADE_CANVAS_PSRAM;
    }
    present_mutex_give(presenter->gate);
    return ESP_OK;
}
esp_err_t esp_display_presenter_reset_metrics(esp_display_presenter_t *presenter)
{
    if (!presenter) {
        return ESP_ERR_INVALID_ARG;
    }
    (void)present_mutex_take(presenter->gate, UINT32_MAX);
    esp_err_t error = presenter->state == ESP_DISPLAY_PRESENTER_STATE_OPEN ?
                      present_presenter_control_reset_metrics(core(presenter)) : ESP_ERR_INVALID_STATE;
    if (error == ESP_OK && presenter->geometry.caps.supports_present_confirmation) {
        present_lock_enter(&presenter->vsync.lock, false);
        presenter->vsync.metrics_engine = core(presenter);
        present_lock_exit(&presenter->vsync.lock, false);
    }
    present_mutex_give(presenter->gate);
    return error;
}

esp_err_t esp_display_presenter_get_metrics(const esp_display_presenter_t *input, esp_display_presenter_metrics_t *out)
{
    if (!input || !out) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_display_presenter_t *presenter = (esp_display_presenter_t *)input;
    (void)present_mutex_take(presenter->gate, UINT32_MAX);
    esp_err_t error = present_presenter_control_get_metrics(core(presenter), out);
    present_mutex_give(presenter->gate);
    return error;
}

esp_err_t esp_display_presenter_get_drawbuf(const esp_display_presenter_t *input, esp_display_presenter_drawbuf_t *out)
{
    if (!input || !out) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));
    esp_display_presenter_t *presenter = (esp_display_presenter_t *)input;
    (void)present_mutex_take(presenter->gate, UINT32_MAX);
    esp_err_t error = presenter->geometry.caps.contract == ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_PARTITION ? ESP_OK : ESP_ERR_INVALID_STATE;
    if (error == ESP_OK) {
        void *buffers[3] = {0};
        size_t count = 0, bytes = 0;
        if (presenter->producer.released && !presenter->producer.lvgl_bound) {
            error = presenter->state == ESP_DISPLAY_PRESENTER_STATE_OPEN ?
                    present_presenter_control_get_draw_buffers(core(presenter), buffers, 3, &count, &bytes) :
                    ESP_ERR_INVALID_STATE;
        } else {
            error = esp_display_present_engine_get_draw_buffers(core(presenter), buffers, 3, &count, &bytes);
        }
        if (error == ESP_OK) {
            *out = (esp_display_presenter_drawbuf_t) {
                .count = count > 2 ? 2 : count,
                .lines = presenter->geometry.caps.max_tile_rows,
                .bytes = bytes,
            };
            for (size_t i = 0; i < out->count; ++i) {
                out->buffers[i] = buffers[i];
            }
        }
    }
    present_mutex_give(presenter->gate);
    return error;
}
esp_err_t esp_display_presenter_get_buffer_alignment(const esp_display_presenter_t *input, size_t *out)
{
    if (!input || !out) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_display_presenter_t *presenter = (esp_display_presenter_t *)input;
    (void)present_mutex_take(presenter->gate, UINT32_MAX);
    *out = presenter->geometry.caps.buffer_alignment;
    present_mutex_give(presenter->gate);
    return ESP_OK;
}
esp_err_t esp_display_presenter_get_frame_status(esp_display_presenter_t *presenter, esp_display_presenter_frame_status_t *out)
{
    if (!presenter || !out) {
        return ESP_ERR_INVALID_ARG;
    }
    (void)present_mutex_take(presenter->gate, UINT32_MAX);
    esp_err_t error = poll(presenter);
    *out = (esp_display_presenter_frame_status_t) {
        .generation = presenter->observer.timeline.generation,
        .last_submitted_frame = presenter->observer.timeline.last_submitted_frame,
        .completed_transfer_frame = presenter->observer.timeline.completed_transfer_frame,
        /* The legacy present watermark mirrors the ownership fence. Only the
         * separate tracked watermark waits for additional VSYNC observations. */
        .completed_present_frame = presenter->observer.timeline.completed_transfer_frame,
        .confirmed_present_frame = presenter->observer.timeline.confirmed_present_frame,
        .completion = presenter->geometry.caps.supports_present_confirmation ? ESP_DISPLAY_PRESENT_COMPLETION_FRAMEBUFFER : ESP_DISPLAY_PRESENT_COMPLETION_TRANSFER,
        .fault_reason = presenter->observer.timeline.fault_reason,
        .tracks_transfer = !presenter->geometry.caps.supports_present_confirmation,
        .accepting_callbacks = presenter->observer.accepting_callbacks,
    };
    present_mutex_give(presenter->gate);
    return error;
}
esp_err_t esp_display_presenter_get_state(const esp_display_presenter_t *input, esp_display_presenter_state_t *out)
{
    esp_display_presenter_t *presenter = (esp_display_presenter_t *)input;
    if (!presenter || !out) {
        return ESP_ERR_INVALID_ARG;
    }
    (void)present_mutex_take(presenter->gate, UINT32_MAX);
    (void)poll(presenter);
    *out = presenter->state;
    present_mutex_give(presenter->gate);
    return ESP_OK;
}
esp_err_t esp_display_presenter_get_fault_reason(const esp_display_presenter_t *input, esp_display_present_fault_reason_t *out)
{
    esp_display_presenter_t *presenter = (esp_display_presenter_t *)input;
    if (!presenter || !out) {
        return ESP_ERR_INVALID_ARG;
    }
    (void)present_mutex_take(presenter->gate, UINT32_MAX);
    (void)poll(presenter);
    *out = presenter->observer.timeline.fault_reason;
    present_mutex_give(presenter->gate);
    return ESP_OK;
}
esp_err_t esp_display_presenter_get_fault_error(const esp_display_presenter_t *input, esp_err_t *out)
{
    esp_display_presenter_t *presenter = (esp_display_presenter_t *)input;
    if (!presenter || !out) {
        return ESP_ERR_INVALID_ARG;
    }
    (void)present_mutex_take(presenter->gate, UINT32_MAX);
    (void)poll(presenter);
    *out = presenter->observer.fault_error;
    present_mutex_give(presenter->gate);
    return ESP_OK;
}
esp_err_t esp_display_presenter_rebind_producer(esp_display_presenter_t *presenter)
{
    if (!presenter) {
        return ESP_ERR_INVALID_ARG;
    }
    (void)present_mutex_take(presenter->gate, UINT32_MAX);
    esp_err_t error = presenter->producer.active || presenter->producer.lvgl_bound ? ESP_ERR_INVALID_STATE :
                      finish_cancel(presenter, budget(presenter));
    if (error == ESP_OK) {
        error = poll(presenter);
    }
    if (error == ESP_OK) {
        error = presenter->producer.active || presenter->producer.lvgl_bound || presenter->state != ESP_DISPLAY_PRESENTER_STATE_OPEN ? ESP_ERR_INVALID_STATE : esp_display_present_engine_rebind_producer(core(presenter), budget(presenter));
    }
    if (error == ESP_OK) {
        presenter->producer.task = present_current_task();
        presenter->producer.released = false;
    }
    present_mutex_give(presenter->gate);
    return error;
}

esp_err_t esp_display_presenter_release_producer(esp_display_presenter_t *presenter)
{
    if (!presenter) {
        return ESP_ERR_INVALID_ARG;
    }
    (void)present_mutex_take(presenter->gate, UINT32_MAX);
    esp_err_t error = presenter->producer.released && !presenter->producer.lvgl_bound ? ESP_OK : producer(presenter);
    if (error == ESP_OK && (presenter->state != ESP_DISPLAY_PRESENTER_STATE_OPEN ||
                            presenter->producer.active || presenter->producer.cancel_pending)) {
        error = ESP_ERR_INVALID_STATE;
    }
    if (error == ESP_OK) {
        presenter->producer.released = true;
        presenter->producer.full_next = true;
    }
    present_mutex_give(presenter->gate);
    return error;
}

static esp_err_t rectangle(const esp_display_present_area_t *a, uint32_t width, uint32_t height, esp_display_present_rect_t *r)
{
    if (!esp_display_present_geometry_area_is_valid(a, width, height)) {
        return ESP_ERR_INVALID_ARG;
    }
    *r = (esp_display_present_rect_t) {
        a->x1, a->y1, a->x2 - a->x1 + 1, a->y2 - a->y1 + 1
    };
    return ESP_OK;
}

static esp_err_t aligned_rectangle(const esp_display_present_area_t *dirty, esp_display_present_size_t size,
                                   const esp_display_present_render_alignment_t *alignment, esp_display_present_rect_t *out)
{
    esp_display_present_area_t aligned;
    esp_err_t error = esp_display_present_geometry_align_area(size, dirty, alignment, &aligned);
    return error == ESP_OK ? rectangle(&aligned, size.width, size.height, out) : error;
}

/* Only expand raster requests. A bounding box never proves write coverage.
 * Validated coordinates fit the 16-bit display dimensions. */
static void add_render_damage(esp_display_present_rect_t *areas, size_t *used, esp_display_present_rect_t r)
{
    size_t best = 0;
    uint32_t cost = UINT32_MAX;
    esp_display_present_rect_t merged = r;
    for (size_t i = 0; i < *used; ++i) {
        esp_display_present_rect_t a = areas[i];
        uint32_t x = a.x < r.x ? a.x : r.x;
        uint32_t y = a.y < r.y ? a.y : r.y;
        uint32_t right = a.x + a.width > r.x + r.width ? a.x + a.width : r.x + r.width;
        uint32_t bottom = a.y + a.height > r.y + r.height ? a.y + a.height : r.y + r.height;
        uint32_t growth = (right - x) * (bottom - y) - (uint32_t)a.width * a.height;
        if (!growth) {
            return;
        }
        if (growth < cost) {
            best = i;
            cost = growth;
            merged = (esp_display_present_rect_t) {
                x, y, right - x, bottom - y
            };
        }
    }
    if (*used < PRESENT_MAX_DAMAGE_AREAS) {
        areas[(*used)++] = r;
    } else {
        areas[best] = merged;
    }
}

/* Full-width alignment can map disjoint widgets onto the same scan lines.
 * Sort the bounded raster plan in place, then take its exact union. */
static size_t merge_row_bands(esp_display_present_rect_t *areas, size_t count)
{
    for (size_t i = 1; i < count; ++i) {
        esp_display_present_rect_t band = areas[i];
        size_t j = i;
        while (j && areas[j - 1].y > band.y) {
            areas[j] = areas[j - 1];
            --j;
        }
        areas[j] = band;
    }
    size_t used = 1;
    for (size_t i = 1; i < count; ++i) {
        if (!present_rect_merge_adjacent(&areas[used - 1], areas[i])) {
            areas[used++] = areas[i];
        }
    }
    return used;
}

/* V1 validates damage even when the negotiated raster is full. Full raster
 * is represented by full=true, count=0; the flag never supplies pixel coverage. */
static esp_err_t plan_frame(esp_display_presenter_t *presenter,
                            const esp_display_present_surface_request_t *input,
                            esp_display_present_rect_t *areas, bool has_output, size_t capacity,
                            size_t *count, bool *full)
{
    const esp_display_present_surface_request_t empty = {0};
    const esp_display_present_surface_request_t *request = input ? input : &empty;
    size_t n = request->dirty_area_count;
    size_t max_damage = presenter->policy.max_damage_areas ? presenter->policy.max_damage_areas : 32;
    uint32_t width = presenter->geometry.caps.draw_layout.width, height = presenter->geometry.caps.draw_layout.height;
    if ((!request->dirty_areas) != (n == 0) || n > max_damage || n > capacity || (n && !has_output)) {
        return ESP_ERR_INVALID_ARG;
    }
    const bool partition = presenter->geometry.caps.contract == ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_PARTITION;
    const bool compact = n > PRESENT_MAX_DAMAGE_AREAS && !presenter->producer.full_next && partition;
    const esp_display_present_render_alignment_t *alignment = &request->render_alignment;
    const esp_display_present_size_t logical_size = {width, height};
    const uint16_t y_step = alignment->y_pixels ? alignment->y_pixels : 1;
    const uint16_t height_step = alignment->height_pixels ? alignment->height_pixels : 1;
    const bool row_bands = partition && alignment->x_pixels == width && alignment->width_pixels == width &&
                           y_step == height_step;
    /* Align before bounding long lists. Merging raw widgets from different
     * strips can otherwise include untouched rows between the strips. */
    const bool prealign = compact && row_bands;
    size_t used = 0;
    for (size_t i = 0; i < n; ++i) {
        const esp_display_present_area_t *dirty = &request->dirty_areas[i];
        esp_display_present_rect_t validated;
        esp_err_t error = prealign ? aligned_rectangle(dirty, logical_size, alignment, &validated) :
                          rectangle(dirty, width, height, &validated);
        if (error != ESP_OK) {
            return error;
        }
        if (compact) {
            if (row_bands && used == PRESENT_MAX_DAMAGE_AREAS) {
                used = merge_row_bands(areas, used);
            }
            add_render_damage(areas, &used, validated);
        } else if (i < PRESENT_MAX_DAMAGE_AREAS) {
            areas[i] = validated;
        }
    }
    if (request->has_scroll) {
        esp_display_present_rect_t viewport;
        if (rectangle(&request->scroll_viewport, width, height, &viewport) != ESP_OK ||
                (!request->scroll_dx && !request->scroll_dy)) {
            return ESP_ERR_INVALID_ARG;
        }
        if (partition) {
            return ESP_ERR_NOT_SUPPORTED;
        }
    }
    bool whole_dirty = n == 1 && areas[0].x == 0 && areas[0].y == 0 &&
                       areas[0].width == width && areas[0].height == height;
    /* DIRECT inherits a coherent previous logical image before acquire.
     * FULL, transforms, scroll and persistent single-FB keep V1's full raster. */
    if (compact) {
        n = used;
    }
    *full = presenter->producer.full_next || !n || n > PRESENT_MAX_DAMAGE_AREAS || whole_dirty ||
            presenter->geometry.caps.contract == ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_FULL ||
            (presenter->geometry.caps.contract == ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_DIRECT && (!previous_readable(presenter) || request->has_scroll));
    *count = *full ? 0 : n;
    for (size_t i = 0; i < *count; ++i) {
        esp_display_present_rect_t r = areas[i];
        if (!prealign) {
            esp_display_present_area_t dirty = {r.x, r.y, r.x + r.width - 1, r.y + r.height - 1};
            esp_err_t error = aligned_rectangle(&dirty, logical_size, alignment, &r);
            if (error != ESP_OK) {
                return error;
            }
        }
        esp_err_t error = esp_display_present_engine_resolve_render_area(core(presenter), &r, &areas[i]);
        if (error != ESP_OK) {
            return error;
        }
    }
    if (*count > 1 && row_bands) {
        *count = merge_row_bands(areas, *count);
    }
    if (compact) {
        uint64_t pixels = 0;
        for (size_t i = 0; i < *count; ++i) {
            pixels += (uint32_t)areas[i].width * areas[i].height;
            if (pixels >= width * height) {
                *full = true;
                *count = 0;
                break;
            }
        }
    }
    return ESP_OK;
}
esp_err_t esp_display_presenter_begin_next_frame(esp_display_presenter_t *presenter, const esp_display_present_surface_request_t *request,
                                                 esp_display_present_area_t *out, size_t capacity, size_t *count, bool *full)
{
    if (count) {
        *count = 0;
    }
    if (full) {
        *full = false;
    }
    if (!presenter || !count || !full) {
        return ESP_ERR_INVALID_ARG;
    }
    (void)present_mutex_take(presenter->gate, UINT32_MAX);
    bool claim = presenter->producer.released;
    esp_err_t error = claim ? ESP_OK : producer(presenter);
    if (error == ESP_OK && (presenter->state != ESP_DISPLAY_PRESENTER_STATE_OPEN || presenter->producer.active)) {
        error = ESP_ERR_INVALID_STATE;
    }
    esp_display_present_rect_t areas[PRESENT_MAX_DAMAGE_AREAS];
    size_t n = 0;
    bool all = false;
    if (error == ESP_OK) {
        error = plan_frame(presenter, request, areas, out != NULL, capacity, &n, &all);
    }
    if (error == ESP_OK) {
        error = poll(presenter);
    }
    if (error == ESP_OK && presenter->state != ESP_DISPLAY_PRESENTER_STATE_OPEN) {
        error = ESP_ERR_INVALID_STATE;
    }
    uint64_t start = present_now_ms();
    if (error == ESP_OK) {
        error = finish_cancel(presenter, remaining_budget(presenter, start));
    }
    while (error == ESP_OK && presenter->observer.public_id) {
        if (present_expired(start, budget(presenter))) {
            error = ESP_ERR_TIMEOUT;
            break;
        }
        /* Completion and cancellation are independent control ingress. The
         * caller must exclude deletion for the entire API call, not just while
         * the mutex is held (same rule as V1 status/control APIs). */
        present_mutex_give(presenter->gate);
        present_pause();
        (void)present_mutex_take(presenter->gate, UINT32_MAX);
        error = claim && presenter->producer.released ? ESP_OK : producer(presenter);
        if (error == ESP_OK && (presenter->state != ESP_DISPLAY_PRESENTER_STATE_OPEN ||
                                presenter->producer.active)) {
            error = ESP_ERR_INVALID_STATE;
        }
        if (error == ESP_OK) {
            error = poll(presenter);
        }
    }
    if (error == ESP_OK) {
        error = present_resources_prepare(presenter->resources, remaining_budget(presenter, start));
    }
    if (error == ESP_OK && claim) {
        error = esp_display_present_engine_rebind_producer(core(presenter), remaining_budget(presenter, start));
    }
    esp_display_present_frame_request_t req = {
        .damage = areas,
        .damage_count = n,
        .full_redraw = all,
    };
    if (error == ESP_OK) {
        error = present_presenter_begin_budget(core(presenter), &req, remaining_budget(presenter, start));
    }
    if (error == ESP_OK) {
        if (claim) {
            presenter->producer.task = present_current_task();
            presenter->producer.released = false;
        }
        presenter->producer.active = true;
        presenter->geometry.alignment = request ? request->render_alignment : (esp_display_present_render_alignment_t) {
            0
        };
        for (size_t i = 0; i < n; ++i) {
            out[i] = (esp_display_present_area_t) {
                areas[i].x, areas[i].y, areas[i].x + areas[i].width - 1, areas[i].y + areas[i].height - 1
            };
        }
        *count = n;
        *full = all;
    }
    present_mutex_give(presenter->gate);
    return error;
}
static esp_err_t resolve_rows(void *user, uint32_t id, size_t stride, size_t requested, size_t *out)
{
    if (!user || !out || requested > UINT32_MAX) {
        return ESP_ERR_INVALID_ARG;
    }
    *out = 0;
    esp_display_presenter_t *presenter = user;
    (void)present_mutex_take(presenter->gate, UINT32_MAX);
    esp_err_t error = producer(presenter);
    if (error == ESP_OK && presenter->state != ESP_DISPLAY_PRESENTER_STATE_OPEN) {
        error = ESP_ERR_INVALID_STATE;
    }
    uint32_t rows = 0;
    if (error == ESP_OK) {
        error = id && id == presenter->producer.lease.public_id ? present_presenter_resolve_lease_rows(core(presenter), presenter->producer.lease.native_id, stride, requested, &rows) : ESP_ERR_INVALID_STATE;
    }
    if (error == ESP_OK) {
        uint16_t alignment = presenter->geometry.alignment.height_pixels;
        if (presenter->geometry.caps.contract == ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_PARTITION && rows < requested && alignment > 1) {
            rows -= rows % alignment;
        }
        if (!rows || rows > UINT16_MAX) {
            error = ESP_ERR_INVALID_SIZE;
        }
    }
    if (error == ESP_OK) {
        *out = rows;
    }
    present_mutex_give(presenter->gate);
    return error;
}
esp_err_t esp_display_presenter_acquire_buffer(esp_display_presenter_t *presenter, esp_display_presenter_buffer_t *out)
{
    if (out) {
        memset(out, 0, sizeof(*out));
    }
    if (!presenter || !out) {
        return ESP_ERR_INVALID_ARG;
    }
    (void)present_mutex_take(presenter->gate, UINT32_MAX);
    esp_err_t error = producer(presenter);
    if (error == ESP_OK && (!presenter->producer.active || presenter->producer.lease.public_id || presenter->state != ESP_DISPLAY_PRESENTER_STATE_OPEN)) {
        error = ESP_ERR_INVALID_STATE;
    }
    esp_display_present_lease_t lease = {0};
    if (error == ESP_OK) {
        error = esp_display_present_engine_acquire_buffer(core(presenter), &lease);
    }
    if (error == ESP_OK) {
        presenter->producer.last_lease = present_next_lease_id(presenter->producer.last_lease);
        presenter->producer.lease = (present_lease_identity_t) {
            .native_id = lease.id,
            .pixels = lease.surface.pixels,
            .public_id = presenter->producer.last_lease
        };
        *out = (esp_display_presenter_buffer_t) {
            .surface = {lease.surface.pixels, lease.surface.layout.stride_bytes,
                        lease.surface.layout.width, lease.surface.layout.height, presenter->policy.pixel_format
                       },
            .capacity_bytes = lease.surface.capacity_bytes,
            .lease_id = presenter->producer.lease.public_id,
            .resolve_rows = resolve_rows,
            .resolve_rows_ctx = presenter
        };
    }
    present_mutex_give(presenter->gate);
    return error;
}
esp_err_t esp_display_presenter_submit_buffer(esp_display_presenter_t *presenter, const esp_display_presenter_buffer_t *buffer,
                                              const esp_display_present_area_t *area, size_t stride)
{
    if (!presenter || !buffer || !area) {
        return ESP_ERR_INVALID_ARG;
    }
    (void)present_mutex_take(presenter->gate, UINT32_MAX);
    esp_err_t error = producer(presenter);
    if (error == ESP_OK && (!presenter->producer.lease.public_id || buffer->lease_id != presenter->producer.lease.public_id || buffer->surface.pixels != presenter->producer.lease.pixels || presenter->state != ESP_DISPLAY_PRESENTER_STATE_OPEN)) {
        error = ESP_ERR_INVALID_STATE;
    }
    if (error == ESP_OK && !esp_display_present_geometry_area_is_valid(area, presenter->geometry.caps.draw_layout.width, presenter->geometry.caps.draw_layout.height)) {
        error = ESP_ERR_INVALID_ARG;
    }
    esp_display_present_engine_area_t a = {area->x1, area->y1, area->x2, area->y2};
    if (error == ESP_OK) {
        error = present_presenter_submit_lease(core(presenter), presenter->producer.lease.native_id, buffer->surface.pixels, &a, stride);
    }
    if (error == ESP_OK) {
        memset(&presenter->producer.lease, 0, sizeof(presenter->producer.lease));
    }
    present_mutex_give(presenter->gate);
    return error;
}
esp_err_t esp_display_presenter_commit_frame_with_receipt(esp_display_presenter_t *presenter, const esp_display_presenter_submit_t *submit,
                                                          bool tracking, esp_display_presenter_frame_receipt_t *out)
{
    if (out) {
        memset(out, 0, sizeof(*out));
    }
    if (!presenter || !out) {
        return ESP_ERR_INVALID_ARG;
    }
    (void)present_mutex_take(presenter->gate, UINT32_MAX);
    esp_err_t error = producer(presenter);
    if (error == ESP_OK && (!presenter->producer.active || presenter->producer.lease.public_id || presenter->state != ESP_DISPLAY_PRESENTER_STATE_OPEN)) {
        error = ESP_ERR_INVALID_STATE;
    }
    if (error == ESP_OK && tracking && presenter->observer.receipt.value) {
        error = ESP_ERR_NO_MEM;
    }
    if (error == ESP_OK && tracking && !presenter->geometry.caps.supports_present_confirmation) {
        error = ESP_ERR_NOT_SUPPORTED;
    }
    esp_display_present_rect_t areas[PRESENT_MAX_DAMAGE_AREAS];
    esp_display_present_frame_coverage_t coverage = {.full_coverage = true};
    if (error == ESP_OK && submit) {
        if (submit->coverage == ESP_DISPLAY_PRESENT_COVERAGE_AREAS) {
            if (!submit->areas || !submit->area_count ||
                    submit->area_count > (presenter->policy.max_damage_areas ? presenter->policy.max_damage_areas : 32)) {
                error = ESP_ERR_INVALID_ARG;
            }
            for (size_t i = 0; i < submit->area_count && error == ESP_OK; ++i) {
                esp_display_present_rect_t validated;
                error = rectangle(&submit->areas[i], presenter->geometry.caps.draw_layout.width, presenter->geometry.caps.draw_layout.height, &validated);
                if (error == ESP_OK && i < PRESENT_MAX_DAMAGE_AREAS) {
                    areas[i] = validated;
                }
            }
            coverage = (esp_display_present_frame_coverage_t) {
                submit->area_count <= PRESENT_MAX_DAMAGE_AREAS ? areas : NULL,
                       submit->area_count <= PRESENT_MAX_DAMAGE_AREAS ? submit->area_count : 0, false
            };
            /* The core derives coverage/history from successful submissions.
             * Omitting oversized, validated hints never fabricates coverage. */
        } else if (submit->coverage != ESP_DISPLAY_PRESENT_COVERAGE_FULL) {
            error = ESP_ERR_INVALID_ARG;
        }
    }
    if (error == ESP_OK) {
        error = tracking ? esp_display_present_engine_commit_with_receipt(core(presenter), &coverage, &presenter->observer.receipt) : esp_display_present_engine_commit_frame(core(presenter), &coverage);
    }
    if (error == ESP_OK) {
        presenter->producer.active = false;
        presenter->producer.full_next = false;
        /* Establish the legacy ID before observing a possibly early fence. */
        (void)observe_core_timeline(presenter);
        *out = (esp_display_presenter_frame_receipt_t) {
            presenter->observer.timeline.last_submitted_frame, presenter->observer.timeline.generation, tracking
        };
        if (tracking) {
            presenter->observer.public_id = out->frame_id;
        }
        (void)poll(presenter);
    }
    present_mutex_give(presenter->gate);
    return error;
}
esp_err_t esp_display_presenter_commit_frame(esp_display_presenter_t *presenter, const esp_display_presenter_submit_t *submit)
{
    esp_display_presenter_frame_receipt_t receipt;
    return esp_display_presenter_commit_frame_with_receipt(presenter, submit, false, &receipt);
}
esp_err_t esp_display_presenter_cancel_frame_tracking(esp_display_presenter_t *presenter, uint64_t id, uint32_t generation)
{
    if (!presenter || !id || !generation) {
        return ESP_ERR_INVALID_ARG;
    }
    (void)present_mutex_take(presenter->gate, UINT32_MAX);
    (void)poll(presenter); /* Observe a confirmation which already arrived. */
    esp_err_t error = ESP_ERR_NOT_FOUND;
    if (presenter->observer.public_id == id && presenter->observer.timeline.generation == generation) {
        /* Explicit observation cancellation leaves the backend receipt and
         * its hardware ownership untouched. It frees the observer immediately. */
        error = presenter->observer.receipt.value ? present_presenter_control_cancel_tracking(core(presenter), presenter->observer.receipt) : ESP_OK;
        if (error == ESP_OK) {
            presenter->observer.receipt.value = 0;
            presenter->observer.public_id = presenter->observer.confirm_after = 0;
        }
    }
    present_mutex_give(presenter->gate);
    return error;
}
void esp_display_presenter_cancel_frame(esp_display_presenter_t *presenter)
{
    if (!presenter) {
        return;
    }
    (void)present_mutex_take(presenter->gate, UINT32_MAX);
    if (producer(presenter) == ESP_OK && (presenter->producer.active || presenter->producer.cancel_pending)) {
        presenter->producer.active = false;
        memset(&presenter->producer.lease, 0, sizeof(presenter->producer.lease));
        presenter->producer.full_next = true;
        presenter->producer.cancel_pending = true;
        (void)finish_cancel(presenter, 0);
    }
    present_mutex_give(presenter->gate);
}
esp_err_t esp_display_presenter_quiesce(esp_display_presenter_t *presenter, uint32_t timeout)
{
    if (!presenter || !timeout) {
        return ESP_ERR_INVALID_ARG;
    }
    uint64_t start = present_now_ms();
    for (;;) {
        if (!present_mutex_take(presenter->gate, present_remaining_ms(start, timeout))) {
            return ESP_ERR_TIMEOUT;
        }
        esp_err_t error = presenter->producer.active || presenter->state != ESP_DISPLAY_PRESENTER_STATE_OPEN ?
                          ESP_ERR_INVALID_STATE : finish_cancel(presenter, 0);
        if (error == ESP_OK) {
            esp_display_present_engine_status_t status = {0};
            esp_display_present_frame_status_t tracked;
            error = present_presenter_control_poll_quiesce(core(presenter), present_remaining_ms(start, timeout),
                                                           presenter->observer.receipt, &status, &tracked);
            if (status.first_error != ESP_OK) {
                fault(presenter, fault_reason_for(status.first_error), status.first_error);
                present_mutex_give(presenter->gate);
                return error;
            }
            if (error == ESP_OK) {
                presenter->observer.timeline.last_submitted_frame = status.committed_frames;
                presenter->observer.timeline.completed_transfer_frame = status.completed_frames;
                if (presenter->observer.receipt.value) {
                    observe_tracking_terminal(presenter, &tracked);
                    presenter->observer.receipt.value = 0;
                }
                publish_tracking_watermark(presenter);
                if (presenter->observer.public_id) {
                    error = ESP_ERR_TIMEOUT;
                }
            }
        }
        present_mutex_give(presenter->gate);
        if (error != ESP_ERR_TIMEOUT || present_expired(start, timeout)) {
            return error;
        }
        present_pause();
        if (present_expired(start, timeout)) {
            return ESP_ERR_TIMEOUT;
        }
    }
}
esp_err_t esp_display_presenter_set_rotation(esp_display_presenter_t *presenter, esp_display_present_rotation_t rotation)
{
    if (!presenter || (rotation != 0 && rotation != 90 && rotation != 180 && rotation != 270)) {
        return ESP_ERR_INVALID_ARG;
    }
    (void)present_mutex_take(presenter->gate, UINT32_MAX);
    bool unbound = presenter->producer.released && !presenter->producer.lvgl_bound;
    esp_err_t error = unbound ? ESP_OK : producer(presenter);
    if (error == ESP_OK) {
        /* Reap completed tracking/fence observations before checking admission.
         * Retrying rotation must not require an unrelated status API call. */
        error = poll(presenter);
    }
    if (error == ESP_OK && (presenter->producer.active || presenter->observer.public_id || presenter->observer.receipt.value || presenter->state != ESP_DISPLAY_PRESENTER_STATE_OPEN || presenter->observer.timeline.generation == UINT32_MAX)) {
        error = ESP_ERR_INVALID_STATE;
    }
    if (error == ESP_OK) {
        error = finish_cancel(presenter, budget(presenter));
    }
    if (error == ESP_OK && presenter->geometry.rotation == rotation) {
        present_mutex_give(presenter->gate);
        return ESP_OK;
    }
    if (error == ESP_OK && unbound) {
        error = esp_display_present_engine_rebind_producer(core(presenter), budget(presenter));
    }
    if (error == ESP_OK) {
        error = present_resources_set_rotation(presenter->resources, (esp_display_present_engine_rotation_t)(rotation / 90), budget(presenter));
    }
    if (error == ESP_OK) {
        presenter->geometry.rotation = rotation;
        (void)present_resources_select_executor(presenter->resources, (esp_display_present_engine_rotation_t)(rotation / 90));
        ++presenter->observer.timeline.generation;
        presenter->producer.full_next = true;
        error = refresh_caps(presenter);
    }
    present_mutex_give(presenter->gate);
    return error;
}
esp_err_t esp_display_presenter_map_point(const esp_display_presenter_t *input, int32_t *x, int32_t *y)
{
    if (!input || !x || !y) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_display_presenter_t *presenter = (esp_display_presenter_t *)input;
    (void)present_mutex_take(presenter->gate, UINT32_MAX);
    const esp_display_present_size_t logical_size = {
        presenter->geometry.caps.draw_layout.width, presenter->geometry.caps.draw_layout.height
    };
    const esp_display_present_point_t physical = {*x, *y};
    esp_display_present_point_t logical;
    esp_err_t error = esp_display_present_geometry_map_physical_point_to_logical(
                          presenter->geometry.rotation, logical_size, &physical, &logical);
    if (error == ESP_OK) {
        *x = logical.x;
        *y = logical.y;
    }
    present_mutex_give(presenter->gate);
    return error;
}
esp_err_t esp_display_presenter_stop(esp_display_presenter_t *presenter)
{
    if (!presenter) {
        return ESP_ERR_INVALID_ARG;
    }
    uint64_t start = present_now_ms();
    if (!present_mutex_take(presenter->gate, budget(presenter))) {
        return ESP_ERR_INVALID_STATE;
    }
    if (presenter->state == ESP_DISPLAY_PRESENTER_STATE_STOPPED) {
        present_mutex_give(presenter->gate);
        return ESP_OK;
    }
    esp_err_t error = presenter->producer.lease.public_id || presenter->producer.lvgl_bound ? ESP_ERR_INVALID_STATE : ESP_OK;
    if (error == ESP_OK) {
        presenter->state = ESP_DISPLAY_PRESENTER_STATE_CLOSING;
        if (presenter->producer.active) {
            presenter->producer.active = false;
            presenter->producer.cancel_pending = true;
            presenter->producer.full_next = true;
        }
        error = finish_cancel(presenter, remaining_budget(presenter, start));
    }
    if (error == ESP_OK) {
        error = present_resources_stop(presenter->resources, remaining_budget(presenter, start));
    }
    if (error == ESP_OK) {
        (void)poll(presenter);
        if (presenter->observer.receipt.value) {
            error = present_presenter_control_release(core(presenter), presenter->observer.receipt);
            if (error == ESP_OK) {
                presenter->observer.receipt.value = 0;
            }
        }
        if (error == ESP_OK) {
            presenter->producer.cancel_pending = false;
            presenter->state = ESP_DISPLAY_PRESENTER_STATE_STOPPED;
            presenter->observer.accepting_callbacks = false;
        }
    }
    present_mutex_give(presenter->gate);
    return error == ESP_ERR_TIMEOUT ? ESP_ERR_INVALID_STATE : error;
}
esp_err_t esp_display_presenter_delete(esp_display_presenter_t *presenter)
{
    if (!presenter) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t error = esp_display_presenter_stop(presenter);
    if (error != ESP_OK) {
        return error;
    }
    (void)present_mutex_take(presenter->gate, UINT32_MAX);
    error = present_resources_destroy(presenter->resources, budget(presenter));
    present_mutex_give(presenter->gate);
    if (error == ESP_OK) {
        present_mutex_destroy(presenter->gate);
        present_lock_destroy(&presenter->vsync.lock);
        present_free(presenter);
    }
    return error == ESP_ERR_TIMEOUT ? ESP_ERR_INVALID_STATE : error;
}

esp_err_t present_session_bind(esp_display_presenter_t *presenter, esp_display_present_engine_t **out)
{
    if (!presenter || !out) {
        return ESP_ERR_INVALID_ARG;
    }
    *out = NULL;
    (void)present_mutex_take(presenter->gate, UINT32_MAX);
    esp_err_t error = presenter->producer.active || presenter->producer.lvgl_bound ? ESP_ERR_INVALID_STATE :
                      finish_cancel(presenter, budget(presenter));
    if (error == ESP_OK) {
        error = poll(presenter);
    }
    if (error == ESP_OK && (presenter->producer.active || presenter->producer.lvgl_bound || presenter->state != ESP_DISPLAY_PRESENTER_STATE_OPEN || presenter->observer.public_id)) {
        error = ESP_ERR_INVALID_STATE;
    }
    if (error == ESP_OK) {
        error = present_resources_prepare(presenter->resources, budget(presenter));
    }
    if (error == ESP_OK) {
        error = present_presenter_control_bind_producer(core(presenter), budget(presenter));
    }
    if (error == ESP_OK) {
        presenter->producer.task = present_current_task();
        presenter->producer.released = false;
        presenter->producer.lvgl_bound = true;
        *out = core(presenter);
    }
    present_mutex_give(presenter->gate);
    return error;
}
esp_err_t present_session_set_rotation(esp_display_presenter_t *presenter, esp_display_present_engine_rotation_t rotation, uint32_t timeout)
{
    if (!presenter || rotation < ESP_DISPLAY_PRESENT_ENGINE_ROTATE_0 || rotation > ESP_DISPLAY_PRESENT_ENGINE_ROTATE_270) {
        return ESP_ERR_INVALID_ARG;
    }
    uint64_t start = present_now_ms();
    if (!present_mutex_take(presenter->gate, timeout)) {
        return ESP_ERR_TIMEOUT;
    }
    esp_err_t error = ESP_ERR_INVALID_STATE;
    if (presenter->producer.lvgl_bound && present_same_task(presenter->producer.task, present_current_task()) &&
            presenter->state == ESP_DISPLAY_PRESENTER_STATE_OPEN && !presenter->producer.active &&
            !presenter->producer.cancel_pending) {
        error = poll(presenter);
        if (error == ESP_OK && (presenter->observer.public_id || presenter->observer.receipt.value ||
                                presenter->observer.timeline.generation == UINT32_MAX)) {
            error = ESP_ERR_INVALID_STATE;
        }
        if (error == ESP_OK) {
            error = present_resources_set_rotation(presenter->resources, rotation, present_remaining_ms(start, timeout));
            /* A backend transition may succeed before a later caps query fails.
             * Publish the actual orientation; never pretend that it rolled back. */
            esp_display_present_engine_rotation_t actual;
            esp_err_t observed = esp_display_present_engine_get_rotation(core(presenter), &actual);
            if (observed == ESP_OK && presenter->geometry.rotation != (esp_display_present_rotation_t)(actual * 90)) {
                presenter->geometry.rotation = (esp_display_present_rotation_t)(actual * 90);
                ++presenter->observer.timeline.generation;
                presenter->producer.full_next = true;
                (void)present_resources_select_executor(presenter->resources, actual);
                observed = refresh_caps(presenter);
            }
            if (error == ESP_OK) {
                error = observed;
            }
        }
    }
    present_mutex_give(presenter->gate);
    return error;
}

void present_session_unbind(esp_display_presenter_t *presenter)
{
    if (!presenter) {
        return;
    }
    (void)present_mutex_take(presenter->gate, UINT32_MAX);
    esp_display_present_engine_status_t st = {0};
    bool valid = false;
    (void)present_presenter_control_get_status_snapshot(core(presenter), &st, &valid);
    if (valid && (st.frame_active || st.cancel_pending)) {
        presenter->producer.cancel_pending = true;
    }
    presenter->producer.lvgl_bound = false;
    presenter->producer.released = true;
    presenter->producer.full_next = true;
    present_mutex_give(presenter->gate);
}

uint64_t present_session_committed(esp_display_presenter_t *presenter)
{
    if (!presenter) {
        return 0;
    }
    (void)present_mutex_take(presenter->gate, UINT32_MAX);
    (void)poll(presenter);
    uint64_t committed = presenter->observer.timeline.last_submitted_frame;
    present_mutex_give(presenter->gate);
    return committed;
}
