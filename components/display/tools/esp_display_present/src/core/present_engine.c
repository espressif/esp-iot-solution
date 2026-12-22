/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 * SPDX-License-Identifier: Apache-2.0
 */
#include "core/present_engine_internal.h"
#include "resources/present_memory.h"
#include "config/present_plan.h"
#include "config/present_mode.h"
#include "platform/present_limits.h"
#include <limits.h>
#include <string.h>

static bool deferred_service_enabled(const esp_display_present_engine_t *presenter)
{
    return presenter->backend && presenter->backend_worker.handle &&
           presenter->ops->can_defer_service;
}

void present_engine_give_gate(esp_display_present_engine_t *presenter)
{
    bool wake = presenter->copy_kick || presenter->service_kick;
    presenter->copy_kick = presenter->service_kick = false;
    present_mutex_give(presenter->gate);
    if (wake) {
        (void)present_event_signal(presenter->work, false);
    }
}

/* Synchronous task-side service requests are published with the gate held. */
void present_engine_schedule_service(esp_display_present_engine_t *presenter)
{
    if (deferred_service_enabled(presenter) || presenter->deferred_region) {
        presenter->service_kick = true;
    } else {
        (void)present_event_signal(presenter->work, false);
    }
}

static bool PRESENT_ISR_ATTR notify(esp_display_present_engine_t *presenter, bool isr)
{
    bool yield = present_event_signal(presenter->changed, isr);
    yield |= present_event_signal(presenter->work, isr);
    return yield;
}

/* The control lock protects timing stamps; never call the backend under it.
 * A completion which races the task timeout reports FAULT before the genuine
 * DONE itself, so a successful receipt cannot escape ahead of the timeout. */
static bool PRESENT_ISR_ATTR finish_transfer(esp_display_present_engine_t *presenter, const esp_display_present_backend_event_t *event, bool isr)
{
    esp_display_present_event_kind_t completion = presenter->kind == ESP_DISPLAY_PRESENT_ENGINE_FB ?
                                                  ESP_DISPLAY_PRESENT_EVENT_SCANOUT_CONFIRMED : ESP_DISPLAY_PRESENT_EVENT_TRANSFER_DONE;
    uint64_t now;
    if (event->kind != completion || !present_transfer_finish(&presenter->transfer, &presenter->control, event, isr, &now)) {
        return false;
    }
    const esp_display_present_backend_event_t failure = {
        .kind = ESP_DISPLAY_PRESENT_EVENT_FAULT,
        .transaction_cookie = event->transaction_cookie,
        .timestamp_us = now,
        .result = ESP_ERR_TIMEOUT,
    };
    return presenter->backend_event(presenter->backend_event_user, &failure, isr);
}

/* Task-only, presenter gate held: submissions cannot start during the scan. */
static void expire_transfers(esp_display_present_engine_t *presenter)
{
    if (!presenter->transfer.timeout_us) {
        return;
    }
    uint64_t expired[PRESENT_MAX_FRAMES];
    uint64_t now = present_now_us();
    size_t count = present_transfer_expired(&presenter->transfer, &presenter->control, now, expired);
    for (size_t i = 0; i < count; ++i) {
        const esp_display_present_backend_event_t event = {
            .kind = ESP_DISPLAY_PRESENT_EVENT_FAULT,
            .transaction_cookie = expired[i],
            .timestamp_us = now,
            .result = ESP_ERR_TIMEOUT,
        };
        (void)presenter->backend_event(presenter->backend_event_user, &event, false);
    }
    if (count) {
        if (presenter->panel.request_abort) {
            presenter->panel.request_abort(presenter->panel.context);
        }
        (void)notify(presenter, false);
    }
}

static uint32_t transfer_wait_ms(esp_display_present_engine_t *presenter)
{
    return present_transfer_wait_ms(&presenter->transfer, &presenter->control);
}

static void pixel_work_ready(void *user)
{
    esp_display_present_engine_t *presenter = user;
    if (deferred_service_enabled(presenter)) {
        presenter->copy_kick = true;
    } else {
        (void)present_event_signal(presenter->work, false);
    }
}

/* REGION READY is a synchronous enqueue notification under the engine gate.
 * Completion callbacks keep using pixel_progress and never touch gate-owned kicks. */
static void region_work_ready(void *user)
{
    esp_display_present_engine_t *presenter = user;
    present_engine_schedule_service(presenter);
    (void)present_event_signal(presenter->changed, false);
    if (presenter->user_progress) {
        (void)presenter->user_progress(presenter->progress_user, false);
    }
}

static bool PRESENT_ISR_ATTR pixel_progress(void *user, bool isr)
{
    esp_display_present_engine_t *presenter = user;
    bool yield = present_event_signal(presenter->changed, isr);
    if (!(presenter->copy_on_backend_worker && !isr && presenter->backend_worker.ready &&
            present_same_task(presenter->backend_worker.task, present_current_task()))) {
        yield |= present_event_signal(presenter->work, isr);
    }
    if (presenter->user_progress) {
        yield |= presenter->user_progress(presenter->progress_user, isr);
    }
    return yield;
}

static bool PRESENT_ISR_ATTR panel_event(void *context, const esp_display_present_backend_event_t *event, bool isr)
{
    esp_display_present_engine_t *presenter = context;
    bool yield = finish_transfer(presenter, event, isr);
    yield |= presenter->backend_event(presenter->backend_event_user, event, isr);
    if (presenter->kind == ESP_DISPLAY_PRESENT_ENGINE_FB &&
            event->kind == ESP_DISPLAY_PRESENT_EVENT_SCANOUT_CONFIRMED && event->transaction_cookie && event->result == ESP_OK) {
        present_metrics_on_scanout_confirmed(presenter, event->transaction_cookie, isr);
    }
    yield |= notify(presenter, isr);
    return yield;
}

static esp_err_t panel_attach(void *context, esp_display_present_panel_event_fn callback, void *user)
{
    esp_display_present_engine_t *presenter = context;
    presenter->backend_event = callback;
    presenter->backend_event_user = user;
    return presenter->panel.attach(presenter->panel.context, panel_event, presenter);
}

/* REGION/TE SUBMITTING slots stay pinned while the backend_worker lends the task gate.
 * Backend task state is resolved only after reacquiring it. Stop joins backend_worker
 * before quiesce/destruction, so the adapter and callback context remain live. */
static esp_display_present_tx_result_t execute_panel_submit(esp_display_present_engine_t *presenter,
                                                            const esp_display_present_surface_t *surface,
                                                            const esp_display_present_rect_t *area, uint64_t cookie,
                                                            bool emit, esp_display_present_engine_rotation_t rotation)
{
    if (presenter->backend_only_submit) {
        present_engine_give_gate(presenter);
    }
    present_metrics_on_panel_submit(presenter, cookie);
    esp_display_present_tx_result_t result = emit ?
                                             presenter->panel.emit(presenter->panel.context, surface, area, rotation, cookie) :
                                             presenter->panel.submit(presenter->panel.context, surface, area, cookie);
    if (result.acceptance == ESP_DISPLAY_PRESENT_TX_REJECTED) {
        present_metrics_on_panel_rejected(presenter);
    }
    if (presenter->backend_only_submit) {
        (void)present_mutex_take(presenter->gate, UINT32_MAX);
    }
    return result;
}

/* Called under the engine gate, before TE pins a frame or consumes an edge. */
static bool panel_can_submit(void *context)
{
    esp_display_present_engine_t *presenter = context;
    bool allowed = presenter->state == ESP_DISPLAY_PRESENT_ENGINE_RUNNING &&
                   presenter->backend_worker.ready &&
                   present_same_task(presenter->backend_worker.task, present_current_task());
    if (!allowed && presenter->state == ESP_DISPLAY_PRESENT_ENGINE_RUNNING) {
        present_engine_schedule_service(presenter);
    }
    return allowed;
}

static esp_display_present_tx_result_t submit_to_panel(void *context, const esp_display_present_surface_t *surface,
                                                       const esp_display_present_rect_t *area, uint64_t cookie,
                                                       bool emit, esp_display_present_engine_rotation_t rotation)
{
    esp_display_present_engine_t *presenter = context;
    /* Foreground query/acquire may service READY slots. Only the backend_worker can
     * enter the driver; this also serializes submissions while its gate is lent. */
    if (presenter->state != ESP_DISPLAY_PRESENT_ENGINE_RUNNING) {
        return (esp_display_present_tx_result_t) {
            ESP_DISPLAY_PRESENT_TX_REJECTED, ESP_ERR_INVALID_STATE
        };
    }
    if (presenter->backend_only_submit && (!presenter->backend_worker.ready ||
                                           !present_same_task(presenter->backend_worker.task, present_current_task()))) {
        present_engine_schedule_service(presenter);
        return (esp_display_present_tx_result_t) {
            ESP_DISPLAY_PRESENT_TX_REJECTED, presenter->kind == ESP_DISPLAY_PRESENT_ENGINE_REGION ? ESP_ERR_NOT_FINISHED : ESP_ERR_NO_MEM
        };
    }
    if (area->x % presenter->output.x_alignment || area->y % presenter->output.y_alignment ||
            area->width % presenter->output.w_align || area->height % presenter->output.h_align)
        return (esp_display_present_tx_result_t) {
        ESP_DISPLAY_PRESENT_TX_REJECTED, ESP_ERR_INVALID_ARG
    };
    if (!presenter->transfer.timeout_us) {
        return execute_panel_submit(presenter, surface, area, cookie, emit, rotation);
    }
    expire_transfers(presenter);
    esp_display_present_backend_fault_t fault;
    esp_err_t error = presenter->ops->get_fault(presenter->backend, &fault);
    if (error != ESP_OK || fault.result != ESP_OK) {
        return (esp_display_present_tx_result_t) {
            ESP_DISPLAY_PRESENT_TX_REJECTED, error != ESP_OK ? error : fault.result
        };
    }
    size_t index = present_transfer_begin(&presenter->transfer, &presenter->control, cookie);
    if (index == presenter->transfer.capacity) {
        return (esp_display_present_tx_result_t) {
            ESP_DISPLAY_PRESENT_TX_REJECTED, presenter->kind == ESP_DISPLAY_PRESENT_ENGINE_REGION ? ESP_ERR_NOT_FINISHED : ESP_ERR_NO_MEM
        };
    }
    esp_display_present_tx_result_t result = execute_panel_submit(presenter, surface, area, cookie, emit, rotation);
    if (result.acceptance == ESP_DISPLAY_PRESENT_TX_REJECTED) {
        present_transfer_rejected(&presenter->transfer, &presenter->control, index, cookie);
    }
    expire_transfers(presenter);
    /* REGION backpressure waits for a real completion (or an existing deadline).
     * A rejected request has no new transfer to progress; self-waking spins. */
    if (presenter->kind != ESP_DISPLAY_PRESENT_ENGINE_REGION || result.acceptance != ESP_DISPLAY_PRESENT_TX_REJECTED) {
        present_engine_schedule_service(presenter);
    }
    return result;
}

static esp_display_present_tx_result_t panel_submit(void *context, const esp_display_present_surface_t *surface,
                                                    const esp_display_present_rect_t *area, uint64_t cookie)
{
    return submit_to_panel(context, surface, area, cookie, false, ESP_DISPLAY_PRESENT_ENGINE_ROTATE_0);
}

static esp_display_present_tx_result_t panel_emit(void *context, const esp_display_present_surface_t *source,
                                                  const esp_display_present_rect_t *area,
                                                  esp_display_present_engine_rotation_t rotation, uint64_t cookie)
{
    return submit_to_panel(context, source, area, cookie, true, rotation);
}

static esp_err_t panel_quiesce(void *context, uint32_t timeout)
{
    esp_display_present_engine_t *presenter = context;
    /* Underlying quiesce joins the entire panel_event callback, including notify. */
    expire_transfers(presenter);
    esp_err_t error = presenter->panel.quiesce(presenter->panel.context, timeout);
    expire_transfers(presenter);
    if (error == ESP_OK) {
        present_transfer_quiesced(&presenter->transfer, &presenter->control);
    }
    return error;
}

static bool exiting(esp_display_present_engine_t *presenter)
{
    present_lock_enter(&presenter->control, false);
    bool exit = presenter->exit_requested;
    present_lock_exit(&presenter->control, false);
    return exit;
}

bool present_engine_continue_repair(void *work_user)
{
    esp_display_present_engine_t *presenter = work_user;
    return presenter->state == ESP_DISPLAY_PRESENT_ENGINE_RUNNING && !presenter->user_progress &&
           !exiting(presenter) && transfer_wait_ms(presenter) != 0;
}

void present_engine_request_exit(esp_display_present_engine_t *presenter)
{
    present_lock_enter(&presenter->control, false);
    presenter->exit_requested = true;
    present_lock_exit(&presenter->control, false);
    (void)present_event_signal(presenter->work, false);
}

static esp_err_t pump_backend(esp_display_present_engine_t *presenter)
{
    expire_transfers(presenter);
    return presenter->ops->service(presenter->backend);
}

static void deferred_service_worker(esp_display_present_engine_t *presenter)
{
    for (;;) {
        uint32_t budget = transfer_wait_ms(presenter);
        bool signaled = present_event_wait(presenter->work, budget);
        bool deadline = !signaled && budget != UINT32_MAX;
        for (;;) {
            if (exiting(presenter)) {
                return;
            }
            deadline |= transfer_wait_ms(presenter) == 0;
            bool defer = presenter->ops->can_defer_service(presenter->backend);
            if (!defer || deadline) {
                (void)present_mutex_take(presenter->gate, UINT32_MAX);
                if (exiting(presenter)) {
                    present_engine_give_gate(presenter);
                    return;
                }
                presenter->last_service_error = pump_backend(presenter);
                present_engine_give_gate(presenter);
                deadline = false;
            }
            if (exiting(presenter)) {
                return;
            }
            if (!presenter->ops->copy_work(presenter->backend)) {
                break;
            }
        }
        (void)present_event_signal(presenter->changed, false);
    }
}

/* Advances backend state and transfer deadlines; not limited to sending. */
static void backend_worker(void *context)
{
    esp_display_present_engine_t *presenter = context;
    /* Creation holds the gate until backend publication (or exit on failure).
     * The blocking copy phase below cannot rely on the per-iteration gate. */
    (void)present_mutex_take(presenter->gate, UINT32_MAX);
    presenter->backend_worker.task = present_current_task();
    presenter->backend_worker.ready = true;
    present_engine_give_gate(presenter);
    if (deferred_service_enabled(presenter)) {
        deferred_service_worker(presenter);
        return;
    }
    uint32_t backend_wait = UINT32_MAX;
    for (;;) {
        uint32_t wait_ms = transfer_wait_ms(presenter);
        if (backend_wait < wait_ms) {
            wait_ms = backend_wait;
        }
        (void)present_event_wait(presenter->work, wait_ms);
        for (;;) {
            if (exiting(presenter)) {
                return;
            }
            /* A hardware callback may be delayed indefinitely. Keep the owner
             * gate available so cancellation and bounded stop can retain ownership
             * and return TIMEOUT while this worker is still using the buffers. */
            while (presenter->ops->copy_work && presenter->ops->copy_work(presenter->backend)) {
                if (exiting(presenter)) {
                    return;
                }
            }
            (void)present_mutex_take(presenter->gate, UINT32_MAX);
            if (exiting(presenter)) {
                present_engine_give_gate(presenter);
                return;
            }
            presenter->last_service_error = pump_backend(presenter);
            backend_wait = presenter->ops->wait_timeout_ms ?
                           presenter->ops->wait_timeout_ms(presenter->backend) : UINT32_MAX;
            present_engine_give_gate(presenter);
            if (!presenter->ops->copy_work || exiting(presenter) ||
                    !presenter->ops->copy_work(presenter->backend)) {
                break;
            }
        }
        if (exiting(presenter)) {
            return;
        }
        /* Wake owner only; signaling work here would cause a busy loop. */
        (void)present_event_signal(presenter->changed, false);
    }
}

void present_engine_free(esp_display_present_engine_t *presenter)
{
    present_worker_destroy(presenter->backend_worker.handle);
    present_event_destroy(presenter->work);
    present_event_destroy(presenter->changed);
    present_mutex_destroy(presenter->gate);
    present_lock_destroy(&presenter->control);
    present_transfer_deinit(&presenter->transfer);
    present_metrics_free(presenter->metrics);
    present_free(presenter->completion.observers);
    present_free(presenter);
}

esp_err_t present_engine_check_owner(esp_display_present_engine_t *presenter)
{
    if (!presenter) {
        return ESP_ERR_INVALID_ARG;
    }
    return present_same_task(presenter->owner, present_current_task()) ? ESP_OK : ESP_ERR_INVALID_STATE;
}

uint32_t present_engine_remaining(uint64_t start, uint32_t timeout)
{
    if (timeout == UINT32_MAX) {
        return timeout;
    }
    uint64_t elapsed = present_now_ms() - start;
    return elapsed >= timeout ? 0 : timeout - (uint32_t)elapsed;
}

esp_err_t present_engine_refresh_fault(esp_display_present_engine_t *presenter)
{
    expire_transfers(presenter);
    esp_display_present_backend_fault_t fault;
    esp_err_t ret = presenter->ops->get_fault(presenter->backend, &fault);
    if (ret == ESP_OK) {
        present_completion_record_error(&presenter->completion, fault.result);
    }
    return ret;
}

esp_err_t present_engine_reap_ready(esp_display_present_engine_t *presenter, bool service)
{
    esp_err_t ret = present_completion_reap(&presenter->completion, presenter->ops, presenter->backend, service);
    return ret != ESP_OK ? ret : present_engine_refresh_fault(presenter);
}

/* A running worker owns progress during bounded observer waits. Once close
 * begins, task-side service may retire completions but panel_submit rejects
 * any new transfer. Cooperative engines still need a foreground pump. */
static bool service_during_wait(const esp_display_present_engine_t *presenter)
{
    return !presenter->backend_worker.handle || presenter->state != ESP_DISPLAY_PRESENT_ENGINE_RUNNING;
}

/* Called with gate held by the owner or exclusive session controller. The
 * controller excludes producer calls. Worker has a separate event, so it
 * cannot consume this waiter's notification. A deadline can expire before
 * reacquisition; the caller must then return without touching gated state. */
esp_err_t present_engine_wait_change(esp_display_present_engine_t *presenter, uint64_t start, uint32_t timeout, bool *gate_held)
{
    uint32_t budget = present_engine_remaining(start, timeout);
    if (!budget) {
        return ESP_ERR_TIMEOUT;
    }
    uint32_t transfer_budget = transfer_wait_ms(presenter);
    if (transfer_budget < budget) {
        budget = transfer_budget;
    }
    uint32_t slice = (presenter->kind == ESP_DISPLAY_PRESENT_ENGINE_TE && budget > 1) ? 1 : budget;
    present_engine_give_gate(presenter);
    (void)present_event_wait(presenter->changed, slice);
    *gate_held = present_mutex_take(presenter->gate, present_engine_remaining(start, timeout));
    if (!*gate_held) {
        return ESP_ERR_TIMEOUT;
    }
    expire_transfers(presenter);
    return present_engine_remaining(start, timeout) ? ESP_OK : ESP_ERR_TIMEOUT;
}

bool present_engine_valid_lease(esp_display_present_engine_t *presenter, const esp_display_present_lease_t *lease)
{
    return lease && presenter->held.id.value && lease->id.value == presenter->held.id.value &&
           lease->surface.pixels == presenter->held.surface.pixels &&
           lease->surface.capacity_bytes == presenter->held.surface.capacity_bytes;
}

esp_err_t esp_display_present_engine_rebind_producer(esp_display_present_engine_t *presenter, uint32_t timeout)
{
    if (!presenter) {
        return ESP_ERR_INVALID_ARG;
    }
    /* Snapshot before taking the engine gate, avoiding its priority inheritance.
     * An explicit priority remains fixed across producer handoffs. */
    bool inherit = presenter->backend_worker.inherit_priority && presenter->backend_worker.handle;
    unsigned priority = present_task_priority();
    if (!present_mutex_take(presenter->gate, timeout)) {
        return ESP_ERR_TIMEOUT;
    }
    esp_err_t error = ESP_ERR_INVALID_STATE;
    if (presenter->state == ESP_DISPLAY_PRESENT_ENGINE_RUNNING && !presenter->frame.value && !presenter->held.id.value && !presenter->canceling) {
        error = present_engine_refresh_fault(presenter);
        if (error == ESP_OK) {
            error = presenter->completion.first_error;
        }
        if (error == ESP_OK) {
            presenter->owner = present_current_task();
            if (presenter->ops->set_copy_priority) {
                presenter->ops->set_copy_priority(presenter->backend, priority);
            }
        }
    }
    bool update_worker = error == ESP_OK && inherit && presenter->backend_worker.priority != priority;
    if (update_worker) {
        presenter->backend_worker.priority = priority;
    }
    present_engine_give_gate(presenter);
    if (update_worker) {
        present_worker_set_priority(presenter->backend_worker.handle, priority);
    }
    return error;
}

esp_err_t esp_display_present_engine_get_draw_buffers(esp_display_present_engine_t *presenter, void **buffers,
                                                      size_t capacity, size_t *count, size_t *bytes)
{
    esp_err_t error = present_engine_check_owner(presenter);
    if (error != ESP_OK) {
        return error;
    }
    (void)present_mutex_take(presenter->gate, UINT32_MAX);
    error = presenter->ops->get_draw_buffers(presenter->backend, buffers, capacity, count, bytes);
    present_engine_give_gate(presenter);
    return error;
}

/* FB and TE serialize panel transactions. REGION limits channels independently
 * of frame receipts; preserve the upper bound for an unresolved configuration. */
static size_t transfer_capacity(const esp_display_present_engine_config_t *config)
{
    if (config->backend_kind == ESP_DISPLAY_PRESENT_ENGINE_FB || config->backend_kind == ESP_DISPLAY_PRESENT_ENGINE_TE) {
        return 1;
    }
    size_t capacity = config->backend.transfer_capacity ? config->backend.transfer_capacity : config->backend.buffer_count;
    return capacity && capacity <= PRESENT_MAX_FRAMES ? capacity : PRESENT_MAX_FRAMES;
}

esp_err_t esp_display_present_engine_create(const esp_display_present_engine_config_t *config, esp_display_present_engine_t **out)
{
    if (!out) {
        return ESP_ERR_INVALID_ARG;
    }
    *out = NULL;
    esp_display_present_engine_config_t resolved;
    esp_err_t resolution = present_mode_resolve_engine(config, ESP_DISPLAY_PRESENT_PLAN_CURRENT_DEFAULTS, false, &resolved);
    if (resolution != ESP_OK) {
        return resolution;
    }
    config = &resolved;
    if (config->backend.copy_on_backend_worker &&
            (config->backend_kind == ESP_DISPLAY_PRESENT_ENGINE_REGION || !config->backend.async_copy || !config->background_service ||
             (config->backend_kind == ESP_DISPLAY_PRESENT_ENGINE_TE && config->backend.compose_count != 1))) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!config->backend.max_frames || config->backend.max_frames > PRESENT_MAX_FRAMES ||
            config->backend.width > INT_MAX || config->backend.height > INT_MAX) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!config->backend.panel.attach || !config->backend.panel.submit || !config->backend.panel.quiesce) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!resolved.output_caps.x_alignment) {
        resolved.output_caps.x_alignment = 1;
    }
    if (!resolved.output_caps.y_alignment) {
        resolved.output_caps.y_alignment = 1;
    }
    if (!resolved.output_caps.w_align) {
        resolved.output_caps.w_align = 1;
    }
    if (!resolved.output_caps.h_align) {
        resolved.output_caps.h_align = 1;
    }
    const esp_display_present_exec_mode_t exec_mode = esp_display_present_resolve_exec_mode(config);
    esp_display_present_engine_t *presenter = present_alloc(sizeof(*presenter) + config->backend.max_frames * sizeof(esp_display_present_receipt_t));
    if (!presenter) {
        return ESP_ERR_NO_MEM;
    }
    presenter->completion.receipts = (esp_display_present_receipt_t *)(presenter + 1);
    atomic_init(&presenter->state, ESP_DISPLAY_PRESENT_ENGINE_RUNNING);
    if (!present_lock_init(&presenter->control)) {
        present_free(presenter);
        return ESP_ERR_NO_MEM;
    }
    esp_err_t error = ESP_ERR_NO_MEM;
    presenter->gate = present_mutex_create();
    if (!presenter->gate) {
        goto fail;
    }
    presenter->changed = present_event_create();
    if (!presenter->changed) {
        goto fail;
    }
    presenter->work = present_event_create();
    if (!presenter->work) {
        goto fail;
    }
    presenter->kind = config->backend_kind;
    presenter->deferred_region = exec_mode == ESP_DISPLAY_PRESENT_EXEC_REGION_DEFERRED;
    presenter->backend_only_submit = presenter->deferred_region ||
                                     exec_mode == ESP_DISPLAY_PRESENT_EXEC_TE_SHARED ||
                                     exec_mode == ESP_DISPLAY_PRESENT_EXEC_TE_SPLIT;
    presenter->copy_on_backend_worker = exec_mode == ESP_DISPLAY_PRESENT_EXEC_TE_SHARED ||
                                        exec_mode == ESP_DISPLAY_PRESENT_EXEC_FB_SHARED;
    presenter->output = config->output_caps;
    presenter->rotation = config->backend.rotation;
    presenter->ops = PRESENT_LINKED_KIND(presenter->kind) == ESP_DISPLAY_PRESENT_ENGINE_TE ? &present_te_backend :
                     PRESENT_LINKED_KIND(presenter->kind) == ESP_DISPLAY_PRESENT_ENGINE_FB ? &present_fb_backend : &present_region_backend;
    presenter->event_isr = presenter->ops->on_event_isr;
    presenter->owner = present_current_task();
    presenter->backend_worker.inherit_priority = config->worker_priority == 0;
    presenter->timeout = config->timeout_ms;
    if (present_transfer_init(&presenter->transfer, config->transfer_timeout_ms, transfer_capacity(config)) != ESP_OK) {
        goto fail;
    }
    presenter->completion.limit = config->backend.max_frames;
    presenter->panel = config->backend.panel;
    presenter->user_progress = config->backend.on_progress;
    presenter->progress_user = config->backend.progress_user;
    unsigned producer_priority = present_task_priority();
    unsigned worker_priority = config->worker_priority;
    if (config->background_service && !worker_priority) {
        worker_priority = producer_priority;
    }
    /* The worker may start immediately; keep the gate until backend creation
     * and callback wiring are complete. Failure joins it before freeing state. */
    (void)present_mutex_take(presenter->gate, UINT32_MAX);
    if (config->background_service) {
        presenter->backend_worker.priority = worker_priority;
        presenter->backend_worker.handle = present_worker_create("present_backend", backend_worker, presenter, config->worker_stack_bytes ? config->worker_stack_bytes : 4096,
                                                                 worker_priority);
        if (!presenter->backend_worker.handle) {
            goto fail_started;
        }
    }
    esp_display_present_backend_config_t backend = config->backend;
    backend.deferred_submit = presenter->deferred_region;
    if (presenter->backend_only_submit && presenter->kind == ESP_DISPLAY_PRESENT_ENGINE_TE) {
        /* The legacy two-image composer is serialized. Pipelining also
         * needs a second receipt slot to admit a second frame. */
        presenter->te_pending_limit = backend.compose_count == 2 && backend.max_frames > 1 ? 2 : 1;
        backend.can_submit = panel_can_submit;
        backend.submit_user = presenter;
    }
    backend.panel = (esp_display_present_panel_adapter_t) {
        .context = presenter,
        .attach = panel_attach,
        .submit = panel_submit,
        .quiesce = panel_quiesce,
        .emit = presenter->panel.emit ? panel_emit : NULL,
    };
    backend.on_progress = pixel_progress;
    backend.progress_user = presenter;
    backend.on_work = presenter->kind == ESP_DISPLAY_PRESENT_ENGINE_REGION ? region_work_ready : pixel_work_ready;
    backend.work_user = presenter;
    error = presenter->ops->create_scheduled ?
            presenter->ops->create_scheduled(&backend, &presenter->backend, config->background_service) :
            presenter->ops->create(&backend, &presenter->backend);
    if (error != ESP_OK) {
        goto fail_started;
    }
    if (presenter->ops->set_copy_priority) {
        presenter->ops->set_copy_priority(presenter->backend, producer_priority);
    }
    (void)presenter->ops->get_caps(presenter->backend, &presenter->caps);
    present_engine_give_gate(presenter);
    *out = presenter;
    return ESP_OK;

fail_started:
    present_engine_request_exit(presenter);
    present_engine_give_gate(presenter);
    if (presenter->backend_worker.handle) {
        (void)present_worker_join(presenter->backend_worker.handle, UINT32_MAX);
    }
fail:
    present_engine_free(presenter);
    return error;
}

static esp_err_t service_impl(esp_display_present_engine_t *presenter)
{
    esp_err_t ret = present_engine_check_owner(presenter);
    if (ret != ESP_OK) {
        return ret;
    }
    esp_err_t service = pump_backend(presenter);
    presenter->last_service_error = service;
    ret = present_engine_reap_ready(presenter, true);
    if (ret != ESP_OK) {
        return ret;
    }
    if (presenter->completion.first_error != ESP_OK) {
        return presenter->completion.first_error;
    }
    return service;
}

void esp_display_present_engine_notify_te(esp_display_present_engine_t *presenter, uint64_t timestamp_us)
{
    if (!presenter || presenter->kind != ESP_DISPLAY_PRESENT_ENGINE_TE) {
        return;
    }
    const esp_display_present_backend_event_t event = {
        .kind = ESP_DISPLAY_PRESENT_EVENT_TE_EDGE,
        .timestamp_us = timestamp_us,
    };
    presenter->ops->on_event(presenter->backend, &event);
    (void)notify(presenter, false);
}

bool PRESENT_ISR_ATTR esp_display_present_engine_notify_te_isr(esp_display_present_engine_t *presenter, uint64_t timestamp_us)
{
    if (!presenter || presenter->kind != ESP_DISPLAY_PRESENT_ENGINE_TE) {
        return false;
    }
    const esp_display_present_backend_event_t event = {
        .kind = ESP_DISPLAY_PRESENT_EVENT_TE_EDGE,
        .timestamp_us = timestamp_us,
    };
    bool yield = presenter->event_isr(presenter->backend, &event);
    yield |= notify(presenter, true);
    return yield;
}

static esp_err_t get_caps_impl(esp_display_present_engine_t *presenter, esp_display_present_backend_caps_t *out)
{
    esp_err_t ret = present_engine_check_owner(presenter);
    if (ret != ESP_OK) {
        return ret;
    }
    if (!out) {
        return ESP_ERR_INVALID_ARG;
    }
    *out = presenter->caps;
    return ESP_OK;
}

/* Called while holding the engine gate. Store time plus one so a clock
 * reading of zero still records a wait. */
static esp_err_t begin_next_frame_impl(esp_display_present_engine_t *presenter, const esp_display_present_frame_request_t *request, uint32_t timeout, bool poll, bool *gate_held, uint64_t *buffer_wait)
{
    esp_err_t ret = present_engine_check_owner(presenter);
    if (ret != ESP_OK) {
        return ret;
    }
    if (!request) {
        return ESP_ERR_INVALID_ARG;
    }
    uint64_t start = present_now_ms();
    bool waiting_for_image = false;
    for (;;) {
        if (presenter->state != ESP_DISPLAY_PRESENT_ENGINE_RUNNING || presenter->frame.value) {
            return ESP_ERR_INVALID_STATE;
        }
        /* After the first admission check, a full TE queue only needs a
         * completion. Servicing it here would wake the worker on each of
         * its own notifications while the same TE window is still closed. */
        ret = present_engine_reap_ready(presenter, !waiting_for_image);
        if (ret != ESP_OK) {
            return ret;
        }
        if (presenter->completion.first_error != ESP_OK) {
            return presenter->completion.first_error;
        }
        if ((!waiting_for_image || presenter->completion.count < presenter->te_pending_limit) &&
                presenter->completion.count < presenter->completion.limit) {
            ret = presenter->ops->begin(presenter->backend, request, &presenter->frame);
            if (ret == ESP_OK) {
                presenter->copy_held = false;
            }
            if (ret != ESP_ERR_NO_MEM || !presenter->completion.count) {
                return ret;
            }
        }
        if (poll) {
            return ESP_ERR_NOT_FINISHED;
        }
        waiting_for_image = presenter->te_pending_limit && presenter->completion.count >= presenter->te_pending_limit;
        present_metrics_on_buffer_wait_mark(presenter, buffer_wait);
        /* Wake on any copy drain or VSYNC completion, not only head terminal:
         * post-seal async copy drain frees b->active in microseconds without
         * waiting for a full VSYNC period. */
        ret = present_engine_wait_change(presenter, start, timeout, gate_held);
        if (ret != ESP_OK) {
            return ret;
        }
    }
}

esp_err_t present_engine_acquire_buffer_impl(esp_display_present_engine_t *presenter, esp_display_present_lease_t *out,
                                             const esp_display_present_rect_t *area, uint32_t timeout, bool poll, bool *gate_held, uint64_t *buffer_wait)
{
    esp_err_t ret = present_engine_check_owner(presenter);
    if (ret != ESP_OK) {
        return ret;
    }
    if (!out) {
        return ESP_ERR_INVALID_ARG;
    }
    uint64_t start = present_now_ms();
    for (;;) {
        if (presenter->state != ESP_DISPLAY_PRESENT_ENGINE_RUNNING || !presenter->frame.value || presenter->held.id.value || presenter->canceling) {
            return ESP_ERR_INVALID_STATE;
        }
        ret = present_engine_refresh_fault(presenter);
        if (ret != ESP_OK || presenter->completion.first_error != ESP_OK) {
            return ret != ESP_OK ? ret : presenter->completion.first_error;
        }
        ret = presenter->ops->acquire(presenter->backend, presenter->frame, area, 0, &presenter->held);
        if (ret != ESP_ERR_TIMEOUT) {
            break;
        }
        if (poll) {
            return ESP_ERR_NOT_FINISHED;
        }
        present_metrics_on_buffer_wait_mark(presenter, buffer_wait);
        ret = present_engine_wait_change(presenter, start, timeout, gate_held);
        if (ret != ESP_OK) {
            return ret;
        }
    }
    if (ret == ESP_OK) {
        *out = presenter->held;
    }
    return ret;
}

esp_err_t present_engine_resolve_rows_impl(esp_display_present_engine_t *presenter, const esp_display_present_lease_t *lease,
                                           size_t stride, uint32_t requested, uint32_t *out)
{
    if (out) {
        *out = 0;
    }
    /* Caller checked the owner and serialized the producer. Keep this a
     * read-only query of producer state; workers run concurrently. */
    if (!out || !stride || !requested) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!present_engine_valid_lease(presenter, lease)) {
        return ESP_ERR_INVALID_STATE;
    }
    size_t bpp = presenter->caps.draw_layout.format == ESP_DISPLAY_PRESENT_FORMAT_RGB565 ? 2 : 3;
    if ((stride % bpp && (presenter->kind != ESP_DISPLAY_PRESENT_ENGINE_REGION || bpp != 3)) || stride > presenter->held.surface.capacity_bytes) {
        return ESP_ERR_INVALID_SIZE;
    }
    size_t rows = presenter->held.surface.capacity_bytes / stride;
    *out = rows < requested ? (uint32_t)rows : requested;
    if (presenter->kind == ESP_DISPLAY_PRESENT_ENGINE_REGION && *out < requested) {
        bool quarter = presenter->rotation == ESP_DISPLAY_PRESENT_ENGINE_ROTATE_90 || presenter->rotation == ESP_DISPLAY_PRESENT_ENGINE_ROTATE_270;
        uint32_t a = quarter ? presenter->output.x_alignment : presenter->output.y_alignment;
        uint32_t extent = quarter ? presenter->output.w_align : presenter->output.h_align;
        uint32_t u = a, v = extent;
        while (v) {
            uint32_t t = u % v;
            u = v;
            v = t;
        }
        uint64_t step = (uint64_t)a / u * extent;
        if (step > *out) {
            return ESP_ERR_INVALID_SIZE;
        }
        *out -= *out % (uint32_t)step;
    }
    return ESP_OK;
}

esp_err_t present_engine_submit_buffer_impl(esp_display_present_engine_t *presenter, const esp_display_present_lease_t *lease,
                                            const esp_display_present_engine_area_t *area, size_t stride, uint64_t start, bool *gate_held)
{
    /* Caller already checked the owner and then took the gate. rebind cannot
     * replace the owner while this held lease still exists. */
    if (!area || !stride || area->x1 < 0 || area->y1 < 0 || area->x2 < area->x1 || area->y2 < area->y1 ||
            (uint32_t)area->x2 >= presenter->caps.draw_layout.width || (uint32_t)area->y2 >= presenter->caps.draw_layout.height) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_display_present_region_submit_t submit = { .logical_area = { (uint32_t)area->x1, (uint32_t)area->y1,
                                                                     (uint32_t)(area->x2 - area->x1) + 1, (uint32_t)(area->y2 - area->y1) + 1
                                                                   }, .stride_bytes = stride
                                                 };
    esp_err_t ret;
    for (;;) {
        if (presenter->state != ESP_DISPLAY_PRESENT_ENGINE_RUNNING || presenter->canceling ||
                presenter->copy_held || !present_engine_valid_lease(presenter, lease)) {
            return ESP_ERR_INVALID_STATE;
        }
        ret = present_engine_refresh_fault(presenter);
        if (ret != ESP_OK || presenter->completion.first_error != ESP_OK) {
            return ret != ESP_OK ? ret : presenter->completion.first_error;
        }
        ret = presenter->ops->submit_region_ex(presenter->backend, presenter->frame, presenter->held.id, &submit);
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
    }
    return ret;
}

static esp_err_t commit_frame_impl(esp_display_present_engine_t *presenter, const esp_display_present_frame_coverage_t *coverage)
{
    esp_err_t ret = present_engine_check_owner(presenter);
    if (ret != ESP_OK) {
        return ret;
    }
    if (presenter->state != ESP_DISPLAY_PRESENT_ENGINE_RUNNING || !presenter->frame.value || presenter->canceling || presenter->held.id.value || presenter->completion.count == presenter->completion.limit) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_display_present_receipt_t receipt;
    ret = presenter->ops->end_ex(presenter->backend, presenter->frame, coverage, &receipt);
    if (ret != ESP_OK) {
        return ret;
    }
    presenter->completion.receipts[(presenter->completion.head + presenter->completion.count) % presenter->completion.limit] = receipt;
    ++presenter->completion.count;
    ++presenter->completion.committed;
    present_metrics_on_commit(presenter);
    presenter->frame.value = 0;
    present_engine_schedule_service(presenter);
    return ESP_OK;
}

/* Gate held. Public cancellation requires the owner. The private facade
 * bridge requires its producer session to have already revoked the frame. */
esp_err_t present_engine_cancel_frame_impl(esp_display_present_engine_t *presenter, uint32_t timeout, bool *gate_held)
{
    esp_err_t ret = ESP_OK;
    if (!presenter->frame.value) {
        return ESP_OK;
    }
    presenter->canceling = true;
    presenter->held = (esp_display_present_lease_t) {
        0
    };
    presenter->copy_held = false;
    uint64_t start = present_now_ms();
    while (presenter->frame.value) {
        ret = presenter->ops->cancel_frame(presenter->backend, presenter->frame, 0);
        if (ret != ESP_ERR_TIMEOUT) {
            break;
        }
        ret = present_engine_wait_change(presenter, start, timeout, gate_held);
        if (ret != ESP_OK) {
            return ret;
        }
    }
    if (ret == ESP_OK) {
        presenter->frame.value = 0;
        presenter->canceling = false;
    }
    return ret;
}

esp_err_t present_engine_drain_impl(esp_display_present_engine_t *presenter, uint32_t timeout, bool *gate_held)
{
    /* Gate held; public callers checked owner, session handoff excludes it. */
    if (presenter->frame.value) {
        return ESP_ERR_INVALID_STATE;
    }
    uint64_t start = present_now_ms();
    if (presenter->completion.count) {
        present_engine_schedule_service(presenter);
    }
    for (;;) {
        esp_err_t error = present_engine_reap_ready(presenter, service_during_wait(presenter));
        if (error != ESP_OK || !presenter->completion.count) {
            return error != ESP_OK ? error : presenter->completion.first_error;
        }
        error = present_engine_wait_change(presenter, start, timeout, gate_held);
        if (error != ESP_OK) {
            return error;
        }
    }
}

esp_err_t present_engine_get_status_impl(esp_display_present_engine_t *presenter, esp_display_present_engine_status_t *out, bool service)
{
    esp_err_t ret;
    if (!out) {
        return ESP_ERR_INVALID_ARG;
    }
    ret = present_engine_reap_ready(presenter, service);
    *out = (esp_display_present_engine_status_t) {
        .state = presenter->state,
        .frame_active = presenter->frame.value != 0,
        .cancel_pending = presenter->canceling,
        .pending_frames = presenter->completion.count,
        .committed_frames = presenter->completion.committed,
        .completed_frames = presenter->completion.completed,
        .first_error = presenter->completion.first_error,
        .last_service_error = presenter->last_service_error
    };
    return ret;
}

esp_err_t present_engine_stop_impl(esp_display_present_engine_t *presenter, uint32_t timeout)
{
    esp_err_t ret;
    ret = presenter->ops->stop(presenter->backend, timeout);
    if (ret != ESP_OK) {
        return ret;
    }
    presenter->held = (esp_display_present_lease_t) {
        0
    };
    presenter->copy_held = false;
    presenter->frame.value = 0;
    presenter->canceling = false;
    ret = present_engine_reap_ready(presenter, true);
    if (ret != ESP_OK) {
        return ret;
    }
    presenter->state = ESP_DISPLAY_PRESENT_ENGINE_STOPPED;
    return ESP_OK;
}

esp_err_t present_engine_destroy_impl(esp_display_present_engine_t *presenter)
{
    esp_err_t ret;
    if (presenter->state != ESP_DISPLAY_PRESENT_ENGINE_STOPPED || presenter->completion.count || presenter->frame.value) {
        return ESP_ERR_INVALID_STATE;
    }
    if (presenter->completion.observers) {
        for (size_t i = 0; i < PRESENT_MAX_FRAMES; ++i)
            if (presenter->completion.observers[i].token) {
                return ESP_ERR_INVALID_STATE;
            }
    }
    ret = presenter->ops->destroy(presenter->backend);
    return ret;
}

esp_err_t esp_display_present_engine_service(esp_display_present_engine_t *presenter)
{
    esp_err_t ret = present_engine_check_owner(presenter);
    if (ret != ESP_OK) {
        return ret;
    }
    (void)present_mutex_take(presenter->gate, UINT32_MAX);
    ret = service_impl(presenter);
    present_engine_give_gate(presenter);
    return ret;
}

esp_err_t esp_display_present_engine_get_caps(esp_display_present_engine_t *presenter, esp_display_present_backend_caps_t *out)
{
    esp_err_t ret = present_engine_check_owner(presenter);
    if (ret != ESP_OK) {
        return ret;
    }
    (void)present_mutex_take(presenter->gate, UINT32_MAX);
    ret = get_caps_impl(presenter, out);
    present_engine_give_gate(presenter);
    return ret;
}

esp_err_t present_presenter_begin_budget(esp_display_present_engine_t *presenter, const esp_display_present_frame_request_t *request, uint32_t timeout)
{
    esp_err_t ret = present_engine_check_owner(presenter);
    if (ret != ESP_OK) {
        return ret;
    }
    uint64_t start = present_now_ms();
    if (presenter->state != ESP_DISPLAY_PRESENT_ENGINE_RUNNING) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!present_mutex_take(presenter->gate, timeout)) {
        return ESP_ERR_TIMEOUT;
    }
    bool gate_held = true;
    uint64_t buffer_wait = 0;
    ret = begin_next_frame_impl(presenter, request, present_engine_remaining(start, timeout), false, &gate_held, &buffer_wait);
    present_metrics_on_buffer_wait_record(presenter, buffer_wait, ret);
    if (ret == ESP_OK) {
        present_metrics_on_frame_start(presenter);
    }
    if (gate_held) {
        present_engine_give_gate(presenter);
    }
    return ret;
}

esp_err_t esp_display_present_engine_begin_next_frame(esp_display_present_engine_t *presenter, const esp_display_present_frame_request_t *request)
{
    return presenter ? present_presenter_begin_budget(presenter, request, presenter->timeout) : ESP_ERR_INVALID_ARG;
}

esp_err_t esp_display_present_engine_get_frame_timeout(esp_display_present_engine_t *presenter, uint32_t *timeout)
{
    esp_err_t error = present_engine_check_owner(presenter);
    if (error != ESP_OK || !timeout) {
        return error != ESP_OK ? error : ESP_ERR_INVALID_ARG;
    }
    *timeout = presenter->timeout;
    return ESP_OK;
}

esp_err_t esp_display_present_engine_try_begin_next_frame(esp_display_present_engine_t *presenter,
                                                          const esp_display_present_frame_request_t *request)
{
    esp_err_t error = present_engine_check_owner(presenter);
    if (error != ESP_OK || !request) {
        return error != ESP_OK ? error : ESP_ERR_INVALID_ARG;
    }
    if (!present_mutex_take(presenter->gate, 0)) {
        return ESP_ERR_NOT_FINISHED;
    }
    bool gate_held = true;
    uint64_t buffer_wait = 0;
    error = begin_next_frame_impl(presenter, request, 0, true, &gate_held, &buffer_wait);
    /* A zero-budget poll never sleeps. Do not count each retry as a timed-out
     * blocking wait. Actual transfer faults still propagate from reap_ready. */
    if (error == ESP_OK) {
        present_metrics_on_frame_start(presenter);
    }
    if (gate_held) {
        present_engine_give_gate(presenter);
    }
    return error;
}

esp_err_t esp_display_present_engine_try_acquire_buffer(esp_display_present_engine_t *presenter, esp_display_present_lease_t *out)
{
    if (out) {
        *out = (esp_display_present_lease_t) {
            0
        };
    }
    esp_err_t error = present_engine_check_owner(presenter);
    if (error != ESP_OK || !out) {
        return error != ESP_OK ? error : ESP_ERR_INVALID_ARG;
    }
    if (!present_mutex_take(presenter->gate, 0)) {
        return ESP_ERR_NOT_FINISHED;
    }
    bool gate_held = true;
    uint64_t buffer_wait = 0;
    error = present_engine_acquire_buffer_impl(presenter, out, NULL, 0, true, &gate_held, &buffer_wait);
    if (gate_held) {
        present_engine_give_gate(presenter);
    }
    return error;
}

static esp_err_t acquire_area(esp_display_present_engine_t *presenter, const esp_display_present_rect_t *area,
                              esp_display_present_lease_t *out)
{
    if (out) {
        *out = (esp_display_present_lease_t) {
            0
        };
    }
    esp_err_t ret = present_engine_check_owner(presenter);
    if (ret != ESP_OK) {
        return ret;
    }
    uint64_t start = present_now_ms();
    if (presenter->state != ESP_DISPLAY_PRESENT_ENGINE_RUNNING) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!present_mutex_take(presenter->gate, presenter->timeout)) {
        return ESP_ERR_TIMEOUT;
    }
    bool gate_held = true;
    uint64_t buffer_wait = 0;
    ret = present_engine_acquire_buffer_impl(presenter, out, area, present_engine_remaining(start, presenter->timeout), false, &gate_held, &buffer_wait);
    present_metrics_on_buffer_wait_record(presenter, buffer_wait, ret);
    if (gate_held) {
        present_engine_give_gate(presenter);
    }
    return ret;
}

esp_err_t esp_display_present_engine_acquire_buffer(esp_display_present_engine_t *presenter, esp_display_present_lease_t *out)
{
    return acquire_area(presenter, NULL, out);
}

esp_err_t esp_display_present_engine_acquire_region(esp_display_present_engine_t *presenter,
                                                    const esp_display_present_rect_t *area,
                                                    esp_display_present_lease_t *out)
{
    if (!area || !area->width || !area->height) {
        if (out) {
            *out = (esp_display_present_lease_t) {
                0
            };
        }
        return ESP_ERR_INVALID_ARG;
    }
    return acquire_area(presenter, area, out);
}

esp_err_t present_presenter_resolve_lease_rows(esp_display_present_engine_t *presenter, esp_display_present_lease_id_t id,
                                               size_t stride, uint32_t requested, uint32_t *out)
{
    esp_err_t ret = present_engine_check_owner(presenter);
    if (ret != ESP_OK) {
        return ret;
    }
    /* The facade mutex excludes submit, cancel, rotation, rebind and stop.
     * Neither worker nor ISR writes the held lease or its layout. Preserve
     * native token validation without serializing with backend service. */
    const esp_display_present_lease_t lease = {.id = id, .surface = presenter->held.surface};
    return present_engine_resolve_rows_impl(presenter, &lease, stride, requested, out);
}

esp_err_t esp_display_present_engine_commit_frame(esp_display_present_engine_t *presenter, const esp_display_present_frame_coverage_t *coverage)
{
    esp_err_t ret = present_engine_check_owner(presenter);
    if (ret != ESP_OK) {
        return ret;
    }
    (void)present_mutex_take(presenter->gate, UINT32_MAX);
    ret = commit_frame_impl(presenter, coverage);
    present_engine_give_gate(presenter);
    return ret;
}

esp_err_t present_presenter_cancel_budget(esp_display_present_engine_t *presenter, uint32_t timeout)
{
    esp_err_t ret = present_engine_check_owner(presenter);
    if (ret != ESP_OK) {
        return ret;
    }
    uint64_t start = present_now_ms();
    if (!present_mutex_take(presenter->gate, timeout)) {
        return ESP_ERR_TIMEOUT;
    }
    bool gate_held = true;
    ret = present_engine_cancel_frame_impl(presenter, present_engine_remaining(start, timeout), &gate_held);
    if (gate_held) {
        present_engine_give_gate(presenter);
    }
    return ret;
}

esp_err_t esp_display_present_engine_cancel_frame(esp_display_present_engine_t *presenter)
{
    return presenter ? present_presenter_cancel_budget(presenter, presenter->timeout) : ESP_ERR_INVALID_ARG;
}

esp_err_t esp_display_present_engine_drain(esp_display_present_engine_t *presenter, uint32_t timeout)
{
    esp_err_t ret = present_engine_check_owner(presenter);
    if (ret != ESP_OK) {
        return ret;
    }
    uint64_t start = present_now_ms();
    if (!present_mutex_take(presenter->gate, timeout)) {
        return ESP_ERR_TIMEOUT;
    }
    bool gate_held = true;
    ret = present_engine_drain_impl(presenter, present_engine_remaining(start, timeout), &gate_held);
    if (gate_held) {
        present_engine_give_gate(presenter);
    }
    return ret;
}

esp_err_t esp_display_present_engine_get_status(esp_display_present_engine_t *presenter, esp_display_present_engine_status_t *out)
{
    esp_err_t error = present_engine_check_owner(presenter);
    return error == ESP_OK ? present_presenter_control_get_status(presenter, out) : error;
}

esp_err_t esp_display_present_engine_stop(esp_display_present_engine_t *presenter, uint32_t timeout)
{
    esp_err_t error = present_engine_check_owner(presenter);
    return error == ESP_OK ? present_presenter_control_stop(presenter, timeout) : error;
}

esp_err_t esp_display_present_engine_destroy(esp_display_present_engine_t *presenter)
{
    esp_err_t error = present_engine_check_owner(presenter);
    return error == ESP_OK ? present_presenter_control_destroy(presenter) : error;
}

esp_err_t esp_display_present_engine_commit_with_receipt(esp_display_present_engine_t *presenter, const esp_display_present_frame_coverage_t *coverage,
                                                         esp_display_present_engine_receipt_t *receipt)
{
    if (!receipt) {
        return ESP_ERR_INVALID_ARG;
    }
    receipt->value = 0;
    esp_err_t error = present_engine_check_owner(presenter);
    if (error != ESP_OK) {
        return error;
    }
    (void)present_mutex_take(presenter->gate, UINT32_MAX);
    if (!presenter->completion.observers) {
        presenter->completion.observers = present_alloc(PRESENT_MAX_FRAMES * sizeof(*presenter->completion.observers));
    }
    present_completion_observer_t *observer = NULL;
    if (presenter->completion.observers) {
        for (size_t i = 0; i < PRESENT_MAX_FRAMES; ++i)
            if (!presenter->completion.observers[i].token) {
                observer = &presenter->completion.observers[i];
                break;
            }
    }
    uint64_t token = observer ? present_new_token() : 0;
    if (!token) {
        error = ESP_ERR_NO_MEM;
    } else {
        error = commit_frame_impl(presenter, coverage);
        if (error == ESP_OK) {
            *observer = (present_completion_observer_t) {
                .token = token,
                .backend = presenter->completion.receipts[(presenter->completion.head + presenter->completion.count - 1) % presenter->completion.limit],
                .status = {.sealed = true}
            };
            receipt->value = token;
        }
    }
    present_engine_give_gate(presenter);
    return error;
}

esp_err_t present_engine_query_observer(esp_display_present_engine_t *presenter, present_completion_observer_t *observer, esp_display_present_frame_status_t *out, bool service)
{
    expire_transfers(presenter);
    return present_completion_query(observer, presenter->ops, presenter->backend, out, service);
}

esp_err_t esp_display_present_engine_query_frame(esp_display_present_engine_t *presenter, esp_display_present_engine_receipt_t receipt, esp_display_present_frame_status_t *out)
{
    esp_err_t error = present_engine_check_owner(presenter);
    return error == ESP_OK ? present_presenter_control_query_frame(presenter, receipt, out) : error;
}

esp_err_t esp_display_present_engine_wait_frame(esp_display_present_engine_t *presenter, esp_display_present_engine_receipt_t receipt,
                                                esp_display_present_completion_point_t point, uint32_t timeout, esp_display_present_frame_status_t *out)
{
    if (!out || !receipt.value) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t error = present_engine_check_owner(presenter);
    if (error != ESP_OK) {
        return error;
    }
    if (point != ESP_DISPLAY_PRESENT_COMPLETION_SOURCE_RELEASED && point != ESP_DISPLAY_PRESENT_COMPLETION_PRESENT_CONFIRMED) {
        return ESP_ERR_INVALID_ARG;
    }
    if (point == ESP_DISPLAY_PRESENT_COMPLETION_PRESENT_CONFIRMED && !presenter->caps.supports_present_confirmation) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    uint64_t start = present_now_ms();
    if (!present_mutex_take(presenter->gate, timeout)) {
        return ESP_ERR_TIMEOUT;
    }
    bool gate_held = true;
    do {
        present_completion_observer_t *observer = present_completion_find(&presenter->completion, receipt);
        error = present_engine_query_observer(presenter, observer, out, service_during_wait(presenter));
        if (error != ESP_OK || out->terminal) {
            break;
        }
        error = present_engine_wait_change(presenter, start, timeout, &gate_held);
    } while (error == ESP_OK);
    if (gate_held) {
        present_engine_give_gate(presenter);
    }
    return error;
}

esp_err_t present_engine_untrack(esp_display_present_engine_t *presenter, esp_display_present_engine_receipt_t receipt, bool require_terminal)
{
    if (!receipt.value) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t error = presenter ? ESP_OK : ESP_ERR_INVALID_ARG;
    if (error != ESP_OK) {
        return error;
    }
    (void)present_mutex_take(presenter->gate, UINT32_MAX);
    present_completion_observer_t *observer = present_completion_find(&presenter->completion, receipt);
    esp_display_present_frame_status_t status;
    if (!observer) {
        error = ESP_ERR_INVALID_STATE;
    } else if (require_terminal) {
        error = present_engine_query_observer(presenter, observer, &status, true);
        if (error == ESP_OK && !status.terminal) {
            error = ESP_ERR_INVALID_STATE;
        }
    }
    if (error == ESP_OK) {
        observer->token = 0;
    }
    present_engine_give_gate(presenter);
    return error;
}

esp_err_t esp_display_present_engine_release_receipt(esp_display_present_engine_t *presenter, esp_display_present_engine_receipt_t receipt)
{
    esp_err_t error = present_engine_check_owner(presenter);
    return error == ESP_OK ? present_engine_untrack(presenter, receipt, true) : error;
}

esp_err_t esp_display_present_engine_cancel_tracking(esp_display_present_engine_t *presenter, esp_display_present_engine_receipt_t receipt)
{
    esp_err_t error = present_engine_check_owner(presenter);
    return error == ESP_OK ? present_engine_untrack(presenter, receipt, false) : error;
}

esp_err_t esp_display_present_engine_set_rotation(esp_display_present_engine_t *presenter, esp_display_present_engine_rotation_t rotation, uint32_t timeout)
{
    esp_err_t error = present_engine_check_owner(presenter);
    if (error != ESP_OK) {
        return error;
    }
    if (rotation < ESP_DISPLAY_PRESENT_ENGINE_ROTATE_0 || rotation > ESP_DISPLAY_PRESENT_ENGINE_ROTATE_270) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!presenter->ops->set_rotation) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    uint64_t start = present_now_ms();
    if (!present_mutex_take(presenter->gate, timeout)) {
        return ESP_ERR_TIMEOUT;
    }
    bool gate_held = true;
    if (presenter->state != ESP_DISPLAY_PRESENT_ENGINE_RUNNING || presenter->frame.value || presenter->held.id.value) {
        error = ESP_ERR_INVALID_STATE;
    } else {
        error = present_engine_drain_impl(presenter, present_engine_remaining(start, timeout), &gate_held);
    }
    if (error == ESP_OK && presenter->state != ESP_DISPLAY_PRESENT_ENGINE_RUNNING) {
        error = ESP_ERR_INVALID_STATE;
    }
    if (error == ESP_OK) {
        error = presenter->ops->set_rotation(presenter->backend, rotation);
    }
    if (error == ESP_OK) {
        presenter->rotation = rotation;
        error = presenter->ops->get_caps(presenter->backend, &presenter->caps);
    }
    if (gate_held) {
        present_engine_give_gate(presenter);
    }
    return error;
}

esp_err_t esp_display_present_engine_resolve_render_area(esp_display_present_engine_t *presenter, const esp_display_present_rect_t *dirty, esp_display_present_rect_t *render)
{
    esp_err_t error = present_engine_check_owner(presenter);
    if (error != ESP_OK) {
        return error;
    }
    (void)present_mutex_take(presenter->gate, UINT32_MAX);
    esp_display_present_resolved_plan_t plan = {
        .logical_layout = presenter->caps.draw_layout,
        .output = presenter->output,
    };
    plan.normalized.backend.rotation = presenter->rotation;
    plan.normalized.backend.render_contract = presenter->caps.contract;
    plan.images.count = presenter->kind == ESP_DISPLAY_PRESENT_ENGINE_REGION ? 0 : 1;
    plan.physical_layout = plan.logical_layout;
    if (presenter->rotation == ESP_DISPLAY_PRESENT_ENGINE_ROTATE_90 || presenter->rotation == ESP_DISPLAY_PRESENT_ENGINE_ROTATE_270) {
        plan.physical_layout.width = plan.logical_layout.height;
        plan.physical_layout.height = plan.logical_layout.width;
    }
    esp_display_present_rect_t physical;
    error = esp_display_present_plan_render_area(&plan, dirty, render, &physical);
    present_engine_give_gate(presenter);
    return error;
}

size_t present_presenter_memory(const esp_display_present_engine_config_t *config)
{
    return sizeof(esp_display_present_engine_t) + config->backend.max_frames * sizeof(esp_display_present_receipt_t) + present_transfer_memory(config->transfer_timeout_ms, transfer_capacity(config)) + present_mutex_memory() + 2 * present_event_memory() +
           (config->background_service ? present_worker_memory() : 0);
}

esp_err_t esp_display_present_engine_get_rotation(esp_display_present_engine_t *presenter, esp_display_present_engine_rotation_t *out)
{
    esp_err_t error = present_engine_check_owner(presenter);
    if (error != ESP_OK) {
        return error;
    }
    if (!out) {
        return ESP_ERR_INVALID_ARG;
    }
    (void)present_mutex_take(presenter->gate, UINT32_MAX);
    *out = presenter->rotation;
    present_engine_give_gate(presenter);
    return ESP_OK;
}

esp_err_t esp_display_present_engine_preview_rotation(esp_display_present_engine_t *presenter,
                                                      esp_display_present_engine_rotation_t rotation,
                                                      esp_display_present_backend_caps_t *out_caps)
{
    esp_err_t error = present_engine_check_owner(presenter);
    if (error != ESP_OK) {
        return error;
    }
    if (!out_caps || rotation < ESP_DISPLAY_PRESENT_ENGINE_ROTATE_0 || rotation > ESP_DISPLAY_PRESENT_ENGINE_ROTATE_270) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!presenter->ops->set_rotation || !presenter->ops->preview_rotation) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    (void)present_mutex_take(presenter->gate, UINT32_MAX);
    if (presenter->state != ESP_DISPLAY_PRESENT_ENGINE_RUNNING) {
        error = ESP_ERR_INVALID_STATE;
    } else {
        error = presenter->ops->preview_rotation(presenter->backend, rotation, out_caps);
    }
    present_engine_give_gate(presenter);
    return error;
}
