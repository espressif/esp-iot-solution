/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 * SPDX-License-Identifier: Apache-2.0
 */
#include "backend/present_fb_internal.h"
#include <string.h>
#ifndef PRESENT_HOST
#include "esp_memory_utils.h"
#endif

/*
 * Explicit single-backend FB pipeline stages (advanced by present_fb_service):
 *
 * 1. FB_SLOT_PREFILL:
 *    - Entry: begin() selects a free slot when DIRECT inherits a different baseline.
 *    - Holds: writes slot.surface, reads the immutable physical baseline.
 *    - Advance: prefill copy ticket reaches terminal state -> FB_SLOT_DRAWING.
 *    - Cancel/Error: drain prefill ticket, then return slot to FREE/SCANNING.
 *
 * 2. FB_SLOT_DRAWING:
 *    - Entry: begin() (no prefill) or FB_SLOT_PREFILL completes.
 *    - Holds: writes the physical image for PARTIAL, otherwise the logical surface.
 *    - Advance: caller invokes end()/end_ex() -> FB_SLOT_DRAIN_TILE.
 *    - Cancel/Error: FB_SLOT_CANCELING drains in-flight tile copy -> FREE/SCANNING.
 *
 * 3. FB_SLOT_DRAIN_TILE:
 *    - Entry: end()/end_ex() seals producer writes.
 *    - Holds: retains each asynchronous tile source until its copy terminates.
 *    - Advance: last tile copy finishes and coverage is verified -> FB_SLOT_REPAIR.
 *    - Error: fails frame record, records sticky fault, returns slot to FREE/SCANNING.
 *
 * 4. FB_SLOT_REPAIR:
 *    - Entry: FB_SLOT_DRAIN_TILE verified coverage.
 *    - Holds: reads the physical baseline, writes history damage minus actual writes.
 *    - Advance: all required spans repaired -> FB_SLOT_CONVERT.
 *    - Error: fails frame record, records sticky fault, returns slot to FREE/SCANNING.
 *
 * 5. FB_SLOT_CONVERT:
 *    - Entry: FB_SLOT_REPAIR completes.
 *    - Holds: FULL/DIRECT read the shared logical canvas and write physical slot.scan.
 *      PARTIAL tiles already have physical orientation; no full-frame rotation.
 *    - Advance: rotation copy finishes (or 0-deg) -> publishes baseline & FB_SLOT_READY.
 *    - Error: fails frame record, records sticky fault, returns slot to FREE/SCANNING.
 *
 * 6. FB_SLOT_READY:
 *    - Entry: candidate is fully prepared and immutable (baseline published).
 *    - Holds: slot.surface (as baseline) and physical scanout target.
 *    - Advance: pending switch slot is idle -> panel.submit -> FB_SLOT_PENDING.
 *    - Error: prior channel fault aborts queued READY frames -> FREE.
 *
 * 7. FB_SLOT_SUBMITTING / FB_SLOT_PENDING:
 *    - Entry: panel.submit called / accepted.
 *    - Holds: hardware may read both old scanning slot and new pending slot.
 *    - Advance: matching ESP_DISPLAY_PRESENT_EVENT_SCANOUT_CONFIRMED -> retires old scanning slot
 *      to FB_SLOT_FREE and promotes pending slot to FB_SLOT_SCANNING.
 *
 * 8. FB_SLOT_SCANNING:
 *    - Entry: scan_buf or confirmed switch.
 *    - Holds: continuous scanout borrow until replaced by a confirmed newer frame
 *      or stopped via panel.quiesce.
 */

bool present_fb_valid_area(present_backend_t *backend, const esp_display_present_rect_t *area)
{
    return present_valid_rect(backend->config.width, backend->config.height, area);
}

static void PRESENT_ISR_ATTR fault(present_backend_t *backend, size_t index, esp_err_t error)
{
    if (error == ESP_OK) {
        return;
    }
    uint64_t token = 0, cookie = 0;
    if (index != SIZE_MAX) {
        fb_slot_t *slot = &backend->slots[index];
        fb_record_t *record = &backend->core.frames[slot->record];
        token = record->common.token;
        cookie = slot->cookie;
        present_record_fail(&record->common, error);
    }
    present_fault_first(&backend->core.fault, token, cookie, error);
}

static bool PRESENT_ISR_ATTR dispatch(void *context, const esp_display_present_backend_event_t *event, bool isr)
{
    present_backend_t *backend = context;
    if (!backend || !event) {
        return false;
    }
    present_lock_enter(&backend->lock, isr);
    if ((backend->core.life != PRESENT_CORE_QUIESCENT)) {
        if (event->kind == ESP_DISPLAY_PRESENT_EVENT_FAULT && !event->transaction_cookie) {
            fault(backend, backend->pending, event->result == ESP_OK ? ESP_FAIL : event->result);
        } else if (backend->pending != SIZE_MAX) {
            fb_slot_t *slot = &backend->slots[backend->pending];
            if (slot->cookie && slot->cookie == event->transaction_cookie) {
                if (event->kind == ESP_DISPLAY_PRESENT_EVENT_SCANOUT_CONFIRMED) {
                    if (!present_transaction_done(&slot->transaction, event->result)) {
                        fault(backend, backend->pending, ESP_ERR_INVALID_STATE);
                    }
                    if (event->result == ESP_OK) {
                        slot->confirmed = true;
                    } else {
                        fault(backend, backend->pending, event->result);
                    }
                } else if (event->kind == ESP_DISPLAY_PRESENT_EVENT_FAULT) {
                    fault(backend, backend->pending, event->result == ESP_OK ? ESP_FAIL : event->result);
                }
            }
        }
    }
    present_lock_exit(&backend->lock, isr);
    return false;
}

static bool PRESENT_ISR_ATTR fb_on_event_isr(present_backend_t *backend, const esp_display_present_backend_event_t *event)
{
    return dispatch(backend, event, true);
}

static void fb_on_event(present_backend_t *backend, const esp_display_present_backend_event_t *event)
{
    (void)dispatch(backend, event, false);
}

/* Lock held. Receipt completion is independent of framebuffer retirement. */
static void terminal(present_backend_t *backend, size_t index)
{
    fb_record_t *record = &backend->core.frames[backend->slots[index].record];
    present_frame_core_terminal(&backend->core, record);
}

void present_fb_cover(present_backend_t *backend, esp_display_present_rect_t area)
{
    esp_err_t error = present_image_cover(&backend->image, area);
    if (error != ESP_OK) {
        present_lock_enter(&backend->lock, false);
        fault(backend, backend->active, error);
        present_lock_exit(&backend->lock, false);
    }
}

/* Reconstruct a logical region from the immutable physical baseline. FULL /
 * DIRECT writers share one logical canvas; physical images never alias it. */
static esp_display_present_copy_request_t baseline_copy(present_backend_t *backend, size_t target, esp_display_present_rect_t area)
{
    if (backend->resolved_direct) {
        /* Resolved DIRECT regions and their repair history are physical. The
         * logical scratch canvas need not be reconstructed from scanout. */
        esp_display_present_surface_t source = backend->scan_storage ? backend->slots[backend->baseline].scan : backend->slots[backend->baseline].surface;
        return (esp_display_present_copy_request_t) {
            .src = {source.pixels, source.capacity_bytes, source.layout},
            .dst = backend->scan_storage ? backend->slots[target].scan : backend->slots[target].surface,
            .src_area = area, .dst_x = area.x, .dst_y = area.y,
            .rotation = ESP_DISPLAY_PRESENT_ENGINE_ROTATE_0
        };
    }
    esp_display_present_surface_t source = backend->scan_storage ? backend->slots[backend->baseline].scan : backend->slots[backend->baseline].surface;
    esp_display_present_rect_t src_area = area;
    esp_display_present_engine_rotation_t rotation = ESP_DISPLAY_PRESENT_ENGINE_ROTATE_0;
    if (backend->scan_storage) {
        (void)esp_display_present_rotate_rect(backend->config.width, backend->config.height, backend->config.rotation, &area, &src_area);
        rotation = (4 - backend->config.rotation) % 4;
    }
    return (esp_display_present_copy_request_t) {
        .src = {source.pixels, source.capacity_bytes, source.layout},
        .dst = backend->slots[target].surface,
        .src_area = src_area,
        .dst_x = area.x,
        .dst_y = area.y,
        .rotation = rotation
    };
}

static void copy_work_ready(void *context)
{
    present_backend_t *backend = context;
    if (backend->config.on_work) {
        backend->config.on_work(backend->config.work_user);
    } else if (backend->config.on_progress) {
        (void)backend->config.on_progress(backend->config.progress_user, false);
    }
}

static bool PRESENT_ISR_ATTR copy_done(void *context, present_copy_handle_t handle, esp_err_t result, bool isr)
{
    (void)handle;
    present_backend_t *backend = context;
    if (result != ESP_OK) {
        present_lock_enter(&backend->lock, isr);
        if (backend->core.life == PRESENT_CORE_RUNNING) {
            fault(backend, backend->active, result);
        }
        present_lock_exit(&backend->lock, isr);
    }
    return backend->config.on_progress ? backend->config.on_progress(backend->config.progress_user, isr) : false;
}

static esp_err_t run_sync_copy(present_backend_t *backend, const esp_display_present_copy_request_t *copy)
{
    esp_err_t error = esp_display_present_pixel_validate_request(copy);
    if (error != ESP_OK) {
        return error;
    }
    return backend->config.copy_execute ? backend->config.copy_execute(backend->config.copy_user, copy)
           : esp_display_present_pixel_execute_cpu(copy);
}

static bool tiles_pending(const present_backend_t *backend)
{
    for (size_t i = 0; i < backend->tile_count; i++)
        if (backend->tiles[i].copy.slot) {
            return true;
        }
    return false;
}
static bool tiles_leased(const present_backend_t *backend)
{
    for (size_t i = 0; i < backend->tile_count; i++)
        if (backend->tiles[i].lease.id.value) {
            return true;
        }
    return false;
}
esp_display_present_lease_t *present_fb_find_draw_lease(present_backend_t *backend, uint64_t token, fb_tile_t **tile)
{
    *tile = NULL;
    if (!token) {
        return NULL;
    }
    if (!backend->tile_count) {
        return backend->lease.id.value == token ? &backend->lease : NULL;
    }
    for (size_t i = 0; i < backend->tile_count; i++)
        if (backend->tiles[i].lease.id.value == token) {
            *tile = &backend->tiles[i];
            return &backend->tiles[i].lease;
        }
    return NULL;
}

/* Owner task only. Scratch and candidate remain pinned through terminal copy. */
void present_fb_progress_copy(present_backend_t *backend)
{
    if (!backend->copy_queue) {
        return;
    }
    for (size_t i = 0; i < backend->tile_count; i++) {
        fb_tile_t *tile = &backend->tiles[i];
        if (!tile->copy.slot) {
            continue;
        }
        esp_err_t result = ESP_OK;
        if (present_copy_queue_take(backend->copy_queue, tile->copy, &result) != ESP_OK) {
            continue;
        }
        tile->copy.slot = 0;
        if (result == ESP_OK) {
            present_fb_cover(backend, tile->area);
            backend->submitted = true;
        } else {
            present_lock_enter(&backend->lock, false);
            fault(backend, backend->active, result);
            present_lock_exit(&backend->lock, false);
        }
    }
    /* Region descriptors never coexist with prefill/repair/conversion tickets.
     * Reuse queue-owned source/destination metadata rather than a second array. */
    while (backend->resolved_jobs) {
        esp_display_present_copy_request_t request;
        esp_err_t result = ESP_OK;
        if (present_copy_queue_take_next(backend->copy_queue, &request, &result) != ESP_OK) {
            break;
        }
        --backend->resolved_jobs;
        if (result == ESP_OK) {
            esp_display_present_rect_t physical = {
                request.dst_x, request.dst_y,
                request.rotation & 1 ? request.src_area.height : request.src_area.width,
                request.rotation & 1 ? request.src_area.width : request.src_area.height
            };
            present_fb_cover(backend, physical);
            backend->submitted = true;
        } else {
            present_lock_enter(&backend->lock, false);
            fault(backend, backend->active, result);
            present_lock_exit(&backend->lock, false);
        }
    }
    if (!backend->copy.slot) {
        return;
    }
    esp_err_t result = ESP_OK;
    if (present_copy_queue_take(backend->copy_queue, backend->copy, &result) != ESP_OK) {
        return;
    }
    backend->copy.slot = 0;
    /* The queue's DONE publication returns ownership of the cursor. The
     * first span was marked at enqueue. Only the owner advances the builder. */
    for (size_t i = backend->image.rect; result == ESP_OK && i < backend->repair_end; ++i) {
        result = present_image_mark_repaired(&backend->image, &backend->image.workspace->repair.areas[i]);
    }
    backend->repair_end = 0;
    if (result == ESP_OK) {
        if (backend->active != SIZE_MAX && backend->slots[backend->active].state == FB_SLOT_PREFILL) {
            backend->slots[backend->active].state = FB_SLOT_DRAWING;
        }
    } else {
        present_lock_enter(&backend->lock, false);
        fault(backend, backend->active, result);
        present_lock_exit(&backend->lock, false);
    }
}

static void fail_active_build(present_backend_t *backend, esp_err_t error)
{
    present_lock_enter(&backend->lock, false);
    size_t idx = backend->active;
    present_image_cancel(&backend->image);
    fault(backend, idx, error);
    terminal(backend, idx);
    backend->slots[idx].state = idx == backend->scanning ? FB_SLOT_SCANNING : FB_SLOT_FREE;
    if (backend->config.buffer_count == 1) {
        backend->baseline = SIZE_MAX;
    }
    memset(&backend->canvas, 0, sizeof(backend->canvas));
    backend->active = SIZE_MAX;
    present_lock_exit(&backend->lock, false);
}

/*
 * Advance post-build stages for b->active:
 *   FB_SLOT_CANCELING -> FREE / SCANNING
 *   FB_SLOT_DRAIN_TILE -> FB_SLOT_REPAIR -> FB_SLOT_CONVERT -> FB_SLOT_READY
 */
/* Internal progress is independent of ESP operation errors: a hardware TIMEOUT
 * must never be interpreted as successful asynchronous acceptance. */
typedef enum {
    FB_ADVANCE_IDLE,
    FB_ADVANCE_PENDING,
    FB_ADVANCE_COMPLETE,
    FB_ADVANCE_FAILED,
} fb_advance_state_t;
typedef struct {
    fb_advance_state_t state;
    esp_err_t error;
} fb_advance_result_t;
/* ATTEMPT can reject end() and leave the producer frame open. Once accepted,
 * failures must terminate its receipt and retain a sticky fault. */
typedef enum {
    FB_SEAL_ATTEMPT,
    FB_SEAL_ACCEPTED,
} fb_seal_context_t;

static fb_advance_result_t advance_build_pipeline(present_backend_t *backend, fb_seal_context_t context)
{
    present_fb_progress_copy(backend);
    if (backend->active == SIZE_MAX) {
        return (fb_advance_result_t) {
            FB_ADVANCE_IDLE, ESP_OK
        };
    }
    fb_slot_t *slot = &backend->slots[backend->active];
    if (slot->state == FB_SLOT_CANCELING) {
        if (backend->copy.slot || backend->resolved_jobs || tiles_pending(backend)) {
            return (fb_advance_result_t) {
                FB_ADVANCE_PENDING, ESP_OK
            };
        }
        present_lock_enter(&backend->lock, false);
        size_t index = backend->active;
        present_image_cancel(&backend->image);
        uint64_t token = backend->core.frames[slot->record].common.token;
        backend->core.frames[slot->record].common.token = 0;
        slot->state = index == backend->scanning ? FB_SLOT_SCANNING : FB_SLOT_FREE;
        if (backend->config.buffer_count == 1) {
            backend->baseline = SIZE_MAX;
        }
        backend->lease.id.value = 0;
        memset(&backend->canvas, 0, sizeof(backend->canvas));
        backend->active = SIZE_MAX;
        present_cancel_publish(&backend->core.canceled, token);
        present_lock_exit(&backend->lock, false);
        return (fb_advance_result_t) {
            FB_ADVANCE_COMPLETE, ESP_OK
        };
    }
    if ((backend->core.life != PRESENT_CORE_RUNNING) || slot->state == FB_SLOT_PREFILL || slot->state == FB_SLOT_DRAWING) {
        return (fb_advance_result_t) {
            FB_ADVANCE_IDLE, ESP_OK
        };
    }

    if (backend->copy.slot || backend->resolved_jobs || tiles_pending(backend)) {
        return (fb_advance_result_t) {
            FB_ADVANCE_PENDING, ESP_OK
        };
    }

    present_lock_enter(&backend->lock, false);
    esp_err_t error = backend->core.fault.result;
    present_lock_exit(&backend->lock, false);
    if (error != ESP_OK) {
        if (context == FB_SEAL_ACCEPTED) {
            fail_active_build(backend, error);
        }
        return (fb_advance_result_t) {
            FB_ADVANCE_FAILED, error
        };
    }

    /* Stage 3 -> 4: FB_SLOT_DRAIN_TILE -> FB_SLOT_REPAIR */
    if (slot->state == FB_SLOT_DRAIN_TILE) {
        bool require_full = backend->baseline == SIZE_MAX || backend->config.render_contract == ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_FULL ||
                            slot->require_full_redraw;
        if (require_full && !present_image_full(&backend->image)) {
            error = ESP_ERR_INVALID_STATE;
            if (context == FB_SEAL_ACCEPTED) {
                fail_active_build(backend, error);
            }
            return (fb_advance_result_t) {
                FB_ADVANCE_FAILED, error
            };
        }
        if (!backend->submitted) {
            error = ESP_ERR_INVALID_STATE;
            if (context == FB_SEAL_ACCEPTED) {
                fail_active_build(backend, error);
            }
            return (fb_advance_result_t) {
                FB_ADVANCE_FAILED, error
            };
        }
        slot->state = FB_SLOT_REPAIR;
    }

    /* Stage 4 -> 5: FB_SLOT_REPAIR -> FB_SLOT_CONVERT */
    if (slot->state == FB_SLOT_REPAIR) {
        if (backend->config.render_contract != ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_FULL &&
                backend->baseline != SIZE_MAX && backend->baseline != backend->active) {
            present_image_prepare_repair(&backend->image,
                                         backend->config.render_contract == ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_DIRECT && !backend->damage_declared);
            esp_display_present_rect_t area;
            while (present_image_next_repair(&backend->image, &area)) {
                esp_display_present_copy_request_t copy = baseline_copy(backend, backend->active, area);
                if (!backend->config.async_copy) {
                    error = backend->config.copy_execute ? backend->config.copy_execute(backend->config.copy_user, &copy)
                            : esp_display_present_pixel_execute_cpu(&copy);
                    if (error != ESP_OK) {
                        if (context == FB_SEAL_ACCEPTED) {
                            fail_active_build(backend, error);
                        }
                        return (fb_advance_result_t) {
                            FB_ADVANCE_FAILED, error
                        };
                    }
                    present_image_mark_repaired(&backend->image, &area);
                    continue;
                }
                if (backend->config.continue_repair && backend->image.repair_mode == PRESENT_REPAIR_RECTS) {
                    backend->repair_end = backend->image.rect + 1;
                }
                error = present_copy_queue_submit(backend->copy_queue, &copy, &backend->copy);
                if (error != ESP_OK) {
                    backend->repair_end = 0;
                    if (context == FB_SEAL_ACCEPTED) {
                        fail_active_build(backend, error);
                    }
                    return (fb_advance_result_t) {
                        FB_ADVANCE_FAILED, error
                    };
                }
                present_image_mark_repaired(&backend->image, &area);
                return (fb_advance_result_t) {
                    FB_ADVANCE_PENDING, ESP_OK
                };
            }
        }
        slot->state = FB_SLOT_CONVERT;
    }

    /* Stage 5 -> 6: FB_SLOT_CONVERT -> FB_SLOT_READY */
    if (slot->state == FB_SLOT_CONVERT) {
        if (backend->scan_storage && !backend->resolved_direct && !backend->converted) {
            esp_display_present_surface_t source = slot->surface;
            esp_display_present_copy_request_t copy = {
                .src = {source.pixels, source.capacity_bytes, source.layout},
                .dst = slot->scan,
                .src_area = {0, 0, backend->config.width, backend->config.height},
                .rotation = backend->config.rotation
            };
            /* FULL shares one logical canvas: the next draw cannot overlap
             * its 180-degree CPU conversion, so avoid a worker round trip. */
            bool inline_cpu = backend->config.render_contract == ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_FULL &&
                              backend->config.rotation == ESP_DISPLAY_PRESENT_ENGINE_ROTATE_180 &&
                              backend->config.copy_is_cpu && backend->config.copy_is_cpu(backend->config.copy_user);
            if (!backend->config.async_copy || inline_cpu) {
                error = run_sync_copy(backend, &copy);
                if (error != ESP_OK) {
                    if (context == FB_SEAL_ACCEPTED) {
                        fail_active_build(backend, error);
                    }
                    return (fb_advance_result_t) {
                        FB_ADVANCE_FAILED, error
                    };
                }
                backend->converted = true;
            } else {
                error = present_copy_queue_submit(backend->copy_queue, &copy, &backend->copy);
                if (error != ESP_OK) {
                    if (context == FB_SEAL_ACCEPTED) {
                        fail_active_build(backend, error);
                    }
                    return (fb_advance_result_t) {
                        FB_ADVANCE_FAILED, error
                    };
                }
                backend->converted = true;
                return (fb_advance_result_t) {
                    FB_ADVANCE_PENDING, ESP_OK
                };
            }
        }
        if (backend->sequence == UINT64_MAX) {
            error = ESP_ERR_NO_MEM;
            if (context == FB_SEAL_ACCEPTED) {
                fail_active_build(backend, error);
            }
            return (fb_advance_result_t) {
                FB_ADVANCE_FAILED, error
            };
        }
        present_lock_enter(&backend->lock, false);
        error = present_image_commit(&backend->image);
        if (error != ESP_OK) {
            present_lock_exit(&backend->lock, false);
            if (context == FB_SEAL_ACCEPTED) {
                fail_active_build(backend, error);
            }
            return (fb_advance_result_t) {
                FB_ADVANCE_FAILED, error
            };
        }
        slot->sequence = ++backend->sequence;
        slot->state = FB_SLOT_READY;
        backend->baseline = backend->active;
        backend->active = SIZE_MAX;
        present_lock_exit(&backend->lock, false);
        return (fb_advance_result_t) {
            FB_ADVANCE_COMPLETE, ESP_OK
        };
    }
    return (fb_advance_result_t) {
        FB_ADVANCE_IDLE, ESP_OK
    };
}

static esp_err_t present_fb_service(present_backend_t *backend)
{
    if (!backend) {
        return ESP_ERR_INVALID_ARG;
    }
    (void)advance_build_pipeline(backend, FB_SEAL_ACCEPTED);
    present_lock_enter(&backend->lock, false);
    if (backend->pending != SIZE_MAX && backend->slots[backend->pending].state == FB_SLOT_PENDING && backend->slots[backend->pending].confirmed) {
        size_t next = backend->pending;
        if (backend->scanning != SIZE_MAX && backend->scanning != next) {
            present_allocation_drop(&backend->image.allocations[backend->scanning], PRESENT_REF_SCANOUT);
            backend->slots[backend->scanning].state = FB_SLOT_FREE;
        }
        present_allocation_drop(&backend->image.allocations[next], PRESENT_REF_TRANSFER);
        if (backend->scanning != next) {
            present_allocation_hold(&backend->image.allocations[next], PRESENT_REF_SCANOUT);
        }
        backend->slots[next].state = FB_SLOT_SCANNING;
        backend->scanning = next;
        backend->pending = SIZE_MAX;
        terminal(backend, next);
    }
    if (backend->core.fault.result != ESP_OK) {
        for (size_t i = 0; i < backend->config.buffer_count; i++) {
            if (backend->slots[i].state == FB_SLOT_READY) {
                fault(backend, i, backend->core.fault.result);
                terminal(backend, i);
                backend->slots[i].state = FB_SLOT_FREE;
            }
        }
    }
    if ((backend->core.life != PRESENT_CORE_RUNNING) || backend->pending != SIZE_MAX || backend->core.fault.result != ESP_OK) {
        present_lock_exit(&backend->lock, false);
        return ESP_OK;
    }
    size_t next = SIZE_MAX;
    for (size_t i = 0; i < backend->config.buffer_count; i++) {
        if (backend->slots[i].state == FB_SLOT_READY && (next == SIZE_MAX || backend->slots[i].sequence < backend->slots[next].sequence)) {
            next = i;
        }
    }
    if (next == SIZE_MAX) {
        present_lock_exit(&backend->lock, false);
        return ESP_OK;
    }
    fb_slot_t *slot = &backend->slots[next];
    slot->cookie = present_new_token();
    if (!slot->cookie) {
        present_lock_exit(&backend->lock, false);
        return ESP_ERR_NO_MEM;
    }
    slot->confirmed = false;
    present_transaction_prepare(&slot->transaction);
    present_allocation_hold(&backend->image.allocations[next], PRESENT_REF_TRANSFER);
    slot->state = FB_SLOT_SUBMITTING;
    backend->pending = next;
    present_lock_exit(&backend->lock, false);
    const esp_display_present_surface_t *surface = backend->scan_storage ? &slot->scan : &slot->surface;
    esp_display_present_rect_t area = {0, 0, surface->layout.width, surface->layout.height};
    esp_display_present_tx_result_t tx = backend->config.panel.submit(backend->config.panel.context, surface, &area, slot->cookie);
    present_lock_enter(&backend->lock, false);
    present_transaction_resolution_t resolved = present_transaction_resolve(&slot->transaction, tx);
    if (resolved.rejected) {
        present_allocation_drop(&backend->image.allocations[next], PRESENT_REF_TRANSFER);
        slot->state = FB_SLOT_READY;
        slot->cookie = 0;
        backend->pending = SIZE_MAX;
        present_lock_exit(&backend->lock, false);
        return tx.result == ESP_OK ? ESP_FAIL : tx.result;
    }
    fault(backend, next, resolved.result);
    slot->state = FB_SLOT_PENDING;
    /* Early confirmation is consumed by the next pump, not recursively sending. */
    present_lock_exit(&backend->lock, false);
    return ESP_OK;
}

static void free_backend(present_backend_t *backend)
{
    if (backend->copy_queue) {
        (void)present_copy_queue_stop(backend->copy_queue, UINT32_MAX);
    }
    for (size_t i = 0; i < backend->config.buffer_count; i++) {
        if (backend->slots[i].draw_owned) {
            present_free(backend->slots[i].surface.pixels);
        }
        if (backend->slots[i].scan_owned) {
            present_free(backend->slots[i].scan.pixels);
        }
    }
    if (backend->logical_owned) {
        present_free(backend->logical_pixels);
    }
    if (backend->copy_queue) {
        (void)present_copy_queue_stop(backend->copy_queue, 0);
        (void)present_copy_queue_destroy(backend->copy_queue);
    }
    present_frame_core_deinit(&backend->core);
    if (backend->tile_pool) {
        present_free(backend->tile_pool);
    } else if (backend->tiles) {
        for (size_t i = 0; i < backend->tile_count; i++) {
            present_free(backend->tiles[i].pixels);
        }
    }
    present_free(backend->tiles);
    present_image_deinit(&backend->image);
    present_lock_destroy(&backend->lock);
    present_free(backend);
}

/* Capacity follows the retained-canvas contract, not rotation or scene type. */
static size_t copy_job_count(const esp_display_present_backend_config_t *config)
{
    if (config->render_contract == ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_PARTITION) {
        return config->tile_count ? config->tile_count : 1;
    }
    return config->render_contract == ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_DIRECT ? PRESENT_MAX_DAMAGE_AREAS : 1;
}

/* Task snapshot outside the engine gate. Slot stages are atomic; identity,
 * confirmation and life/fault publication use the existing backend lock. */
static bool can_defer_stage(present_backend_t *backend, fb_state_t stage)
{
    present_lock_enter(&backend->lock, false);
    bool defer = backend->core.life == PRESENT_CORE_RUNNING &&
                 backend->core.fault.result == ESP_OK && backend->active != SIZE_MAX &&
                 backend->slots[backend->active].state == stage;
    if (defer && backend->pending != SIZE_MAX && backend->slots[backend->pending].confirmed) {
        defer = false;
    }
    for (size_t i = 0; defer && i < backend->config.buffer_count; ++i) {
        if (backend->slots[i].state == FB_SLOT_READY) {
            defer = false;
        }
    }
    present_lock_exit(&backend->lock, false);
    return defer;
}

static bool fb_can_defer_service(present_backend_t *backend)
{
    return can_defer_stage(backend, FB_SLOT_DRAWING);
}

/* Only the internal PARTITION executor opts in. A RECTS ticket pins the
 * immutable physical baseline, destination and disjoint list until take.
 * Never hold the engine gate during the blocking copy. */
static esp_err_t execute_fb_copy(void *user, const esp_display_present_copy_request_t *request)
{
    present_backend_t *backend = user;
    esp_err_t result = backend->config.copy_execute(backend->config.copy_user, request);
    while (result == ESP_OK && backend->repair_end &&
            backend->repair_end < backend->image.workspace->repair.count &&
            backend->config.continue_repair(backend->config.work_user) &&
            can_defer_stage(backend, FB_SLOT_REPAIR)) {
        esp_display_present_rect_t area = backend->image.workspace->repair.areas[backend->repair_end];
        esp_display_present_copy_request_t copy = baseline_copy(backend, backend->active, area);
        result = run_sync_copy(backend, &copy);
        ++backend->repair_end;
    }
    return result;
}

static void fb_set_copy_priority(present_backend_t *backend, unsigned priority)
{
    backend->copy_priority = priority;
    backend->copy_priority_set = true;
    present_copy_queue_set_priority(backend->copy_queue, priority);
}

static esp_err_t create_copy_queue(present_backend_t *backend)
{
    const esp_display_present_backend_config_t *config = &backend->config;
    present_copy_queue_config_t qc = {
        .max_jobs = copy_job_count(config),
        .external_worker = config->copy_on_backend_worker,
        .on_work = copy_work_ready,
        .on_done = copy_done,
        .execute = config->continue_repair ? execute_fb_copy : config->copy_execute,
        .work_user = backend,
        .done_user = backend,
        .execute_user = config->continue_repair ? backend : config->copy_user,
    };
    present_copy_queue_t *queue = NULL;
    esp_err_t result = present_copy_queue_create(&qc, &queue);
    if (result == ESP_OK) {
        if (backend->copy_priority_set) {
            present_copy_queue_set_priority(queue, backend->copy_priority);
        }
        /* Runtime rotation can create the first copy queue while the shared
         * worker is awake. Publish once; stop joins it before pointer cleanup. */
        present_lock_enter(&backend->lock, false);
        backend->copy_queue = queue;
        present_lock_exit(&backend->lock, false);
    }
    return result;
}

static bool fb_copy_work(present_backend_t *backend)
{
    present_lock_enter(&backend->lock, false);
    present_copy_queue_t *queue = backend->config.copy_on_backend_worker ? backend->copy_queue : NULL;
    present_lock_exit(&backend->lock, false);
    return present_copy_queue_run_one(queue);
}

static esp_err_t fb_create(const esp_display_present_backend_config_t *config, present_backend_t **out)
{
    if (!out) {
        return ESP_ERR_INVALID_ARG;
    }
    *out = NULL;
    if (!config || !config->panel.attach || !config->panel.submit || !config->panel.quiesce) {
        return ESP_ERR_INVALID_ARG;
    }
    if ((config->copy_on_backend_worker && !config->async_copy) ||
            config->tile_count > PRESENT_MAX_TILE_BUFFERS || !config->buffer_count || config->buffer_count > FB_LIMIT) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t shared = present_backend_config_validate_shared(config);
    if (shared != ESP_OK) {
        return shared;
    }
    if (config->in_place || (config->buffer_count == 1 && !config->active_writes)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (config->render_contract == ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_PARTITION && (!config->tile_rows || config->tile_rows > config->height)) {
        return ESP_ERR_INVALID_ARG;
    }
    size_t bpp = config->format == ESP_DISPLAY_PRESENT_FORMAT_RGB565 ? 2 : 3;
    if (config->width > SIZE_MAX / config->height || (size_t)config->width * config->height > (SIZE_MAX - (PRESENT_ALLOC_ALIGNMENT - 1)) / bpp) {
        return ESP_ERR_INVALID_SIZE;
    }
    size_t pixels = (size_t)config->width * config->height, bytes = pixels * bpp;
    size_t aligned_bytes = (bytes + PRESENT_ALLOC_ALIGNMENT - 1) & ~(size_t)(PRESENT_ALLOC_ALIGNMENT - 1);
    if ((!config->ext_bufs && (config->ext_bytes || config->ext_logical_buf)) ||
            (config->ext_bufs && config->ext_bytes < bytes) ||
            (config->ext_logical_buf && config->render_contract == ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_PARTITION)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (config->ext_bufs) {
        for (size_t i = 0; i < config->buffer_count; i++) {
            uintptr_t p = (uintptr_t)config->ext_bufs[i];
            if (!p || p % PRESENT_BUFFER_ALIGNMENT || p > UINTPTR_MAX - config->ext_bytes) {
                return ESP_ERR_INVALID_ARG;
            }
            for (size_t j = 0; j < i; j++) {
                uintptr_t q = (uintptr_t)config->ext_bufs[j];
                if (p < q + config->ext_bytes && q < p + config->ext_bytes) {
                    return ESP_ERR_INVALID_ARG;
                }
            }
        }
        if (config->ext_logical_buf) {
            uintptr_t lp = (uintptr_t)config->ext_logical_buf;
            if (lp % PRESENT_BUFFER_ALIGNMENT || lp > UINTPTR_MAX - config->ext_bytes) {
                return ESP_ERR_INVALID_ARG;
            }
            for (size_t i = 0; i < config->buffer_count; i++) {
                uintptr_t q = (uintptr_t)config->ext_bufs[i];
                if (lp < q + config->ext_bytes && q < lp + config->ext_bytes) {
                    return ESP_ERR_INVALID_ARG;
                }
            }
        }
    }
    const bool swaps_axes = config->rotation == ESP_DISPLAY_PRESENT_ENGINE_ROTATE_90 ||
                            config->rotation == ESP_DISPLAY_PRESENT_ENGINE_ROTATE_270;
    const bool physical_partial = config->render_contract == ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_PARTITION;
    const bool needs_conversion = !physical_partial &&
                                  (config->rotation != ESP_DISPLAY_PRESENT_ENGINE_ROTATE_0 ||
                                   config->draw_order != config->panel_order);
    const esp_display_present_layout_t logical_layout = {
        .width = config->width,
        .height = config->height,
        .stride_bytes = (size_t)config->width * bpp,
        .format = config->format,
        .byte_order = config->draw_order,
    };
    const esp_display_present_layout_t physical_layout = {
        .width = swaps_axes ? config->height : config->width,
        .height = swaps_axes ? config->width : config->height,
        .stride_bytes = (size_t)(swaps_axes ? config->height : config->width) * bpp,
        .format = config->format,
        .byte_order = config->panel_order,
    };
    const uint32_t image_width = physical_partial ? physical_layout.width : logical_layout.width;
    const uint32_t image_height = physical_partial ? physical_layout.height : logical_layout.height;
    const size_t history_slots = config->render_contract == ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_FULL ? 0 : config->buffer_count;
    size_t workspace_bytes = config->render_contract == ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_FULL ? 0 : sizeof(present_image_workspace_t);
    size_t canvas_bytes = physical_partial ? 0 : PRESENT_MAX_DAMAGE_AREAS * sizeof(esp_display_present_rect_t);
    present_backend_t *backend = present_alloc(sizeof(*backend) + workspace_bytes + canvas_bytes);
    if (!backend) {
        return ESP_ERR_NO_MEM;
    }
    if (!present_lock_init(&backend->lock)) {
        present_free(backend);
        return ESP_ERR_NO_MEM;
    }
    backend->config = *config;
    backend->canvas_areas = canvas_bytes ? (esp_display_present_rect_t *)((uint8_t *)(backend + 1) + workspace_bytes) : NULL;
    esp_err_t error = present_frame_core_init(&backend->core, config->max_frames);
    if (error != ESP_OK) {
        goto fail;
    }
    backend->bytes = bytes;
    backend->tile_bytes = config->render_contract == ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_PARTITION ? (size_t)config->width * config->tile_rows * bpp : bytes;
    backend->active = backend->pending = backend->scanning = backend->baseline = SIZE_MAX;
    present_image_workspace_t *workspace = workspace_bytes ? (present_image_workspace_t *)(backend + 1) : NULL;
    error = present_image_init_in(&backend->image, image_width, image_height, history_slots, workspace);
    if (error != ESP_OK) {
        goto fail;
    }
    error = ESP_ERR_NO_MEM;
    backend->image.allow_scanout_writes = config->active_writes;
    backend->image_physical = physical_partial;
    if (config->render_contract == ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_PARTITION) {
        backend->tile_count = config->tile_count ? config->tile_count : 1;
        backend->tiles = present_alloc(backend->tile_count * sizeof(*backend->tiles));
        if (!backend->tiles) {
            goto fail;
        }
        size_t pitch = (backend->tile_bytes + PRESENT_ALLOC_ALIGNMENT - 1) & ~(size_t)(PRESENT_ALLOC_ALIGNMENT - 1);
        if (!config->tile_in_psram && backend->tile_count > 1 && pitch <= SIZE_MAX / backend->tile_count &&
                present_internal_dma_pool_available(pitch * backend->tile_count)) {
            /* Keep internal DMA tiles together so long-lived allocations cannot
             * occupy gaps between them and prevent coalescing on close. */
            backend->tile_pool = present_alloc_pixels_in(pitch * backend->tile_count, false);
        }
        for (size_t i = 0; i < backend->tile_count; i++) {
            backend->tiles[i].pixels = backend->tile_pool ? backend->tile_pool + i * pitch :
                                       present_alloc_pixels_in(backend->tile_bytes, config->tile_in_psram);
            if (!backend->tiles[i].pixels) {
                goto fail;
            }
        }
    }
    if (needs_conversion) {
        if (config->ext_logical_buf) {
            backend->logical_pixels = config->ext_logical_buf;
            backend->logical_owned = false;
        } else {
            backend->logical_pixels = present_alloc_pixels_in(bytes, config->logical_in_psram);
            if (!backend->logical_pixels) {
                goto fail;
            }
            backend->logical_owned = true;
        }
        backend->scan_storage = true;
    }
    for (size_t i = 0; i < config->buffer_count; i++) {
        fb_slot_t *slot = &backend->slots[i];
        const esp_display_present_surface_t physical = {
            .pixels = config->ext_bufs ? config->ext_bufs[i] : present_alloc_pixels_in(bytes, config->image_in_psram),
            .capacity_bytes = config->ext_bufs ? config->ext_bytes : aligned_bytes,
            .layout = physical_layout,
        };
        if (!physical.pixels) {
            goto fail;
        }
        if (needs_conversion) {
            slot->scan = physical;
            slot->scan_owned = !config->ext_bufs;
            slot->surface = (esp_display_present_surface_t) {
                .pixels = backend->logical_pixels,
                .capacity_bytes = backend->logical_owned ? aligned_bytes : config->ext_bytes,
                .layout = logical_layout,
            };
        } else {
            slot->surface = physical;
            slot->draw_owned = !config->ext_bufs;
        }
    }
    if (config->scan_buf) {
        if (!config->ext_bufs) {
            error = ESP_ERR_INVALID_ARG;
            goto fail;
        }
        for (size_t i = 0; i < config->buffer_count; ++i) {
            if (config->ext_bufs[i] == config->scan_buf) {
                backend->slots[i].state = FB_SLOT_SCANNING;
                backend->scanning = i;
                present_allocation_hold(&backend->image.allocations[i], PRESENT_REF_SCANOUT);
            }
        }
        if (backend->scanning == SIZE_MAX) {
            error = ESP_ERR_INVALID_ARG;
            goto fail;
        }
    }
    error = (config->async_copy && present_fb_needs_pixel_engine(config)) ? create_copy_queue(backend) : ESP_OK;
    if (error == ESP_OK) {
        error = config->panel.attach(config->panel.context, dispatch, backend);
    }
    if (error != ESP_OK) {
        goto fail;
    }
    *out = backend;
    return ESP_OK;

fail:
    free_backend(backend);
    return error;
}

static esp_display_present_memory_domain_t fb_image_memory(const present_backend_t *backend)
{
    if (!backend->config.ext_bufs) {
        return backend->config.image_in_psram ? ESP_DISPLAY_PRESENT_MEMORY_PSRAM : ESP_DISPLAY_PRESENT_MEMORY_INTERNAL;
    }
#ifdef PRESENT_HOST
    return ESP_DISPLAY_PRESENT_MEMORY_UNKNOWN;
#else
    esp_display_present_memory_domain_t memory = ESP_DISPLAY_PRESENT_MEMORY_NONE;
    for (size_t i = 0; i < backend->config.buffer_count; ++i) {
        const void *pixels = backend->scan_storage ? backend->slots[i].scan.pixels : backend->slots[i].surface.pixels;
        esp_display_present_memory_domain_t domain = esp_ptr_external_ram(pixels) ? ESP_DISPLAY_PRESENT_MEMORY_PSRAM :
                                                     esp_ptr_internal(pixels) ? ESP_DISPLAY_PRESENT_MEMORY_INTERNAL : ESP_DISPLAY_PRESENT_MEMORY_UNKNOWN;
        if (domain == ESP_DISPLAY_PRESENT_MEMORY_UNKNOWN) {
            return domain;
        }
        if (memory == ESP_DISPLAY_PRESENT_MEMORY_NONE) {
            memory = domain;
        } else if (memory != domain) {
            memory = ESP_DISPLAY_PRESENT_MEMORY_MIXED;
        }
    }
    return memory;
#endif
}

static esp_display_present_memory_domain_t fb_logical_memory(const present_backend_t *backend)
{
    if (!backend->config.ext_logical_buf) {
        return backend->config.logical_in_psram ? ESP_DISPLAY_PRESENT_MEMORY_PSRAM : ESP_DISPLAY_PRESENT_MEMORY_INTERNAL;
    }
#ifdef PRESENT_HOST
    return ESP_DISPLAY_PRESENT_MEMORY_UNKNOWN;
#else
    return esp_ptr_external_ram(backend->config.ext_logical_buf) ? ESP_DISPLAY_PRESENT_MEMORY_PSRAM :
           esp_ptr_internal(backend->config.ext_logical_buf) ? ESP_DISPLAY_PRESENT_MEMORY_INTERNAL : ESP_DISPLAY_PRESENT_MEMORY_UNKNOWN;
#endif
}

static esp_err_t fb_get_caps(present_backend_t *backend, esp_display_present_backend_caps_t *out)
{
    if (!backend || !out) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_display_present_memory_domain_t image_memory = fb_image_memory(backend);
    *out = (esp_display_present_backend_caps_t) {
        .contract = backend->config.render_contract,
        .draw_buffer_count = backend->tile_count ? backend->tile_count : backend->scan_storage ? 1 : backend->config.buffer_count,
        .tile_count = backend->tile_count,
        .image_count = backend->config.buffer_count,
        .draw_memory = backend->tile_count ?
                       (backend->config.tile_in_psram ? ESP_DISPLAY_PRESENT_MEMORY_PSRAM : ESP_DISPLAY_PRESENT_MEMORY_INTERNAL) :
                       backend->scan_storage ?
                       fb_logical_memory(backend) :
                       image_memory,
                       .image_memory = image_memory,
                       .draw_layout = backend->slots[0].surface.layout,
                       .drawbuf_capacity_bytes = backend->tile_bytes,
                       .buffer_alignment = PRESENT_BUFFER_ALIGNMENT,
                       .max_damage_areas = PRESENT_MAX_DAMAGE_AREAS,
                       .max_tile_rows = backend->config.render_contract == ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_PARTITION ? backend->config.tile_rows : backend->config.height,
                       .retains_content = true,
                       .supports_present_confirmation = true,
                       .writes_active_scanout = backend->config.buffer_count == 1
    };
    out->draw_layout.width = backend->config.width;
    out->draw_layout.height = backend->config.height;
    out->draw_layout.stride_bytes = backend->config.width * (backend->config.format == ESP_DISPLAY_PRESENT_FORMAT_RGB565 ? 2 : 3);
    out->draw_layout.byte_order = backend->config.draw_order;
    return ESP_OK;
}

static esp_err_t validate_damage(present_backend_t *backend, const esp_display_present_rect_t *areas, size_t count)
{
    return present_validate_damage(backend->config.width, backend->config.height, areas, count);
}

static bool post_seal_stage(fb_state_t state)
{
    return state == FB_SLOT_DRAIN_TILE || state == FB_SLOT_REPAIR || state == FB_SLOT_CONVERT;
}

static esp_err_t fb_begin(present_backend_t *backend, const esp_display_present_frame_request_t *request, esp_display_present_frame_t *out)
{
    if (!out) {
        return ESP_ERR_INVALID_ARG;
    }
    out->value = 0;
    if (!backend || !request) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t error = validate_damage(backend, request->damage, request->damage_count);
    if (error != ESP_OK) {
        return error;
    }
    (void)present_fb_service(backend);
    if (backend->active != SIZE_MAX) {
        return post_seal_stage(backend->slots[backend->active].state) ? ESP_ERR_NO_MEM : ESP_ERR_INVALID_STATE;
    }
    error = present_frame_core_admit(&backend->core, &backend->lock, backend->config.width, backend->config.height, request, out);
    if (error != ESP_OK) {
        return error;
    }
    size_t slot = SIZE_MAX, record = SIZE_MAX;
    for (size_t i = 0; i < backend->config.buffer_count; i++) {
        if (backend->slots[i].state == FB_SLOT_FREE || (backend->config.buffer_count == 1 && backend->slots[i].state == FB_SLOT_SCANNING)) {
            slot = i;
            break;
        }
    }
    for (size_t i = 0; i < backend->config.max_frames; i++) {
        if (!backend->core.frames[i].common.token) {
            record = i;
            break;
        }
    }
    if (slot == SIZE_MAX || record == SIZE_MAX) {
        return ESP_ERR_NO_MEM;
    }
    uint64_t token = present_new_token();
    if (!token) {
        return ESP_ERR_NO_MEM;
    }
    /* Prepopulate a stable latest sealed frame. Sealed buffers are immutable;
     * single-producer pump cannot retire/reuse it during this CPU copy. */
    bool direct = backend->config.render_contract == ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_DIRECT;
    bool different_baseline = backend->baseline != SIZE_MAX && backend->baseline != slot;
    /* A producer that requests a full raster need not read the previous image.
     * The request is not coverage: seal checks actual submitted pixels below. */
    bool require_full_redraw = direct && different_baseline && request->full_redraw;
    bool resolved = direct && request->resolved_pixels;
    bool prefill = direct && !resolved && different_baseline && !request->full_redraw;
    bool selective_direct = prefill && !request->full_redraw && request->damage_count > 0 &&
                            !backend->scan_storage && backend->image.versions[slot] != 0;
    esp_display_present_rect_t prefill_area = {0, 0, backend->config.width, backend->config.height};
    if (selective_direct) {
        uint32_t x1 = request->damage[0].x, y1 = request->damage[0].y;
        uint32_t x2 = x1 + request->damage[0].width, y2 = y1 + request->damage[0].height;
        for (size_t i = 1; i < request->damage_count; ++i) {
            if (request->damage[i].x < x1) {
                x1 = request->damage[i].x;
            }
            if (request->damage[i].y < y1) {
                y1 = request->damage[i].y;
            }
            if (request->damage[i].x + request->damage[i].width > x2) {
                x2 = request->damage[i].x + request->damage[i].width;
            }
            if (request->damage[i].y + request->damage[i].height > y2) {
                y2 = request->damage[i].y + request->damage[i].height;
            }
        }
        prefill_area = (esp_display_present_rect_t) {
            x1, y1, x2 - x1, y2 - y1
        };
    }
    /* Switching producer contracts invalidates history, not the immutable
     * physical baseline or hardware borrows. Unknown history repairs in full. */
    bool physical = resolved || backend->config.render_contract == ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_PARTITION;
    if (backend->image_physical != physical) {
        bool quarter = physical && (backend->config.rotation & 1);
        present_image_reset(&backend->image, quarter ? backend->config.height : backend->config.width,
                            quarter ? backend->config.width : backend->config.height);
        backend->image_physical = physical;
    }
    backend->resolved_direct = resolved;
    error = present_image_begin(&backend->image, slot, backend->baseline);
    if (error != ESP_OK) {
        return error;
    }
    if (prefill && !backend->config.async_copy) {
        esp_display_present_copy_request_t copy = baseline_copy(backend, slot, prefill_area);
        error = esp_display_present_pixel_execute_cpu(&copy);
        if (error != ESP_OK) {
            present_image_cancel(&backend->image);
            return error;
        }
        /* Record the initialized area only. It is not application coverage. */
        present_image_seed(&backend->image, prefill_area);
    }
    present_lock_enter(&backend->lock, false);
    backend->active = slot;
    backend->slots[slot].state = (prefill && backend->config.async_copy) ? FB_SLOT_PREFILL : FB_SLOT_DRAWING;
    backend->slots[slot].record = record;
    backend->slots[slot].require_full_redraw = require_full_redraw;
    backend->core.frames[record] = (fb_record_t) {
        .common = {.token = token}
    };
    present_lock_exit(&backend->lock, false);
    backend->submitted = false;
    backend->resolved_jobs = 0;
    backend->converted = false;
    backend->damage_declared = selective_direct || resolved;
    memset(&backend->canvas, 0, sizeof(backend->canvas));
    if (prefill && backend->config.async_copy) {
        esp_display_present_copy_request_t copy = baseline_copy(backend, slot, prefill_area);
        error = present_copy_queue_submit(backend->copy_queue, &copy, &backend->copy);
        if (error != ESP_OK) {
            present_lock_enter(&backend->lock, false);
            present_image_cancel(&backend->image);
            backend->core.frames[record].common.token = 0;
            backend->slots[slot].state = FB_SLOT_FREE;
            backend->active = SIZE_MAX;
            present_lock_exit(&backend->lock, false);
            return error;
        }
        present_image_seed(&backend->image, prefill_area);
    }
    out->value = token;
    return ESP_OK;
}

bool present_fb_building(present_backend_t *backend, esp_display_present_frame_t frame)
{
    if (!backend || (backend->core.life != PRESENT_CORE_RUNNING) || backend->active == SIZE_MAX || !frame.value) {
        return false;
    }
    fb_state_t st = backend->slots[backend->active].state;
    return (st == FB_SLOT_PREFILL || st == FB_SLOT_DRAWING) &&
           backend->core.frames[backend->slots[backend->active].record].common.token == frame.value;
}

static esp_err_t fb_acquire(present_backend_t *backend, esp_display_present_frame_t frame, const esp_display_present_rect_t *area,
                            uint32_t timeout, esp_display_present_lease_t *out)
{
    (void)timeout;
    if (!backend || !out) {
        return ESP_ERR_INVALID_ARG;
    }
    *out = (esp_display_present_lease_t) {
        0
    };
    if (!present_fb_building(backend, frame)) {
        return ESP_ERR_INVALID_STATE;
    }
    present_fb_progress_copy(backend);
    present_lock_enter(&backend->lock, false);
    bool failed = backend->core.fault.result != ESP_OK;
    present_lock_exit(&backend->lock, false);
    if (failed) {
        return ESP_ERR_INVALID_STATE;
    }
    if (backend->slots[backend->active].state == FB_SLOT_PREFILL || backend->lease.id.value ||
            backend->copy.slot || backend->canvas.active || backend->canvas.handed_off) {
        return ESP_ERR_TIMEOUT;
    }
    if (area && !present_fb_valid_area(backend, area)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (backend->resolved_jobs && present_copy_queue_source_busy(backend->copy_queue,
                                                                 backend->slots[backend->active].surface.pixels, area)) {
        return ESP_ERR_TIMEOUT;
    }
    fb_tile_t *tile = NULL;
    if (backend->tile_count) {
        for (size_t i = 0; i < backend->tile_count; i++) {
            size_t idx = (backend->next_tile + i) % backend->tile_count;
            if (!backend->tiles[idx].lease.id.value && !backend->tiles[idx].copy.slot) {
                tile = &backend->tiles[idx];
                backend->next_tile = (idx + 1) % backend->tile_count;
                break;
            }
        }
        if (!tile) {
            return ESP_ERR_TIMEOUT;
        }
    }
    esp_display_present_rect_t actual = area && backend->resolved_direct && backend->scan_storage ? *area :
    (esp_display_present_rect_t) {
        0, 0, backend->config.width, backend->config.height
    };
    esp_display_present_surface_t surface = backend->slots[backend->active].surface;
    if (area && !present_fb_valid_area(backend, area)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (backend->config.render_contract == ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_PARTITION) {
        actual = area ? *area : (esp_display_present_rect_t) {
            0, 0, backend->config.width, backend->config.tile_rows
        };
        if (actual.height > backend->config.tile_rows) {
            actual.height = backend->config.tile_rows;
        }
        size_t bpp = backend->config.format == ESP_DISPLAY_PRESENT_FORMAT_RGB565 ? 2 : 3;
        surface = (esp_display_present_surface_t) {
            tile->pixels, backend->tile_bytes,
            {actual.width, actual.height, actual.width * bpp, backend->config.format, backend->config.draw_order}
        };
    }
    uint64_t token = present_new_token();
    if (!token) {
        return ESP_ERR_NO_MEM;
    }
    esp_display_present_lease_t *lease = tile ? &tile->lease : &backend->lease;
    *lease = (esp_display_present_lease_t) {
        .id = {token},
        .surface = surface,
        .logical_area = actual
    };
    *out = *lease;
    return ESP_OK;
}

/* Enqueue resolved regions immediately. Each descriptor pins its source
 * rectangle, so disjoint later writes can overlap execution. The shared canvas
 * stays frame-owned until every descriptor has actually completed. */
esp_err_t present_fb_submit_resolved_region(present_backend_t *backend, esp_display_present_rect_t area)
{
    fb_slot_t *slot = &backend->slots[backend->active];
    esp_display_present_rect_t physical;
    esp_err_t error = esp_display_present_rotate_rect(backend->config.width, backend->config.height,
                                                      backend->config.rotation, &area, &physical);
    if (error != ESP_OK) {
        return error;
    }
    esp_display_present_copy_request_t copy = {
        .src = {slot->surface.pixels, slot->surface.capacity_bytes, slot->surface.layout},
        .dst = slot->scan, .src_area = area,
        .dst_x = physical.x, .dst_y = physical.y, .rotation = backend->config.rotation
    };
    if (!backend->config.async_copy) {
        error = run_sync_copy(backend, &copy);
        if (error != ESP_OK) {
            return error;
        }
        present_fb_cover(backend, physical);
        backend->submitted = true;
        return ESP_OK;
    }
    present_copy_handle_t handle;
    error = present_copy_queue_submit(backend->copy_queue, &copy, &handle);
    if (error != ESP_OK) {
        return error;
    }
    ++backend->resolved_jobs;
    return ESP_OK;
}

static esp_err_t fb_submit_region_ex(present_backend_t *backend, esp_display_present_frame_t frame,
                                     esp_display_present_lease_id_t lease, const esp_display_present_region_submit_t *submit)
{
    if (backend) {
        present_fb_progress_copy(backend);
    }
    fb_tile_t *tile = NULL;
    esp_display_present_lease_t *draw = backend ? present_fb_find_draw_lease(backend, lease.value, &tile) : NULL;
    if (!present_fb_building(backend, frame) || !draw || backend->canvas.active || backend->canvas.handed_off) {
        return ESP_ERR_INVALID_STATE;
    }
    present_lock_enter(&backend->lock, false);
    bool failed = backend->core.fault.result != ESP_OK;
    present_lock_exit(&backend->lock, false);
    if (failed) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_display_present_rect_t area = draw->logical_area;
    if (submit && (submit->logical_area.x || submit->logical_area.y || submit->logical_area.width || submit->logical_area.height)) {
        area = submit->logical_area;
    }
    if (!present_fb_valid_area(backend, &area)) {
        return ESP_ERR_INVALID_ARG;
    }
    size_t bpp = backend->config.format == ESP_DISPLAY_PRESENT_FORMAT_RGB565 ? 2 : 3;
    if (backend->config.render_contract == ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_PARTITION) {
        size_t stride = submit && submit->stride_bytes ? submit->stride_bytes : area.width * bpp;
        esp_display_present_rect_t physical;
        esp_err_t map_error = esp_display_present_rotate_rect(backend->config.width, backend->config.height, backend->config.rotation, &area, &physical);
        if (map_error != ESP_OK) {
            return map_error;
        }
        esp_display_present_copy_request_t copy = {
            .src = {tile->pixels, backend->tile_bytes, {area.width, area.height, stride, backend->config.format, backend->config.draw_order}},
            .src_area = {0, 0, area.width, area.height},
            .dst = backend->slots[backend->active].surface,
            .dst_x = physical.x,
            .dst_y = physical.y,
            .rotation = backend->config.rotation
        };
        /* One tile cannot overlap its next draw with this copy. Avoid a
         * worker round trip only when the selected executor is CPU-only;
         * retain async repair, hardware/custom executors and transposed copies. */
        bool inline_cpu = backend->tile_count == 1 &&
                          (backend->config.rotation == ESP_DISPLAY_PRESENT_ENGINE_ROTATE_0 || backend->config.rotation == ESP_DISPLAY_PRESENT_ENGINE_ROTATE_180) &&
                          backend->config.copy_is_cpu && backend->config.copy_is_cpu(backend->config.copy_user);
        if (!backend->config.async_copy || inline_cpu) {
            esp_err_t error = run_sync_copy(backend, &copy);
            if (error != ESP_OK) {
                return error;
            }
            present_fb_cover(backend, physical);
        } else {
            present_copy_handle_t handle;
            esp_err_t error = present_copy_queue_submit(backend->copy_queue, &copy, &handle);
            if (error != ESP_OK) {
                return error == ESP_ERR_NO_MEM ? ESP_ERR_NOT_FINISHED : error;
            }
            tile->copy = handle;
            tile->area = physical;
            draw->id.value = 0;
            return ESP_OK;
        }
    } else {
        if (submit && submit->stride_bytes && submit->stride_bytes != draw->surface.layout.stride_bytes) {
            return ESP_ERR_INVALID_ARG;
        }
        if (backend->config.render_contract == ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_FULL &&
                (area.x || area.y || area.width != backend->config.width || area.height != backend->config.height)) {
            return ESP_ERR_INVALID_ARG;
        }
        if (backend->resolved_direct && backend->scan_storage) {
            const esp_display_present_rect_t *allowed = &draw->logical_area;
            if (area.x < allowed->x || area.y < allowed->y ||
                    (uint64_t)area.x + area.width > (uint64_t)allowed->x + allowed->width ||
                    (uint64_t)area.y + area.height > (uint64_t)allowed->y + allowed->height) {
                return ESP_ERR_INVALID_ARG;
            }
            esp_err_t error = present_fb_submit_resolved_region(backend, area);
            if (error != ESP_OK) {
                /* Only async enqueue uses NO_MEM for a full descriptor pool. */
                return backend->config.async_copy && error == ESP_ERR_NO_MEM ? ESP_ERR_NOT_FINISHED : error;
            }
            draw->id.value = 0;
            return ESP_OK;
        }
        present_fb_cover(backend, area);
    }
    backend->submitted = true;
    draw->id.value = 0;
    return ESP_OK;
}

static esp_err_t fb_submit_region(present_backend_t *backend, esp_display_present_frame_t frame, esp_display_present_lease_id_t lease)
{
    return fb_submit_region_ex(backend, frame, lease, NULL);
}

static esp_err_t fb_cancel_region(present_backend_t *backend, esp_display_present_frame_t frame, esp_display_present_lease_id_t lease)
{
    fb_tile_t *tile = NULL;
    esp_display_present_lease_t *draw = backend ? present_fb_find_draw_lease(backend, lease.value, &tile) : NULL;
    if (!present_fb_building(backend, frame) || !draw) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!tile) {
        memset(&backend->canvas, 0, sizeof(backend->canvas));
    }
    draw->id.value = 0;
    return ESP_OK;
}

static esp_err_t fb_get_draw_buffers(present_backend_t *backend, void **out, size_t capacity, size_t *count, size_t *bytes)
{
    if (!backend || !count || (capacity && !out)) {
        return ESP_ERR_INVALID_ARG;
    }
    *count = backend->tile_count ? backend->tile_count : backend->scan_storage ? 1 : backend->config.buffer_count;
    if (bytes) {
        *bytes = backend->tile_bytes;
    }
    if (capacity < *count) {
        return ESP_ERR_INVALID_SIZE;
    }
    for (size_t i = 0; i < *count; i++) {
        out[i] = backend->tile_count ? backend->tiles[i].pixels : backend->slots[i].surface.pixels;
    }
    return ESP_OK;
}

static esp_err_t fb_end_ex(present_backend_t *backend, esp_display_present_frame_t frame,
                           const esp_display_present_frame_coverage_t *coverage, esp_display_present_receipt_t *out)
{
    if (out) {
        out->value = 0;
    }
    if (!present_fb_building(backend, frame) || backend->lease.id.value || tiles_leased(backend)) {
        return ESP_ERR_INVALID_STATE;
    }
    if (coverage) {
        esp_err_t error = validate_damage(backend, coverage->areas, coverage->area_count);
        if (error != ESP_OK) {
            return error;
        }
    }
    esp_err_t canvas_err = present_fb_schedule_canvas(backend);
    if (canvas_err != ESP_OK) {
        return canvas_err;
    }
    fb_slot_t *slot = &backend->slots[backend->active];
    fb_record_t *record = &backend->core.frames[slot->record];
    slot->state = FB_SLOT_DRAIN_TILE;
    record->common.external = out != NULL;
    record->sealed = true;
    record->pending = 1;
    fb_advance_result_t progress = advance_build_pipeline(backend, FB_SEAL_ATTEMPT);
    if (progress.state == FB_ADVANCE_PENDING) {
        if (out) {
            out->value = frame.value;
        }
        return ESP_OK;
    }
    if (progress.state != FB_ADVANCE_COMPLETE) {
        slot->state = FB_SLOT_DRAWING;
        record->common.external = false;
        record->sealed = false;
        record->pending = 0;
        return progress.state == FB_ADVANCE_FAILED ? progress.error : ESP_ERR_INVALID_STATE;
    }
    if (out) {
        out->value = frame.value;
    }
    return ESP_OK;
}

static esp_err_t fb_end(present_backend_t *backend, esp_display_present_frame_t frame, esp_display_present_receipt_t *out)
{
    return fb_end_ex(backend, frame, NULL, out);
}

static esp_err_t fb_cancel_frame(present_backend_t *backend, esp_display_present_frame_t frame, uint32_t timeout)
{
    if (!backend || !frame.value) {
        return ESP_ERR_INVALID_ARG;
    }
    if (present_cancel_matches(&backend->core.canceled, frame.value)) {
        return ESP_OK;
    }
    if (backend->active != SIZE_MAX && backend->slots[backend->active].state == FB_SLOT_CANCELING &&
            backend->core.frames[backend->slots[backend->active].record].common.token == frame.value) {
        /* Retry the same cancellation, without reopening drawing. */
    } else if (!present_fb_building(backend, frame)) {
        return ESP_ERR_INVALID_STATE;
    }
    backend->slots[backend->active].state = FB_SLOT_CANCELING;
    backend->lease.id.value = 0;
    memset(&backend->canvas, 0, sizeof(backend->canvas));
    for (size_t i = 0; i < backend->tile_count; i++) {
        backend->tiles[i].lease.id.value = 0;
    }
    uint64_t start = present_now_ms();
    for (;;) {
        (void)advance_build_pipeline(backend, FB_SEAL_ACCEPTED);
        if (present_cancel_matches(&backend->core.canceled, frame.value)) {
            return ESP_OK;
        }
        if (present_expired(start, timeout)) {
            return ESP_ERR_TIMEOUT;
        }
        present_pause();
    }
}

static esp_err_t fb_peek(present_backend_t *backend, esp_display_present_receipt_t receipt, esp_display_present_frame_status_t *out)
{
    return present_frame_core_query(&backend->core, &backend->lock, receipt, true, out);
}

static esp_err_t fb_query(present_backend_t *backend, esp_display_present_receipt_t receipt, esp_display_present_frame_status_t *out)
{
    if (!backend || !out) {
        return ESP_ERR_INVALID_ARG;
    }
    (void)present_fb_service(backend);
    return fb_peek(backend, receipt, out);
}

static esp_err_t fb_get_fault(present_backend_t *backend, esp_display_present_backend_fault_t *out)
{
    return backend ? present_frame_core_get_fault(&backend->core, &backend->lock, out) : ESP_ERR_INVALID_ARG;
}

static esp_err_t fb_wait(present_backend_t *backend, esp_display_present_receipt_t receipt, esp_display_present_completion_point_t point,
                         uint32_t timeout, esp_display_present_frame_status_t *out)
{
    return present_frame_core_wait(backend, fb_query, receipt, point, true, timeout, out);
}

static esp_err_t fb_forget(present_backend_t *backend, esp_display_present_receipt_t receipt)
{
    return present_frame_core_release_receipt(&backend->core, &backend->lock, receipt);
}

static esp_err_t fb_release_receipt(present_backend_t *backend, esp_display_present_receipt_t receipt)
{
    if (!backend) {
        return ESP_ERR_INVALID_ARG;
    }
    (void)present_fb_service(backend);
    return fb_forget(backend, receipt);
}

static esp_err_t fb_stop(present_backend_t *backend, uint32_t timeout)
{
    if (!backend) {
        return ESP_ERR_INVALID_ARG;
    }
    if ((backend->core.life == PRESENT_CORE_QUIESCENT)) {
        return ESP_OK;
    }
    present_lock_enter(&backend->lock, false);
    backend->core.life = PRESENT_CORE_CLOSING;
    present_lock_exit(&backend->lock, false);
    uint64_t start = present_now_ms();
    esp_err_t error = backend->copy_queue ? present_copy_queue_stop(backend->copy_queue, timeout) : ESP_OK;
    if (error != ESP_OK) {
        return error;
    }
    present_fb_progress_copy(backend);
    uint32_t left = present_remaining_ms(start, timeout);
    error = backend->config.panel.quiesce(backend->config.panel.context, left);
    if (error != ESP_OK) {
        return error;
    }
    (void)present_fb_service(backend);
    present_lock_enter(&backend->lock, false);
    for (size_t i = 0; i < backend->config.buffer_count; i++) {
        fb_slot_t *slot = &backend->slots[i];
        if (slot->state != FB_SLOT_FREE && slot->state != FB_SLOT_SCANNING) {
            fault(backend, i, ESP_ERR_INVALID_STATE);
            terminal(backend, i);
        }
        slot->state = FB_SLOT_FREE;
        backend->image.allocations[i] = (present_allocation_t) {
            0
        };
    }
    backend->image.published_baseline = SIZE_MAX;
    backend->active = backend->pending = backend->scanning = backend->baseline = SIZE_MAX;
    backend->lease.id.value = 0;
    for (size_t i = 0; i < backend->tile_count; i++) {
        backend->tiles[i].lease.id.value = 0;
    }
    backend->core.life = PRESENT_CORE_QUIESCENT;
    present_lock_exit(&backend->lock, false);
    return ESP_OK;
}

static esp_err_t fb_destroy(present_backend_t *backend)
{
    if (!backend) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t err = present_frame_core_can_destroy(&backend->core);
    if (err != ESP_OK) {
        return err;
    }
    free_backend(backend);
    return ESP_OK;
}

static esp_err_t fb_preview_rotation(present_backend_t *backend, esp_display_present_engine_rotation_t rotation,
                                     esp_display_present_backend_caps_t *out)
{
    if (!backend || !out || rotation < ESP_DISPLAY_PRESENT_ENGINE_ROTATE_0 || rotation > ESP_DISPLAY_PRESENT_ENGINE_ROTATE_270) {
        return ESP_ERR_INVALID_ARG;
    }
    uint32_t width, height, rows;
    esp_err_t error = present_backend_rotated_geometry(&backend->config, backend->tile_bytes, rotation,
                                                       &width, &height, &rows);
    if (error != ESP_OK) {
        return error;
    }
    error = fb_get_caps(backend, out);
    if (error != ESP_OK) {
        return error;
    }
    size_t bpp = backend->config.format == ESP_DISPLAY_PRESENT_FORMAT_RGB565 ? 2 : 3;
    bool will_scan_storage = !backend->tile_count &&
                             (rotation != ESP_DISPLAY_PRESENT_ENGINE_ROTATE_0 ||
                              backend->config.draw_order != backend->config.panel_order);
    out->draw_buffer_count = backend->tile_count ? backend->tile_count :
                             will_scan_storage ? 1 : backend->config.buffer_count;
    out->draw_memory = backend->tile_count ?
                       (backend->config.tile_in_psram ? ESP_DISPLAY_PRESENT_MEMORY_PSRAM : ESP_DISPLAY_PRESENT_MEMORY_INTERNAL) :
                       will_scan_storage ?
                       fb_logical_memory(backend) :
                       out->image_memory;
    out->draw_layout.width = width;
    out->draw_layout.height = height;
    out->draw_layout.stride_bytes = (size_t)width * bpp;
    out->max_tile_rows = backend->config.render_contract == ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_PARTITION ? rows : height;
    return ESP_OK;
}

static esp_err_t fb_set_rotation(present_backend_t *backend, esp_display_present_engine_rotation_t rotation)
{
    if (!backend || rotation < ESP_DISPLAY_PRESENT_ENGINE_ROTATE_0 || rotation > ESP_DISPLAY_PRESENT_ENGINE_ROTATE_270) {
        return ESP_ERR_INVALID_ARG;
    }
    if ((backend->core.life != PRESENT_CORE_RUNNING) || backend->active != SIZE_MAX || backend->pending != SIZE_MAX) {
        return ESP_ERR_INVALID_STATE;
    }
    for (size_t i = 0; i < backend->config.max_frames; ++i) {
        if (backend->core.frames[i].common.token) {
            return ESP_ERR_INVALID_STATE;
        }
    }
    if (rotation == backend->config.rotation) {
        return ESP_OK;
    }
    uint32_t width, height, rows;
    esp_err_t geometry = present_backend_rotated_geometry(&backend->config, backend->tile_bytes, rotation,
                                                          &width, &height, &rows);
    if (geometry != ESP_OK) {
        return geometry;
    }
    size_t bpp = backend->config.format == ESP_DISPLAY_PRESENT_FORMAT_RGB565 ? 2 : 3;
    uint32_t physical_width = rotation & 1 ? height : width;
    uint32_t physical_height = rotation & 1 ? width : height;
    if (backend->config.render_contract == ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_PARTITION) {
        for (size_t i = 0; i < backend->config.buffer_count; ++i) {
            backend->slots[i].surface.layout.width = physical_width;
            backend->slots[i].surface.layout.height = physical_height;
            backend->slots[i].surface.layout.stride_bytes = (size_t)physical_width * bpp;
        }
        backend->config.width = width;
        backend->config.height = height;
        backend->config.rotation = rotation;
        backend->config.tile_rows = rows > height ? height : rows;
        backend->baseline = SIZE_MAX;
        present_image_reset(&backend->image, physical_width, physical_height);
        return ESP_OK;
    }
    bool need_scan_storage = rotation != ESP_DISPLAY_PRESENT_ENGINE_ROTATE_0 || backend->config.draw_order != backend->config.panel_order;
    if (!need_scan_storage && backend->scan_storage) {
        /* Drained receipts do not retire current scanout. Preserve the physical
         * pool and each slot's FB_SLOT_SCANNING/FB_SLOT_FREE state; free only owned logical storage. */
        if (backend->logical_owned) {
            present_free(backend->logical_pixels);
        }
        backend->logical_pixels = NULL;
        backend->logical_owned = false;
        for (size_t i = 0; i < backend->config.buffer_count; i++) {
            backend->slots[i].surface = backend->slots[i].scan;
            backend->slots[i].draw_owned = backend->slots[i].scan_owned;
            backend->slots[i].scan = (esp_display_present_surface_t) {
                0
            };
            backend->slots[i].scan_owned = false;
        }
        backend->scan_storage = false;
    } else if (need_scan_storage && !backend->scan_storage) {
        bool owned = !backend->config.ext_logical_buf;
        void *draw = owned ? present_alloc_pixels_in(backend->bytes, backend->config.logical_in_psram) :
                     backend->config.ext_logical_buf;
        if (!draw) {
            return ESP_ERR_NO_MEM;
        }
        /* A native FULL backend starts without a pixel engine. Make both
         * allocations before publishing the new producer layout. Once created,
         * the engine stays available for future rotations until stop. */
        if (backend->config.async_copy && !backend->copy_queue) {
            esp_err_t error = create_copy_queue(backend);
            if (error != ESP_OK) {
                if (owned) {
                    present_free(draw);
                }
                return error;
            }
        }
        backend->logical_pixels = draw;
        backend->logical_owned = owned;
        size_t aligned_bytes = (backend->bytes + PRESENT_ALLOC_ALIGNMENT - 1) & ~(size_t)(PRESENT_ALLOC_ALIGNMENT - 1);
        size_t draw_capacity = owned ? aligned_bytes : backend->config.ext_bytes;
        /* Preserve every existing physical scan pointer, including current. */
        for (size_t i = 0; i < backend->config.buffer_count; ++i) {
            backend->slots[i].scan = backend->slots[i].surface;
            backend->slots[i].scan_owned = backend->slots[i].draw_owned;
            backend->slots[i].surface.pixels = draw;
            backend->slots[i].surface.capacity_bytes = draw_capacity;
            backend->slots[i].surface.layout.byte_order = backend->config.draw_order;
            backend->slots[i].draw_owned = false;
        }
        backend->scan_storage = true;
    }
    for (size_t i = 0; i < backend->config.buffer_count; ++i) {
        backend->slots[i].surface.layout.width = width;
        backend->slots[i].surface.layout.height = height;
        backend->slots[i].surface.layout.stride_bytes = width * bpp;
        backend->slots[i].surface.layout.byte_order = backend->config.draw_order;
        if (backend->scan_storage) {
            backend->slots[i].scan.layout.width = physical_width;
            backend->slots[i].scan.layout.height = physical_height;
            backend->slots[i].scan.layout.stride_bytes = (size_t)physical_width * bpp;
        }
    }
    backend->config.width = width;
    backend->config.height = height;
    backend->config.rotation = rotation;
    backend->config.tile_rows = rows > height ? height : rows;
    backend->baseline = SIZE_MAX; /* Logical orientation changed: require full redraw. */
    present_image_reset(&backend->image, backend->image_physical ? physical_width : width,
                        backend->image_physical ? physical_height : height);
    return ESP_OK;
}

const present_backend_ops_t present_fb_backend = {
    .name = "fb",
    .service = present_fb_service,
    .set_copy_priority = fb_set_copy_priority,
    .copy_work = fb_copy_work,
    .can_defer_service = fb_can_defer_service,
    .create = fb_create,
    .get_caps = fb_get_caps,
    .begin = fb_begin,
    .acquire = fb_acquire,
    .get_draw_buffers = fb_get_draw_buffers,
    .submit_region = fb_submit_region,
    .submit_region_ex = fb_submit_region_ex,
    .report_dirty = present_fb_report_dirty,
    .submit_canvas = present_fb_submit_canvas,
    .cancel_region = fb_cancel_region,
    .end = fb_end,
    .end_ex = fb_end_ex,
    .cancel_frame = fb_cancel_frame,
    .query = fb_query,
    .peek = fb_peek,
    .forget = fb_forget,
    .get_fault = fb_get_fault,
    .wait = fb_wait,
    .release_receipt = fb_release_receipt,
    .on_event_isr = fb_on_event_isr,
    .on_event = fb_on_event,
    .stop = fb_stop,
    .destroy = fb_destroy,
    .preview_rotation = fb_preview_rotation,
    .set_rotation = fb_set_rotation,
};

size_t present_fb_memory(const esp_display_present_backend_config_t *config)
{
    size_t tiles = config->render_contract == ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_PARTITION ? (config->tile_count ? config->tile_count : 1) : 0;
    size_t canvas_bytes = config->render_contract == ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_PARTITION ? 0 : PRESENT_MAX_DAMAGE_AREAS * sizeof(esp_display_present_rect_t);
    /* Runtime rotation may create and retain the initially absent copy queue. */
    return sizeof(present_backend_t) + canvas_bytes + (config->render_contract == ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_FULL ? 0 : sizeof(present_image_workspace_t)) + present_image_history_memory(config->render_contract == ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_FULL ? 0 : config->buffer_count) + tiles * sizeof(fb_tile_t) + config->max_frames * sizeof(present_core_frame_t) +
           (config->async_copy ? present_copy_queue_memory(copy_job_count(config), !config->copy_on_backend_worker) : 0);
}
