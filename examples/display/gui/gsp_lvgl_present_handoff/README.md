| Supported Targets | ESP32-P4 | ESP32-S3 | ESP32-S31 | ESP32-C3 |
| ----------------- | -------- | -------- | --------- | -------- |

# GSP ↔ LVGL Presenter Ownership Handoff

On-target example of GSP ↔ LVGL display handoff over a shared
`esp_display_present` presenter. The app owns the presenter; GSP borrows
it (`esp_gsp_esp_lcd_config_t.presenter`) and LVGL binds through
`esp_lv_present` during its exclusive phase.

Each cycle runs fully automatically:

1. **GSP phase** — the animated hello_world scene runs for
   `CONFIG_APP_PHASE_SECONDS` (perf_log prints fps every 5 s).
2. `esp_gsp_esp_lcd_pause(gsp, 1000, &pause)` quiesces the GSP render
   task and the presenter transfer/present fences.
3. **LVGL phase** — `esp_lv_present_start()` creates an LVGL display on
   the same presenter (producer lease rebound to the app task). A demo
   screen ("LVGL exclusive" title, animated bar, cycle counter) is pumped
   with `lv_timer_handler()` for `CONFIG_APP_PHASE_SECONDS`.
4. On the same task, read `esp_lv_present_get_frame_count()` and
   `esp_lv_present_get_error()`. Stop pumping and call `esp_lv_present_stop()`.
   It releases the unfinished frame, destroys the display and its UI and
   detaches the binding. A pending LVGL frame may prevent an earlier drain.
5. Wait for `esp_display_presenter_quiesce()` to retire outstanding transfers.
   Then `esp_gsp_esp_lcd_resume_paused()` restores the same GSP UI and forces a
   full redraw. GSP rebinds the producer on its render task.

The app repeats batches of `CONFIG_APP_HANDOFF_CYCLES` cycles (default 5).
A failed pause skips LVGL. If it returns `ESP_ERR_NOT_FINISHED`, use the
returned token to restore GSP. The token stays valid until resume succeeds.
Failed attempts count as errors even after recovery. If stop, drain or resume
cannot complete within the retry limit, the example logs `FAIL` and aborts.

## Build / flash

The panel is selected by the `Hardware Configuration` Kconfig choice (ESP32-P4
defaults to the EK79007 1024x600 MIPI-DSI panel). On 800x480 RGB panels,
the presenter rotates both renderers and maps physical touch coordinates.
Select 90 or 270 degrees for the 480x800 portrait scene. LCD bring-up reuses
`examples/display/gui/common/hw_init`. Scene JSON lives in `scenes/`.
`scenes/DejaVuSans.ttf` is vendored with the example (DejaVu license next to
it). Use ESP-IDF 6.1+, LVGL 9.5 or newer within 9.x and `esp-gsp` 1.13.0 or
newer within 1.x. The example uses `esp_lv_present` 0.2.x and
`esp_display_present` 2.x from this repository. GSP 1.12.2 requires
`esp_display_present` 1.x (`^1.2.0`). A local override can bypass that
constraint, but the prebuilt library expects a different `presenter` field
offset in `esp_gsp_esp_lcd_config_t`.

Registry builds require both the GSP release and its matching GSPC compiler
to be published. Install the tool manager in the active IDF environment:

```sh
python -m pip install -U esp-gsp-tools
idf.py set-target esp32p4 build flash monitor
```

To test a pre-release package, unpack the GSP component into this example's
`components/espressif__esp-gsp/` so its `idf_component.yml` is directly in
that directory. Set `GSPC_EXECUTABLE` to the absolute path of the compiler
matching `.gspc_version` (0.14.0 for GSP 1.13.0) before running `idf.py`.
Remove the local component to return to Registry builds.

## Expected serial output

```
I (xxx) gsp_lvgl_handoff: GSP started on app-owned presenter 1024x600 (panel 1024x600)
I (xxx) gsp_lvgl_handoff: batch 1 cycle 1/5: GSP phase (5 s)
...
I (xxx) gsp_lvgl_handoff: PASS batch=1 cycle=1/5 pause=12ms lvgl_frames=140 resume=8ms gsp_frames=20 resumed_frames=1 cycle_errors=0 total_errors=0
...
I (xxx) gsp_lvgl_handoff: batch 1 complete; continuing (total_errors=0)
```

Expect nonzero `gsp_frames` during the animated phase, `lvgl_frames` committed
by LVGL and `resumed_frames` across the pause/resume boundary. These software
counters do not measure optical refresh. Check that both error counts stay at
zero. The 1000 ms timeout applies to pause and each drain attempt separately.
