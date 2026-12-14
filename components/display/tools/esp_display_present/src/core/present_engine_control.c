/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 * SPDX-License-Identifier: Apache-2.0
 */
#include "core/present_engine_internal.h"
#include <limits.h>

esp_err_t present_presenter_control_get_draw_buffers(esp_display_present_engine_t *presenter, void **buffers,
                                                     size_t capacity, size_t *count, size_t *bytes)
{
    if (!presenter) {
        return ESP_ERR_INVALID_ARG;
    }
    (void)present_mutex_take(presenter->gate, UINT32_MAX);
    esp_err_t error = presenter->ops->get_draw_buffers(presenter->backend, buffers, capacity, count, bytes);
    present_engine_give_gate(presenter);
    return error;
}

esp_err_t present_presenter_control_finish_cancel(esp_display_present_engine_t *presenter, uint32_t timeout)
{
    if (!presenter) {
        return ESP_ERR_INVALID_ARG;
    }
    uint64_t start = present_now_ms();
    if (!present_mutex_take(presenter->gate, timeout)) {
        return ESP_ERR_TIMEOUT;
    }
    bool gate_held = true;
    esp_err_t error = present_engine_cancel_frame_impl(presenter, present_engine_remaining(start, timeout), &gate_held);
    if (gate_held) {
        present_engine_give_gate(presenter);
    }
    return error;
}

esp_err_t present_presenter_control_bind_producer(esp_display_present_engine_t *presenter, uint32_t timeout)
{
    if (!presenter) {
        return ESP_ERR_INVALID_ARG;
    }
    /* Snapshot before taking the engine gate, avoiding its priority inheritance.
     * An explicit priority remains fixed across producer handoffs. */
    bool inherit = presenter->backend_worker.inherit_priority && presenter->backend_worker.handle;
    unsigned priority = present_task_priority();
    uint64_t start = present_now_ms();
    if (!present_mutex_take(presenter->gate, timeout)) {
        return ESP_ERR_TIMEOUT;
    }
    bool gate_held = true;
    esp_err_t error = ESP_ERR_INVALID_STATE;
    if (presenter->state == ESP_DISPLAY_PRESENT_ENGINE_RUNNING && !presenter->frame.value && !presenter->held.id.value && !presenter->canceling) {
        error = present_engine_drain_impl(presenter, present_engine_remaining(start, timeout), &gate_held);
    }
    if (error == ESP_OK) {
        /* Drain may release the gate while waiting. Revalidate before commit. */
        if (presenter->state != ESP_DISPLAY_PRESENT_ENGINE_RUNNING || presenter->frame.value || presenter->held.id.value || presenter->canceling) {
            error = ESP_ERR_INVALID_STATE;
        } else {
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
    if (gate_held) {
        present_engine_give_gate(presenter);
    }
    if (update_worker) {
        present_worker_set_priority(presenter->backend_worker.handle, priority);
    }
    return error;
}

esp_err_t present_presenter_control_poll_quiesce(esp_display_present_engine_t *presenter, uint32_t timeout,
                                                 esp_display_present_engine_receipt_t receipt,
                                                 esp_display_present_engine_status_t *out,
                                                 esp_display_present_frame_status_t *tracked)
{
    if (!present_mutex_take(presenter->gate, timeout)) {
        return ESP_ERR_TIMEOUT;
    }
    /* The producer is paused. Async backends progress on their worker;
     * synchronous REGION has already submitted its transfers. A status poll
     * here must not enter a driver submit with an independent wait budget. */
    esp_err_t error = present_engine_get_status_impl(presenter, out, false);
    if (error == ESP_OK && (out->frame_active || out->cancel_pending || out->state != ESP_DISPLAY_PRESENT_ENGINE_RUNNING)) {
        error = ESP_ERR_INVALID_STATE;
    }
    if (error == ESP_OK && out->first_error != ESP_OK) {
        error = ESP_ERR_INVALID_STATE;
    }
    if (error == ESP_OK && out->pending_frames) {
        present_engine_schedule_service(presenter);
        error = ESP_ERR_TIMEOUT;
    }
    if (error == ESP_OK && receipt.value) {
        present_completion_observer_t *observer = present_completion_find(&presenter->completion, receipt);
        if (!observer || !observer->status.terminal) {
            error = ESP_ERR_INVALID_STATE;
        } else {
            *tracked = observer->status;
            observer->token = 0;
        }
    }
    present_engine_give_gate(presenter);
    return error;
}

esp_err_t present_presenter_control_get_status_snapshot(esp_display_present_engine_t *presenter, esp_display_present_engine_status_t *out, bool *valid)
{
    if (!valid) {
        return ESP_ERR_INVALID_ARG;
    }
    *valid = false;
    if (!presenter || !out) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!present_mutex_take(presenter->gate, UINT32_MAX)) {
        return ESP_ERR_TIMEOUT;
    }
    esp_err_t ret = present_engine_get_status_impl(presenter, out, true);
    *valid = true; /* present_engine_get_status_impl always fills out, including reap failure. */
    present_engine_give_gate(presenter);
    return ret;
}

esp_err_t present_presenter_control_get_status(esp_display_present_engine_t *presenter, esp_display_present_engine_status_t *out)
{
    bool valid;
    return present_presenter_control_get_status_snapshot(presenter, out, &valid);
}

esp_err_t present_presenter_control_stop(esp_display_present_engine_t *presenter, uint32_t timeout)
{
    esp_err_t ret = presenter ? ESP_OK : ESP_ERR_INVALID_ARG;
    if (ret != ESP_OK) {
        return ret;
    }
    uint64_t start = present_now_ms();
    /* Publish closing before joining backend_worker. Private control callers have
     * stopped the producer; task-neutral observation reads this atomically. */
    esp_display_present_engine_state_t state = ESP_DISPLAY_PRESENT_ENGINE_RUNNING;
    (void)atomic_compare_exchange_strong(&presenter->state, &state, ESP_DISPLAY_PRESENT_ENGINE_CLOSING);
    if (state == ESP_DISPLAY_PRESENT_ENGINE_STOPPED) {
        return ESP_OK;
    }
    if (presenter->panel.request_abort) {
        presenter->panel.request_abort(presenter->panel.context);
    }
    present_engine_request_exit(presenter);
    (void)present_event_signal(presenter->changed, false);
    if (presenter->backend_worker.handle &&
            !present_worker_join(presenter->backend_worker.handle, present_engine_remaining(start, timeout))) {
        return ESP_ERR_TIMEOUT;
    }
    if (!present_mutex_take(presenter->gate, present_engine_remaining(start, timeout))) {
        return ESP_ERR_TIMEOUT;
    }
    ret = presenter->state == ESP_DISPLAY_PRESENT_ENGINE_STOPPED ? ESP_OK :
          present_engine_stop_impl(presenter, present_engine_remaining(start, timeout));
    (void)present_event_signal(presenter->changed, false);
    present_engine_give_gate(presenter);
    return ret;
}

esp_err_t present_presenter_control_destroy(esp_display_present_engine_t *presenter)
{
    esp_err_t ret = presenter ? ESP_OK : ESP_ERR_INVALID_ARG;
    if (ret != ESP_OK) {
        return ret;
    }
    if (presenter->state != ESP_DISPLAY_PRESENT_ENGINE_STOPPED) {
        return ESP_ERR_INVALID_STATE;
    }
    (void)present_mutex_take(presenter->gate, UINT32_MAX);
    ret = present_engine_destroy_impl(presenter);
    present_engine_give_gate(presenter);
    if (ret == ESP_OK) {
        present_engine_free(presenter);
    }
    return ret;
}

esp_err_t present_presenter_control_query_frame(esp_display_present_engine_t *presenter, esp_display_present_engine_receipt_t receipt, esp_display_present_frame_status_t *out)
{
    if (!out || !receipt.value) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t error = presenter ? ESP_OK : ESP_ERR_INVALID_ARG;
    if (error != ESP_OK) {
        return error;
    }
    (void)present_mutex_take(presenter->gate, UINT32_MAX);
    error = present_engine_query_observer(presenter, present_completion_find(&presenter->completion, receipt), out, true);
    present_engine_give_gate(presenter);
    return error;
}

esp_err_t present_presenter_control_release(esp_display_present_engine_t *presenter, esp_display_present_engine_receipt_t receipt)
{
    return present_engine_untrack(presenter, receipt, true);
}

esp_err_t present_presenter_control_cancel_tracking(esp_display_present_engine_t *presenter, esp_display_present_engine_receipt_t receipt)
{
    return present_engine_untrack(presenter, receipt, false);
}

#ifdef PRESENT_HOST
void present_presenter_test_gate_lock(esp_display_present_engine_t *presenter)
{
    (void)present_mutex_take(presenter->gate, UINT32_MAX);
}

void present_presenter_test_gate_unlock(esp_display_present_engine_t *presenter)
{
    present_engine_give_gate(presenter);
}
#endif
