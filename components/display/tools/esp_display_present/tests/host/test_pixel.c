/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 * SPDX-License-Identifier: Apache-2.0
 */
#include "pixel/present_pixel_ops.h"
#include "pixel/present_copy_queue.h"
#include "platform/present_limits.h"
#include "platform/present_os.h"
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

static _Atomic unsigned priority_set_calls;
static _Atomic unsigned priority_set_value;
static _Thread_local unsigned simulated_priority;
static pthread_mutex_t priority_gate_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t priority_gate_changed = PTHREAD_COND_INITIALIZER;
static bool priority_gate_blocked, priority_gate_entered;
void __real_present_task_set_priority(unsigned priority);
unsigned __wrap_present_task_priority(void)
{
    return simulated_priority;
}
void __wrap_present_task_set_priority(unsigned priority)
{
    atomic_store(&priority_set_value, priority);
    atomic_fetch_add(&priority_set_calls, 1);
    pthread_mutex_lock(&priority_gate_lock);
    if (priority_gate_blocked) {
        priority_gate_entered = true;
        pthread_cond_signal(&priority_gate_changed);
        while (priority_gate_blocked) {
            pthread_cond_wait(&priority_gate_changed, &priority_gate_lock);
        }
    }
    pthread_mutex_unlock(&priority_gate_lock);
    __real_present_task_set_priority(priority);
}

static pthread_mutex_t signal_gate_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t signal_gate_changed = PTHREAD_COND_INITIALIZER;
static bool signal_gate_armed, signal_gate_entered, signal_gate_leave;
static pthread_t signal_gate_target;
bool __real_present_event_signal(present_os_event_t *event, bool from_isr);
bool __wrap_present_event_signal(present_os_event_t *event, bool from_isr)
{
    pthread_mutex_lock(&signal_gate_lock);
    if (signal_gate_armed && pthread_equal(pthread_self(), signal_gate_target)) {
        signal_gate_armed = false;
        signal_gate_entered = true;
        pthread_cond_broadcast(&signal_gate_changed);
        while (!signal_gate_leave) {
            pthread_cond_wait(&signal_gate_changed, &signal_gate_lock);
        }
    }
    pthread_mutex_unlock(&signal_gate_lock);
    return __real_present_event_signal(event, from_isr);
}

typedef struct {
    present_copy_queue_t *queue;
    esp_display_present_copy_request_t request;
    present_copy_handle_t handle;
} priority_submit_t;

static void *priority_submit(void *user)
{
    priority_submit_t *submit = user;
    simulated_priority = 6;
    assert(present_copy_queue_submit(submit->queue, &submit->request, &submit->handle) == ESP_OK);
    return NULL;
}

/* The first accepted asynchronous submitter, not create() or an invalid
 * request, determines the worker's scheduling priority. Later producers must
 * not silently change it during a handoff. */
static void async_worker_priority(void)
{
    uint8_t src[2] = {1, 2}, dst[2] = {0};
    present_copy_queue_config_t cfg = {.max_jobs = 1};
    priority_submit_t submit = {.request = {
            .src = {src, sizeof(src), {1, 1, 2, ESP_DISPLAY_PRESENT_FORMAT_RGB565, ESP_DISPLAY_PRESENT_ORDER_NATIVE}},
            .dst = {dst, sizeof(dst), {1, 1, 2, ESP_DISPLAY_PRESENT_FORMAT_RGB565, ESP_DISPLAY_PRESENT_ORDER_NATIVE}},
            .src_area = {0, 0, 1, 1},
        }
    };
    atomic_store(&priority_set_calls, 0);
    assert(present_copy_queue_create(&cfg, &submit.queue) == ESP_OK);
    esp_display_present_copy_request_t invalid = submit.request;
    invalid.src.pixels = NULL;
    assert(present_copy_queue_submit(submit.queue, &invalid, &submit.handle) == ESP_ERR_INVALID_ARG);
    assert(atomic_load(&priority_set_calls) == 0);

    pthread_t producer;
    assert(pthread_create(&producer, NULL, priority_submit, &submit) == 0);
    assert(pthread_join(producer, NULL) == 0);
    esp_err_t result = ESP_FAIL;
    while (present_copy_queue_take(submit.queue, submit.handle, &result) == ESP_ERR_TIMEOUT) {
        present_pause();
    }
    assert(atomic_load(&priority_set_calls) == 1);
    assert(atomic_load(&priority_set_value) == 6);
    assert(result == ESP_OK && memcmp(src, dst, sizeof(src)) == 0);
    assert(present_copy_queue_submit(submit.queue, &submit.request, &submit.handle) == ESP_OK);
    while (present_copy_queue_take(submit.queue, submit.handle, &result) == ESP_ERR_TIMEOUT) {
        present_pause();
    }
    assert(result == ESP_OK);
    assert(atomic_load(&priority_set_calls) == 1);
    assert(present_copy_queue_stop(submit.queue, UINT32_MAX) == ESP_OK);
    assert(present_copy_queue_destroy(submit.queue) == ESP_OK);
}

/* stop must keep the worker and buffers alive while its first scheduling
 * adjustment is in progress, and must be retryable after the worker finishes. */
static void stop_during_priority_setup(void)
{
    uint8_t src[2] = {0x12, 0x34}, dst[2] = {0};
    present_copy_queue_config_t cfg = {.max_jobs = 1};
    esp_display_present_copy_request_t request = {
        .src = {src, sizeof(src), {1, 1, 2, ESP_DISPLAY_PRESENT_FORMAT_RGB565, ESP_DISPLAY_PRESENT_ORDER_NATIVE}},
        .dst = {dst, sizeof(dst), {1, 1, 2, ESP_DISPLAY_PRESENT_FORMAT_RGB565, ESP_DISPLAY_PRESENT_ORDER_NATIVE}},
        .src_area = {0, 0, 1, 1},
    };
    present_copy_queue_t *queue;
    assert(present_copy_queue_create(&cfg, &queue) == ESP_OK);
    pthread_mutex_lock(&priority_gate_lock);
    priority_gate_entered = false;
    priority_gate_blocked = true;
    pthread_mutex_unlock(&priority_gate_lock);
    simulated_priority = 4;
    present_copy_handle_t handle;
    assert(present_copy_queue_submit(queue, &request, &handle) == ESP_OK);
    pthread_mutex_lock(&priority_gate_lock);
    while (!priority_gate_entered) {
        pthread_cond_wait(&priority_gate_changed, &priority_gate_lock);
    }
    pthread_mutex_unlock(&priority_gate_lock);
    assert(present_copy_queue_stop(queue, 0) == ESP_ERR_TIMEOUT);
    assert(present_copy_queue_destroy(queue) == ESP_ERR_INVALID_STATE);
    pthread_mutex_lock(&priority_gate_lock);
    priority_gate_blocked = false;
    pthread_cond_signal(&priority_gate_changed);
    pthread_mutex_unlock(&priority_gate_lock);
    assert(present_copy_queue_stop(queue, UINT32_MAX) == ESP_OK);
    esp_err_t result = ESP_FAIL;
    assert(present_copy_queue_take(queue, handle, &result) == ESP_OK);
    assert(result == ESP_OK && memcmp(src, dst, sizeof(src)) == 0);
    assert(present_copy_queue_destroy(queue) == ESP_OK);
}

static void pixels_and_padding(bool asynchronous)
{
    /* Independently enumerated expected clockwise rotations of 3 x 2. */
    const uint8_t expected[4][6] = {
        {11, 12, 13, 21, 22, 23}, {21, 11, 22, 12, 23, 13},
        {23, 22, 21, 13, 12, 11}, {13, 23, 12, 22, 11, 21},
    };
    present_copy_queue_t *q = NULL;
    if (asynchronous) {
        present_copy_queue_config_t config = {.max_jobs = 1};
        assert(present_copy_queue_create(&config, &q) == ESP_OK);
    }
    for (int format = ESP_DISPLAY_PRESENT_FORMAT_RGB565; format <= ESP_DISPLAY_PRESENT_FORMAT_RGB888; ++format) {
        size_t bpp = format == ESP_DISPLAY_PRESENT_FORMAT_RGB565 ? 2 : 3;
        for (int swap = 0; swap <= (format == ESP_DISPLAY_PRESENT_FORMAT_RGB565); ++swap) {
            for (int rot = ESP_DISPLAY_PRESENT_ENGINE_ROTATE_0; rot <= ESP_DISPLAY_PRESENT_ENGINE_ROTATE_270; ++rot) {
                uint8_t src[128], snapshot[128], dst[160], reference[160];
                memset(src, 0xA5, sizeof(src));
                memset(dst, 0xCD, sizeof(dst));
                memset(reference, 0xCD, sizeof(reference));
                for (size_t y = 0; y < 2; ++y) {
                    for (size_t x = 0; x < 3; ++x) {
                        size_t at = (y + 1) * 6 * bpp + (x + 1) * bpp;
                        src[at] = (uint8_t)(11 + y * 10 + x);
                        src[at + 1] = 0x71;
                        if (bpp == 3) {
                            src[at + 2] = 0x93;
                        }
                    }
                }
                memcpy(snapshot, src, sizeof(src));
                uint32_t w = (rot % 2) ? 2 : 3, h = (rot % 2) ? 3 : 2;
                for (uint32_t y = 0; y < h; ++y) {
                    for (uint32_t x = 0; x < w; ++x) {
                        size_t at = (y + 2) * 8 * bpp + (x + 1) * bpp;
                        reference[at] = swap ? 0x71 : expected[rot][y * w + x];
                        reference[at + 1] = swap ? expected[rot][y * w + x] : 0x71;
                        if (bpp == 3) {
                            reference[at + 2] = 0x93;
                        }
                    }
                }
                esp_display_present_copy_request_t r = {
                    .src = { src, sizeof(src), { 5, 4, 6 * bpp, format, ESP_DISPLAY_PRESENT_ORDER_NATIVE } },
                    .dst = { dst, sizeof(dst), { 6, 6, 8 * bpp, format, swap } },
                    .src_area = { 1, 1, 3, 2 }, .dst_x = 1, .dst_y = 2,
                    .rotation = rot,
                };
                if (asynchronous) {
                    present_copy_handle_t handle;
                    esp_err_t result = ESP_FAIL;
                    assert(present_copy_queue_submit(q, &r, &handle) == ESP_OK);
                    while (present_copy_queue_take(q, handle, &result) == ESP_ERR_TIMEOUT) {
                        present_pause();
                    }
                    assert(result == ESP_OK);
                } else {
                    assert(esp_display_present_pixel_execute_cpu(&r) == ESP_OK);
                }
                assert(memcmp(src, snapshot, sizeof(src)) == 0);
                assert(memcmp(dst, reference, sizeof(dst)) == 0);
            }
        }
    }
    if (asynchronous) {
        assert(present_copy_queue_stop(q, UINT32_MAX) == ESP_OK);
        assert(present_copy_queue_destroy(q) == ESP_OK);
    }
}

static void validation_and_in_place(void)
{
    uint8_t src[32] = {0}, dst[32];
    memset(dst, 0xB6, sizeof(dst));
    esp_display_present_copy_request_t valid = {
        .src = { src, sizeof(src), { 2, 2, 4, ESP_DISPLAY_PRESENT_FORMAT_RGB565, ESP_DISPLAY_PRESENT_ORDER_NATIVE } },
        .dst = { dst, sizeof(dst), { 2, 2, 4, ESP_DISPLAY_PRESENT_FORMAT_RGB565, ESP_DISPLAY_PRESENT_ORDER_NATIVE } },
        .src_area = { 0, 0, 2, 2 },
    };
    for (int variant = 0; variant < 10; ++variant) {
        esp_display_present_copy_request_t r = valid;
        switch (variant) {
        case 0:
            r.src.layout.stride_bytes = 5;
            break;
        case 1:
            r.dst.layout.stride_bytes = 5;
            break;
        case 2:
            r.src.capacity_bytes = 7;
            break;
        case 3:
            r.dst.capacity_bytes = 7;
            break;
        case 4:
            r.dst.pixels = src + 2;
            break;
        case 5:
            r.src_area.x = UINT16_MAX;
            break;
        case 6:
            r.dst_x = UINT32_MAX;
            break;
        case 7:
            r.src.layout.stride_bytes = SIZE_MAX - 1;
            r.src.layout.height = 3;
            break;
        case 8:
            r.rotation = (esp_display_present_engine_rotation_t)99;
            break;
        case 9:
            r.src.layout.format = (esp_display_present_engine_pixel_format_t)99;
            break;
        }
        assert(esp_display_present_pixel_execute_cpu(&r) == ESP_ERR_INVALID_ARG);
        for (size_t i = 0; i < sizeof(dst); ++i) {
            assert(dst[i] == 0xB6);
        }
    }

    uint8_t buf[8] = { 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88 };
    esp_display_present_copy_request_t r = {
        .src = { buf, sizeof(buf), { 2, 2, 4, ESP_DISPLAY_PRESENT_FORMAT_RGB565, ESP_DISPLAY_PRESENT_ORDER_NATIVE } },
        .dst = { buf, sizeof(buf), { 2, 2, 4, ESP_DISPLAY_PRESENT_FORMAT_RGB565, ESP_DISPLAY_PRESENT_ORDER_SWAPPED } },
        .src_area = { 0, 0, 2, 2 },
        .dst_x = 0, .dst_y = 0, .rotation = ESP_DISPLAY_PRESENT_ENGINE_ROTATE_0,
    };
    assert(esp_display_present_pixel_execute_cpu(&r) == ESP_OK);
    const uint8_t expected[8] = { 0x22, 0x11, 0x44, 0x33, 0x66, 0x55, 0x88, 0x77 };
    assert(memcmp(buf, expected, sizeof(buf)) == 0);

    /* In-place with rotation must be rejected. */
    r.rotation = ESP_DISPLAY_PRESENT_ENGINE_ROTATE_180;
    assert(esp_display_present_pixel_execute_cpu(&r) == ESP_ERR_INVALID_ARG);
}

typedef struct {
    pthread_mutex_t lock;
    pthread_cond_t changed;
    bool entered, leave;
    unsigned calls;
} executor_gate_t;

static esp_err_t delayed_executor(void *user, const esp_display_present_copy_request_t *r)
{
    executor_gate_t *gate = user;
    pthread_mutex_lock(&gate->lock);
    gate->calls++;
    gate->entered = true;
    pthread_cond_broadcast(&gate->changed);
    while (!gate->leave) {
        pthread_cond_wait(&gate->changed, &gate->lock);
    }
    pthread_mutex_unlock(&gate->lock);
    /* Test executor intentionally supports only these two-byte requests. */
    memcpy(r->dst.pixels, r->src.pixels, 2);
    return ESP_OK;
}

static void count_external_work(void *user)
{
    atomic_fetch_add((_Atomic unsigned *)user, 1);
}

typedef struct {
    present_copy_queue_t *queue;
    _Atomic bool stop;
} external_runner_t;

static void *external_runner_loop(void *user)
{
    external_runner_t *runner = user;
    while (!atomic_load(&runner->stop)) {
        if (!present_copy_queue_run_one(runner->queue)) {
            present_pause();
        }
    }
    while (present_copy_queue_run_one(runner->queue)) {
    }
    return NULL;
}

static void wait_finish_interleaving(bool external)
{
    uint8_t src[2] = {0x34, 0x12}, dst[2] = {0};
    present_copy_queue_t *queue;
    external_runner_t runner = {0};
    _Atomic unsigned wakes = 0;
    present_copy_queue_config_t cfg = {
        .max_jobs = 1,
        .external_worker = external,
        .on_work = external ? count_external_work : NULL,
        .work_user = &wakes,
    };
    assert(present_copy_queue_create(&cfg, &queue) == ESP_OK);
    runner.queue = queue;
    pthread_t consumer;
    if (external) {
        assert(pthread_create(&consumer, NULL, external_runner_loop, &runner) == 0);
    }
    esp_display_present_copy_request_t req = {
        .src = {src, sizeof(src), {1, 1, 2, ESP_DISPLAY_PRESENT_FORMAT_RGB565, ESP_DISPLAY_PRESENT_ORDER_NATIVE}},
        .dst = {dst, sizeof(dst), {1, 1, 2, ESP_DISPLAY_PRESENT_FORMAT_RGB565, ESP_DISPLAY_PRESENT_ORDER_NATIVE}},
        .src_area = {0, 0, 1, 1},
    };
    for (unsigned i = 0; i < 400; ++i) {
        dst[0] = 0;
        dst[1] = 0;
        present_copy_handle_t handle;
        esp_err_t result = ESP_FAIL;
        assert(present_copy_queue_submit(queue, &req, &handle) == ESP_OK);
        while (present_copy_queue_take(queue, handle, &result) == ESP_ERR_TIMEOUT) {
            present_pause();
        }
        assert(result == ESP_OK);
        assert(memcmp(src, dst, sizeof(src)) == 0);
    }
    if (external) {
        atomic_store(&runner.stop, true);
        assert(pthread_join(consumer, NULL) == 0);
    }
    assert(present_copy_queue_stop(queue, 2000) == ESP_OK);
    assert(present_copy_queue_destroy(queue) == ESP_OK);
}

static void *run_external_copy_maybe(void *user)
{
    (void)present_copy_queue_run_one(user);
    return NULL;
}

static void stop_finish_interleaving(void)
{
    uint8_t src[2] = {0x56, 0x78}, dst[2] = {0};
    esp_display_present_copy_request_t req = {
        .src = {src, sizeof(src), {1, 1, 2, ESP_DISPLAY_PRESENT_FORMAT_RGB565, ESP_DISPLAY_PRESENT_ORDER_NATIVE}},
        .dst = {dst, sizeof(dst), {1, 1, 2, ESP_DISPLAY_PRESENT_FORMAT_RGB565, ESP_DISPLAY_PRESENT_ORDER_NATIVE}},
        .src_area = {0, 0, 1, 1},
    };
    for (unsigned i = 0; i < 200; ++i) {
        _Atomic unsigned wakes = 0;
        present_copy_queue_t *queue;
        present_copy_queue_config_t cfg = {
            .max_jobs = 1, .external_worker = true,
            .on_work = count_external_work, .work_user = &wakes,
        };
        assert(present_copy_queue_create(&cfg, &queue) == ESP_OK);
        present_copy_handle_t handle;
        assert(present_copy_queue_submit(queue, &req, &handle) == ESP_OK);
        pthread_t consumer;
        assert(pthread_create(&consumer, NULL, run_external_copy_maybe, queue) == 0);
        assert(present_copy_queue_stop(queue, 2000) == ESP_OK);
        assert(pthread_join(consumer, NULL) == 0);
        esp_err_t result = ESP_FAIL;
        assert(present_copy_queue_take(queue, handle, &result) == ESP_OK);
        assert(present_copy_queue_destroy(queue) == ESP_OK);
    }
}

typedef struct {
    pthread_mutex_t lock;
    pthread_cond_t start;
    unsigned ready;
    bool go;
    present_copy_queue_t *queue;
    uint8_t src[4][2];
    uint8_t dst[4][2];
    present_copy_handle_t handles[4];
    unsigned index;
} concurrent_submit_t;

static void *concurrent_submit_worker(void *arg)
{
    concurrent_submit_t *ctx = arg;
    pthread_mutex_lock(&ctx->lock);
    unsigned idx = ctx->index++;
    ctx->ready++;
    pthread_cond_broadcast(&ctx->start);
    while (!ctx->go) {
        pthread_cond_wait(&ctx->start, &ctx->lock);
    }
    pthread_mutex_unlock(&ctx->lock);
    simulated_priority = 4 + idx;
    esp_display_present_copy_request_t req = {
        .src = {ctx->src[idx], 2, {1, 1, 2, ESP_DISPLAY_PRESENT_FORMAT_RGB565, ESP_DISPLAY_PRESENT_ORDER_NATIVE}},
        .dst = {ctx->dst[idx], 2, {1, 1, 2, ESP_DISPLAY_PRESENT_FORMAT_RGB565, ESP_DISPLAY_PRESENT_ORDER_NATIVE}},
        .src_area = {0, 0, 1, 1},
    };
    assert(present_copy_queue_submit(ctx->queue, &req, &ctx->handles[idx]) == ESP_OK);
    return NULL;
}

static void concurrent_priority_submit(void)
{
    concurrent_submit_t ctx = {.lock = PTHREAD_MUTEX_INITIALIZER, .start = PTHREAD_COND_INITIALIZER};
    present_copy_queue_config_t cfg = {.max_jobs = 4};
    assert(present_copy_queue_create(&cfg, &ctx.queue) == ESP_OK);
    pthread_t threads[4];
    for (unsigned i = 0; i < 4; ++i) {
        ctx.src[i][0] = (uint8_t)(0x10 + i);
        ctx.src[i][1] = 0x55;
        assert(pthread_create(&threads[i], NULL, concurrent_submit_worker, &ctx) == 0);
    }
    pthread_mutex_lock(&ctx.lock);
    while (ctx.ready < 4) {
        pthread_cond_wait(&ctx.start, &ctx.lock);
    }
    ctx.go = true;
    pthread_cond_broadcast(&ctx.start);
    pthread_mutex_unlock(&ctx.lock);
    for (unsigned i = 0; i < 4; ++i) {
        assert(pthread_join(threads[i], NULL) == 0);
    }
    for (unsigned i = 0; i < 4; ++i) {
        esp_err_t result = ESP_FAIL;
        while (present_copy_queue_take(ctx.queue, ctx.handles[i], &result) == ESP_ERR_TIMEOUT) {
            present_pause();
        }
        assert(result == ESP_OK);
        assert(memcmp(ctx.src[i], ctx.dst[i], 2) == 0);
    }
    assert(present_copy_queue_stop(ctx.queue, 2000) == ESP_OK);
    assert(present_copy_queue_destroy(ctx.queue) == ESP_OK);
    pthread_cond_destroy(&ctx.start);
    pthread_mutex_destroy(&ctx.lock);
}

typedef struct {
    pthread_mutex_t lock;
    pthread_cond_t changed;
    present_copy_queue_t *queue;
    bool block_execute;
    bool entered_execute;
    bool release_execute;
    unsigned execute_calls;
    unsigned work_calls;
    unsigned done_calls;
    esp_err_t last_done_error;
    present_copy_handle_t last_done_handle;
} copy_queue_test_ctx_t;

static void cq_on_work(void *user)
{
    copy_queue_test_ctx_t *ctx = user;
    pthread_mutex_lock(&ctx->lock);
    ctx->work_calls++;
    pthread_cond_broadcast(&ctx->changed);
    pthread_mutex_unlock(&ctx->lock);
}

static bool cq_on_done(void *user, present_copy_handle_t handle, esp_err_t result, bool isr)
{
    (void)isr;
    copy_queue_test_ctx_t *ctx = user;
    pthread_mutex_lock(&ctx->lock);
    ctx->done_calls++;
    ctx->last_done_handle = handle;
    ctx->last_done_error = result;
    pthread_cond_broadcast(&ctx->changed);
    pthread_mutex_unlock(&ctx->lock);
    return false;
}

static esp_err_t cq_execute(void *user, const esp_display_present_copy_request_t *request)
{
    copy_queue_test_ctx_t *ctx = user;
    pthread_mutex_lock(&ctx->lock);
    ctx->execute_calls++;
    if (ctx->block_execute) {
        ctx->entered_execute = true;
        pthread_cond_broadcast(&ctx->changed);
        while (!ctx->release_execute) {
            pthread_cond_wait(&ctx->changed, &ctx->lock);
        }
    }
    pthread_mutex_unlock(&ctx->lock);
    return esp_display_present_pixel_execute_cpu(request);
}

static void *cq_external_runner(void *arg)
{
    copy_queue_test_ctx_t *ctx = arg;
    assert(present_copy_queue_run_one(ctx->queue));
    return NULL;
}

static void copy_queue_lifecycle_and_cancellation(void)
{
    present_copy_queue_t *queue = NULL;
    assert(present_copy_queue_create(NULL, NULL) == ESP_ERR_INVALID_ARG);
    assert(present_copy_queue_create(NULL, &queue) == ESP_ERR_INVALID_ARG);
    present_copy_queue_config_t bad = {.max_jobs = 0};
    assert(present_copy_queue_create(&bad, &queue) == ESP_ERR_INVALID_ARG);
    bad.max_jobs = PRESENT_MAX_COPY_JOBS + 1;
    assert(present_copy_queue_create(&bad, &queue) == ESP_ERR_INVALID_ARG);
    bad = (present_copy_queue_config_t) {
        .max_jobs = 1, .external_worker = true
    };
    assert(present_copy_queue_create(&bad, &queue) == ESP_ERR_INVALID_ARG);

    copy_queue_test_ctx_t ctx = {
        .lock = PTHREAD_MUTEX_INITIALIZER,
        .changed = PTHREAD_COND_INITIALIZER,
    };
    present_copy_queue_config_t ext_cfg = {
        .max_jobs = 2,
        .external_worker = true,
        .on_work = cq_on_work,
        .on_done = cq_on_done,
        .execute = cq_execute,
        .work_user = &ctx,
        .done_user = &ctx,
        .execute_user = &ctx,
    };
    assert(present_copy_queue_create(&ext_cfg, &ctx.queue) == ESP_OK);

    uint8_t src1[2] = {0x12, 0x34}, dst1[2] = {0};
    uint8_t src2[2] = {0x56, 0x78}, dst2[2] = {0};
    esp_display_present_copy_request_t r1 = {
        .src = {src1, 2, {1, 1, 2, ESP_DISPLAY_PRESENT_FORMAT_RGB565, ESP_DISPLAY_PRESENT_ORDER_NATIVE}},
        .dst = {dst1, 2, {1, 1, 2, ESP_DISPLAY_PRESENT_FORMAT_RGB565, ESP_DISPLAY_PRESENT_ORDER_NATIVE}},
        .src_area = {0, 0, 1, 1},
    };
    esp_display_present_copy_request_t r2 = r1;
    r2.src.pixels = src2;
    r2.dst.pixels = dst2;

    present_copy_handle_t h1 = {0}, h2 = {0}, h3 = {0};
    assert(present_copy_queue_submit(ctx.queue, &r1, &h1) == ESP_OK && h1.slot == 1);
    assert(present_copy_queue_submit(ctx.queue, &r2, &h2) == ESP_OK && h2.slot == 2);
    assert(present_copy_queue_submit(ctx.queue, &r1, &h3) == ESP_ERR_NO_MEM && h3.slot == 0);
    assert(ctx.work_calls == 2);

    esp_err_t res = ESP_OK;
    assert(present_copy_queue_take(ctx.queue, h1, &res) == ESP_ERR_TIMEOUT);
    assert(present_copy_queue_cancel(ctx.queue, h2, &res) == ESP_ERR_TIMEOUT);

    assert(present_copy_queue_run_one(ctx.queue));
    assert(ctx.execute_calls == 1 && ctx.done_calls == 1 && ctx.last_done_error == ESP_OK &&
           ctx.last_done_handle.slot == h1.slot);
    assert(memcmp(src1, dst1, 2) == 0);

    assert(present_copy_queue_run_one(ctx.queue));
    assert(ctx.execute_calls == 1 && ctx.done_calls == 2 && ctx.last_done_error == ESP_ERR_INVALID_STATE &&
           ctx.last_done_handle.slot == h2.slot);
    assert(!present_copy_queue_run_one(ctx.queue));

    assert(present_copy_queue_take(ctx.queue, h1, &res) == ESP_OK && res == ESP_OK);
    assert(present_copy_queue_take(ctx.queue, h1, &res) == ESP_ERR_INVALID_STATE);
    assert(present_copy_queue_cancel(ctx.queue, h2, &res) == ESP_OK && res == ESP_ERR_INVALID_STATE);
    assert(present_copy_queue_destroy(ctx.queue) == ESP_ERR_INVALID_STATE);

    /* Stalled external executor must reject stop(0) and destroy() until it finishes. */
    memset(dst1, 0, sizeof(dst1));
    memset(dst2, 0, sizeof(dst2));
    ctx.block_execute = true;
    assert(present_copy_queue_submit(ctx.queue, &r1, &h1) == ESP_OK);
    pthread_t runner;
    assert(pthread_create(&runner, NULL, cq_external_runner, &ctx) == 0);
    pthread_mutex_lock(&ctx.lock);
    while (!ctx.entered_execute) {
        pthread_cond_wait(&ctx.changed, &ctx.lock);
    }
    pthread_mutex_unlock(&ctx.lock);

    assert(present_copy_queue_submit(ctx.queue, &r2, &h2) == ESP_OK);
    assert(present_copy_queue_cancel(ctx.queue, h1, &res) == ESP_ERR_TIMEOUT);
    assert(present_copy_queue_stop(ctx.queue, 0) == ESP_ERR_TIMEOUT);
    assert(present_copy_queue_destroy(ctx.queue) == ESP_ERR_INVALID_STATE);

    pthread_mutex_lock(&ctx.lock);
    ctx.release_execute = true;
    pthread_cond_broadcast(&ctx.changed);
    pthread_mutex_unlock(&ctx.lock);
    assert(pthread_join(runner, NULL) == 0);

    assert(present_copy_queue_stop(ctx.queue, 2000) == ESP_OK);
    assert(present_copy_queue_submit(ctx.queue, &r1, &h3) == ESP_ERR_INVALID_STATE);
    assert(present_copy_queue_destroy(ctx.queue) == ESP_ERR_INVALID_STATE);
    assert(present_copy_queue_take(ctx.queue, h1, &res) == ESP_OK && res == ESP_OK);
    assert(present_copy_queue_take(ctx.queue, h2, &res) == ESP_OK && res == ESP_ERR_INVALID_STATE);
    assert(present_copy_queue_destroy(ctx.queue) == ESP_OK);

    /* Dedicated worker path inherits submitter priority on first submit. */
    atomic_store(&priority_set_calls, 0);
    atomic_store(&priority_set_value, 0);
    simulated_priority = 7;
    present_copy_queue_config_t split_cfg = {
        .max_jobs = 1,
        .external_worker = false,
        .on_done = cq_on_done,
        .done_user = &ctx,
    };
    assert(present_copy_queue_create(&split_cfg, &ctx.queue) == ESP_OK);
    memset(dst1, 0, sizeof(dst1));
    ctx.done_calls = 0;
    assert(present_copy_queue_submit(ctx.queue, &r1, &h1) == ESP_OK);
    pthread_mutex_lock(&ctx.lock);
    while (ctx.done_calls == 0) {
        pthread_cond_wait(&ctx.changed, &ctx.lock);
    }
    pthread_mutex_unlock(&ctx.lock);
    assert(atomic_load(&priority_set_calls) == 1 && atomic_load(&priority_set_value) == 7);
    assert(memcmp(src1, dst1, 2) == 0);
    assert(present_copy_queue_take(ctx.queue, h1, &res) == ESP_OK && res == ESP_OK);
    assert(present_copy_queue_stop(ctx.queue, 2000) == ESP_OK);
    assert(present_copy_queue_destroy(ctx.queue) == ESP_OK);

    pthread_cond_destroy(&ctx.changed);
    pthread_mutex_destroy(&ctx.lock);
}

typedef struct {
    pthread_mutex_t lock;
    pthread_cond_t changed;
    bool entered;
    bool leave;
    present_copy_queue_t *queue;
    esp_display_present_copy_request_t request;
} cq_callback_gate_t;

static bool cq_blocking_done(void *user, present_copy_handle_t handle, esp_err_t result, bool isr)
{
    cq_callback_gate_t *gate = user;
    assert(!isr && result == ESP_OK);
    present_copy_handle_t nested = {0};
    assert(present_copy_queue_submit(gate->queue, &gate->request, &nested) == ESP_ERR_NO_MEM);
    esp_err_t take_res = ESP_FAIL;
    assert(present_copy_queue_take(gate->queue, handle, &take_res) == ESP_OK && take_res == ESP_OK);
    /* Self-stop from inside callback must fail cleanly without deadlocking. */
    assert(present_copy_queue_stop(gate->queue, UINT32_MAX) == ESP_ERR_INVALID_STATE);
    pthread_mutex_lock(&gate->lock);
    gate->entered = true;
    pthread_cond_broadcast(&gate->changed);
    while (!gate->leave) {
        pthread_cond_wait(&gate->changed, &gate->lock);
    }
    pthread_mutex_unlock(&gate->lock);
    return false;
}

static void cq_noop_work(void *user)
{
    (void)user;
}

static void *cq_callback_runner(void *arg)
{
    cq_callback_gate_t *gate = arg;
    if (gate->queue) {
        while (!present_copy_queue_run_one(gate->queue)) {
            present_pause();
        }
    }
    return NULL;
}

static void copy_queue_callback_lifetime(bool external_worker)
{
    uint8_t src[2] = {0x12, 0x34}, dst[2] = {0};
    cq_callback_gate_t gate = {
        .lock = PTHREAD_MUTEX_INITIALIZER,
        .changed = PTHREAD_COND_INITIALIZER,
        .request = {
            .src = {src, 2, {1, 1, 2, ESP_DISPLAY_PRESENT_FORMAT_RGB565, ESP_DISPLAY_PRESENT_ORDER_NATIVE}},
            .dst = {dst, 2, {1, 1, 2, ESP_DISPLAY_PRESENT_FORMAT_RGB565, ESP_DISPLAY_PRESENT_ORDER_NATIVE}},
            .src_area = {0, 0, 1, 1},
        },
    };
    present_copy_queue_config_t cfg = {
        .max_jobs = 1,
        .external_worker = external_worker,
        .on_work = external_worker ? cq_noop_work : NULL,
        .on_done = cq_blocking_done,
        .done_user = &gate,
    };
    assert(present_copy_queue_create(&cfg, &gate.queue) == ESP_OK);

    present_copy_handle_t handle = {0};
    assert(present_copy_queue_submit(gate.queue, &gate.request, &handle) == ESP_OK);
    pthread_t runner;
    if (external_worker) {
        assert(pthread_create(&runner, NULL, cq_callback_runner, &gate) == 0);
    }

    pthread_mutex_lock(&gate.lock);
    while (!gate.entered) {
        pthread_cond_wait(&gate.changed, &gate.lock);
    }
    pthread_mutex_unlock(&gate.lock);

    /* Slot was already recycled by take() in callback, yet callback still owns context. */
    assert(present_copy_queue_stop(gate.queue, 0) == ESP_ERR_TIMEOUT);
    assert(present_copy_queue_destroy(gate.queue) == ESP_ERR_INVALID_STATE);

    pthread_mutex_lock(&gate.lock);
    gate.leave = true;
    pthread_cond_broadcast(&gate.changed);
    pthread_mutex_unlock(&gate.lock);

    if (external_worker) {
        assert(pthread_join(runner, NULL) == 0);
    }
    assert(memcmp(src, dst, 2) == 0);
    assert(present_copy_queue_stop(gate.queue, 2000) == ESP_OK);
    assert(present_copy_queue_destroy(gate.queue) == ESP_OK);
    pthread_cond_destroy(&gate.changed);
    pthread_mutex_destroy(&gate.lock);
}

static void *cq_release_signal_gate_delayed(void *arg)
{
    (void)arg;
    present_pause();
    pthread_mutex_lock(&signal_gate_lock);
    signal_gate_leave = true;
    pthread_cond_broadcast(&signal_gate_changed);
    pthread_mutex_unlock(&signal_gate_lock);
    return NULL;
}

static void copy_queue_idle_signal_retirement(void)
{
    executor_gate_t exec_gate = {
        .lock = PTHREAD_MUTEX_INITIALIZER,
        .changed = PTHREAD_COND_INITIALIZER,
    };
    copy_queue_test_ctx_t ctx = {
        .lock = PTHREAD_MUTEX_INITIALIZER,
        .changed = PTHREAD_COND_INITIALIZER,
    };
    present_copy_queue_config_t cfg = {
        .max_jobs = 1,
        .external_worker = true,
        .on_work = cq_on_work,
        .execute = delayed_executor,
        .work_user = &ctx,
        .execute_user = &exec_gate,
    };
    assert(present_copy_queue_create(&cfg, &ctx.queue) == ESP_OK);

    uint8_t src[2] = {0xaa, 0xbb}, dst[2] = {0};
    esp_display_present_copy_request_t req = {
        .src = {src, 2, {1, 1, 2, ESP_DISPLAY_PRESENT_FORMAT_RGB565, ESP_DISPLAY_PRESENT_ORDER_NATIVE}},
        .dst = {dst, 2, {1, 1, 2, ESP_DISPLAY_PRESENT_FORMAT_RGB565, ESP_DISPLAY_PRESENT_ORDER_NATIVE}},
        .src_area = {0, 0, 1, 1},
    };
    present_copy_handle_t h = {0};
    assert(present_copy_queue_submit(ctx.queue, &req, &h) == ESP_OK);

    pthread_t runner;
    assert(pthread_create(&runner, NULL, cq_external_runner, &ctx) == 0);
    pthread_mutex_lock(&exec_gate.lock);
    while (!exec_gate.entered) {
        pthread_cond_wait(&exec_gate.changed, &exec_gate.lock);
    }
    pthread_mutex_unlock(&exec_gate.lock);

    /* Arm closing before the worker enters the idle-notification window. */
    assert(present_copy_queue_stop(ctx.queue, 0) == ESP_ERR_TIMEOUT);

    pthread_mutex_lock(&signal_gate_lock);
    signal_gate_target = runner;
    signal_gate_entered = false;
    signal_gate_leave = false;
    signal_gate_armed = true;
    pthread_mutex_unlock(&signal_gate_lock);

    pthread_mutex_lock(&exec_gate.lock);
    exec_gate.leave = true;
    pthread_cond_broadcast(&exec_gate.changed);
    pthread_mutex_unlock(&exec_gate.lock);

    pthread_mutex_lock(&signal_gate_lock);
    while (!signal_gate_entered) {
        pthread_cond_wait(&signal_gate_changed, &signal_gate_lock);
    }
    pthread_mutex_unlock(&signal_gate_lock);

    /* Even after take() recycles the slot, stop(0)/destroy() must wait until idle signal finishes. */
    esp_err_t res = ESP_FAIL;
    assert(present_copy_queue_take(ctx.queue, h, &res) == ESP_OK && res == ESP_OK);
    assert(present_copy_queue_stop(ctx.queue, 0) == ESP_ERR_TIMEOUT);
    assert(present_copy_queue_destroy(ctx.queue) == ESP_ERR_INVALID_STATE);

    pthread_t releaser;
    assert(pthread_create(&releaser, NULL, cq_release_signal_gate_delayed, NULL) == 0);
    assert(present_copy_queue_stop(ctx.queue, 2000) == ESP_OK);
    assert(pthread_join(releaser, NULL) == 0);
    assert(pthread_join(runner, NULL) == 0);
    assert(present_copy_queue_destroy(ctx.queue) == ESP_OK);
    assert(memcmp(src, dst, 2) == 0);

    pthread_cond_destroy(&ctx.changed);
    pthread_mutex_destroy(&ctx.lock);
    pthread_cond_destroy(&exec_gate.changed);
    pthread_mutex_destroy(&exec_gate.lock);
}

static void copy_queue_split_stalled_and_invalid_args(void)
{
    uint8_t src[4] = {1, 2, 3, 4}, dst[4] = {0};
    esp_display_present_copy_request_t valid = {
        .src = {src, 2, {1, 1, 2, ESP_DISPLAY_PRESENT_FORMAT_RGB565, ESP_DISPLAY_PRESENT_ORDER_NATIVE}},
        .dst = {dst, 2, {1, 1, 2, ESP_DISPLAY_PRESENT_FORMAT_RGB565, ESP_DISPLAY_PRESENT_ORDER_NATIVE}},
        .src_area = {0, 0, 1, 1},
    };
    present_copy_handle_t h1 = {99}, h2 = {0};
    esp_err_t res = ESP_OK;

    assert(present_copy_queue_submit(NULL, &valid, NULL) == ESP_ERR_INVALID_ARG);
    assert(present_copy_queue_submit(NULL, &valid, &h1) == ESP_ERR_INVALID_ARG && h1.slot == 0);
    assert(present_copy_queue_take(NULL, h1, &res) == ESP_ERR_INVALID_ARG);
    assert(present_copy_queue_cancel(NULL, h1, &res) == ESP_ERR_INVALID_ARG);
    assert(present_copy_queue_stop(NULL, 0) == ESP_ERR_INVALID_ARG);
    assert(present_copy_queue_destroy(NULL) == ESP_ERR_INVALID_ARG);

    executor_gate_t gate = {
        .lock = PTHREAD_MUTEX_INITIALIZER,
        .changed = PTHREAD_COND_INITIALIZER,
    };
    present_copy_queue_config_t cfg = {
        .max_jobs = 2,
        .external_worker = false,
        .execute = delayed_executor,
        .execute_user = &gate,
    };
    present_copy_queue_t *queue = NULL;
    assert(present_copy_queue_create(&cfg, &queue) == ESP_OK);

    assert(present_copy_queue_submit(queue, NULL, &h1) == ESP_ERR_INVALID_ARG && h1.slot == 0);
    esp_display_present_copy_request_t bad = valid;
    bad.src.layout.stride_bytes = 1;
    assert(present_copy_queue_submit(queue, &bad, &h1) == ESP_ERR_INVALID_ARG && h1.slot == 0);
    assert(present_copy_queue_take(queue, (present_copy_handle_t) {
        0
    }, &res) == ESP_ERR_INVALID_ARG);
    assert(present_copy_queue_take(queue, (present_copy_handle_t) {
        3
    }, &res) == ESP_ERR_INVALID_ARG);
    assert(present_copy_queue_take(queue, (present_copy_handle_t) {
        1
    }, NULL) == ESP_ERR_INVALID_ARG);
    assert(present_copy_queue_cancel(queue, (present_copy_handle_t) {
        0
    }, &res) == ESP_ERR_INVALID_ARG);
    assert(present_copy_queue_cancel(queue, (present_copy_handle_t) {
        3
    }, &res) == ESP_ERR_INVALID_ARG);
    assert(present_copy_queue_cancel(queue, (present_copy_handle_t) {
        1
    }, NULL) == ESP_ERR_INVALID_ARG);

    assert(present_copy_queue_submit(queue, &valid, &h1) == ESP_OK);
    pthread_mutex_lock(&gate.lock);
    while (!gate.entered) {
        pthread_cond_wait(&gate.changed, &gate.lock);
    }
    pthread_mutex_unlock(&gate.lock);

    assert(present_copy_queue_submit(queue, &valid, &h2) == ESP_OK);
    assert(present_copy_queue_cancel(queue, h2, &res) == ESP_ERR_TIMEOUT);
    assert(present_copy_queue_stop(queue, 0) == ESP_ERR_TIMEOUT);
    assert(present_copy_queue_destroy(queue) == ESP_ERR_INVALID_STATE);

    pthread_mutex_lock(&gate.lock);
    gate.leave = true;
    pthread_cond_broadcast(&gate.changed);
    pthread_mutex_unlock(&gate.lock);

    assert(present_copy_queue_stop(queue, 2000) == ESP_OK);
    assert(gate.calls == 1);
    assert(present_copy_queue_take(queue, h1, &res) == ESP_OK && res == ESP_OK);
    assert(present_copy_queue_take(queue, h2, &res) == ESP_OK && res == ESP_ERR_INVALID_STATE);
    assert(present_copy_queue_destroy(queue) == ESP_OK);

    pthread_cond_destroy(&gate.changed);
    pthread_mutex_destroy(&gate.lock);
}

int main(void)
{
    async_worker_priority();
    stop_during_priority_setup();
    pixels_and_padding(false);
    pixels_and_padding(true);
    validation_and_in_place();
    wait_finish_interleaving(false);
    wait_finish_interleaving(true);
    stop_finish_interleaving();
    concurrent_priority_submit();
    copy_queue_lifecycle_and_cancellation();
    copy_queue_callback_lifetime(false);
    copy_queue_callback_lifetime(true);
    copy_queue_idle_signal_retirement();
    copy_queue_split_stalled_and_invalid_args();
    puts("PASS pixel: RGB565/RGB888, all rotations, swap, in-place, padding, source integrity, invalid layouts, token ownership");
    return 0;
}
