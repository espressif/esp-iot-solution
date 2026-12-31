/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 * SPDX-License-Identifier: Apache-2.0
 */
#include "core/present_control.h"
#include "resources/present_resources.h"
#include "config/present_mode.h"
#include "config/present_defaults.h"
#include "platform/present_os.h"
#include "backend/present_records.h"
#include "resources/present_memory.h"
#include "core/present_engine.h"
#include "platform/lcd/present_lcd_io.h"
#include "esp_lcd_io_spi.h"
#include "platform/te/present_te_sync.h"
#include "platform/lcd/present_lcd_fb_scanout.h"
#include <string.h>
#ifndef PRESENT_HOST
#include "esp_heap_caps.h"
#include "esp_log.h"
#include <inttypes.h>
#endif

/* Guard the entire adapter lifetime so single-backend images can discard
 * unrelated panel drivers, including probe and teardown entry points. */
enum {
    FB_LINKED = PRESENT_LINKED_KIND(ESP_DISPLAY_PRESENT_ENGINE_FB) == ESP_DISPLAY_PRESENT_ENGINE_FB,
    TE_LINKED = PRESENT_LINKED_KIND(ESP_DISPLAY_PRESENT_ENGINE_TE) == ESP_DISPLAY_PRESENT_ENGINE_TE,
    IO_LINKED = TE_LINKED || PRESENT_LINKED_KIND(ESP_DISPLAY_PRESENT_ENGINE_REGION) == ESP_DISPLAY_PRESENT_ENGINE_REGION,
};

struct present_resources {
    esp_display_present_engine_t *presenter;
    esp_display_present_lcd_fb_scanout_t *scanout;
    esp_display_present_lcd_io_t *spi;
    esp_display_present_te_sync_context_t *te;
    esp_display_present_te_sync_config_t te_config;
    bool te_required, te_armed;
    esp_display_present_executor_t *cpu, *dma2d, *ppa;
    bool dma2d_attempted, ppa_attempted;
    esp_display_present_executor_dispatch_t dispatch;
    present_lock_t lock;
    present_resource_status_t status;
    void *buffers[3];
};

static esp_err_t te_admit(void *user, size_t bytes, uint64_t after, uint64_t *edge)
{
    present_resources_t *resources = user;
    return resources && resources->te ? esp_display_present_te_sync_admit(resources->te, bytes, after, edge) : ESP_ERR_TIMEOUT;
}
static void te_start(void *user)
{
    present_resources_t *resources = user;
    esp_display_present_te_sync_record_tx_start(resources->te);
}
static void PRESENT_ISR_ATTR te_done(void *user, esp_err_t error)
{
    present_resources_t *resources = user;
    if (error == ESP_OK) {
        esp_display_present_te_sync_record_tx_done(resources->te);
    } else {
        esp_display_present_te_sync_abort_tx(resources->te);
    }
}
static bool te_has_phase_timer(void *user)
{
    present_resources_t *resources = user;
    return resources && resources->te && esp_display_present_te_sync_has_phase_timer(resources->te);
}
static bool PRESENT_ISR_ATTR te_wakeup(void *user, bool isr)
{
    present_resources_t *resources = user;
    if (isr) {
        return esp_display_present_engine_notify_te_isr(resources->presenter, present_now_us());
    }
    esp_display_present_engine_notify_te(resources->presenter, present_now_us());
    return false;
}

/* Transport facts remain separate from CPU-readable PSRAM staged by Present. */
static bool io_direct_psram(const esp_display_present_hw_config_t *hw)
{
    bool direct = hw->spi_psram_dma_direct;
#ifdef ESP_LCD_SPI_IO_HAS_MEMORY_INFO
    esp_lcd_panel_io_spi_memory_info_t memory;
    if (esp_lcd_panel_io_spi_get_memory_info(hw->io, &memory) == ESP_OK) {
        direct = memory.psram_dma_direct;
    }
#endif
    return direct;
}

/* Per-slot budget, physical whole rows. Never grow beyond the fixed target. */
static size_t io_band_bytes(const esp_display_presenter_config_t *input)
{
    bool quarter = (input->target.hw.rotation / 90) & 1;
    size_t row = (size_t)(quarter ? input->height : input->width) *
                 (input->pixel_format == ESP_DISPLAY_PRESENT_PIXEL_FORMAT_RGB565 ? 2 : 3);
    size_t height = quarter ? input->width : input->height;
    return present_default_io_stage_bytes(row, height);
}

static esp_display_present_plan_memory_t preferred_external_memory(size_t bytes, size_t count)
{
    return present_psram_can_fit(bytes, count) ? ESP_DISPLAY_PRESENT_MEMORY_EXTERNAL : ESP_DISPLAY_PRESENT_MEMORY_INTERNAL_DMA;
}
static size_t default_tiles(bool overlap, esp_display_present_plan_memory_t memory, size_t bytes, size_t staging, uint32_t *degradation)
{
#ifdef PRESENT_HOST
    (void)overlap;
    (void)memory;
    (void)bytes;
    (void)staging;
    (void)degradation;
    return 2;
#else
    if (!overlap) {
        return 2;    /* REGION default; submission follows the final count. */
    }
    if (portNUM_PROCESSORS < 2) {
        *degradation |= ESP_DISPLAY_PRESENT_DEGRADE_TILE_SINGLE_CORE;
        return 1;
    }
    if (memory == ESP_DISPLAY_PRESENT_MEMORY_EXTERNAL) {
        bytes = 0;
    }
    if (staging <= SIZE_MAX - 128 * 1024 && bytes <= (SIZE_MAX - staging - 128 * 1024) / 2 &&
            heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA) >= bytes * 2 + staging + 128 * 1024) {
        return 2;
    }
    *degradation |= ESP_DISPLAY_PRESENT_DEGRADE_TILE_HEADROOM;
    return 1;
#endif
}

/* Memory and layout are already selected. No IO/heap query or task creation.
 * Keep transmission staging distinct from pixel conversion requirements. */
static void resolve_pixel_path(esp_display_present_plan_config_t *plan)
{
    esp_display_present_backend_config_t *backend = &plan->presenter.backend;
    backend->tx_staging = false;
    backend->async_copy = true;
    backend->in_place = false;
    if (plan->presenter.backend_kind != ESP_DISPLAY_PRESENT_ENGINE_REGION) {
        return;
    }

    /* REGION conversion is emitted by the IO adapter in bounded physical
     * bands. Input memory/rotation no longer create a pixel task or X pool. */
    backend->async_copy = false;
}

/* Derive queue sharing and output context from the final resource counts. */
static void resolve_worker_policy(esp_display_present_plan_config_t *plan)
{
    esp_display_present_backend_config_t *backend = &plan->presenter.backend;
    backend->copy_on_backend_worker = false;
    if (plan->presenter.backend_kind == ESP_DISPLAY_PRESENT_ENGINE_FB) {
        backend->copy_on_backend_worker = true;
    } else if (plan->presenter.backend_kind == ESP_DISPLAY_PRESENT_ENGINE_TE) {
        backend->copy_on_backend_worker = plan->resources.image_count == 1;
    }

#if CONFIG_ESP_DISPLAY_PRESENT_REGION_INLINE
    backend->deferred_submit = false;
#else
    bool region = plan->presenter.backend_kind == ESP_DISPLAY_PRESENT_ENGINE_REGION;
    backend->deferred_submit = region && plan->resources.tile_count == 2;
#endif
    plan->presenter.background_service = backend->async_copy || backend->deferred_submit;
#if CONFIG_IDF_TARGET_ESP32S3
    /* One draw tile cannot be rendered again until its CPU copy finishes.
     * Compose it in submit and keep the existing worker for TE and output. */
    if (plan->presenter.backend_kind == ESP_DISPLAY_PRESENT_ENGINE_TE &&
            plan->resources.tile_count == 1) {
        backend->async_copy = false;
        backend->copy_on_backend_worker = false;
    }
#endif

    /* All backend topologies share one application override. Zero snapshots
     * producer priority at creation/bind; frame processing never changes it. */
    plan->presenter.worker_priority = plan->presenter.background_service ?
                                      CONFIG_ESP_DISPLAY_PRESENT_BACKEND_TASK_PRIORITY : 0;
    plan->presenter.worker_stack_bytes = plan->presenter.background_service ?
                                         CONFIG_ESP_DISPLAY_PRESENT_BACKEND_TASK_STACK_SIZE : 0;
}

static esp_err_t plan_resources(const esp_display_presenter_config_t *input, bool bounce,
                                esp_display_present_plan_config_t *out, uint32_t *degradation)
{
    if (!input || !out || !input->width || !input->height ||
            input->pixel_format < ESP_DISPLAY_PRESENT_PIXEL_FORMAT_RGB565 || input->pixel_format > ESP_DISPLAY_PRESENT_PIXEL_FORMAT_RGB888 ||
            input->pixel_format != input->target.hw.input_pixel_format || input->max_damage_areas > UINT16_MAX ||
            input->target.drawbuf.buffers > 2 || input->target.drawbuf.te_compose_buffers > 2 ||
            input->target.fb.frame_buffer_count > 3) {
        return ESP_ERR_INVALID_ARG;
    }
    (void)bounce; /* Adapter queries authoritative RGB facts at creation. */
    const esp_display_present_hw_config_t *hw = &input->target.hw;
    if (hw->rotation != 0 && hw->rotation != 90 && hw->rotation != 180 && hw->rotation != 270) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_display_present_panel_t panel_type = hw->panel_type;
    if (panel_type == ESP_DISPLAY_PRESENT_PANEL_AUTO && hw->io) {
        panel_type = ESP_DISPLAY_PRESENT_PANEL_IO;
    }
    if (panel_type <= ESP_DISPLAY_PRESENT_PANEL_AUTO || panel_type > ESP_DISPLAY_PRESENT_PANEL_IO) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (hw->swap_bytes && input->pixel_format != ESP_DISPLAY_PRESENT_PIXEL_FORMAT_RGB565 &&
            panel_type != ESP_DISPLAY_PRESENT_PANEL_IO) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_display_present_target_config_t target = input->target;
    if (FB_LINKED && target.fb.mode == ESP_DISPLAY_PRESENT_MODE_AUTO && !target.fb.frame_buffer_count && hw->panel &&
            (panel_type == ESP_DISPLAY_PRESENT_PANEL_RGB || panel_type == ESP_DISPLAY_PRESENT_PANEL_MIPI_DSI)) {
        size_t count;
        esp_err_t error = present_lcd_fb_scanout_probe_buffers(hw->panel,
                                                               panel_type == ESP_DISPLAY_PRESENT_PANEL_RGB ? ESP_DISPLAY_PRESENT_LCD_FB_SCANOUT_RGB : ESP_DISPLAY_PRESENT_LCD_FB_SCANOUT_DSI,
                                                               target.fb.frame_buffers, &count);
        if (error != ESP_OK) {
            return error;
        }
        target.fb.frame_buffer_count = count;
    }
    present_mode_resolution_t mode;
    esp_err_t mode_error = present_mode_resolve_target(&target, &mode);
    if (mode_error != ESP_OK) {
        return mode_error;
    }
    bool te = mode.kind == ESP_DISPLAY_PRESENT_ENGINE_TE;
    bool framebuffer = mode.kind == ESP_DISPLAY_PRESENT_ENGINE_FB;
    if (framebuffer && !FB_LINKED) {
        return ESP_ERR_NOT_SUPPORTED;
    }
#if !defined(PRESENT_HOST) && !CONFIG_FREERTOS_UNICORE && !CONFIG_ESP_IPC_ENABLE
    if (framebuffer) {
        return ESP_ERR_NOT_SUPPORTED; /* Cannot join borrowed-panel ISRs safely. */
    }
#endif
    size_t bytes_per_pixel = input->pixel_format == ESP_DISPLAY_PRESENT_PIXEL_FORMAT_RGB565 ? 2 : 3;
    if ((size_t)input->width > SIZE_MAX / input->height / bytes_per_pixel) {
        return ESP_ERR_INVALID_SIZE;
    }
    /* Keep exact logical capacities. Accelerator probe must fall back to CPU
     * when its aligned destination window does not fit; never invent padding. */
    size_t rows = input->target.drawbuf.lines;
    if (!rows) {
        rows = present_default_tile_rows((size_t)input->width * bytes_per_pixel, input->height);
    }
    if (rows > input->height) {
        return ESP_ERR_INVALID_ARG;
    }
    bool partial = mode.contract == ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_PARTITION;
    size_t images = framebuffer ? mode.frame_buffers : te ? (input->target.drawbuf.te_compose_buffers ? input->target.drawbuf.te_compose_buffers : 1) : 0;
    bool allow_spare = framebuffer && !partial && images == 2;
    if (input->target.fb.frame_buffer_count && framebuffer &&
            input->target.fb.frame_buffer_count != images &&
            !(allow_spare && input->target.fb.frame_buffer_count == 3)) {
        return ESP_ERR_INVALID_ARG;
    }
    size_t tile_bytes = (size_t)input->width * rows * bytes_per_pixel;
    esp_display_present_plan_memory_t tile_memory = input->target.drawbuf.in_psram ? preferred_external_memory(tile_bytes, input->target.drawbuf.buffers ? input->target.drawbuf.buffers : 1) : ESP_DISPLAY_PRESENT_MEMORY_INTERNAL_DMA;
    esp_display_present_plan_memory_t image_memory = te ? preferred_external_memory((size_t)input->width * input->height * bytes_per_pixel, images) : ESP_DISPLAY_PRESENT_MEMORY_EXTERNAL;
    bool staged_te = TE_LINKED && te && image_memory == ESP_DISPLAY_PRESENT_MEMORY_EXTERNAL && !io_direct_psram(hw);
    bool region = mode.kind == ESP_DISPLAY_PRESENT_ENGINE_REGION;
    size_t staging = (staged_te || region) ? io_band_bytes(input) : 0;
    if ((staged_te || region) && !staging) {
        return ESP_ERR_INVALID_SIZE; /* One physical row cannot fit the bounded staging slot. */
    }
    size_t io_bytes = IO_LINKED && !framebuffer ? esp_display_present_lcd_io_memory(staging) : 0;
    if (io_bytes == SIZE_MAX) {
        return ESP_ERR_INVALID_SIZE;
    }
    size_t reserved = staging ? io_bytes : 0;
    if (te && image_memory == ESP_DISPLAY_PRESENT_MEMORY_INTERNAL_DMA) {
        size_t image_bytes = (size_t)input->width * input->height * bytes_per_pixel;
        if (images > (SIZE_MAX - reserved) / image_bytes) {
            return ESP_ERR_INVALID_SIZE;
        }
        reserved += image_bytes * images;
    }
    *out = (esp_display_present_plan_config_t) {
        .presenter = {
            .backend_kind = mode.kind,
            .mode = mode.engine_mode,
            .transfer_timeout_ms = input->transfer_timeout_ms ? input->transfer_timeout_ms : 1000,
            .timeout_ms = input->pipeline_acquire_timeout_ms ? input->pipeline_acquire_timeout_ms : 1000,
            .backend = {
                .width = input->width,
                .height = input->height,
                .tile_rows = rows,
                .render_contract = mode.engine_mode == ESP_DISPLAY_PRESENT_MODE_DEFAULT ? mode.contract : ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_PARTITION,
                .buffer_count = images,
                .max_frames = framebuffer ? images + 1 : 8,
                .format = input->pixel_format == ESP_DISPLAY_PRESENT_PIXEL_FORMAT_RGB565 ? ESP_DISPLAY_PRESENT_FORMAT_RGB565 : ESP_DISPLAY_PRESENT_FORMAT_RGB888,
                .rotation = (esp_display_present_engine_rotation_t)(hw->rotation / 90),
                /* The panel's physical axes stay fixed. Runtime quarter-turns
                 * transpose the producer layout in the backend. */
                .fixed_rotation = false,
                .active_writes = mode.active_writes,
                .te_gate = TE_LINKED && te ? (esp_display_present_te_gate_t)
                {
                    te_admit, te_start, te_done, te_has_phase_timer, NULL
} : (esp_display_present_te_gate_t)
                {
                    0
                },
                .panel_order = hw->swap_bytes ? ESP_DISPLAY_PRESENT_ORDER_SWAPPED : ESP_DISPLAY_PRESENT_ORDER_NATIVE,
            },
        },
        .extra_bytes = sizeof(present_resources_t) + io_bytes + (TE_LINKED && te ? esp_display_present_te_sync_memory() : 0),
        .resources = {
            .image_count = images,
            .tile_memory = tile_memory,
            .image_memory = image_memory,
            .logical_memory = preferred_external_memory((size_t)input->width * input->height * bytes_per_pixel, 1),
        },
    };
    resolve_pixel_path(out);
    size_t slot_bytes = tile_bytes;
    if (partial) {
        bool overlap = out->presenter.backend.async_copy;
        out->resources.tile_count = input->target.drawbuf.buffers ? input->target.drawbuf.buffers :
                                    default_tiles(overlap, tile_memory, slot_bytes, reserved, degradation);
        if (!framebuffer) {
            out->presenter.backend.buffer_count = out->resources.tile_count;
        }
    }
    resolve_worker_policy(out);
    return ESP_OK;
}

esp_err_t present_resources_plan(const esp_display_presenter_config_t *input, bool bounce, esp_display_present_plan_config_t *out)
{
    uint32_t degradation = 0;
    return plan_resources(input, bounce, out, &degradation);
}

/* Executor selection is refreshed on rotation changes; do not cache CPU
 * eligibility in the backend configuration or infer it from chip names. */
static bool copy_is_cpu(void *user)
{
    present_resources_t *resources = user;
    present_lock_enter(&resources->lock, false);
    bool cpu = resources->cpu && resources->dispatch.primary == resources->cpu;
    present_lock_exit(&resources->lock, false);
    return cpu;
}

static esp_err_t copy_execute(void *user, const esp_display_present_copy_request_t *request)
{
    present_resources_t *resources = user;
    present_lock_enter(&resources->lock, false);
    esp_display_present_executor_dispatch_t dispatch = resources->dispatch;
    present_lock_exit(&resources->lock, false);
    esp_display_present_executor_selection_t selection;
    esp_err_t error = esp_display_present_executor_run(&dispatch, request, &selection);
    present_lock_enter(&resources->lock, false);
    if (selection.executor) {
        if (selection.executor == resources->cpu) {
            ++resources->status.cpu_copies;
        } else {
            ++resources->status.hardware_copies;
        }
    }
    present_lock_exit(&resources->lock, false);
    return error; /* No CPU retry after an executor starts. */
}

esp_err_t present_resources_select_executor(present_resources_t *resources, esp_display_present_engine_rotation_t rotation)
{
    if (!resources || resources->status.closing || rotation < ESP_DISPLAY_PRESENT_ENGINE_ROTATE_0 || rotation > ESP_DISPLAY_PRESENT_ENGINE_ROTATE_270) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_display_present_backend_config_t backend = resources->status.plan.normalized.backend;
    backend.rotation = rotation;
    bool needs_copy = backend.async_copy &&
                      (resources->status.plan.normalized.backend_kind != ESP_DISPLAY_PRESENT_ENGINE_FB ||
                       present_fb_needs_pixel_engine(&backend));
    bool needs_swap = backend.draw_order != backend.panel_order;
    bool region_transform = resources->status.plan.normalized.backend_kind == ESP_DISPLAY_PRESENT_ENGINE_REGION &&
                            (rotation != ESP_DISPLAY_PRESENT_ENGINE_ROTATE_0 || needs_swap);
    bool hw_swap_ok = !needs_swap || backend.format == ESP_DISPLAY_PRESENT_FORMAT_RGB565;
    if (needs_copy && hw_swap_ok && rotation == ESP_DISPLAY_PRESENT_ENGINE_ROTATE_0 &&
            !needs_swap && !resources->dma2d_attempted) {
        resources->dma2d_attempted = true;
        esp_err_t result = esp_display_present_executor_dma2d_create(&resources->dma2d);
        present_lock_enter(&resources->lock, false);
        resources->status.dma2d_create_result = result;
        present_lock_exit(&resources->lock, false);
    }
    if ((needs_copy || region_transform) && hw_swap_ok &&
            (region_transform || rotation != ESP_DISPLAY_PRESENT_ENGINE_ROTATE_0 || needs_swap || !resources->dma2d) &&
            !resources->ppa_attempted) {
        resources->ppa_attempted = true;
        esp_err_t result = esp_display_present_executor_ppa_create(&resources->ppa);
        present_lock_enter(&resources->lock, false);
        resources->status.ppa_create_result = result;
        present_lock_exit(&resources->lock, false);
    }
    bool needs_exec = needs_copy || region_transform;
    esp_display_present_executor_t *primary = !needs_exec ? resources->cpu :
                                              (region_transform || rotation != ESP_DISPLAY_PRESENT_ENGINE_ROTATE_0) ?
                                              resources->ppa : resources->dma2d;
    if (!primary) {
        primary = (needs_exec && resources->ppa) ? resources->ppa : resources->cpu;
    }
    esp_display_present_executor_caps_t caps;
    esp_err_t error = esp_display_present_executor_get_caps(primary, &caps);
    if (error != ESP_OK) {
        return error;
    }
    if (primary != resources->cpu &&
            !esp_display_present_executor_supports(&caps, backend.format, backend.rotation, needs_swap)) {
        primary = resources->ppa && primary != resources->ppa ? resources->ppa : resources->cpu;
        error = esp_display_present_executor_get_caps(primary, &caps);
        if (error != ESP_OK) {
            return error;
        }
        if (primary != resources->cpu &&
                !esp_display_present_executor_supports(&caps, backend.format, backend.rotation, needs_swap)) {
            primary = resources->cpu;
            error = esp_display_present_executor_get_caps(primary, &caps);
            if (error != ESP_OK) {
                return error;
            }
        }
    }
    present_lock_enter(&resources->lock, false);
    resources->dispatch = (esp_display_present_executor_dispatch_t) {
        primary, primary == resources->cpu ? NULL : resources->cpu
    };
    resources->status.preferred_executor = caps.name;
    present_lock_exit(&resources->lock, false);
    return ESP_OK;
}

static esp_err_t free_resources(present_resources_t *resources)
{
    if (FB_LINKED && resources->scanout) {
        esp_err_t error = esp_display_present_lcd_fb_scanout_destroy(resources->scanout);
        if (error != ESP_OK) {
            return error;
        }
        resources->scanout = NULL;
    }
    if (IO_LINKED && resources->spi) {
        esp_err_t error = esp_display_present_lcd_io_destroy(resources->spi);
        if (error != ESP_OK) {
            return error;
        }
        resources->spi = NULL;
    }
    esp_display_present_executor_t **executors[] = {&resources->ppa, &resources->dma2d, &resources->cpu};
    for (size_t i = 0; i < 3; ++i) {
        if (*executors[i]) {
            esp_err_t error = esp_display_present_executor_destroy(*executors[i]);
            if (error != ESP_OK) {
                return error;
            }
            *executors[i] = NULL;
        }
    }
    present_lock_destroy(&resources->lock);
    present_free(resources);
    return ESP_OK;
}

/* The driver owns the scanout framebuffers; the backend borrows their addresses. */
static esp_err_t create_scanout_adapter(present_resources_t *resources, const esp_display_presenter_config_t *input,
                                        bool bounce, esp_display_present_scanout_vsync_fn on_vsync, void *vsync_user,
                                        esp_display_present_plan_config_t *config)
{
    esp_err_t error;
    bool quarter = config->presenter.backend.rotation & 1;
    esp_display_present_lcd_fb_scanout_kind_t kind = input->target.hw.panel_type == ESP_DISPLAY_PRESENT_PANEL_RGB ?
                                                     ESP_DISPLAY_PRESENT_LCD_FB_SCANOUT_RGB : ESP_DISPLAY_PRESENT_LCD_FB_SCANOUT_DSI;
    bool allow_spare = config->presenter.mode == ESP_DISPLAY_PRESENT_ENGINE_MODE_DOUBLE_FULL ||
                       config->presenter.mode == ESP_DISPLAY_PRESENT_ENGINE_MODE_DOUBLE_DIRECT;
    size_t fetch = config->resources.image_count;
    if (allow_spare && fetch == 2) {
        if (input->target.fb.frame_buffer_count == 3) {
            fetch = 3;
        } else if (!input->target.fb.frame_buffer_count) {
            void *probed[3] = {0};
            size_t probed_count = 0;
            if (present_lcd_fb_scanout_probe_buffers(input->target.hw.panel, kind, probed, &probed_count) == ESP_OK &&
                    probed_count >= 3) {
                fetch = 3;
            }
        }
    }
    esp_display_present_lcd_fb_scanout_config_t scan = {
        .panel = input->target.hw.panel,
        .kind = kind,
        .width = quarter ? input->height : input->width,
        .height = quarter ? input->width : input->height,
        .format = config->presenter.backend.format,
        .buffer_count = config->resources.image_count,
        .fetch_count = fetch,
        .byte_order = config->presenter.backend.panel_order,
        .bounce = bounce,
        .retain_scanout = true,
        .on_vsync = on_vsync,
        .vsync_user = vsync_user,
    };
    error = esp_display_present_lcd_fb_scanout_create(&scan, &resources->scanout);
    if (error != ESP_OK) {
        return error;
    }
    size_t count;
    error = esp_display_present_lcd_fb_scanout_get_buffers(resources->scanout, resources->buffers, 3, &count);
    if (error != ESP_OK) {
        return error;
    }
    if (input->target.fb.frame_buffer_count) {
        for (size_t i = 0; i < count; ++i) {
            if (input->target.fb.frame_buffers[i] != resources->buffers[i]) {
                return ESP_ERR_INVALID_ARG;
            }
        }
    }
    size_t bpp = input->pixel_format == ESP_DISPLAY_PRESENT_PIXEL_FORMAT_RGB565 ? 2 : 3;
    config->presenter.backend.ext_bufs = resources->buffers;
    config->presenter.backend.ext_logical_buf = count > config->resources.image_count ?
                                                resources->buffers[config->resources.image_count] : NULL;
    config->presenter.backend.ext_bytes = (size_t)input->width * input->height * bpp;
    config->presenter.backend.scan_buf = resources->buffers[0];
    error = esp_display_present_lcd_fb_scanout_get_interface(resources->scanout, &config->presenter.backend.panel);
    return error != ESP_OK ? error : esp_display_present_lcd_fb_scanout_get_output_caps(resources->scanout, &config->output);
}

/* Direct DMA requires driver facts or an explicit matching IO declaration. */
static esp_err_t create_lcd_io_adapter(present_resources_t *resources, const esp_display_presenter_config_t *input,
                                       esp_display_present_plan_config_t *config)
{
    esp_err_t error;
    bool direct_psram = io_direct_psram(&input->target.hw);
    bool region = config->presenter.backend_kind == ESP_DISPLAY_PRESENT_ENGINE_REGION;
    size_t staging = region || (resources->te_required && config->resources.image_memory == ESP_DISPLAY_PRESENT_MEMORY_EXTERNAL && !direct_psram) ? io_band_bytes(input) : 0;
    esp_display_present_lcd_io_config_t spi = {
        .panel = input->target.hw.panel,
        .io = input->target.hw.io,
        .psram_dma_direct = direct_psram,
        .region_mode = region,
        .staging_bytes = staging,
        .staging_timeout_ms = input->transfer_timeout_ms,
        .format = config->presenter.backend.format,
        .byte_order = config->presenter.backend.panel_order,
        .max_inflight = config->resources.tile_count,
        .copy_execute = region ? copy_execute : NULL,
        .copy_user = region ? resources : NULL,
    };
    error = esp_display_present_lcd_io_create(&spi, &resources->spi);
    if (error != ESP_OK) {
        return error;
    }
    error = esp_display_present_lcd_io_get_interface(resources->spi, &config->presenter.backend.panel);
    if (error != ESP_OK) {
        return error;
    }
    return esp_display_present_lcd_io_get_output_caps(resources->spi, &config->output);
}

#if CONFIG_ESP_DISPLAY_PRESENT_FB_TILE_PREFERRED_BYTES > CONFIG_ESP_DISPLAY_PRESENT_DEFAULT_TILE_BYTES
/* Keep the original tile count. Reserve the same 128 KiB for two tiles as
 * default_tiles(), scaled to 64 KiB for a single tile. Heap checks are hints. */
static size_t preferred_fb_rows(const esp_display_presenter_config_t *input,
                                const esp_display_present_plan_config_t *config)
{
    size_t rows = config->presenter.backend.tile_rows;
    size_t count = config->resources.tile_count;
    if (!count || config->presenter.backend_kind != ESP_DISPLAY_PRESENT_ENGINE_FB ||
            input->target.drawbuf.lines || input->target.drawbuf.in_psram) {
        return rows;
    }
    bool rgb888 = input->pixel_format == ESP_DISPLAY_PRESENT_PIXEL_FORMAT_RGB888;
    size_t stride = (size_t)input->width * (rgb888 ? 3 : 2);
    size_t preferred = CONFIG_ESP_DISPLAY_PRESENT_FB_TILE_PREFERRED_BYTES / stride;
    if (rgb888) {
        while (preferred > rows && preferred * stride % 64) {
            --preferred;
        }
    }
    /* A full-height tile has no next tile in the frame to align.
     * The pool pads each allocation separately from its pixel payload. */
    if (preferred > input->height) {
        preferred = input->height;
    }
    if (preferred <= rows || !present_internal_dma_pool_available(preferred * stride)) {
        return rows;
    }
#ifndef PRESENT_HOST
    size_t available = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    if (available / count < preferred * stride + 64 * 1024) {
        return rows;
    }
#endif
    return preferred;
}
#endif

static esp_err_t create_planned_engine(present_resources_t *resources, const esp_display_presenter_config_t *input,
                                       esp_display_present_plan_config_t *config)
{
    /* Only the internal executor can share a ticket across independent rectangles. */
    if (FB_LINKED && config->presenter.backend_kind == ESP_DISPLAY_PRESENT_ENGINE_FB &&
            config->presenter.backend.copy_on_backend_worker &&
            config->presenter.backend.render_contract == ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_PARTITION) {
        config->presenter.backend.continue_repair = present_engine_continue_repair;
    }
    /* Single resolve per attempt: status.plan is the plan actually used. */
    config->presenter.backend.copy_execute = config->presenter.backend.async_copy ? copy_execute : NULL;
    config->presenter.backend.copy_is_cpu = copy_is_cpu;
#if CONFIG_ESP_DISPLAY_PRESENT_FB_TILE_PREFERRED_BYTES > CONFIG_ESP_DISPLAY_PRESENT_DEFAULT_TILE_BYTES
    size_t base_rows = config->presenter.backend.tile_rows;
    size_t preferred = preferred_fb_rows(input, config);
    if (preferred > base_rows) {
        config->presenter.backend.tile_rows = preferred;
        esp_err_t attempt = present_engine_create_with_plan(config, &resources->status.plan, &resources->presenter);
        if (attempt != ESP_ERR_NO_MEM) {
            return attempt;
        }
        config->presenter.backend.tile_rows = base_rows;
    }
#endif
    esp_err_t error = present_engine_create_with_plan(config, &resources->status.plan, &resources->presenter);
    if (error != ESP_ERR_NO_MEM || input->target.drawbuf.buffers != 0 || config->resources.tile_count != 2) {
        return error;
    }

    /* No pixels were submitted; only an automatically selected count may shrink. */
    config->resources.tile_count = 1;
    resources->status.degradation_flags |= ESP_DISPLAY_PRESENT_DEGRADE_TILE_ALLOCATION;
    if (config->presenter.backend_kind != ESP_DISPLAY_PRESENT_ENGINE_FB) {
        config->presenter.backend.buffer_count = 1;
    }
    /* Public drawbuf policy describes this same presenter input tile pool. */
    if (input->target.drawbuf.in_psram) {
        size_t bpp = input->pixel_format == ESP_DISPLAY_PRESENT_PIXEL_FORMAT_RGB565 ? 2 : 3;
        size_t bytes = (size_t)input->width * config->presenter.backend.tile_rows * bpp;
        config->resources.tile_memory = preferred_external_memory(bytes, 1);
    }
    /* A retry may change both tile memory and count. Recompute each decision
     * from the final resources, including REGION submission context. */
    resolve_pixel_path(config);
    resolve_worker_policy(config);
    config->presenter.backend.copy_execute = config->presenter.backend.async_copy ? copy_execute : NULL;
    config->presenter.backend.copy_is_cpu = copy_is_cpu;
    return present_engine_create_with_plan(config, &resources->status.plan, &resources->presenter);
}

#ifndef PRESENT_HOST
/* Report the final pools, including any allocation retry. TE compose images
 * are not driver framebuffers. Keep the target line readable by 1.x tools. */
static void log_target(const esp_display_present_resolved_plan_t *plan, const esp_display_present_hw_config_t *hw)
{
    static const char *const names[] = {
        [ESP_DISPLAY_PRESENT_ENGINE_MODE_NONE] = "NONE",
        [ESP_DISPLAY_PRESENT_ENGINE_MODE_DOUBLE_FULL] = "DOUBLE_FULL",
        [ESP_DISPLAY_PRESENT_ENGINE_MODE_TRIPLE_FULL] = "TRIPLE_FULL",
        [ESP_DISPLAY_PRESENT_ENGINE_MODE_DOUBLE_DIRECT] = "DOUBLE_DIRECT",
        [ESP_DISPLAY_PRESENT_ENGINE_MODE_TRIPLE_PARTIAL] = "TRIPLE_PARTIAL",
        [ESP_DISPLAY_PRESENT_ENGINE_MODE_TE_SYNC] = "TE_SYNC",
        [ESP_DISPLAY_PRESENT_ENGINE_MODE_DOUBLE_PARTIAL] = "DOUBLE_PARTIAL",
    };
    bool fb = plan->normalized.backend_kind == ESP_DISPLAY_PRESENT_ENGINE_FB;
    const char *panel = !fb ? "IO/GRAM" : hw->panel_type == ESP_DISPLAY_PRESENT_PANEL_RGB ? "RGB" : "MIPI_DSI";
    unsigned mode = plan->normalized.mode;
    ESP_LOGI("present_target", "target: mode=%s panel=%s gram=%u rotation=%d te=%u fb=%u drawbuf=%ux%u",
             mode > 0 && mode < sizeof(names) / sizeof(names[0]) ? names[mode] : "UNKNOWN",
             panel, (unsigned)!fb, (int)hw->rotation, (unsigned)(plan->normalized.backend_kind == ESP_DISPLAY_PRESENT_ENGINE_TE),
             fb ? (unsigned)plan->images.count : 0, plan->tiles.count ? (unsigned)plan->normalized.backend.tile_rows : 0,
             (unsigned)plan->tiles.count);
}
#endif

esp_err_t present_resources_create(const esp_display_presenter_config_t *input, bool bounce,
                                   esp_display_present_scanout_vsync_fn on_vsync, void *vsync_user, present_resources_t **out)
{
    if (!out) {
        return ESP_ERR_INVALID_ARG;
    }
    *out = NULL;
    esp_display_present_plan_config_t config;
    uint32_t degradation = 0;
    esp_err_t error = plan_resources(input, bounce, &config, &degradation);
    if (error != ESP_OK) {
        return error;
    }
    if (!input->target.hw.panel || (config.presenter.backend_kind != ESP_DISPLAY_PRESENT_ENGINE_FB && !input->target.hw.io)) {
        return ESP_ERR_INVALID_ARG;
    }
    present_resources_t *resources = present_alloc(sizeof(*resources));
    if (!resources) {
        return ESP_ERR_NO_MEM;
    }
    if (!present_lock_init(&resources->lock)) {
        present_free(resources);
        return ESP_ERR_NO_MEM;
    }
    esp_err_t cleanup;
    error = esp_display_present_executor_cpu_create(&resources->cpu);
    if (error != ESP_OK) {
        goto fail;
    }
    resources->status.degradation_flags = degradation;
    resources->dispatch.primary = resources->cpu;
    resources->te_required = config.presenter.backend_kind == ESP_DISPLAY_PRESENT_ENGINE_TE;
    resources->te_config = input->target.hw.te_sync;
    if (PRESENT_LINKED_KIND(config.presenter.backend_kind) == ESP_DISPLAY_PRESENT_ENGINE_FB) {
        error = create_scanout_adapter(resources, input, bounce, on_vsync, vsync_user, &config);
    } else {
        error = create_lcd_io_adapter(resources, input, &config);
    }
    if (error != ESP_OK) {
        goto fail;
    }
    config.presenter.backend.copy_user = resources;
    config.presenter.backend.te_gate.user = resources;
    error = create_planned_engine(resources, input, &config);
    if (error != ESP_OK) {
        goto fail;
    }
    /* Optional accelerators are created last: no later initialization failure
     * needs to discard a hardware handle whose unregister may fail. A setup
     * failure uses CPU and is visible in the diagnostic snapshot. */
    resources->status.dma2d_create_result = ESP_ERR_NOT_SUPPORTED;
    resources->status.ppa_create_result = ESP_ERR_NOT_SUPPORTED;
    const esp_display_present_resolved_plan_t *plan = &resources->status.plan;
    if (input->target.fb.mode == ESP_DISPLAY_PRESENT_MODE_AUTO &&
            plan->normalized.mode == ESP_DISPLAY_PRESENT_ENGINE_MODE_DOUBLE_PARTIAL) {
        resources->status.degradation_flags |= ESP_DISPLAY_PRESENT_DEGRADE_AUTO_FB_POOL;
    }
    if (input->target.drawbuf.in_psram && plan->tiles.count && plan->tiles.memory == ESP_DISPLAY_PRESENT_MEMORY_INTERNAL_DMA) {
        resources->status.degradation_flags |= ESP_DISPLAY_PRESENT_DEGRADE_TILE_PSRAM;
    }
    (void)present_resources_select_executor(resources, config.presenter.backend.rotation);
    resources->status.ready = resources->scanout == NULL && !resources->te_required;
#ifndef PRESENT_HOST
    log_target(plan, &input->target.hw);
#endif
    *out = resources;
    return ESP_OK;

fail:
    /* No pixels have been submitted and failed attach retains no callback.
     * Optional hardware executors have not been created yet. */
    cleanup = free_resources(resources);
    return cleanup == ESP_OK ? error : cleanup;
}

esp_display_present_engine_t *present_resources_presenter(present_resources_t *resources)
{
    return resources ? resources->presenter : NULL;
}

esp_err_t present_resources_prepare(present_resources_t *resources, uint32_t timeout)
{
    if (!resources || resources->status.closing) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t error = ESP_OK;
    if (TE_LINKED && resources->te_required && !resources->te_armed) {
        if (resources->te) {
            error = esp_display_present_te_sync_destroy_checked(resources->te);
            if (error != ESP_OK) {
                return error;
            }
            resources->te = NULL;
        }
        error = esp_display_present_te_sync_create(&resources->te_config, false, &resources->te);
        if (error == ESP_OK) {
            esp_display_present_te_sync_set_wakeup(resources->te, te_wakeup, resources);
            resources->te_armed = true;
        }
    }
    if (FB_LINKED && error == ESP_OK && resources->scanout) {
        error = present_lcd_fb_scanout_initialize(resources->scanout, timeout);
    }
    if (error == ESP_OK) {
        resources->status.ready = true;
    }
    return error;
}

void present_resources_get_selection(const present_resources_t *resources, esp_display_present_mode_t *mode, uint32_t *degradation)
{
    *mode = present_mode_to_public(resources->status.plan.normalized.mode);
    *degradation = resources->status.degradation_flags;
}

esp_err_t present_resources_status(present_resources_t *resources, present_resource_status_t *out)
{
    if (!resources || !out) {
        return ESP_ERR_INVALID_ARG;
    }
    present_lock_enter(&resources->lock, false);
    *out = resources->status;
    present_lock_exit(&resources->lock, false);
    return ESP_OK;
}

esp_err_t present_resources_stop(present_resources_t *resources, uint32_t timeout)
{
    if (!resources) {
        return ESP_ERR_INVALID_ARG;
    }
    resources->status.closing = true;
    uint64_t start = present_now_ms();
    esp_err_t error = resources->presenter ? present_presenter_control_stop(resources->presenter, timeout) : ESP_OK;
    if (TE_LINKED && error == ESP_OK && resources->te) {
        error = esp_display_present_te_sync_destroy_budget(resources->te, present_remaining_ms(start, timeout));
        if (error == ESP_OK) {
            resources->te = NULL;
        }
    }
#ifndef PRESENT_HOST
    if (error == ESP_OK) {
        ESP_LOGI("present", "executor=%s cpu_attempts=%" PRIu64 " hardware_attempts=%" PRIu64
                 " dma2d_create=%s ppa_create=%s",
                 resources->status.preferred_executor, resources->status.cpu_copies,
                 resources->status.hardware_copies, esp_err_to_name(resources->status.dma2d_create_result),
                 esp_err_to_name(resources->status.ppa_create_result));
    }
#endif
    return error;
}

esp_err_t present_resources_destroy(present_resources_t *resources, uint32_t timeout)
{
    if (!resources) {
        return ESP_ERR_INVALID_ARG;
    }
    resources->status.closing = true;
    if (resources->presenter) {
        esp_err_t error = present_resources_stop(resources, timeout);
        if (error != ESP_OK) {
            return error;
        }
        error = present_presenter_control_destroy(resources->presenter);
        if (error != ESP_OK) {
            return error;
        }
        resources->presenter = NULL;
    }
    return free_resources(resources);
}

esp_err_t present_resources_set_rotation(present_resources_t *resources, esp_display_present_engine_rotation_t rotation, uint32_t timeout)
{
    if (!resources || resources->status.closing) {
        return ESP_ERR_INVALID_STATE;
    }
    /* The engine owns the logical layout transition. The adapter owns the
     * immutable driver dimensions; do not introduce a second shape commit. */
    return esp_display_present_engine_set_rotation(resources->presenter, rotation, timeout);
}
