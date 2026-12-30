/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Pure-C per-group PAwR arbiter: one payload in flight, bounded queue, 4:2:1 weights
 * with one-step aging after a periodic advertising interval.
 */

#include "esl_ap_arbiter.h"

#include <string.h>
#include <stdint.h>

#ifdef ESL_AP_ARBITER_HOST_TEST
#ifndef BLE_ESL_CMD_PING
#define BLE_ESL_CMD_PING 0
#endif
#ifndef BLE_ESL_BROADCAST_ADDRESS
#define BLE_ESL_BROADCAST_ADDRESS 0xff
#endif
typedef int portMUX_TYPE;
#define portMUX_INITIALIZER_UNLOCKED 0
#define portENTER_CRITICAL(mux) ((void)(mux))
#define portEXIT_CRITICAL(mux) ((void)(mux))
#else
#include "ble_esl_ap.h"
#include "freertos/FreeRTOS.h"
#include "freertos/portmacro.h"
#endif

#ifndef ESL_AP_ARBITER_AGING_MS
#define ESL_AP_ARBITER_AGING_MS BLE_ESL_AP_PAI_MS
#endif

typedef struct {
    esl_ap_arbiter_request_t req;
    uint64_t enqueued_ms;
    bool in_use;
    bool stale;
} esl_ap_arbiter_slot_t;

typedef struct {
    esl_ap_arbiter_slot_t queue[ESL_AP_ARBITER_QUEUE_DEPTH];
    uint8_t count;
    bool has_active;
    esl_ap_arbiter_slot_t active;
    uint64_t active_deadline_ms;
    /* Weighted fair queue deficit counters (recovery:app:health = 4:2:1). */
    int deficit[3];
    /* Next priority class to service in the DRR cycle (0=HEALTH..2=RECOVERY). */
    uint8_t drr_cursor;
} esl_ap_arbiter_group_t;

static esl_ap_arbiter_group_t s_groups[ESL_AP_ARBITER_MAX_GROUPS];
static esl_ap_arbiter_completion_cb_t s_completion_cb;
static esl_ap_arbiter_send_cb_t s_send_cb;
static portMUX_TYPE s_arbiter_lock = portMUX_INITIALIZER_UNLOCKED;
static bool s_inited;
static uint64_t s_now_ms;

#ifdef ESL_AP_ARBITER_HOST_TEST
static uint32_t s_completed_by_prio[3];
static uint32_t s_cancelled_count;
#endif

static const int s_weights[3] = {
    [ESL_AP_ARBITER_PRIO_HEALTH] = 1,
    [ESL_AP_ARBITER_PRIO_APP] = 2,
    [ESL_AP_ARBITER_PRIO_RECOVERY] = 4,
};

static void complete_request(const esl_ap_arbiter_request_t *req,
                             const uint8_t *data, uint8_t len, esp_err_t status)
{
#ifdef ESL_AP_ARBITER_HOST_TEST
    if (status == ESP_OK) {
        if (req->priority <= ESL_AP_ARBITER_PRIO_RECOVERY) {
            s_completed_by_prio[req->priority]++;
        }
    } else if (status == ESP_ERR_INVALID_STATE || status == ESP_ERR_INVALID_RESPONSE) {
        s_cancelled_count++;
    }
#endif
    if (s_completion_cb != NULL) {
        s_completion_cb(req, data, len, status);
    }
}

static esl_ap_arbiter_priority_t effective_priority(const esl_ap_arbiter_slot_t *slot)
{
    if (s_now_ms < slot->enqueued_ms + ESL_AP_ARBITER_AGING_MS) {
        return slot->req.priority;
    }
    /* Always derive from the original class, even after multiple PAIs. */
    return slot->req.priority == ESL_AP_ARBITER_PRIO_HEALTH
           ? ESL_AP_ARBITER_PRIO_APP : ESL_AP_ARBITER_PRIO_RECOVERY;
}

static bool has_queued_app(const esl_ap_arbiter_group_t *g)
{
    for (uint8_t i = 0; i < ESL_AP_ARBITER_QUEUE_DEPTH; i++) {
        const esl_ap_arbiter_slot_t *s = &g->queue[i];
        if (s->in_use && !s->stale && s->req.priority == ESL_AP_ARBITER_PRIO_APP) {
            return true;
        }
    }
    return false;
}

static int find_oldest_at_prio(const esl_ap_arbiter_group_t *g, esl_ap_arbiter_priority_t prio,
                               bool app_waiting)
{
    int best = -1;
    uint64_t best_t = UINT64_MAX;
    for (uint8_t i = 0; i < ESL_AP_ARBITER_QUEUE_DEPTH; i++) {
        const esl_ap_arbiter_slot_t *s = &g->queue[i];
        if (!s->in_use || s->stale) {
            continue;
        }
        /* Aged Health Pings share APP weight but still yield to real APP commands. */
        if (app_waiting && s->req.priority == ESL_AP_ARBITER_PRIO_HEALTH) {
            continue;
        }
        if (effective_priority(s) != prio) {
            continue;
        }
        if (s->enqueued_ms < best_t) {
            best_t = s->enqueued_ms;
            best = (int)i;
        }
    }
    return best;
}

static int select_next_index(esl_ap_arbiter_group_t *g)
{
    const bool app_waiting = has_queued_app(g);
    /* Deficit round-robin: stay on a class until its quantum is consumed,
     * then advance. Quantum equals the class weight (4:2:1). */
    for (int tries = 0; tries < 3; tries++) {
        int p = g->drr_cursor % 3;
        int idx = find_oldest_at_prio(g, (esl_ap_arbiter_priority_t)p, app_waiting);
        if (idx < 0) {
            g->deficit[p] = 0;
            g->drr_cursor = (uint8_t)((p + 1) % 3);
            continue;
        }
        if (g->deficit[p] <= 0) {
            g->deficit[p] += s_weights[p];
        }
        if (g->deficit[p] <= 0) {
            g->drr_cursor = (uint8_t)((p + 1) % 3);
            continue;
        }
        g->deficit[p] -= 1;
        if (g->deficit[p] <= 0) {
            g->drr_cursor = (uint8_t)((p + 1) % 3);
        }
        return idx;
    }

    /* Fallback: highest effective priority, FIFO. */
    for (int p = ESL_AP_ARBITER_PRIO_RECOVERY; p >= ESL_AP_ARBITER_PRIO_HEALTH; p--) {
        int idx = find_oldest_at_prio(g, (esl_ap_arbiter_priority_t)p, app_waiting);
        if (idx >= 0) {
            return idx;
        }
    }
    return -1;
}

/** Caller holds s_arbiter_lock. Returns true if *out_send should be passed to s_send_cb. */
static bool try_schedule_under_lock(uint8_t group_id, esl_ap_arbiter_request_t *out_send)
{
    if (group_id >= ESL_AP_ARBITER_MAX_GROUPS) {
        return false;
    }
    esl_ap_arbiter_group_t *g = &s_groups[group_id];
    if (g->has_active) {
        return false;
    }

    int idx = select_next_index(g);
    if (idx < 0) {
        return false;
    }

    g->active = g->queue[idx];
    g->queue[idx].in_use = false;
    g->count--;
    g->active.stale = false;
    g->active.req.submitted = false;
    g->active.req.batch_id = g->active.req.request_id;
    g->active.req.response_slot = 0;
    uint32_t guard = g->active.req.guard_timeout_ms;
    /* Deadline before has_active so tick cannot observe stale deadline=0. */
    g->active_deadline_ms = s_now_ms + guard;
    g->has_active = true;
    if (out_send != NULL) {
        *out_send = g->active.req;
    }
    return true;
}

static void try_schedule(uint8_t group_id)
{
    esl_ap_arbiter_request_t to_send;
    bool do_send;

    portENTER_CRITICAL(&s_arbiter_lock);
    do_send = try_schedule_under_lock(group_id, &to_send);
    portEXIT_CRITICAL(&s_arbiter_lock);

    if (do_send && s_send_cb != NULL) {
        s_send_cb(&to_send);
    }
}

esp_err_t esl_ap_arbiter_init(esl_ap_arbiter_completion_cb_t completion_cb)
{
    memset(s_groups, 0, sizeof(s_groups));
    s_completion_cb = completion_cb;
    /* Preserve send_cb across host_reset() so production wiring survives re-init. */
    s_inited = true;
    s_now_ms = 0;
#ifdef ESL_AP_ARBITER_HOST_TEST
    memset(s_completed_by_prio, 0, sizeof(s_completed_by_prio));
    s_cancelled_count = 0;
#endif
    return ESP_OK;
}

void esl_ap_arbiter_set_send_cb(esl_ap_arbiter_send_cb_t send_cb)
{
    s_send_cb = send_cb;
}

uint32_t esl_ap_arbiter_next_id(void)
{
    static uint32_t sequence;
    portENTER_CRITICAL(&s_arbiter_lock);
    if (++sequence == 0) {
        ++sequence;
    }
    uint32_t id = sequence;
    portEXIT_CRITICAL(&s_arbiter_lock);
    return id;
}

bool esl_ap_arbiter_mark_submitted(uint8_t group_id, uint32_t request_id, uint64_t now_ms)
{
    if (group_id >= ESL_AP_ARBITER_MAX_GROUPS || !request_id) {
        return false;
    }
    portENTER_CRITICAL(&s_arbiter_lock);
    esl_ap_arbiter_group_t *g = &s_groups[group_id];
    bool match = g->has_active && !g->active.stale && !g->active.req.submitted &&
                 g->active.req.batch_id == request_id;
    if (match) {
        g->active.req.submitted = true;
        if (g->active.req.response_timeout_ms) {
            g->active_deadline_ms = now_ms + g->active.req.response_timeout_ms;
            for (unsigned i = 0; i < ESL_AP_ARBITER_QUEUE_DEPTH; ++i) {
                esl_ap_arbiter_slot_t *s = &g->queue[i];
                if (s->in_use && s->req.batch_id == request_id) {
                    s->req.submitted = true;
                }
            }
        }
    }
    portEXIT_CRITICAL(&s_arbiter_lock);
    return match;
}

/* The first pending member represents the payload. Other members keep their
 * queue slots, so a failed Profile replacement never needs a new allocation.
 * No other payload can be scheduled until the last member retires. */
static bool tracked_ping(const esl_ap_arbiter_request_t *req)
{
    return (req->priority == ESL_AP_ARBITER_PRIO_HEALTH ||
            (req->priority == ESL_AP_ARBITER_PRIO_RECOVERY && req->recovery_generation)) &&
           req->response_timeout_ms && req->command_opcode == BLE_ESL_CMD_PING &&
           req->params_len == 1 && req->params[0] == (uint8_t)req->esl_addr &&
           req->params[0] != BLE_ESL_BROADCAST_ADDRESS;
}

uint8_t esl_ap_arbiter_stage_pings(uint8_t group_id, uint32_t batch_id, uint8_t limit,
                                   esl_ap_arbiter_request_t *out, uint8_t *previous_count)
{
    if (group_id >= ESL_AP_ARBITER_MAX_GROUPS || !batch_id || !out || !previous_count ||
            !limit || limit > ESL_AP_RECOVERY_BATCH_MAX) {
        return 0;
    }
    esl_ap_arbiter_group_t *g = &s_groups[group_id];
    portENTER_CRITICAL(&s_arbiter_lock);
    const esl_ap_arbiter_request_t *first = &g->active.req;
    if (!g->has_active || first->batch_id != batch_id || first->submitted ||
            first->response_slot != 0 || !tracked_ping(first)) {
        portEXIT_CRITICAL(&s_arbiter_lock);
        return 0;
    }
    out[0] = *first;
    uint8_t count = 1;
    uint8_t slots = 1;
    for (unsigned i = 0; i < ESL_AP_ARBITER_QUEUE_DEPTH; ++i) {
        const esl_ap_arbiter_slot_t *s = &g->queue[i];
        if (s->in_use && s->req.batch_id == batch_id) {
            if (s->req.response_slot >= limit) {
                portEXIT_CRITICAL(&s_arbiter_lock);
                return 0;
            }
            out[s->req.response_slot] = s->req;
            slots |= 1u << s->req.response_slot;
            ++count;
        }
    }
    /* An invalidation raced controller acceptance. Never compact a payload
     * with holes: surviving members must keep their original slot numbers. */
    if (slots != (1u << count) - 1u) {
        portEXIT_CRITICAL(&s_arbiter_lock);
        return 0;
    }
    *previous_count = count;
    /* Health batches arrive complete. Only Recovery can extend a payload
     * as additional ACLs finish before the controller's DATA_REQ. */
    while (first->priority == ESL_AP_ARBITER_PRIO_RECOVERY && count < limit) {
        esl_ap_arbiter_slot_t *next = NULL;
        for (unsigned i = 0; i < ESL_AP_ARBITER_QUEUE_DEPTH; ++i) {
            esl_ap_arbiter_slot_t *s = &g->queue[i];
            if (!s->in_use || s->stale || s->req.batch_id || s->req.priority != first->priority ||
                    !tracked_ping(&s->req) ||
                    s->req.boot_id != first->boot_id || (next && next->enqueued_ms <= s->enqueued_ms)) {
                continue;
            }
            bool duplicate = false;
            for (unsigned j = 0; j < count; ++j) {
                duplicate |= out[j].esl_addr == s->req.esl_addr;
            }
            if (!duplicate) {
                next = s;
            }
        }
        if (!next) {
            break;
        }
        next->req.batch_id = batch_id;
        next->req.response_slot = count;
        out[count++] = next->req;
    }
    portEXIT_CRITICAL(&s_arbiter_lock);
    return count;
}

void esl_ap_arbiter_rollback_pings(uint8_t group_id, uint32_t batch_id, uint8_t previous_count)
{
    if (group_id >= ESL_AP_ARBITER_MAX_GROUPS || !batch_id) {
        return;
    }
    portENTER_CRITICAL(&s_arbiter_lock);
    esl_ap_arbiter_group_t *g = &s_groups[group_id];
    for (unsigned i = 0; i < ESL_AP_ARBITER_QUEUE_DEPTH; ++i) {
        esl_ap_arbiter_slot_t *s = &g->queue[i];
        if (s->in_use && !s->req.submitted && s->req.batch_id == batch_id &&
                s->req.response_slot >= previous_count) {
            s->req.batch_id = 0;
            s->req.response_slot = 0;
        }
    }
    portEXIT_CRITICAL(&s_arbiter_lock);
}

/* Caller holds the lock. Promotion preserves the original response slot, ID
 * and deadline; losing a member never grants another response window. */
static void retire_active(esl_ap_arbiter_group_t *g)
{
    for (unsigned i = 0; i < ESL_AP_ARBITER_QUEUE_DEPTH; ++i) {
        esl_ap_arbiter_slot_t *s = &g->queue[i];
        if (s->in_use && s->req.batch_id && s->req.batch_id == g->active.req.batch_id) {
            g->active = *s;
            s->in_use = false;
            --g->count;
            return;
        }
    }
    g->has_active = false;
    memset(&g->active, 0, sizeof(g->active));
}

static esl_ap_arbiter_slot_t *active_member(esl_ap_arbiter_group_t *g, uint16_t addr)
{
    if (!g->has_active) {
        return NULL;
    }
    if (g->active.req.esl_addr == addr) {
        return &g->active;
    }
    for (unsigned i = 0; i < ESL_AP_ARBITER_QUEUE_DEPTH; ++i) {
        esl_ap_arbiter_slot_t *s = &g->queue[i];
        if (s->in_use && s->req.batch_id && s->req.batch_id == g->active.req.batch_id &&
                s->req.esl_addr == addr) {
            return s;
        }
    }
    return NULL;
}

bool esl_ap_arbiter_find_response(uint8_t group_id, uint16_t esl_addr, uint32_t batch_id,
                                  uint8_t response_slot, esl_ap_arbiter_request_t *out)
{
    if (group_id >= ESL_AP_ARBITER_MAX_GROUPS || !out) {
        return false;
    }
    portENTER_CRITICAL(&s_arbiter_lock);
    esl_ap_arbiter_slot_t *s = active_member(&s_groups[group_id], esl_addr);
    bool match = s && !s->stale && (!batch_id || s->req.batch_id == batch_id);
    if (match && s->req.response_timeout_ms) {
        /* Timed PAwR responses must match both the submitted ID and slot. */
        match = batch_id && s->req.response_slot == response_slot;
    }
    if (match) {
        *out = s->req;
    }
    portEXIT_CRITICAL(&s_arbiter_lock);
    return match;
}

static bool same_health_ping(const esl_ap_arbiter_slot_t *slot, const esl_ap_arbiter_request_t *req)
{
    return !slot->stale && slot->req.priority == ESL_AP_ARBITER_PRIO_HEALTH &&
           slot->req.esl_addr == req->esl_addr && slot->req.record_generation == req->record_generation;
}

esp_err_t esl_ap_arbiter_submit(const esl_ap_arbiter_request_t *request)
{
    if (!s_inited || request == NULL || !request->guard_timeout_ms) {
        return ESP_ERR_INVALID_ARG;
    }
    if (request->group_id >= ESL_AP_ARBITER_MAX_GROUPS) {
        return ESP_ERR_INVALID_ARG;
    }
    if (request->params_len > BLE_ESL_TLV_MAX_SIZE) {
        return ESP_ERR_INVALID_ARG;
    }
    if (request->priority > ESL_AP_ARBITER_PRIO_RECOVERY) {
        return ESP_ERR_INVALID_ARG;
    }

    esl_ap_arbiter_request_t to_send;
    bool do_send = false;
    esp_err_t ret = ESP_OK;

    portENTER_CRITICAL(&s_arbiter_lock);
    esl_ap_arbiter_group_t *g = &s_groups[request->group_id];
    if (request->priority == ESL_AP_ARBITER_PRIO_HEALTH) {
        if (g->has_active && same_health_ping(&g->active, request)) {
            ret = ESP_ERR_INVALID_STATE;
        }
        for (uint8_t i = 0; i < ESL_AP_ARBITER_QUEUE_DEPTH; i++) {
            if (g->queue[i].in_use && same_health_ping(&g->queue[i], request)) {
                ret = ESP_ERR_INVALID_STATE;
                break;
            }
        }
    }
    if (ret != ESP_OK) {
        portEXIT_CRITICAL(&s_arbiter_lock);
        return ret;
    }
    if (g->count >= ESL_AP_ARBITER_QUEUE_DEPTH) {
        ret = ESP_ERR_NO_MEM; /* busy / queue full */
    } else {
        int free_idx = -1;
        for (uint8_t i = 0; i < ESL_AP_ARBITER_QUEUE_DEPTH; i++) {
            if (!g->queue[i].in_use) {
                free_idx = (int)i;
                break;
            }
        }
        if (free_idx < 0) {
            ret = ESP_ERR_NO_MEM;
        } else {
            esl_ap_arbiter_slot_t *s = &g->queue[free_idx];
            memset(s, 0, sizeof(*s));
            s->req = *request;
            s->req.batch_id = 0;
            s->req.response_slot = 0;
            s->req.submitted = false;
            s->enqueued_ms = s_now_ms;
            s->in_use = true;
            s->stale = false;
            g->count++;
            do_send = try_schedule_under_lock(request->group_id, &to_send);
        }
    }
    portEXIT_CRITICAL(&s_arbiter_lock);

    if (ret != ESP_OK) {
        return ret;
    }
    if (do_send && s_send_cb != NULL) {
        s_send_cb(&to_send);
    }
    return ESP_OK;
}

esp_err_t esl_ap_arbiter_submit_health_batch(const esl_ap_arbiter_request_t *requests, uint8_t count)
{
    if (!s_inited || !requests || !count || count > ESL_AP_RECOVERY_BATCH_MAX ||
            count > ESL_AP_ARBITER_QUEUE_DEPTH || requests[0].group_id >= ESL_AP_ARBITER_MAX_GROUPS) {
        return ESP_ERR_INVALID_ARG;
    }
    uint8_t group = requests[0].group_id;
    for (unsigned i = 0; i < count; ++i) {
        const esl_ap_arbiter_request_t *r = &requests[i];
        if (!r->request_id || r->group_id != group || (r->esl_addr >> 8) != group ||
                r->boot_id != requests[0].boot_id || r->priority != ESL_AP_ARBITER_PRIO_HEALTH ||
                !r->guard_timeout_ms || !tracked_ping(r)) {
            return ESP_ERR_INVALID_ARG;
        }
        for (unsigned j = 0; j < i; ++j) {
            if (r->esl_addr == requests[j].esl_addr || r->request_id == requests[j].request_id) {
                return ESP_ERR_INVALID_ARG;
            }
        }
    }

    esl_ap_arbiter_request_t leader;
    esl_ap_arbiter_group_t *g = &s_groups[group];
    portENTER_CRITICAL(&s_arbiter_lock);
    if (g->has_active || g->count) {
        portEXIT_CRITICAL(&s_arbiter_lock);
        return ESP_ERR_INVALID_STATE;
    }
    /* Same age and priority: the scheduler selects index 0 first. Reserve
     * every sibling before releasing the lock or calling the transport. */
    for (unsigned i = 0; i < count; ++i) {
        g->queue[i] = (esl_ap_arbiter_slot_t) {
            .req = requests[i], .in_use = true, .enqueued_ms = s_now_ms,
        };
        g->queue[i].req.batch_id = requests[0].request_id;
        g->queue[i].req.response_slot = i;
        g->queue[i].req.submitted = false;
    }
    g->count = count;
    bool send = try_schedule_under_lock(group, &leader);
    portEXIT_CRITICAL(&s_arbiter_lock);
    if (send && s_send_cb) {
        s_send_cb(&leader);
    }
    return ESP_OK;
}

void esl_ap_arbiter_cancel_recovery(uint8_t group_id, uint32_t request_id)
{
    if (!s_inited || group_id >= ESL_AP_ARBITER_MAX_GROUPS || !request_id) {
        return;
    }

    esl_ap_arbiter_request_t cancelled;
    bool found = false;
    portENTER_CRITICAL(&s_arbiter_lock);
    esl_ap_arbiter_group_t *g = &s_groups[group_id];
    if (g->has_active && g->active.req.priority == ESL_AP_ARBITER_PRIO_RECOVERY &&
            g->active.req.request_id == request_id) {
        cancelled = g->active.req;
        retire_active(g);
        found = true;
    } else {
        for (uint8_t i = 0; i < ESL_AP_ARBITER_QUEUE_DEPTH; ++i) {
            esl_ap_arbiter_slot_t *s = &g->queue[i];
            if (s->in_use && s->req.priority == ESL_AP_ARBITER_PRIO_RECOVERY &&
                    s->req.request_id == request_id) {
                cancelled = s->req;
                s->in_use = false;
                --g->count;
                found = true;
                break;
            }
        }
    }
    portEXIT_CRITICAL(&s_arbiter_lock);
    /* Let the next tick dispatch after the caller has retired all stale slots. */
    if (found) {
        complete_request(&cancelled, NULL, 0, ESP_ERR_INVALID_STATE);
    }
}

esp_err_t esl_ap_arbiter_invalidate_generation(uint8_t group_id, uint16_t esl_addr,
                                               uint32_t before_generation)
{
    if (!s_inited || group_id >= ESL_AP_ARBITER_MAX_GROUPS) {
        return ESP_ERR_INVALID_ARG;
    }

    esl_ap_arbiter_request_t cancelled[ESL_AP_ARBITER_QUEUE_DEPTH + 1];
    uint8_t cancelled_n = 0;

    portENTER_CRITICAL(&s_arbiter_lock);
    esl_ap_arbiter_group_t *g = &s_groups[group_id];

    for (uint8_t i = 0; i < ESL_AP_ARBITER_QUEUE_DEPTH; i++) {
        esl_ap_arbiter_slot_t *s = &g->queue[i];
        if (!s->in_use) {
            continue;
        }
        if (s->req.esl_addr != esl_addr) {
            continue;
        }
        if (s->req.recovery_generation >= before_generation) {
            continue;
        }
        if (cancelled_n < ESL_AP_ARBITER_QUEUE_DEPTH) {
            cancelled[cancelled_n++] = s->req;
        }
        s->in_use = false;
        g->count--;
    }

    if (g->has_active &&
            g->active.req.esl_addr == esl_addr &&
            g->active.req.recovery_generation < before_generation) {
        if (g->active.req.priority == ESL_AP_ARBITER_PRIO_APP) {
            /* Never preempt an app command already in flight. */
            g->active.stale = true;
        } else {
            /* An old Health/Recovery Ping would block the post-PAST Ping
             * for up to three intervals. Dispatch the next job on tick. */
            cancelled[cancelled_n++] = g->active.req;
            retire_active(g);
        }
    }
    portEXIT_CRITICAL(&s_arbiter_lock);

    for (uint8_t i = 0; i < cancelled_n; i++) {
        complete_request(&cancelled[i], NULL, 0, ESP_ERR_INVALID_STATE);
    }

    return ESP_OK;
}

bool esl_ap_arbiter_group_busy(uint8_t group_id, esl_ap_arbiter_priority_t *out_active_priority)
{
    if (group_id >= ESL_AP_ARBITER_MAX_GROUPS) {
        return false;
    }
    bool busy = false;
    esl_ap_arbiter_priority_t prio = ESL_AP_ARBITER_PRIO_HEALTH;

    portENTER_CRITICAL(&s_arbiter_lock);
    esl_ap_arbiter_group_t *g = &s_groups[group_id];
    if (g->has_active) {
        busy = true;
        prio = g->active.req.priority;
    }
    portEXIT_CRITICAL(&s_arbiter_lock);

    if (busy && out_active_priority != NULL) {
        *out_active_priority = prio;
    }
    return busy;
}

esp_err_t esl_ap_arbiter_complete(uint8_t group_id, uint16_t esl_addr,
                                  uint8_t command_opcode, uint32_t request_id,
                                  esp_err_t status)
{
    if (!s_inited || group_id >= ESL_AP_ARBITER_MAX_GROUPS) {
        return ESP_ERR_INVALID_ARG;
    }

    esl_ap_arbiter_request_t req_copy;
    bool was_stale = false;
    esp_err_t ret = ESP_OK;

    portENTER_CRITICAL(&s_arbiter_lock);
    esl_ap_arbiter_group_t *g = &s_groups[group_id];
    esl_ap_arbiter_slot_t *member = active_member(g, esl_addr);
    if (!member) {
        ret = g->has_active ? ESP_ERR_INVALID_RESPONSE : ESP_ERR_INVALID_STATE;
    } else if (member->req.command_opcode != command_opcode || member->req.request_id != request_id) {
        ret = ESP_ERR_INVALID_RESPONSE;
    } else {
        req_copy = member->req;
        was_stale = member->stale;
        if (member == &g->active) {
            retire_active(g);
        } else {
            member->in_use = false;
            --g->count;
        }
    }
    portEXIT_CRITICAL(&s_arbiter_lock);

    if (ret != ESP_OK) {
        return ret;
    }

    if (was_stale) {
        complete_request(&req_copy, NULL, 0, ESP_ERR_INVALID_STATE);
    } else {
        complete_request(&req_copy, NULL, 0, status);
    }
    /* A local send failure can complete synchronously inside s_send_cb.
     * Let the tick dispatch the next payload rather than recursively draining
     * a full queue on the AP task stack. */
    if (req_copy.submitted || status == ESP_OK) {
        try_schedule(group_id);
    }
    return ESP_OK;
}

esp_err_t esl_ap_arbiter_on_response(uint8_t group_id, uint16_t esl_addr,
                                     uint8_t command_opcode, uint32_t request_id,
                                     const uint8_t *data, uint8_t len)
{
    (void)data;
    (void)len;
    return esl_ap_arbiter_complete(group_id, esl_addr, command_opcode, request_id, ESP_OK);
}

bool esl_ap_arbiter_peek_active(uint8_t group_id, esl_ap_arbiter_request_t *out)
{
    if (!s_inited || group_id >= ESL_AP_ARBITER_MAX_GROUPS) {
        return false;
    }
    bool has = false;

    portENTER_CRITICAL(&s_arbiter_lock);
    esl_ap_arbiter_group_t *g = &s_groups[group_id];
    if (g->has_active) {
        has = true;
        if (out != NULL) {
            *out = g->active.req;
        }
    }
    portEXIT_CRITICAL(&s_arbiter_lock);
    return has;
}

void esl_ap_arbiter_tick(uint64_t now_ms)
{
    if (!s_inited) {
        return;
    }

    for (uint8_t g = 0; g < ESL_AP_ARBITER_MAX_GROUPS; g++) {
        bool timed_out = false;
        bool idle = false;
        esl_ap_arbiter_request_t to_send;
        bool do_send = false;

        portENTER_CRITICAL(&s_arbiter_lock);
        s_now_ms = now_ms;
        esl_ap_arbiter_group_t *grp = &s_groups[g];
        if (grp->has_active && s_now_ms >= grp->active_deadline_ms) {
            timed_out = true;
        } else if (!grp->has_active) {
            idle = true;
            do_send = try_schedule_under_lock(g, &to_send);
        }
        portEXIT_CRITICAL(&s_arbiter_lock);

        if (timed_out) {
            /* Re-check under finish_active lock so a concurrent complete cannot
             * leave a freshly scheduled request timed out by a stale deadline. */
            esl_ap_arbiter_group_t *grp2 = &s_groups[g];
            esl_ap_arbiter_request_t expired[ESL_AP_RECOVERY_BATCH_MAX];
            bool was_stale = false;
            unsigned expired_count = 0;

            portENTER_CRITICAL(&s_arbiter_lock);
            if (grp2->has_active && s_now_ms >= grp2->active_deadline_ms) {
                was_stale = grp2->active.stale;
                do {
                    expired[expired_count++] = grp2->active.req;
                    retire_active(grp2);
                } while (grp2->has_active && expired_count < ESL_AP_RECOVERY_BATCH_MAX);
            }
            portEXIT_CRITICAL(&s_arbiter_lock);

            if (expired_count) {
                for (unsigned i = 0; i < expired_count; ++i) {
                    complete_request(&expired[i], NULL, 0, was_stale ? ESP_ERR_INVALID_STATE : ESP_ERR_TIMEOUT);
                }
                try_schedule(g);
            }
        } else if (idle && do_send && s_send_cb != NULL) {
            s_send_cb(&to_send);
        }
    }
}

#ifdef ESL_AP_ARBITER_HOST_TEST
void esl_ap_arbiter_host_reset(void)
{
    (void)esl_ap_arbiter_init(s_completion_cb);
}

uint32_t esl_ap_arbiter_host_queue_depth(uint8_t group_id)
{
    if (group_id >= ESL_AP_ARBITER_MAX_GROUPS) {
        return 0;
    }
    uint32_t count;
    portENTER_CRITICAL(&s_arbiter_lock);
    count = s_groups[group_id].count;
    portEXIT_CRITICAL(&s_arbiter_lock);
    return count;
}

bool esl_ap_arbiter_host_has_active(uint8_t group_id)
{
    if (group_id >= ESL_AP_ARBITER_MAX_GROUPS) {
        return false;
    }
    bool has;
    portENTER_CRITICAL(&s_arbiter_lock);
    has = s_groups[group_id].has_active;
    portEXIT_CRITICAL(&s_arbiter_lock);
    return has;
}

esl_ap_arbiter_priority_t esl_ap_arbiter_host_active_priority(uint8_t group_id)
{
    esl_ap_arbiter_priority_t prio = ESL_AP_ARBITER_PRIO_HEALTH;
    if (group_id >= ESL_AP_ARBITER_MAX_GROUPS) {
        return prio;
    }
    portENTER_CRITICAL(&s_arbiter_lock);
    if (s_groups[group_id].has_active) {
        prio = s_groups[group_id].active.req.priority;
    }
    portEXIT_CRITICAL(&s_arbiter_lock);
    return prio;
}

uint32_t esl_ap_arbiter_host_completed_count(esl_ap_arbiter_priority_t prio)
{
    if (prio > ESL_AP_ARBITER_PRIO_RECOVERY) {
        return 0;
    }
    return s_completed_by_prio[prio];
}

uint32_t esl_ap_arbiter_host_cancelled_count(void)
{
    return s_cancelled_count;
}
#endif
