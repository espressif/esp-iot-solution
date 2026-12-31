/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once
#include "backend/present_backend_config.h"
#include "core/present_producer.h"
#include "core/present_control.h"
#include "backend/present_backend.h"
#include "core/present_engine.h"
#include "platform/present_os.h"
#include "core/present_transfer_tracker.h"
#include "core/present_completion_tracker.h"
#include <stdatomic.h>

typedef struct present_metrics present_metrics_t;

struct esp_display_present_engine {
    present_backend_t *backend;
    present_mutex_t *gate;
    present_os_event_t *changed;
    present_os_event_t *work;
    struct {
        present_worker_t *handle;
        present_task_t task;
        bool ready;
        bool inherit_priority;
        unsigned priority;
    } backend_worker;
    bool copy_kick;
    bool service_kick;
    bool deferred_region;
    bool backend_only_submit;
    bool copy_on_backend_worker;
    uint8_t te_pending_limit; /* Zero unless a worker owns TE submission. */
    present_lock_t control;
    present_metrics_t *metrics; /* Opt-in sampler protected by control. */
    present_transfer_tracker_t transfer;
    bool exit_requested;
    esp_display_present_panel_adapter_t panel;
    esp_display_present_progress_fn user_progress;
    void *progress_user;
    esp_display_present_panel_event_fn backend_event;
    void *backend_event_user;
    esp_err_t last_service_error;
    const present_backend_ops_t *ops;
    esp_display_present_engine_backend_t kind;
    esp_display_present_engine_rotation_t rotation;
    bool (*event_isr)(present_backend_t *, const esp_display_present_backend_event_t *);
    esp_display_present_backend_caps_t caps;
    esp_display_present_output_caps_t output;
    present_task_t owner;
    esp_display_present_frame_t frame;
    esp_display_present_lease_t held;
    bool copy_held;
    present_completion_tracker_t completion;
    uint32_t timeout;
    bool canceling;
    _Atomic esp_display_present_engine_state_t state;
};

void present_engine_give_gate(esp_display_present_engine_t *presenter);
void present_engine_schedule_service(esp_display_present_engine_t *presenter);
void present_engine_request_exit(esp_display_present_engine_t *presenter);
void present_engine_free(esp_display_present_engine_t *presenter);
esp_err_t present_engine_check_owner(esp_display_present_engine_t *presenter);
uint32_t present_engine_remaining(uint64_t start, uint32_t timeout);
esp_err_t present_engine_refresh_fault(esp_display_present_engine_t *presenter);
esp_err_t present_engine_reap_ready(esp_display_present_engine_t *presenter, bool service);
esp_err_t present_engine_wait_change(esp_display_present_engine_t *presenter, uint64_t start, uint32_t timeout,
                                     bool *gate_held);
bool present_engine_valid_lease(esp_display_present_engine_t *presenter, const esp_display_present_lease_t *lease);
esp_err_t present_engine_acquire_buffer_impl(esp_display_present_engine_t *presenter,
                                             esp_display_present_lease_t *out,
                                             const esp_display_present_rect_t *area,
                                             uint32_t timeout, bool poll, bool *gate_held, uint64_t *buffer_wait);
esp_err_t present_engine_resolve_rows_impl(esp_display_present_engine_t *presenter,
                                           const esp_display_present_lease_t *lease,
                                           size_t stride, uint32_t requested, uint32_t *out);
esp_err_t present_engine_submit_buffer_impl(esp_display_present_engine_t *presenter,
                                            const esp_display_present_lease_t *lease,
                                            const esp_display_present_engine_area_t *area,
                                            size_t stride, uint64_t start, bool *gate_held);
esp_err_t present_engine_cancel_frame_impl(esp_display_present_engine_t *presenter, uint32_t timeout, bool *gate_held);
esp_err_t present_engine_drain_impl(esp_display_present_engine_t *presenter, uint32_t timeout, bool *gate_held);
esp_err_t present_engine_get_status_impl(esp_display_present_engine_t *presenter,
                                         esp_display_present_engine_status_t *out, bool service);
esp_err_t present_engine_stop_impl(esp_display_present_engine_t *presenter, uint32_t timeout);
esp_err_t present_engine_destroy_impl(esp_display_present_engine_t *presenter);
esp_err_t present_engine_query_observer(esp_display_present_engine_t *presenter,
                                        present_completion_observer_t *observer,
                                        esp_display_present_frame_status_t *out, bool service);
esp_err_t present_engine_untrack(esp_display_present_engine_t *presenter,
                                 esp_display_present_engine_receipt_t receipt, bool require_terminal);

void present_metrics_free(present_metrics_t *metrics);
void present_metrics_on_frame_start(esp_display_present_engine_t *presenter);
void present_metrics_on_commit(esp_display_present_engine_t *presenter);
void present_metrics_on_buffer_wait_mark(esp_display_present_engine_t *presenter, uint64_t *started);
void present_metrics_on_buffer_wait_record(esp_display_present_engine_t *presenter, uint64_t started, esp_err_t result);
void present_metrics_on_panel_submit(esp_display_present_engine_t *presenter, uint64_t cookie);
void present_metrics_on_panel_rejected(esp_display_present_engine_t *presenter);
void present_metrics_on_scanout_confirmed(esp_display_present_engine_t *presenter, uint64_t cookie, bool isr);
