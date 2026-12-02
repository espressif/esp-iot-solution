/* SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 * SPDX-License-Identifier: Apache-2.0 */
#include "pixel/present_pixel_ops.h"
#include "backend/present_backend_config.h"
#include "backend/present_backend.h"
#include "platform/present_os.h"
#include "scan_panel.h"
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#define OK(x) assert((x) == ESP_OK)
#define W 7
#define H 5
static const present_backend_ops_t *ops = &present_fb_backend;
static atomic_size_t copied_pixels;
static atomic_bool fail_next_copy;
static esp_err_t counted_copy(void *user, const esp_display_present_copy_request_t *request)
{
    (void)user;
    if (atomic_exchange(&fail_next_copy, false)) {
        return ESP_FAIL;
    }
    atomic_fetch_add(&copied_pixels, request->src_area.width * request->src_area.height);
    return esp_display_present_pixel_execute_cpu(request);
}
static esp_display_present_lease_t acquire(present_backend_t *b, esp_display_present_frame_t f)
{
    esp_display_present_lease_t lease;
    uint64_t start = present_now_ms();
    esp_err_t error;
    while ((error = ops->acquire(b, f, NULL, 0, &lease)) == ESP_ERR_TIMEOUT) {
        assert(!present_expired(start, 1000));
        OK(present_fb_backend.service(b));
        present_pause();
    }
    OK(error);
    return lease;
}
static void write_area(present_backend_t *b, esp_display_present_frame_t f,
                       esp_display_present_rect_t area, size_t bpp, unsigned color, uint8_t *oracle)
{
    esp_display_present_lease_t lease = acquire(b, f);
    for (unsigned y = area.y; y < area.y + area.height; ++y)
        for (unsigned x = area.x; x < area.x + area.width; ++x) {
            uint8_t pixel[3] = {(uint8_t)color, (uint8_t)(color + 1), (uint8_t)(color + 2)};
            memcpy((uint8_t *)lease.surface.pixels + y * lease.surface.layout.stride_bytes + x * bpp, pixel, bpp);
            if (oracle) {
                memcpy(oracle + (y * W + x) * bpp, pixel, bpp);
            }
        }
    esp_display_present_region_submit_t submit = {.logical_area = area, .stride_bytes = W * bpp};
    OK(ops->submit_region_ex(b, f, lease.id, &submit));
}
static void check(scan_panel_t *panel, unsigned rotation, size_t bpp, bool swap, const uint8_t *oracle)
{
    unsigned pw = rotation & 1 ? H : W;
    assert(panel->current.layout.width == pw);
    assert(panel->current.layout.height == (rotation & 1 ? W : H));
    for (unsigned y = 0; y < H; ++y)
        for (unsigned x = 0; x < W; ++x) {
            unsigned px = x, py = y;
            switch (rotation) {
            case 1: px = H - 1 - y; py = x; break;
            case 2: px = W - 1 - x; py = H - 1 - y; break;
            case 3: px = y; py = W - 1 - x; break;
            }
            const uint8_t *actual = (uint8_t *)panel->current.pixels + (py * pw + px) * bpp;
            const uint8_t *expected = oracle + (y * W + x) * bpp;
            for (unsigned i = 0; i < bpp; ++i) {
                assert(actual[i] == expected[swap ? bpp - 1 - i : i]);
            }
        }
}
static void exercise(unsigned rotation, bool asynchronous, size_t buffers, size_t bpp, bool swap)
{
    scan_panel_t panel = {0};
    esp_display_present_backend_config_t cfg = {
        .width = W, .height = H, .tile_rows = 2, .buffer_count = buffers, .max_frames = 4,
        .format = bpp == 2 ? ESP_DISPLAY_PRESENT_FORMAT_RGB565 : ESP_DISPLAY_PRESENT_FORMAT_RGB888,
        .rotation = rotation, .render_contract = ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_DIRECT,
        .async_copy = asynchronous, .copy_execute = counted_copy, .panel = scan_interface(&panel),
        .panel_order = swap ? ESP_DISPLAY_PRESENT_ORDER_SWAPPED : ESP_DISPLAY_PRESENT_ORDER_NATIVE
    };
    present_backend_t *b;
    OK(ops->create(&cfg, &b));
    uint8_t oracle[W * H * 3] = {0};
    for (unsigned step = 0; step < 26; ++step) {
        /* Mix a regular read-modify-write producer into the resolved stream.
         * Changing coordinate contracts must invalidate history safely. */
        bool resolved = step != 12;
        esp_display_present_frame_request_t request = {.resolved_pixels = resolved};
        size_t before = atomic_load(&copied_pixels);
        esp_display_present_frame_t frame;
        OK(ops->begin(b, &request, &frame));
        if (resolved) {
            esp_display_present_lease_t lease;
            OK(ops->acquire(b, frame, NULL, 0, &lease)); /* No prefill ticket. */
            assert(atomic_load(&copied_pixels) == before);
            OK(ops->cancel_region(b, frame, lease.id));
        }
        esp_display_present_rect_t area = {0, 0, W, H};
        if (step) {
            area.x = (step * 2) % (W - 1);
            area.y = step % H;
            area.width = 2;
            area.height = 1;
        }
        uint8_t snapshot[W * H * 3];
        if (panel.current.pixels) {
            memcpy(snapshot, panel.current.pixels, W * H * bpp);
        }
        if (step == 8) {
            write_area(b, frame, area, bpp, 0xe0, NULL);
            OK(ops->cancel_frame(b, frame, 1000));
            OK(ops->begin(b, &request, &frame));
            area = (esp_display_present_rect_t) {
                0, H - 1, 1, 1
            };
        }
        write_area(b, frame, area, bpp, step + 3, oracle);
        esp_display_present_receipt_t receipt;
        OK(ops->end(b, frame, &receipt));
        if (step == 6 && !asynchronous) {
            panel.reject = true;
            assert(present_fb_backend.service(b) == ESP_FAIL);
            assert(!panel.cookie);
            panel.reject = false; /* READY pixels remain available for retry. */
        }
        uint64_t start = present_now_ms();
        while (!panel.cookie) {
            OK(present_fb_backend.service(b));
            assert(!present_expired(start, 1000));
            present_pause();
        }
        if (panel.current.pixels) {
            assert(panel.pending.pixels != panel.current.pixels);
            assert(memcmp(snapshot, panel.current.pixels, W * H * bpp) == 0);
        }
        scan_confirm(&panel);
        esp_display_present_frame_status_t status;
        OK(ops->wait(b, receipt, ESP_DISPLAY_PRESENT_COMPLETION_PRESENT_CONFIRMED, 0, &status));
        assert(status.terminal && status.result == ESP_OK);
        OK(ops->release_receipt(b, receipt));
        check(&panel, rotation, bpp, swap, oracle);
        /* Once pools/history are warm, small damage must not trigger a whole
         * canvas reconstruction or full-frame rotation. Allow contract/cancel
         * recovery to repair conservatively before asserting steady state. */
        if (step > 17) {
            assert(atomic_load(&copied_pixels) - before < W * H);
        }
    }
    OK(ops->stop(b, 1000));
    OK(ops->destroy(b));
}
static void failed_transform(bool asynchronous)
{
    scan_panel_t panel = {0};
    esp_display_present_backend_config_t cfg = {
        .width = W, .height = H, .buffer_count = 2, .max_frames = 4,
        .format = ESP_DISPLAY_PRESENT_FORMAT_RGB565, .rotation = ESP_DISPLAY_PRESENT_ENGINE_ROTATE_90,
        .render_contract = ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_DIRECT,
        .async_copy = asynchronous, .copy_execute = counted_copy, .panel = scan_interface(&panel)
    };
    present_backend_t *b;
    OK(ops->create(&cfg, &b));
    esp_display_present_frame_request_t request = {.resolved_pixels = true};
    esp_display_present_frame_t frame;
    OK(ops->begin(b, &request, &frame));
    atomic_store(&fail_next_copy, true);
    esp_display_present_lease_t lease = acquire(b, frame);
    memset(lease.surface.pixels, 0x55, W * H * 2);
    esp_display_present_region_submit_t region = {.logical_area = {0, 0, W, H}, .stride_bytes = W * 2};
    esp_err_t error = ops->submit_region_ex(b, frame, lease.id, &region);
    assert(error == (asynchronous ? ESP_OK : ESP_FAIL));
    esp_display_present_receipt_t receipt = {0};
    if (asynchronous) {
        error = ops->end(b, frame, &receipt);
        assert(error == ESP_OK || error == ESP_FAIL);
        esp_display_present_backend_fault_t fault;
        uint64_t start = present_now_ms();
        do {
            OK(present_fb_backend.service(b));
            OK(ops->get_fault(b, &fault));
            assert(!present_expired(start, 1000));
            present_pause();
        } while (fault.result == ESP_OK);
        assert(fault.result == ESP_FAIL);
    }
    assert(!panel.submissions && !panel.cookie);
    OK(ops->stop(b, 1000));
    if (receipt.value) {
        esp_display_present_frame_status_t status;
        OK(ops->query(b, receipt, &status));
        assert(status.terminal && status.result == ESP_FAIL);
        OK(ops->release_receipt(b, receipt));
    }
    OK(ops->destroy(b));
}

static void persistent_canvas_contract(void)
{
    /* 1. source_valid=true coalesces overlapping rects and degrades >32 overflow safely. */
    for (unsigned overflow = 0; overflow < 2; ++overflow) {
        scan_panel_t panel = {.immediate = true};
        const unsigned cw = overflow ? 64 : W, ch = overflow ? 8 : H;
        esp_display_present_backend_config_t cfg = {
            .width = cw, .height = ch, .tile_rows = 2, .buffer_count = 2, .max_frames = 4,
            .format = ESP_DISPLAY_PRESENT_FORMAT_RGB888, .rotation = ESP_DISPLAY_PRESENT_ENGINE_ROTATE_90,
            .render_contract = ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_DIRECT,
            .async_copy = true, .copy_execute = counted_copy, .panel = scan_interface(&panel),
            .panel_order = ESP_DISPLAY_PRESENT_ORDER_SWAPPED
        };
        present_backend_t *b;
        OK(ops->create(&cfg, &b));
        uint8_t oracle[64 * 8 * 3] = {0};
        /* Frame 1: full screen establishes valid persistent canvas and baseline. */
        esp_display_present_frame_request_t req = {.resolved_pixels = true};
        esp_display_present_frame_t frame;
        OK(ops->begin(b, &req, &frame));
        esp_display_present_lease_t lease = acquire(b, frame);
        for (unsigned y = 0; y < ch; ++y) {
            for (unsigned x = 0; x < cw; ++x) {
                uint8_t px[3] = {0x11, 0x22, 0x33};
                memcpy((uint8_t *)lease.surface.pixels + y * lease.surface.layout.stride_bytes + x * 3, px, 3);
                memcpy(oracle + (y * cw + x) * 3, px, 3);
            }
        }
        esp_display_present_rect_t full = {0, 0, cw, ch};
        OK(ops->report_dirty(b, frame, lease.id, &full));
        esp_display_present_canvas_submit_t submit = {.source_valid = false};
        OK(ops->submit_canvas(b, frame, lease.id, &submit));
        esp_display_present_receipt_t receipt;
        OK(ops->end(b, frame, &receipt));
        while (true) {
            OK(present_fb_backend.service(b));
            esp_display_present_frame_status_t st;
            OK(ops->query(b, receipt, &st));
            if (st.terminal) {
                assert(st.result == ESP_OK);
                break;
            }
            present_pause();
        }
        OK(ops->release_receipt(b, receipt));

        /* Frame 2: overlapping or >32 rects with source_valid=true. */
        OK(ops->begin(b, &req, &frame));
        lease = acquire(b, frame);
        size_t before = atomic_load(&copied_pixels);
        if (!overflow) {
            esp_display_present_rect_t r1 = {0, 0, 3, 3};
            esp_display_present_rect_t r2 = {2, 2, 3, 2};
            for (unsigned y = 0; y < 4; ++y) {
                for (unsigned x = 0; x < 5; ++x) {
                    if ((x < 3 && y < 3) || (x >= 2 && y >= 2)) {
                        uint8_t px[3] = {0xaa, 0xbb, 0xcc};
                        memcpy((uint8_t *)lease.surface.pixels + y * lease.surface.layout.stride_bytes + x * 3, px, 3);
                        memcpy(oracle + (y * cw + x) * 3, px, 3);
                    }
                }
            }
            OK(ops->report_dirty(b, frame, lease.id, &r1));
            OK(ops->report_dirty(b, frame, lease.id, &r2));
        } else {
            for (unsigned i = 0; i < 33; ++i) {
                esp_display_present_rect_t r = {(i % 16) * 4, (i / 16) * 2, 1, 1};
                uint8_t px[3] = {0x44, 0x55, 0x66};
                memcpy((uint8_t *)lease.surface.pixels + r.y * lease.surface.layout.stride_bytes + r.x * 3, px, 3);
                memcpy(oracle + (r.y * cw + r.x) * 3, px, 3);
                OK(ops->report_dirty(b, frame, lease.id, &r));
            }
        }
        submit.source_valid = true;
        OK(ops->submit_canvas(b, frame, lease.id, &submit));
        OK(ops->end(b, frame, &receipt));
        while (true) {
            OK(present_fb_backend.service(b));
            esp_display_present_frame_status_t st;
            OK(ops->query(b, receipt, &st));
            if (st.terminal) {
                assert(st.result == ESP_OK);
                break;
            }
            present_pause();
        }
        OK(ops->release_receipt(b, receipt));
        if (!overflow) {
            /* Coalesced to 5x4 = 20px + repair 15px = 35px; bounding box valid because source_valid=true. */
            assert(atomic_load(&copied_pixels) - before == cw * ch);
        }
        for (unsigned y = 0; y < ch; ++y) {
            for (unsigned x = 0; x < cw; ++x) {
                unsigned px = ch - 1 - y, py = x;
                const uint8_t *actual = (uint8_t *)panel.current.pixels + (py * ch + px) * 3;
                const uint8_t *exp = oracle + (y * cw + x) * 3;
                assert(actual[0] == exp[2] && actual[1] == exp[1] && actual[2] == exp[0]);
            }
        }
        OK(ops->stop(b, 1000));
        OK(ops->destroy(b));
    }

    /* 2. source_valid=false must NEVER degrade >32 overflow to full-screen, and splits overlaps without reading outside. */
    {
        scan_panel_t panel = {.immediate = true};
        const unsigned cw = 64, ch = 8;
        esp_display_present_backend_config_t cfg = {
            .width = cw, .height = ch, .tile_rows = 2, .buffer_count = 2, .max_frames = 4,
            .format = ESP_DISPLAY_PRESENT_FORMAT_RGB888, .rotation = ESP_DISPLAY_PRESENT_ENGINE_ROTATE_90,
            .render_contract = ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_DIRECT,
            .async_copy = true, .copy_execute = counted_copy, .panel = scan_interface(&panel),
            .panel_order = ESP_DISPLAY_PRESENT_ORDER_SWAPPED
        };
        present_backend_t *b;
        OK(ops->create(&cfg, &b));
        uint8_t oracle[64 * 8 * 3] = {0};
        esp_display_present_frame_request_t req = {.resolved_pixels = true};
        esp_display_present_frame_t frame;
        OK(ops->begin(b, &req, &frame));
        esp_display_present_lease_t lease = acquire(b, frame);
        for (unsigned y = 0; y < ch; ++y) {
            for (unsigned x = 0; x < cw; ++x) {
                uint8_t px[3] = {0x10, 0x20, 0x30};
                memcpy((uint8_t *)lease.surface.pixels + y * lease.surface.layout.stride_bytes + x * 3, px, 3);
                memcpy(oracle + (y * cw + x) * 3, px, 3);
            }
        }
        esp_display_present_rect_t full = {0, 0, cw, ch};
        OK(ops->report_dirty(b, frame, lease.id, &full));
        esp_display_present_canvas_submit_t submit = {.source_valid = false};
        OK(ops->submit_canvas(b, frame, lease.id, &submit));
        esp_display_present_receipt_t receipt;
        OK(ops->end(b, frame, &receipt));
        while (true) {
            OK(present_fb_backend.service(b));
            esp_display_present_frame_status_t st;
            OK(ops->query(b, receipt, &st));
            if (st.terminal) {
                assert(st.result == ESP_OK);
                break;
            }
            present_pause();
        }
        OK(ops->release_receipt(b, receipt));

        /* Frame 2a: overlapping rects with poison outside reported areas + source_valid=false. */
        OK(ops->begin(b, &req, &frame));
        lease = acquire(b, frame);
        memset(lease.surface.pixels, 0xAA, cw * ch * 3); /* Poison entire scratch canvas. */
        esp_display_present_rect_t r1 = {0, 0, 4, 3};
        esp_display_present_rect_t r2 = {2, 1, 4, 3};
        for (unsigned y = 0; y < 4; ++y) {
            for (unsigned x = 0; x < 6; ++x) {
                if ((x < 4 && y < 3) || (x >= 2 && y >= 1)) {
                    uint8_t px[3] = {0x77, 0x88, 0x99};
                    memcpy((uint8_t *)lease.surface.pixels + y * lease.surface.layout.stride_bytes + x * 3, px, 3);
                    memcpy(oracle + (y * cw + x) * 3, px, 3);
                }
            }
        }
        OK(ops->report_dirty(b, frame, lease.id, &r1));
        OK(ops->report_dirty(b, frame, lease.id, &r2));
        OK(ops->submit_canvas(b, frame, lease.id, &submit));
        OK(ops->end(b, frame, &receipt));
        while (true) {
            OK(present_fb_backend.service(b));
            esp_display_present_frame_status_t st;
            OK(ops->query(b, receipt, &st));
            if (st.terminal) {
                assert(st.result == ESP_OK);
                break;
            }
            present_pause();
        }
        OK(ops->release_receipt(b, receipt));
        for (unsigned y = 0; y < ch; ++y) {
            for (unsigned x = 0; x < cw; ++x) {
                unsigned px = ch - 1 - y, py = x;
                const uint8_t *actual = (uint8_t *)panel.current.pixels + (py * ch + px) * 3;
                const uint8_t *exp = oracle + (y * cw + x) * 3;
                assert(actual[0] == exp[2] && actual[1] == exp[1] && actual[2] == exp[0]);
            }
        }

        /* Frame 2b: >32 non-mergeable rects with source_valid=false must reject. */
        OK(ops->begin(b, &req, &frame));
        lease = acquire(b, frame);
        for (unsigned i = 0; i < 33; ++i) {
            esp_display_present_rect_t r = {(i % 16) * 4, (i / 16) * 2, 1, 1};
            OK(ops->report_dirty(b, frame, lease.id, &r));
        }
        assert(ops->submit_canvas(b, frame, lease.id, &submit) == ESP_ERR_NOT_SUPPORTED);
        assert(ops->submit_canvas(b, frame, lease.id, &submit) == ESP_ERR_NOT_SUPPORTED);
        OK(ops->cancel_frame(b, frame, 1000));

        /* Frame 2c: <=32 overlapping rects whose split exceeds 32 must stay rejected on retry. */
        OK(ops->begin(b, &req, &frame));
        lease = acquire(b, frame);
        for (unsigned i = 0; i < 10; ++i) {
            esp_display_present_rect_t r = {i * 6 + 2, 0, 2, 8};
            OK(ops->report_dirty(b, frame, lease.id, &r));
        }
        for (unsigned j = 0; j < 22; ++j) {
            esp_display_present_rect_t r = {(j % 10) * 6 + 1, (j / 10) * 2, 4, 1};
            OK(ops->report_dirty(b, frame, lease.id, &r));
        }
        assert(ops->submit_canvas(b, frame, lease.id, &submit) == ESP_ERR_NOT_SUPPORTED);
        /* Retrying with source_valid=false on the same lease must remain rejected rather than dropping a split rect. */
        assert(ops->submit_canvas(b, frame, lease.id, &submit) == ESP_ERR_NOT_SUPPORTED);
        /* Upgrading the same lease after filling valid full-canvas pixels must still work. */
        for (unsigned y = 0; y < ch; ++y) {
            for (unsigned x = 0; x < cw; ++x) {
                uint8_t px[3] = {0x55, 0x66, 0x77};
                memcpy((uint8_t *)lease.surface.pixels + y * lease.surface.layout.stride_bytes + x * 3, px, 3);
                memcpy(oracle + (y * cw + x) * 3, px, 3);
            }
        }
        submit.source_valid = true;
        OK(ops->submit_canvas(b, frame, lease.id, &submit));
        OK(ops->end(b, frame, &receipt));
        while (true) {
            OK(present_fb_backend.service(b));
            esp_display_present_frame_status_t st;
            OK(ops->query(b, receipt, &st));
            if (st.terminal) {
                assert(st.result == ESP_OK);
                break;
            }
            present_pause();
        }
        OK(ops->release_receipt(b, receipt));
        for (unsigned y = 0; y < ch; ++y) {
            for (unsigned x = 0; x < cw; ++x) {
                unsigned px = ch - 1 - y, py = x;
                const uint8_t *actual = (uint8_t *)panel.current.pixels + (py * ch + px) * 3;
                const uint8_t *exp = oracle + (y * cw + x) * 3;
                assert(actual[0] == exp[2] && actual[1] == exp[1] && actual[2] == exp[0]);
            }
        }
        OK(ops->stop(b, 1000));
        OK(ops->destroy(b));
    }
}

static void coalesce_transitive_overlap(void)
{
    scan_panel_t panel = {.immediate = true};
    const unsigned cw = 8, ch = 6;
    esp_display_present_backend_config_t cfg = {
        .width = cw, .height = ch, .tile_rows = 2, .buffer_count = 2, .max_frames = 4,
        .format = ESP_DISPLAY_PRESENT_FORMAT_RGB888, .rotation = ESP_DISPLAY_PRESENT_ENGINE_ROTATE_90,
        .render_contract = ESP_DISPLAY_PRESENT_ENGINE_CONTRACT_DIRECT,
        .async_copy = true, .copy_execute = counted_copy, .panel = scan_interface(&panel),
        .panel_order = ESP_DISPLAY_PRESENT_ORDER_SWAPPED
    };
    present_backend_t *b;
    OK(ops->create(&cfg, &b));

    esp_display_present_frame_request_t req = {.resolved_pixels = true};
    esp_display_present_frame_t frame;
    OK(ops->begin(b, &req, &frame));
    esp_display_present_lease_t lease = acquire(b, frame);
    memset(lease.surface.pixels, 0x11, cw * ch * 3);
    esp_display_present_rect_t full = {0, 0, cw, ch};
    OK(ops->report_dirty(b, frame, lease.id, &full));
    esp_display_present_canvas_submit_t submit = {.source_valid = false};
    OK(ops->submit_canvas(b, frame, lease.id, &submit));
    esp_display_present_receipt_t receipt;
    OK(ops->end(b, frame, &receipt));
    while (true) {
        OK(present_fb_backend.service(b));
        esp_display_present_frame_status_t st;
        OK(ops->query(b, receipt, &st));
        if (st.terminal) {
            assert(st.result == ESP_OK);
            break;
        }
        present_pause();
    }
    OK(ops->release_receipt(b, receipt));

    /* Frame 2: [1] and [3] expand into [2], which then encloses disjoint [0]. */
    OK(ops->begin(b, &req, &frame));
    lease = acquire(b, frame);
    const size_t before = atomic_load(&copied_pixels);
    const esp_display_present_rect_t rects[4] = {
        {1, 1, 2, 2},
        {4, 0, 3, 2},
        {0, 3, 5, 2},
        {4, 1, 2, 3},
    };
    for (size_t i = 0; i < 4; ++i) {
        OK(ops->report_dirty(b, frame, lease.id, &rects[i]));
    }
    submit.source_valid = true;
    OK(ops->submit_canvas(b, frame, lease.id, &submit));
    OK(ops->end(b, frame, &receipt));
    while (true) {
        OK(present_fb_backend.service(b));
        esp_display_present_frame_status_t st;
        OK(ops->query(b, receipt, &st));
        if (st.terminal) {
            assert(st.result == ESP_OK);
            break;
        }
        present_pause();
    }
    OK(ops->release_receipt(b, receipt));
    /* Single merged bounding box (7x5) + repair of remaining pixels must equal cw * ch, never double-copy [0]. */
    assert(atomic_load(&copied_pixels) - before == cw * ch);
    OK(ops->stop(b, 1000));
    OK(ops->destroy(b));
}

int main(void)
{
    for (unsigned r = 0; r < 4; ++r)
        for (unsigned async = 0; async < 2; ++async)
            for (size_t count = 2; count <= 3; ++count) {
                exercise(r, async, count, 2, false);
                exercise(r, async, count, 2, true);
                exercise(r, async, count, 3, false);
                exercise(r, async, count, 3, true);
            }
    persistent_canvas_contract();
    coalesce_transitive_overlap();
    failed_transform(false);
    failed_transform(true);
    puts("DIRECT resolved pixels: physical repair, rotations, cancellation, contract changes and bounded copy passed");
}
