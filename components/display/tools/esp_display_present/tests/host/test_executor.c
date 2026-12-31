/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 * SPDX-License-Identifier: Apache-2.0
 */
#include "pixel/present_copy_queue.h"
#include "pixel/present_executor.h"
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#if PRESENT_HOST_PPA || PRESENT_HOST_DMA2D
#include <pthread.h>
#include <stdatomic.h>
#endif
#if PRESENT_HOST_PPA
#include "driver/ppa.h"
#endif
#if PRESENT_HOST_DMA2D
#if PRESENT_IDF_COLOR_CONVERT_DMA2D_API
#include "esp_async_color_convert.h"
typedef async_color_convert_handle_t mock_dma_handle_t;
typedef async_color_convert_request_t mock_dma_request_t;
typedef async_color_convert_isr_cb_t mock_dma_callback_t;
typedef async_color_convert_config_t mock_dma_config_t;
#define mock_dma_install esp_async_color_convert_install_dma2d
#define mock_dma_uninstall esp_async_color_convert_uninstall
#define mock_dma_submit esp_async_color_convert
#else
#include "esp_private/async_memcpy_dma2d.h"
typedef async_memcpy_dma2d_handle_t mock_dma_handle_t;
typedef async_memcpy_dma2d_trans_desc_t mock_dma_request_t;
typedef async_memcpy_dma2d_isr_cb_t mock_dma_callback_t;
typedef async_memcpy_dma2d_config_t mock_dma_config_t;
#define mock_dma_install esp_async_memcpy_install_dma2d
#define mock_dma_uninstall esp_async_memcpy_uninstall_dma2d
#define mock_dma_submit esp_async_memcpy_dma2d
#endif
#endif
#if PRESENT_HOST_PPA || PRESENT_HOST_DMA2D
#include "esp_cache.h"
static atomic_uint submissions, syncs;
static atomic_uint source_flushes, flushes, invalidates;
static void *expected_sync;
static size_t expected_sync_bytes;
static void *expected_source;
static size_t expected_source_bytes;
static size_t cache_line = 64;
static size_t strict_alignment = 1;
static const void *psram_source, *psram_destination;
#if !PRESENT_IDF_DMA2D_ALIGNMENT_API
static bool flash_encrypted;
static const void *unmapped_pointer;
bool esp_ptr_external_ram(const void *p)
{
    return p == psram_source || p == psram_destination || strict_alignment > 1;
}
bool esp_ptr_internal(const void *p)
{
    return p != unmapped_pointer && !esp_ptr_external_ram(p);
}
bool esp_efuse_is_flash_encryption_enabled(void)
{
    return flash_encrypted || strict_alignment > 1;
}
bool esp_flash_encryption_enabled(void)
{
    return flash_encrypted || strict_alignment > 1;
}
#endif
static _Thread_local unsigned cache_stage;
static bool check_cache_order, check_cache_order_no_c2m, poison_on_invalidate_failure;
typedef struct {
    bool active;
} mock_client_t;
static mock_client_t *last_client, *hold_client;
static pthread_mutex_t clients_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t clients_changed = PTHREAD_COND_INITIALIZER;
static bool release_client;

static mock_client_t *create_client(void)
{
    last_client = calloc(1, sizeof(*last_client));
    assert(last_client);
    return last_client;
}

static esp_err_t destroy_client(mock_client_t *client, esp_err_t error)
{
    pthread_mutex_lock(&clients_lock);
    assert(client && !client->active);
    pthread_mutex_unlock(&clients_lock);
    if (error == ESP_OK) {
        free(client);
    }
    return error;
}

static void begin_driver_copy(mock_client_t *client)
{
    if (check_cache_order) {
        assert(cache_stage == (check_cache_order_no_c2m ? 0u : 2u));
        cache_stage = 3;
    }
    pthread_mutex_lock(&clients_lock);
    assert(client && !client->active);
    client->active = true;
    pthread_cond_broadcast(&clients_changed);
    while (client == hold_client && !release_client) {
        pthread_cond_wait(&clients_changed, &clients_lock);
    }
    pthread_mutex_unlock(&clients_lock);
}

static void end_driver_copy(mock_client_t *client)
{
    pthread_mutex_lock(&clients_lock);
    assert(client->active);
    client->active = false;
    pthread_mutex_unlock(&clients_lock);
    if (check_cache_order) {
        assert(cache_stage == 3);
        cache_stage = 4;
    }
}
static esp_err_t driver_error, unregister_error, cache_error;
static int cache_error_flags;
size_t dma2d_get_buffer_alignment_constraint(const void *p)
{
    return p == psram_source || p == psram_destination ? 64 : strict_alignment;
}
size_t esp_cache_get_line_size_by_addr(const void *p)
{
    (void)p;
    return cache_line;
}
esp_err_t esp_cache_msync(void *p, size_t n, int flags)
{
    if (flags == (ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_UNALIGNED)) {
        if (expected_source) {
            assert(p == expected_source && n == expected_source_bytes);
        }
        if (check_cache_order) {
            assert(cache_stage == 0);
            cache_stage = 1;
        }
        source_flushes++;
    } else if (flags == ESP_CACHE_MSYNC_FLAG_DIR_C2M) {
        assert((uintptr_t)p % cache_line == 0 && n % cache_line == 0);
        if (expected_sync) {
            assert(p == expected_sync && n == expected_sync_bytes);
        }
        if (check_cache_order) {
            assert(cache_stage == 1);
            cache_stage = 2;
        }
        flushes++;
    } else {
        assert(flags == ESP_CACHE_MSYNC_FLAG_DIR_M2C);
        assert((uintptr_t)p % cache_line == 0 && n % cache_line == 0);
        if (expected_sync) {
            assert(p == expected_sync && n == expected_sync_bytes);
        }
        if (check_cache_order) {
            assert(cache_stage == 4);
            cache_stage = 0;
        }
        invalidates++;
    }
    syncs++;
    if (poison_on_invalidate_failure && flags == ESP_CACHE_MSYNC_FLAG_DIR_M2C) {
        ((uint8_t *)p)[0] = 0xef; /* Model a destination the failed invalidate did not make coherent. */
    }
    return flags == cache_error_flags ? cache_error : ESP_OK;
}
#endif
/* Independent pixel oracle, also used to interpret fake driver descriptors. */
static void paint(const uint8_t *src, size_t ss, uint8_t *dst, size_t ds,
                  unsigned sx, unsigned sy, unsigned w, unsigned h,
                  unsigned dx, unsigned dy, unsigned rot, unsigned bpp, bool swap)
{
    for (unsigned y = 0; y < h; y++) {
        for (unsigned x = 0; x < w; x++) {
            unsigned ox = x, oy = y;
            if (rot == 1) {
                ox = h - 1 - y;
                oy = x;
            }
            if (rot == 2) {
                ox = w - 1 - x;
                oy = h - 1 - y;
            }
            if (rot == 3) {
                ox = y;
                oy = w - 1 - x;
            }
            for (unsigned b = 0; b < bpp; b++) {
                dst[(dy + oy)*ds + (dx + ox)*bpp + b] =
                    src[(sy + y) * ss + (sx + x) * bpp + (swap ? bpp - b - 1 : b)];
            }
        }
    }
}
#if PRESENT_HOST_PPA
esp_err_t ppa_register_client(const ppa_client_config_t *c, ppa_client_handle_t *h)
{
    assert(c->max_pending_trans_num == 1);
    *h = (void *)create_client();
    return ESP_OK;
}
esp_err_t ppa_unregister_client(ppa_client_handle_t h)
{
    return destroy_client((void *)h, unregister_error);
}
esp_err_t ppa_do_scale_rotate_mirror(ppa_client_handle_t h, const ppa_srm_oper_config_t *o)
{
    assert(h);
    submissions++;
    if (driver_error) {
        return driver_error;
    }
    begin_driver_copy((void *)h);
    unsigned bpp = o->in.srm_cm == PPA_SRM_COLOR_MODE_RGB565 ? 2 : 3;
    paint(o->in.buffer, o->in.pic_w * bpp, o->out.buffer, o->out.pic_w * bpp,
          o->in.block_offset_x, o->in.block_offset_y, o->in.block_w, o->in.block_h,
          o->out.block_offset_x, o->out.block_offset_y, (4 - o->rotation_angle) % 4, bpp, o->byte_swap);
    end_driver_copy((void *)h);
    return ESP_OK;
}
#endif
#if PRESENT_HOST_PPA
/* Real P4 failure: (466,248) 131x352 RGB565 on rev3. The CPU fallback must
 * preserve both the copied region and pixels outside it; adjacent widths
 * remain eligible for SRM, and rejection must not touch cache or hardware. */
static void verify_fifo_boundary(esp_display_present_executor_t *ppa, esp_display_present_executor_t *cpu)
{
    const size_t allocation = 1024 * 600 * 3;
    uint8_t *src = aligned_alloc(64, allocation), *dst = aligned_alloc(64, allocation);
    uint8_t *expected = malloc(allocation);
    assert(src && dst && expected);
    for (size_t i = 0; i < allocation; ++i) {
        src[i] = (uint8_t)(i * 37 + i / 1024);
    }
    for (unsigned bpp = 2; bpp <= 3; ++bpp) {
        unsigned width = PRESENT_HOST_PPA_MB_HEIGHT == 32 ? (bpp == 2 ? 131 : 34) : (bpp == 2 ? 134 : 36);
        size_t bytes = 1024 * 600 * bpp;
        esp_display_present_layout_t layout = {1024, 600, 1024 * bpp,
                                               bpp == 2 ? ESP_DISPLAY_PRESENT_FORMAT_RGB565 : ESP_DISPLAY_PRESENT_FORMAT_RGB888,
                                               ESP_DISPLAY_PRESENT_ORDER_NATIVE
                                              };
        esp_display_present_copy_request_t request = {
            .src = {src, bytes, layout}, .dst = {dst, bytes, layout},
            .src_area = {466, 248, width, 352}, .dst_x = 466, .dst_y = 248
        };
        unsigned before = submissions, before_syncs = syncs;
        esp_display_present_executor_reason_t reason;
        assert(esp_display_present_executor_probe(ppa, &request, &reason) == ESP_ERR_NOT_SUPPORTED);
        assert(reason == ESP_DISPLAY_PRESENT_EXEC_LAYOUT);
        assert(esp_display_present_executor_execute(ppa, &request) == ESP_ERR_NOT_SUPPORTED);
        assert(submissions == before && syncs == before_syncs);
        memset(dst, 0xa5, bytes);
        memset(expected, 0xa5, bytes);
        paint(src, layout.stride_bytes, expected, layout.stride_bytes, 466, 248, width, 352, 466, 248, 0, bpp, false);
        esp_display_present_executor_dispatch_t dispatch = {ppa, cpu};
        esp_display_present_executor_selection_t selected;
        assert(esp_display_present_executor_run(&dispatch, &request, &selected) == ESP_OK);
        assert(selected.executor == cpu && selected.used_fallback);
        assert(submissions == before && syncs == before_syncs && !memcmp(dst, expected, bytes));
        for (int adjacent = -1; adjacent <= 1; adjacent += 2) {
            request.src_area.width = width + adjacent;
            assert(esp_display_present_executor_probe(ppa, &request, &reason) == ESP_OK);
        }
        request.src_area.width = width;
        request.src_area.height = 351;
        assert(esp_display_present_executor_probe(ppa, &request, &reason) == ESP_OK);
        request.src_area.height = 353;
        request.src_area.y = request.dst_y = 247;
        assert(esp_display_present_executor_probe(ppa, &request, &reason) == ESP_OK);
        /* Equality inside a single macro block does not hit the cut-unit bug. */
        request.src_area = (esp_display_present_rect_t) {
            0, 0,
            PRESENT_HOST_PPA_MB_HEIGHT == 32 ? (bpp == 2 ? 3 : 2) : (bpp == 2 ? 6 : 4),
            PRESENT_HOST_PPA_MB_HEIGHT
        };
        request.dst_x = request.dst_y = 0;
        assert(esp_display_present_executor_probe(ppa, &request, &reason) == ESP_OK);
    }
    free(src);
    free(dst);
    free(expected);
}
/* Quarter-turn output tails differ from IDF's input-dimension workaround.
 * The 128x130 RGB565 request blocked after 18 isolated hardware calls on P4.
 * Probe is pure; CPU fallback must preserve the entire destination allocation. */
static void verify_rotated_fifo_tail(esp_display_present_executor_t *ppa, esp_display_present_executor_t *cpu)
{
    const size_t capacity = 1024 * 600 * 3;
    uint8_t *src = aligned_alloc(64, capacity), *dst = aligned_alloc(64, capacity);
    uint8_t *expected = malloc(capacity);
    assert(src && dst && expected);
    for (size_t i = 0; i < capacity; ++i) {
        src[i] = (uint8_t)(i * 37 + i / 128);
    }
    for (unsigned bpp = 2; bpp <= 3; ++bpp) {
        esp_display_present_engine_pixel_format_t format = bpp == 2 ? ESP_DISPLAY_PRESENT_FORMAT_RGB565 : ESP_DISPLAY_PRESENT_FORMAT_RGB888;
        for (unsigned rotation = 1; rotation <= 3; rotation += 2) {
            esp_display_present_copy_request_t request = {
                .src = {src, 128 * 160 * bpp, {128, 160, 128 * bpp, format, ESP_DISPLAY_PRESENT_ORDER_NATIVE}},
                .dst = {dst, 1024 * 600 * bpp, {1024, 600, 1024 * bpp, format, ESP_DISPLAY_PRESENT_ORDER_NATIVE}},
                .src_area = {0, 0, 128, 130}, .dst_x = 727, .dst_y = 353, .rotation = rotation
            };
            esp_display_present_executor_reason_t reason;
            unsigned before = submissions, before_syncs = syncs;
            assert(esp_display_present_executor_probe(ppa, &request, &reason) == ESP_ERR_NOT_SUPPORTED);
            assert(reason == ESP_DISPLAY_PRESENT_EXEC_LAYOUT);
            assert(esp_display_present_executor_execute(ppa, &request) == ESP_ERR_NOT_SUPPORTED);
            assert(submissions == before && syncs == before_syncs);
            memset(dst, 0xa5, capacity); memset(expected, 0xa5, capacity);
            paint(src, 128 * bpp, expected, 1024 * bpp, 0, 0, 128, 130, 727, 353, rotation, bpp, false);
            esp_display_present_executor_dispatch_t dispatch = {ppa, cpu};
            esp_display_present_executor_selection_t selected;
            assert(esp_display_present_executor_run(&dispatch, &request, &selected) == ESP_OK);
            assert(selected.executor == cpu && selected.used_fallback);
            assert(submissions == before && syncs == before_syncs && !memcmp(dst, expected, capacity));
            /* Small input tails already enable IDF's bypass; large output tails
             * are safe. Neither neighbor should lose hardware acceleration. */
            request.src_area.height = 129;
            assert(esp_display_present_executor_probe(ppa, &request, &reason) == ESP_OK);
            request.src_area.height = 137;
            assert(esp_display_present_executor_probe(ppa, &request, &reason) == ESP_OK);
        }
    }
    free(src); free(dst); free(expected);
}

#endif
#if PRESENT_HOST_DMA2D
static pthread_mutex_t dma_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t dma_changed = PTHREAD_COND_INITIALIZER;
static bool dma_deferred, dma_entered;
static unsigned dma_busy_count;
static mock_dma_request_t dma_pending;
static mock_dma_callback_t dma_pending_cb;
static mock_dma_handle_t dma_pending_handle;
static void *dma_pending_user;

esp_err_t mock_dma_install(const mock_dma_config_t *c, mock_dma_handle_t *h)
{
    assert(c->backlog == 1);
#if PRESENT_IDF_COLOR_CONVERT_DMA2D_API
#if CONFIG_ESP_DISPLAY_PRESENT_DMA2D_BURST_32
    assert(c->dma_burst_size == 32);
#else
    assert(c->dma_burst_size == 128);
#endif
#endif
    *h = (void *)create_client();
    return ESP_OK;
}
esp_err_t mock_dma_uninstall(mock_dma_handle_t h)
{
    return destroy_client((void *)h, unregister_error);
}
esp_err_t mock_dma_submit(mock_dma_handle_t h, const mock_dma_request_t *o,
                          mock_dma_callback_t cb, void *user)
{
    submissions++;
    if (dma_busy_count) {
        dma_busy_count--;
        return ESP_ERR_INVALID_STATE;
    }
    if (driver_error) {
        return driver_error;
    }
    pthread_mutex_lock(&dma_lock);
    if (dma_deferred) {
        dma_pending = *o;
        dma_pending_cb = cb;
        dma_pending_handle = h;
        dma_pending_user = user;
        dma_entered = true;
        pthread_cond_signal(&dma_changed);
        pthread_mutex_unlock(&dma_lock);
        return ESP_OK;
    }
    pthread_mutex_unlock(&dma_lock);
    begin_driver_copy((void *)h);
#if PRESENT_IDF_COLOR_CONVERT_DMA2D_API
    assert(o->src_color_format == o->dst_color_format);
    unsigned bpp = o->src_color_format == ESP_COLOR_FOURCC_RGB16 ? 2 : 3;
    /* The actual driver synchronizes both declared pictures with cache-aligned
     * base addresses. Unsafe descriptors must fail this strict fixture. */
    assert((uintptr_t)o->src_buffer % cache_line == 0);
    assert(o->src_y + o->copy_height <= o->src_height);
    assert((uintptr_t)o->dst_buffer % cache_line == 0);
    assert((o->dst_stride * bpp * o->dst_height) % cache_line == 0);
    assert(o->dst_y + o->copy_height <= o->dst_height);
#else
    unsigned bpp = o->pixel_format == ESP_COLOR_FOURCC_RGB16 ? 2 : 3;
#endif
    paint(o->src_buffer, o->src_stride * bpp, o->dst_buffer, o->dst_stride * bpp,
          o->src_x, o->src_y, o->copy_width, o->copy_height, o->dst_x, o->dst_y, 0, bpp, false);
    end_driver_copy((void *)h);
    cb(h, NULL, user);
    return ESP_OK;
}
#endif

#if PRESENT_HOST_PPA || PRESENT_HOST_DMA2D
/* Cache maintenance must cover exactly the destination rows, including the
 * extra rotated row and the last cache line. The compact source must not be
 * rejected merely because its valid capacity ends before a cache line. */
static void verify_cache_bands(esp_display_present_executor_t *executor, bool is_dma)
{
    uint8_t *src = aligned_alloc(128, 3072), *dst = aligned_alloc(128, 3072);
    uint8_t expected[3072];
    assert(src && dst);
    for (size_t i = 0; i < 3072; i++) {
        src[i] = (uint8_t)i;
    }
    esp_display_present_layout_t layout = {32, 32, 96, ESP_DISPLAY_PRESENT_FORMAT_RGB565,
                                           ESP_DISPLAY_PRESENT_ORDER_NATIVE
                                          };
    esp_display_present_copy_request_t request = {
        .src = {src, 3072, layout}, .dst = {dst, 3072, layout},
        .src_area = {1, 1, 3, 2}, .dst_x = 1,
    };
    for (unsigned rotation = 0; rotation < (is_dma ? 1U : 4U); rotation++) {
        request.rotation = rotation;
        for (unsigned last = 0; last < 2; last++) {
            bool quarter = rotation & 1U;
            request.dst_y = last ? (quarter ? 29 : 30) : 3;
            memset(dst, 0xa5, 3072);
            memset(expected, 0xa5, 3072);
            paint(src, 96, expected, 96, 1, 1, 3, 2, 1, request.dst_y, rotation, 2, false);
            expected_sync = dst + (last ? (quarter ? 2752 : 2880) : 256);
            expected_sync_bytes = last ? (quarter ? 320 : 192) : (quarter ? 320 : 256);
            expected_source = src + 96;
            expected_source_bytes = 192;
            unsigned before_sources = source_flushes, before_flushes = flushes, before_invalidates = invalidates;
            assert(esp_display_present_executor_execute(executor, &request) == ESP_OK);
#if PRESENT_IDF_COLOR_CONVERT_DMA2D_API
            if (is_dma) {
                assert(source_flushes == before_sources && flushes == before_flushes && invalidates == before_invalidates + 1);
            } else
#endif
            {
                assert(source_flushes == before_sources + 1 && flushes == before_flushes + 1 && invalidates == before_invalidates + 1);
            }
            assert(!memcmp(dst, expected, 3072));
            expected_sync = NULL;
            expected_source = NULL;
        }
    }
    esp_display_present_layout_t compact = {4, 4, 8, ESP_DISPLAY_PRESENT_FORMAT_RGB565,
                                            ESP_DISPLAY_PRESENT_ORDER_NATIVE
                                           };
    request = (esp_display_present_copy_request_t) {
        .src = {src, 32, compact}, .dst = {dst, 64, compact},
        .src_area = {0, 0, 4, 4},
    };
    expected_sync = dst;
    expected_sync_bytes = 64;
    expected_source = src;
    expected_source_bytes = 32;
    unsigned before_submissions = submissions, before_sources = source_flushes;
    unsigned before_flushes = flushes, before_invalidates = invalidates;
    assert(esp_display_present_executor_execute(executor, &request) == ESP_OK);
    assert(submissions == before_submissions + 1);
#if PRESENT_IDF_COLOR_CONVERT_DMA2D_API
    if (is_dma) {
        assert(source_flushes == before_sources && flushes == before_flushes && invalidates == before_invalidates + 1);
    } else
#endif
    {
        assert(source_flushes == before_sources + 1 && flushes == before_flushes + 1 && invalidates == before_invalidates + 1);
    }
    assert(!memcmp(src, dst, 32));
    expected_sync = NULL;
    expected_source = NULL;

    /* A larger runtime cache line requires a correspondingly padded
     * destination; rejection must have no hardware or cache side effects. */
    cache_line = 128;
    esp_display_present_executor_reason_t reason;
    before_submissions = submissions;
    unsigned before_syncs = syncs;
    assert(esp_display_present_executor_probe(executor, &request, &reason) == ESP_ERR_NOT_SUPPORTED);
    assert(reason == ESP_DISPLAY_PRESENT_EXEC_CAPACITY);
    assert(executor->ops->execute(executor->context, &request) == ESP_ERR_NOT_SUPPORTED);
    request.dst.capacity_bytes = 128;
    assert(esp_display_present_executor_probe(executor, &request, &reason) == ESP_OK);
    assert(reason == ESP_DISPLAY_PRESENT_EXEC_SUPPORTED);
    assert(submissions == before_submissions && syncs == before_syncs);
    expected_sync = dst;
    expected_sync_bytes = 128;
    expected_source = src;
    expected_source_bytes = 32;
    assert(esp_display_present_executor_execute(executor, &request) == ESP_OK);
    assert(submissions == before_submissions + 1 && !memcmp(src, dst, 32));
    expected_sync = NULL;
    expected_source = NULL;
    cache_line = 64;
    free(src);
    free(dst);
}

#if PRESENT_HOST_DMA2D && PRESENT_IDF_COLOR_CONVERT_DMA2D_API
static void verify_color_destination_rows(esp_display_present_executor_t *executor, esp_display_present_executor_t *cpu)
{
    uint8_t *src = aligned_alloc(128, 768), *dst = aligned_alloc(128, 768), expected[768];
    assert(src && dst);
    for (size_t i = 0; i < 768; ++i) {
        src[i] = (uint8_t)i;
    }
    for (unsigned variant = 0; variant < 3; ++variant) {
        size_t stride = variant == 0 ? 96 : 18;
        size_t capacity = variant == 1 ? 192 : 768;
        esp_display_present_layout_t layout = {4, 8, stride, ESP_DISPLAY_PRESENT_FORMAT_RGB888, ESP_DISPLAY_PRESENT_ORDER_NATIVE};
        esp_display_present_copy_request_t request = {
            .src = {src, 768, layout}, .dst = {dst, capacity, layout},
            .src_area = {1, 1, 3, 1}, .dst_x = 1, .dst_y = 7,
        };
        memset(dst, 0xa5, 768);
        memset(expected, 0xa5, 768);
        paint(src, stride, expected, stride, 1, 1, 3, 1, 1, 7, 0, 3, false);
        esp_display_present_executor_dispatch_t dispatch = {executor, cpu};
        esp_display_present_executor_selection_t selected;
        unsigned before = submissions, before_sync = syncs;
        assert(esp_display_present_executor_select(&dispatch, &request, &selected) == ESP_OK);
        assert(submissions == before && syncs == before_sync);
        assert(selected.used_fallback == (variant == 1));
        if (variant == 1) {
            assert(selected.primary_reason == ESP_DISPLAY_PRESENT_EXEC_CAPACITY);
        }
        assert(esp_display_present_executor_run(&dispatch, &request, &selected) == ESP_OK);
        assert(submissions == before + (variant == 1 ? 0u : 1u));
        assert(!memcmp(dst, expected, 768));
    }
    free(src);
    free(dst);
}
#endif

static void verify_cache_failures(esp_display_present_executor_t *executor, esp_display_present_executor_t *cpu, bool is_dma)
{
    uint8_t *src = aligned_alloc(64, 64), *dst = aligned_alloc(64, 64);
    assert(src && dst);
    esp_display_present_layout_t layout = {4, 4, 8, ESP_DISPLAY_PRESENT_FORMAT_RGB565,
                                           ESP_DISPLAY_PRESENT_ORDER_NATIVE
                                          };
    esp_display_present_copy_request_t request = {
        .src = {src, 32, layout}, .dst = {dst, 64, layout}, .src_area = {0, 0, 4, 4},
    };
    const int stages[] = {
        ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_UNALIGNED,
        ESP_CACHE_MSYNC_FLAG_DIR_C2M,
        ESP_CACHE_MSYNC_FLAG_DIR_M2C,
    };
    for (size_t i = 0; i < sizeof(stages) / sizeof(stages[0]); ++i) {
        unsigned before = submissions;
        cache_error = ESP_FAIL;
        cache_error_flags = stages[i];
#if PRESENT_IDF_COLOR_CONVERT_DMA2D_API
        if (is_dma && i < 2) {
            assert(esp_display_present_executor_execute(executor, &request) == ESP_OK);
            assert(submissions == before + 1);
            continue;
        }
#else
        (void)is_dma;
#endif
        assert(esp_display_present_executor_execute(executor, &request) == ESP_FAIL);
        assert(submissions == before + (i == 2));
    }
    for (size_t i = 0; i < sizeof(stages) / sizeof(stages[0]); ++i) {
        unsigned before = submissions;
        cache_error = ESP_ERR_NOT_SUPPORTED;
        cache_error_flags = stages[i];
        assert(esp_display_present_executor_execute(executor, &request) == ESP_OK);
        assert(submissions == before + 1);
    }
    const esp_display_present_executor_dispatch_t dispatch = {executor, cpu};
    esp_display_present_executor_selection_t selected;
    memset(src, 0x38, 32);
    memset(dst, 0, 64);
    cache_error = ESP_FAIL;
    cache_error_flags = ESP_CACHE_MSYNC_FLAG_DIR_M2C;
    poison_on_invalidate_failure = true;
    assert(esp_display_present_executor_run(&dispatch, &request, &selected) == ESP_FAIL);
    assert(selected.executor == executor && !selected.used_fallback && dst[0] == 0xef);
    assert(!memcmp(src + 1, dst + 1, 31));
    poison_on_invalidate_failure = false;
    cache_error = ESP_OK;
    cache_error_flags = 0;
    free(src);
    free(dst);
}

#if !PRESENT_IDF_DMA2D_ALIGNMENT_API
static void verify_legacy_memory(esp_display_present_executor_t *executor, esp_display_present_executor_t *cpu)
{
    uint8_t *src = aligned_alloc(64, 128), *dst = aligned_alloc(64, 128);
    assert(src && dst);
    memset(src, 0x79, 128);
    const esp_display_present_layout_t layout = {32, 2, 64, ESP_DISPLAY_PRESENT_FORMAT_RGB565,
                                                 ESP_DISPLAY_PRESENT_ORDER_NATIVE
                                                };
    esp_display_present_copy_request_t request = {
        .src = {src, 128, layout}, .dst = {dst, 128, layout}, .src_area = {0, 0, 32, 2},
    };
    const esp_display_present_executor_dispatch_t dispatch = {executor, cpu};
    esp_display_present_executor_selection_t selected;
    psram_source = src;
    psram_destination = dst;
    unsigned before = submissions, before_sync = syncs;
    assert(esp_display_present_executor_run(&dispatch, &request, &selected) == ESP_OK);
#if CONFIG_SPIRAM_ECC_ENABLE
    assert(selected.used_fallback && selected.primary_reason == ESP_DISPLAY_PRESENT_EXEC_MEMORY);
    assert(submissions == before && syncs == before_sync);
#else
    assert(!selected.used_fallback && submissions == before + 1 && syncs > before_sync);
#endif
    assert(!memcmp(src, dst, 128));

    /* Strict external memory is rejected before either cache or DMA access,
     * even if this individual rectangle happens to be aligned. */
    flash_encrypted = true;
    before = submissions;
    before_sync = syncs;
    assert(esp_display_present_executor_run(&dispatch, &request, &selected) == ESP_OK);
    assert(selected.used_fallback && selected.primary_reason == ESP_DISPLAY_PRESENT_EXEC_MEMORY);
    assert(submissions == before && syncs == before_sync);
    flash_encrypted = false;
    psram_source = psram_destination = NULL;

    unmapped_pointer = src;
    assert(esp_display_present_executor_run(&dispatch, &request, &selected) == ESP_OK);
    assert(selected.used_fallback && selected.primary_reason == ESP_DISPLAY_PRESENT_EXEC_MEMORY);
    assert(submissions == before && syncs == before_sync);
    unmapped_pointer = NULL;
    assert(esp_display_present_executor_run(&dispatch, &request, &selected) == ESP_OK);
    assert(!selected.used_fallback && submissions == before + 1);
    free(src);
    free(dst);
}
#endif

typedef struct {
    esp_display_present_executor_t *executor;
    esp_display_present_copy_request_t request;
    esp_err_t result;
} copy_thread_t;

typedef struct {
    present_copy_queue_t *queue;
    unsigned calls;
    esp_err_t result;
} inline_observer_t;

static void inline_work(void *context)
{
    (void)context;
}

static bool inline_completed(void *context, present_copy_handle_t handle, esp_err_t result, bool isr)
{
    inline_observer_t *observer = context;
    assert(!isr && handle.slot == 1);
    observer->calls++;
    observer->result = result;
    return false;
}

static void verify_inline_hardware(esp_display_present_executor_t *executor)
{
    uint8_t *src = aligned_alloc(64, 128), *dst = aligned_alloc(64, 128);
    assert(src && dst);
    memset(src, 0x47, 128);
    const esp_display_present_layout_t layout = {32, 2, 64, ESP_DISPLAY_PRESENT_FORMAT_RGB565,
                                                 ESP_DISPLAY_PRESENT_ORDER_NATIVE
                                                };
    const esp_display_present_copy_request_t request = {
        .src = {src, 128, layout}, .dst = {dst, 128, layout}, .src_area = {0, 0, 32, 2},
    };
    assert(esp_display_present_executor_execute(executor, &request) == ESP_OK);
    assert(!memcmp(src, dst, 128));
    memset(dst, 0, 128);

    inline_observer_t observer = {0};
    const present_copy_queue_config_t config = {
        .max_jobs = 1, .external_worker = true, .on_work = inline_work,
        .execute = esp_display_present_executor_execute, .execute_user = executor,
        .on_done = inline_completed, .done_user = &observer,
    };
    assert(present_copy_queue_create(&config, &observer.queue) == ESP_OK);
    present_copy_handle_t handle;
    esp_err_t result = ESP_FAIL;
    assert(present_copy_queue_submit(observer.queue, &request, &handle) == ESP_OK);
    assert(present_copy_queue_run_one(observer.queue));
    assert(observer.calls == 1 && observer.result == ESP_OK && !memcmp(src, dst, 128));
    assert(present_copy_queue_take(observer.queue, handle, &result) == ESP_OK && result == ESP_OK);
    driver_error = ESP_FAIL;
    assert(present_copy_queue_submit(observer.queue, &request, &handle) == ESP_OK);
    assert(present_copy_queue_run_one(observer.queue));
    assert(observer.calls == 2 && observer.result == ESP_FAIL);
    assert(present_copy_queue_take(observer.queue, handle, &result) == ESP_OK && result == ESP_FAIL);
    driver_error = ESP_OK;
    assert(present_copy_queue_stop(observer.queue, 0) == ESP_OK);
    assert(present_copy_queue_destroy(observer.queue) == ESP_OK);
    free(src);
    free(dst);
}

static void *execute_copy(void *context)
{
    copy_thread_t *copy = context;
    copy->result = esp_display_present_executor_execute(copy->executor, &copy->request);
    assert(cache_stage == 0);
    return NULL;
}

static void verify_instance_isolation(bool is_dma, esp_display_present_executor_t *cpu)
{
    esp_err_t (*create)(esp_display_present_executor_t **) = is_dma ?
                                                             esp_display_present_executor_dma2d_create : esp_display_present_executor_ppa_create;
    copy_thread_t copies[2] = {0};
    for (unsigned i = 0; i < 2; ++i) {
        assert(create(&copies[i].executor) == ESP_OK);
        uint8_t *src = aligned_alloc(64, 128), *dst = aligned_alloc(64, 128);
        assert(src && dst);
        memset(src, 0x5a + i, 128);
        memset(dst, 0, 128);
        esp_display_present_layout_t layout = {32, 2, 64, ESP_DISPLAY_PRESENT_FORMAT_RGB565,
                                               ESP_DISPLAY_PRESENT_ORDER_NATIVE
                                              };
        copies[i].request = (esp_display_present_copy_request_t) {
            .src = {src, 128, layout}, .dst = {dst, 128, layout}, .src_area = {0, 0, 32, 2},
        };
    }

    psram_source = copies[1].request.src.pixels;
    psram_destination = copies[1].request.dst.pixels;
    bool expect_fallback = !is_dma;
#if !PRESENT_IDF_DMA2D_ALIGNMENT_API
    expect_fallback = false;
#if CONFIG_SPIRAM_ECC_ENABLE
    expect_fallback = true;
#endif
#endif
    if (expect_fallback) {
        esp_display_present_executor_dispatch_t dispatch = {copies[1].executor, cpu};
        esp_display_present_executor_selection_t selected;
        unsigned before = submissions, before_sync = syncs;
        assert(esp_display_present_executor_run(&dispatch, &copies[1].request, &selected) == ESP_OK);
        assert(selected.used_fallback && selected.primary_reason == ESP_DISPLAY_PRESENT_EXEC_MEMORY);
        assert(submissions == before && syncs == before_sync);
        assert(!memcmp(psram_source, psram_destination, 128));
        memset(copies[1].request.dst.pixels, 0, 128);
        psram_source = psram_destination = NULL;
    }

    /* B enters the driver first and stays active while A executes and unregisters. */
    hold_client = last_client;
    release_client = false;
    check_cache_order = true;
#if defined(PRESENT_IDF_COLOR_CONVERT_DMA2D_API) && PRESENT_IDF_COLOR_CONVERT_DMA2D_API
    check_cache_order_no_c2m = is_dma;
#else
    check_cache_order_no_c2m = false;
#endif
    pthread_t thread;
    assert(!pthread_create(&thread, NULL, execute_copy, &copies[1]));
    pthread_mutex_lock(&clients_lock);
    while (!hold_client->active) {
        pthread_cond_wait(&clients_changed, &clients_lock);
    }
    pthread_mutex_unlock(&clients_lock);
    (void)execute_copy(&copies[0]);
    assert(copies[0].result == ESP_OK);
    assert(!memcmp(copies[0].request.src.pixels, copies[0].request.dst.pixels, 128));
    assert(esp_display_present_executor_destroy(copies[0].executor) == ESP_OK);
    assert(((uint8_t *)copies[1].request.dst.pixels)[0] == 0);

    pthread_mutex_lock(&clients_lock);
    release_client = true;
    pthread_cond_broadcast(&clients_changed);
    pthread_mutex_unlock(&clients_lock);
    assert(!pthread_join(thread, NULL));
    assert(copies[1].result == ESP_OK);
    assert(!memcmp(copies[1].request.src.pixels, copies[1].request.dst.pixels, 128));
    hold_client = NULL;
    memset(copies[1].request.dst.pixels, 0, 128);
    (void)execute_copy(&copies[1]);
    assert(copies[1].result == ESP_OK);
    assert(!memcmp(copies[1].request.src.pixels, copies[1].request.dst.pixels, 128));
    assert(esp_display_present_executor_destroy(copies[1].executor) == ESP_OK);
    psram_source = psram_destination = NULL;
    check_cache_order = false;
    check_cache_order_no_c2m = false;
    for (unsigned i = 0; i < 2; ++i) {
        free((void *)copies[i].request.src.pixels);
        free(copies[i].request.dst.pixels);
    }
}
#endif

#if PRESENT_HOST_DMA2D
static void verify_dma_retry_and_drain(esp_display_present_executor_t *executor)
{
    uint8_t *src = aligned_alloc(64, 64), *dst = aligned_alloc(64, 64);
    assert(src && dst);
    for (unsigned i = 0; i < 64; i++) {
        src[i] = (uint8_t)i;
    }
    esp_display_present_layout_t layout = {4, 4, 8, ESP_DISPLAY_PRESENT_FORMAT_RGB565,
                                           ESP_DISPLAY_PRESENT_ORDER_NATIVE
                                          };
    esp_display_present_copy_request_t request = {
        .src = {src, 32, layout}, .dst = {dst, 64, layout},
        .src_area = {0, 0, 4, 4},
    };
    memset(dst, 0xa5, 64);
    unsigned before = submissions;
    dma_busy_count = 1;
    assert(esp_display_present_executor_execute(executor, &request) == ESP_OK);
    assert(dma_busy_count == 0 && submissions == before + 2);
    assert(!memcmp(src, dst, 32));

    present_copy_queue_t *queue;
    present_copy_queue_config_t config = {
        .max_jobs = 1,
        .execute = esp_display_present_executor_execute, .execute_user = executor,
    };
    assert(present_copy_queue_create(&config, &queue) == ESP_OK);
    memset(dst, 0xa5, 64);
    pthread_mutex_lock(&dma_lock);
    dma_deferred = true;
    dma_entered = false;
    pthread_mutex_unlock(&dma_lock);
    present_copy_handle_t handle;
    assert(present_copy_queue_submit(queue, &request, &handle) == ESP_OK);
    pthread_mutex_lock(&dma_lock);
    while (!dma_entered) {
        pthread_cond_wait(&dma_changed, &dma_lock);
    }
    mock_dma_request_t pending = dma_pending;
    mock_dma_callback_t callback = dma_pending_cb;
    mock_dma_handle_t handle_dma = dma_pending_handle;
    void *user = dma_pending_user;
    dma_deferred = false;
    pthread_mutex_unlock(&dma_lock);
    esp_err_t status = ESP_FAIL;
    /* Exceed the former 1 s executor wait while the accepted DMA copy still
     * owns both buffers. The stop caller must time out without retiring it. */
    assert(present_copy_queue_stop(queue, 1200) == ESP_ERR_TIMEOUT);
    assert(present_copy_queue_source_busy(queue, src, &request.src_area));
    /* Withhold the driver's callback: deadlines may expire, ownership may not. */
    for (unsigned i = 0; i < 3; ++i) {
        assert(present_copy_queue_take(queue, handle, &status) == ESP_ERR_TIMEOUT);
        assert(present_copy_queue_cancel(queue, handle, &status) == ESP_ERR_TIMEOUT);
        assert(present_copy_queue_stop(queue, 0) == ESP_ERR_TIMEOUT);
        assert(present_copy_queue_destroy(queue) == ESP_ERR_INVALID_STATE);
    }
    assert(dst[0] == 0xa5);
    paint(pending.src_buffer, pending.src_stride * 2, pending.dst_buffer, pending.dst_stride * 2,
          pending.src_x, pending.src_y, pending.copy_width, pending.copy_height,
          pending.dst_x, pending.dst_y, 0, 2, false);
    /* Even if pixels were written, missing notification still isn't completion. */
    assert(present_copy_queue_take(queue, handle, &status) == ESP_ERR_TIMEOUT);
    assert(present_copy_queue_destroy(queue) == ESP_ERR_INVALID_STATE);
    callback(handle_dma, NULL, user); /* Late completion safely permits drain/release. */
    assert(present_copy_queue_stop(queue, UINT32_MAX) == ESP_OK);
    assert(!memcmp(src, dst, 32));
    assert(present_copy_queue_take(queue, handle, &status) == ESP_OK && status == ESP_OK);
    assert(present_copy_queue_destroy(queue) == ESP_OK);
    free(src);
    free(dst);
}
#endif
static void verify(esp_display_present_executor_t *e, esp_display_present_executor_t *cpu, bool is_dma)
{
    uint8_t *src = aligned_alloc(64, 192), *dst = aligned_alloc(64, 192), expected[192];
    assert(src && dst);
    for (size_t i = 0; i < 192; i++) {
        src[i] = (uint8_t)i;
    }
    esp_display_present_executor_caps_t caps;
    assert(esp_display_present_executor_get_caps(e, &caps) == ESP_OK);
    assert(caps.format_mask == 3 && caps.rotation_mask == (is_dma ? 1 : 15));
    assert(caps.swap_format_mask == (e == cpu ? 3u : (is_dma ? 0u : (1u << ESP_DISPLAY_PRESENT_FORMAT_RGB565))));
    for (unsigned bpp = 2; bpp <= 3; bpp++) {
        for (unsigned rot = 0; rot < 4; rot++) {
            for (unsigned swap = 0; swap < 2; swap++) {
                esp_display_present_layout_t layout = {5, 5, 6 * bpp, bpp == 2 ? ESP_DISPLAY_PRESENT_FORMAT_RGB565 : ESP_DISPLAY_PRESENT_FORMAT_RGB888, ESP_DISPLAY_PRESENT_ORDER_NATIVE};
                esp_display_present_copy_request_t r = {.src = {src, 192, layout}, .dst = {dst, 192, layout},
                                                        .src_area = {1, 1, 3, 2}, .dst_x = 1, .dst_y = 1, .rotation = rot
                                                       };
                if (swap) {
                    r.dst.layout.byte_order = ESP_DISPLAY_PRESENT_ORDER_SWAPPED;
                }
                memset(dst, 0xa5, 192);
                memset(expected, 0xa5, 192);
                esp_display_present_executor_reason_t why;
#if PRESENT_HOST_PPA || PRESENT_HOST_DMA2D
                unsigned before = submissions, before_sync = syncs;
#endif
                bool unsupported_transform = is_dma ? (rot || swap) : (e != cpu && bpp == 3 && swap);
                bool unsupported_capacity = false;
#if PRESENT_IDF_COLOR_CONVERT_DMA2D_API
                /* An 18-byte RGB888 stride needs a 32-row aligned driver picture,
                 * which cannot fit this 192-byte borrowed destination. */
                unsupported_capacity = is_dma && !rot && !swap && bpp == 3;
#endif
                bool fallback = unsupported_transform || unsupported_capacity;
                esp_err_t error = esp_display_present_executor_probe(e, &r, &why);
                assert(error == (fallback ? ESP_ERR_NOT_SUPPORTED : ESP_OK));
                assert(why == (unsupported_transform ? ESP_DISPLAY_PRESENT_EXEC_TRANSFORM :
                               unsupported_capacity ? ESP_DISPLAY_PRESENT_EXEC_CAPACITY : ESP_DISPLAY_PRESENT_EXEC_SUPPORTED));
                assert(!memcmp(dst, expected, 192));
#if PRESENT_HOST_PPA || PRESENT_HOST_DMA2D
                assert(submissions == before && syncs == before_sync);
#endif
                esp_display_present_executor_dispatch_t dispatch = {e, NULL};
                esp_display_present_executor_selection_t selected;
                assert(esp_display_present_executor_select(&dispatch, &r, &selected) == error);
                if (error) {
                    assert(!selected.executor);
                }
                dispatch.fallback = cpu;
                assert(esp_display_present_executor_run(&dispatch, &r, &selected) == ESP_OK);
                assert(selected.executor == (fallback ? cpu : e));
                assert(selected.used_fallback == fallback);
                paint(src, layout.stride_bytes, expected, layout.stride_bytes, 1, 1, 3, 2, 1, 1, rot, bpp, swap);
                assert(!memcmp(dst, expected, 192));
                r.src_area.width = 100;
                assert(esp_display_present_executor_run(&dispatch, &r, &selected) == ESP_ERR_INVALID_ARG);
                assert(!selected.executor && selected.primary_reason == ESP_DISPLAY_PRESENT_EXEC_INVALID_REQUEST);
            }
        }
    }
#if PRESENT_HOST_PPA || PRESENT_HOST_DMA2D
    if (e != cpu) {
        esp_display_present_layout_t l = {4, 4, 8, ESP_DISPLAY_PRESENT_FORMAT_RGB565, ESP_DISPLAY_PRESENT_ORDER_NATIVE};
        esp_display_present_copy_request_t r = {.src = {src, 32, l}, .dst = {dst, 64, l}, .src_area = {0, 0, 4, 4}};
        esp_display_present_executor_dispatch_t d = {e, cpu};
        esp_display_present_executor_selection_t selected;
        unsigned before = submissions, before_sync = syncs;
        assert(esp_display_present_executor_select(&d, &r, &selected) == ESP_OK && selected.executor == e);
        assert(submissions == before && syncs == before_sync);
        memset(dst, 0xa5, 192);
        driver_error = ESP_FAIL;
        assert(esp_display_present_executor_run(&d, &r, &selected) == ESP_FAIL);
        assert(selected.executor == e && !selected.used_fallback && dst[0] == 0xa5);
        driver_error = ESP_OK;
        strict_alignment = 16;
        assert(esp_display_present_executor_select(&d, &r, &selected) == ESP_OK && selected.used_fallback);
#if PRESENT_IDF_DMA2D_ALIGNMENT_API
        assert(selected.primary_reason == (is_dma ? ESP_DISPLAY_PRESENT_EXEC_ALIGNMENT : ESP_DISPLAY_PRESENT_EXEC_MEMORY));
#else
        assert(selected.primary_reason == ESP_DISPLAY_PRESENT_EXEC_MEMORY);
#endif
        if (!is_dma) {
            /* IDF PPA SRM rejects strict MSPI memory even when every row and
             * the complete window are individually aligned: macroblocks
             * inside SRM cannot preserve that alignment. */
            esp_display_present_layout_t aligned = {8, 2, 16, ESP_DISPLAY_PRESENT_FORMAT_RGB565, ESP_DISPLAY_PRESENT_ORDER_NATIVE};
            esp_display_present_copy_request_t aligned_request = {
                .src = {src, 32, aligned}, .dst = {dst, 64, aligned}, .src_area = {0, 0, 8, 2},
            };
            unsigned prior = submissions;
            assert(esp_display_present_executor_run(&d, &aligned_request, &selected) == ESP_OK);
            assert(selected.used_fallback && selected.primary_reason == ESP_DISPLAY_PRESENT_EXEC_MEMORY);
            assert(submissions == prior && memcmp(src, dst, 32) == 0);
        }
        strict_alignment = 1;
        unregister_error = ESP_FAIL;
        assert(esp_display_present_executor_destroy(e) == ESP_FAIL);
        assert(esp_display_present_executor_run(&d, &r, &selected) == ESP_OK && selected.executor == e);
        unregister_error = ESP_OK;
    }
#endif
    free(src);
    free(dst);
}
/* Arbitrary injected executor: chooser must not depend on built-in kind enums. */
typedef struct {
    unsigned calls;
    esp_err_t probe_error, execute_error;
} injected_t;
static esp_err_t injected_caps(void *context, esp_display_present_executor_caps_t *c)
{
    (void)context;
    *c = (esp_display_present_executor_caps_t) {
        .name = "injected"
    };
    return ESP_OK;
}
static esp_err_t injected_probe(void *context, const esp_display_present_copy_request_t *r, esp_display_present_executor_reason_t *why)
{
    (void)r;
    injected_t *i = context;
    *why = i->probe_error ? ESP_DISPLAY_PRESENT_EXEC_LAYOUT : ESP_DISPLAY_PRESENT_EXEC_SUPPORTED;
    return i->probe_error;
}
static esp_err_t injected_execute(void *context, const esp_display_present_copy_request_t *r)
{
    (void)r;
    injected_t *i = context;
    i->calls++;
    return i->execute_error;
}
static esp_err_t injected_destroy(void *context)
{
    (void)context;
    return ESP_OK;
}
static void injection(esp_display_present_executor_t *cpu)
{
    const esp_display_present_executor_ops_t ops = {injected_caps, injected_probe, injected_execute, injected_destroy};
    injected_t state = {0};
    esp_display_present_executor_t e = {&ops, &state};
    uint16_t src = 0x1234, dst = 0;
    esp_display_present_layout_t l = {1, 1, 2, ESP_DISPLAY_PRESENT_FORMAT_RGB565, ESP_DISPLAY_PRESENT_ORDER_NATIVE};
    esp_display_present_copy_request_t r = {.src = {&src, 2, l}, .dst = {&dst, 2, l}, .src_area = {0, 0, 1, 1}};
    esp_display_present_executor_dispatch_t d = {&e, cpu};
    esp_display_present_executor_selection_t selected;
    state.probe_error = ESP_ERR_INVALID_STATE;
    assert(esp_display_present_executor_run(&d, &r, &selected) == ESP_ERR_INVALID_STATE && !state.calls && dst == 0);
    state.probe_error = ESP_OK;
    state.execute_error = ESP_ERR_NOT_SUPPORTED;
    assert(esp_display_present_executor_run(&d, &r, &selected) == ESP_ERR_NOT_SUPPORTED && state.calls == 1 && dst == 0);
    state.probe_error = ESP_ERR_NOT_SUPPORTED;
    assert(esp_display_present_executor_run(&d, &r, &selected) == ESP_OK && selected.used_fallback && dst == src);
    assert(esp_display_present_executor_destroy(&e) == ESP_OK);
}

#if PRESENT_HOST_PPA || PRESENT_HOST_DMA2D
#define CPU_CONCURRENT_INCLUDE_PTHREAD 1
#endif
#ifndef CPU_CONCURRENT_INCLUDE_PTHREAD
#include <pthread.h>
#endif

typedef struct {
    esp_display_present_executor_t *cpu;
    unsigned tid;
} cpu_worker_arg_t;

static void *cpu_concurrent_worker(void *arg)
{
    cpu_worker_arg_t *w = arg;
    uint8_t src[192], dst[192], expected[192];
    for (size_t i = 0; i < sizeof(src); ++i) {
        src[i] = (uint8_t)(i + w->tid * 17u);
    }
    esp_display_present_executor_dispatch_t dispatch = {w->cpu, NULL};
    for (unsigned iter = 0; iter < 32; ++iter) {
        for (unsigned bpp = 2; bpp <= 3; ++bpp) {
            for (unsigned rot = 0; rot < 4; ++rot) {
                bool swap = ((iter + rot) & 1) != 0;
                esp_display_present_layout_t sl = {5, 5, 6 * bpp, bpp == 2 ? ESP_DISPLAY_PRESENT_FORMAT_RGB565 : ESP_DISPLAY_PRESENT_FORMAT_RGB888, ESP_DISPLAY_PRESENT_ORDER_NATIVE};
                esp_display_present_layout_t dl = sl;
                dl.byte_order = swap ? ESP_DISPLAY_PRESENT_ORDER_SWAPPED : ESP_DISPLAY_PRESENT_ORDER_NATIVE;
                esp_display_present_copy_request_t r = {
                    .src = {src, sizeof(src), sl}, .dst = {dst, sizeof(dst), dl},
                    .src_area = {1, 1, 3, 2}, .dst_x = 1, .dst_y = 1, .rotation = rot,
                };
                memset(dst, 0xa5, sizeof(dst));
                memset(expected, 0xa5, sizeof(expected));
                esp_display_present_executor_selection_t sel;
                if ((iter + w->tid) & 1) {
                    assert(esp_display_present_executor_run(&dispatch, &r, &sel) == ESP_OK);
                    assert(sel.executor == w->cpu && !sel.used_fallback);
                } else {
                    assert(esp_display_present_executor_execute(w->cpu, &r) == ESP_OK);
                }
                paint(src, sl.stride_bytes, expected, dl.stride_bytes, 1, 1, 3, 2, 1, 1, rot, bpp, swap);
                assert(memcmp(dst, expected, sizeof(dst)) == 0);
            }
        }
    }
    return NULL;
}

static void cpu_concurrent_and_validation(esp_display_present_executor_t *cpu)
{
    pthread_t threads[4];
    cpu_worker_arg_t args[4];
    for (unsigned i = 0; i < 4; ++i) {
        args[i] = (cpu_worker_arg_t) {
            cpu, i
        };
        assert(pthread_create(&threads[i], NULL, cpu_concurrent_worker, &args[i]) == 0);
    }
    for (unsigned i = 0; i < 4; ++i) {
        assert(pthread_join(threads[i], NULL) == 0);
    }
    uint8_t src[32] = {0x12, 0x34}, dst[32];
    memset(dst, 0xb6, sizeof(dst));
    esp_display_present_layout_t l = {2, 2, 4, ESP_DISPLAY_PRESENT_FORMAT_RGB565, ESP_DISPLAY_PRESENT_ORDER_NATIVE};
    esp_display_present_copy_request_t bad = {.src = {src, sizeof(src), l}, .dst = {dst, sizeof(dst), l}, .src_area = {0, 0, 5, 2}};
    assert(esp_display_present_executor_execute(cpu, &bad) == ESP_ERR_INVALID_ARG);
    bad.src_area.width = 2;
    bad.src.pixels = NULL;
    assert(esp_display_present_executor_execute(cpu, &bad) == ESP_ERR_INVALID_ARG);
    bad.src.pixels = src;
    bad.dst.pixels = src;
    bad.rotation = ESP_DISPLAY_PRESENT_ENGINE_ROTATE_90;
    assert(esp_display_present_executor_execute(cpu, &bad) == ESP_ERR_INVALID_ARG);
    assert(cpu->ops->execute(cpu->context, &bad) == ESP_ERR_INVALID_ARG);
    bad.src.pixels = NULL;
    assert(cpu->ops->execute(cpu->context, &bad) == ESP_ERR_INVALID_ARG);
    for (size_t i = 0; i < sizeof(dst); ++i) {
        assert(dst[i] == 0xb6);
    }
}

int main(void)
{
    esp_display_present_executor_t *cpu, *e;
    assert(esp_display_present_executor_cpu_create(&cpu) == ESP_OK);
    verify(cpu, cpu, false);
    cpu_concurrent_and_validation(cpu);
    injection(cpu);
    assert(esp_display_present_executor_ppa_create(NULL) == ESP_ERR_INVALID_ARG);
    e = NULL;
#if PRESENT_HOST_PPA
    assert(esp_display_present_executor_ppa_create(&e) == ESP_OK);
    verify(e, cpu, false);
    verify_cache_bands(e, false);
    verify_cache_failures(e, cpu, false);
#if !PRESENT_IDF_DMA2D_ALIGNMENT_API
    verify_legacy_memory(e, cpu);
#endif
    verify_fifo_boundary(e, cpu);
    verify_rotated_fifo_tail(e, cpu);
    verify_inline_hardware(e);
    assert(esp_display_present_executor_destroy(e) == ESP_OK);
    verify_instance_isolation(false, cpu);
#else
    assert(esp_display_present_executor_ppa_create(&e) == ESP_ERR_NOT_SUPPORTED && !e);
#endif
    e = NULL;
#if PRESENT_HOST_DMA2D
    assert(esp_display_present_executor_dma2d_create(&e) == ESP_OK);
    verify(e, cpu, true);
    verify_cache_bands(e, true);
#if PRESENT_IDF_COLOR_CONVERT_DMA2D_API
    verify_color_destination_rows(e, cpu);
#endif
    verify_cache_failures(e, cpu, true);
#if !PRESENT_IDF_DMA2D_ALIGNMENT_API
    verify_legacy_memory(e, cpu);
#endif
    verify_dma_retry_and_drain(e);
    verify_inline_hardware(e);
    assert(esp_display_present_executor_destroy(e) == ESP_OK);
    verify_instance_isolation(true, cpu);
#else
    assert(esp_display_present_executor_dma2d_create(&e) == ESP_ERR_NOT_SUPPORTED && !e);
#endif
    assert(esp_display_present_executor_destroy(cpu) == ESP_OK);
    puts("executor matrix: capability, pure probe, injection, fallback, pixels and teardown passed");
    return 0;
}
