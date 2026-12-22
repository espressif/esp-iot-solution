# State machines

The component uses one presentation engine. See [mode contracts](docs/MODE_ARCHITECTURE.md), [compatibility](COMPATIBILITY.md) and [regression instructions](https://github.com/espressif/esp-iot-solution/blob/master/components/display/tools/esp_display_present/tests/host/README.md).


## GRAM cancellation, deadlines and retirement

These invariants describe the current implementation; they do not add a new
public API or change scheduling or release conditions.

- A producer lease grants write access. Successful submission consumes that
  lease; accepted copy/transfer work retains the actual source independently
  of the public lease identity and the frame observation record.
- Exhausting the acquire/admission budget is retryable while no physical
  transfer has expired. Expiring an accepted physical transfer records a
  sticky fault. Cancellation and a close request are not transfer completion.
- Cancel revokes the logical build and old lease identities. Pending copies or
  transfers still own their sources; a repeated cancel may need another bounded
  drain attempt. An outstanding producer lease cannot be confiscated by STOP.
- Source retirement requires a genuine matching completion or successful
  adapter quiescence proving that hardware access and callbacks have ended.
  A timeout or failed STOP/delete cannot establish that proof. The real IO
  adapter retains its pending transaction and callback registration while a
  completion is missing. There is no forced-free path for a missing callback.
- A late completion may establish resource safety and allow explicit teardown;
  it does not clear the first fault or turn a failed frame into a success.
  Finishing one band cannot release another band's outstanding source.

The public facade serializes acquire and STOP with its mutex. It has no legacy
`active_calls` counter. Successful deletion still requires the caller to exclude
concurrent API calls; testing STOP against acquire does not authorize racing
successful deletion against a live caller.

Facade `quiesce` drains the hardware fences and any outstanding tracked VSYNC
confirmation. `set_rotation` independently checks for and reaps these
observations before changing rotation, dimensions or generation.

## Recovery after a timeout or fault

| Situation | Caller action |
|---|---|
| Admission, lease acquisition, or observation budget expires with no latched fault | Retry the same operation on the live presenter. A failed observation does not revoke a lease, consume a receipt, or reset an already accepted transfer's deadline. |
| Adapter rejects before accepting access | Correct the rejection cause and retry. An unconsumed producer lease remains valid. An already committed frame may still be queued for backend service. |
| A pre-commit cancel has not finished draining | Retry cancellation or finish draining it before starting a new frame. The canceled lease has already been revoked. |
| A physical transfer expires or an accepted operation records a fault | Pause the producer and revoke its lease or stop its binding before stopping the presenter. Late matching completion can retire hardware references. The fault remains latched and the same engine cannot accept a new frame or producer. |
| STOP cannot join a worker, acquire a gate, or quiesce the output within budget | Retain the closing presenter and its resources and retry STOP. While the adapter cannot prove quiescence, keep the panel/IO and all potentially in-flight storage alive. |
| STOP succeeds after a fault | Release terminal observers as needed, delete the old presenter and create a new one. If a callback is permanently missing, this requires the adapter to independently prove hardware access and callback exit. The SPI adapter has no such abort path today. |

The engine reports a wait budget expiry as `ESP_ERR_TIMEOUT`. Consult the sticky
`first_error` or public `esp_display_presenter_get_fault_error()` to distinguish
it from a transfer fault. The public `esp_display_presenter_stop()` retains its
`ESP_ERR_INVALID_STATE` result when its stop budget expires.

## Service and lock domains

This section records who may advance state; it changes no scheduling.

One engine instance has one `gate` mutex. It serializes the engine's
task-side callers, listed below; it is not the only lock protecting
backend state. Backend ISR event handlers run under the backend's own
lock (`present_lock_enter(&backend->lock, isr)`), not the gate: for
example the REGION ISR path calls `complete_tx()` directly, mutating
transaction and completion state in ISR context. That ISR-side mutation
is immediate, not deferred until the gate is next held; the gate only
serializes when task-side callers observe and act on the results. Do not
reason about backend state as if the gate alone made it single-threaded.

- The owner task, through the owner-checked engine APIs (`service`,
  `begin`/`acquire`/`submit`/`commit`/`cancel`, `query`/`wait`/`release`,
  `drain`, `stop`, `set_rotation`). `esp_display_present_engine_service()`
  and the background worker are the only callers of the backend `service`
  op (via `pump_backend`); the other owner calls reap completions and
  refresh the fault under the same gate, and reaping may invoke the
  backend `query`/`release_receipt` ops, which are not guaranteed free of
  service side effects (the FB release path advances its pipeline first).
- The per-instance background backend worker, when the backend runs in
  background mode. Each pass can first execute one queued FB copy outside
  the gate, then takes the gate, runs one `service` pass plus transfer-deadline
  expiry, releases the gate and wakes the owner.
  For background REGION and TE backends it is also the only context allowed
  to enter the panel driver submit; foreground calls that reach a ready slot
  signal the worker instead. TE checks this identity before pinning/admission,
  so a foreground service pass cannot consume an edge and then reject submit.
  While the worker is inside the driver submit it lends the gate back,
  with the submitting slots pinned; backend task state is only resolved
  after the gate is reacquired.
- The owner-neutral `present_presenter_control_*` bypass used by the
  facade/resources layer. These take the gate without an owner check, so
  their callers must serialize against producer calls themselves (the
  facade mutex and the resources create/stop sequencing do this).

Gate handling while blocked depends on the wait, and the two cases must
not be conflated. `wait_change` (used by `wait_frame` and drain) releases
the gate, waits on the instance `changed` event, and uses the remaining
budget to reacquire it. If reacquisition expires, the waiter returns without
accessing gated state. A running backend worker advances hardware during
these observations. Cooperative driver calls already entered by a task are
not preempted by the deadline. STOP first publishes CLOSING, requests the adapter to stop future bands
when that internal hook exists, and joins the backend worker within the total remaining budget, without holding the gate.
A shared copy waiting for a missing hardware callback makes this join time out;
the worker, tickets and buffers remain alive for a later completion and STOP
retry. After a successful join, `present_presenter_control_stop` takes the gate
and holds it across `stop_impl`, whose backend `stop` may wait for a dedicated
pixel worker or for panel quiesce. During that window every other gate user is
excluded, and callback/reentrancy analysis must assume the gate is held. ISR-context
panel/TE events do not take the gate; they update the ISR-safe trackers
and, as above, mutate backend state under the backend's own lock.

REGION has no pixel-copy queue or pixel worker. It retains D until logical
TRANSFER_DONE and emits direct pixels or bounded physical-row bands through
`lcd_io.emit`. The public factory derives submission context from the final
input count. One D uses CALLER. Two D use the backend worker (BACKGROUND)
unless `CONFIG_ESP_DISPLAY_PRESENT_REGION_INLINE=y` selects CALLER.
Automatic 2->1 fallback recomputes this policy before creating the final engine.
REGION acquire/query never advance sending. Only a worker
rejection with ESP_ERR_NOT_FINISHED retains READY for retry after a real
completion makes room. Allocation failure (ESP_ERR_NO_MEM) and other preflight
failures terminate accepted work with a sticky fault, safely releasing D because
explicit rejection proves no DMA borrow. Rejected REGION emits do not self-wake
service; the outstanding transfer completion/deadline or a new submission wakes it.
CALLER keeps its lease on rejection. Only a private ESP_ERR_NOT_FINISHED
signals capacity that pending work can release. The engine waits within the
original timeout for that case. Allocation and synchronous copy failures return
directly, even on the first submit with no outstanding work.
The FB/TE pixel-copy queue is a separate domain per instance, using the
lightweight slot-indexed `present_copy_queue` in FIFO order, one copy at a time. Advanced asynchronous configurations use a
dedicated pixel worker. The facade's FB paths and TE
paths with one compose image (`copy_on_backend_worker`) instead let the existing
backend worker consume this queue outside the engine gate; this avoids a
separate 4096-byte stack and preserves bounded owner waits.
The backend worker retains its own priority. Stop cancels unstarted shared
copies without entering the hardware executor; an already-running copy, its
completion callback, and any idle notification must finish before storage is
released or the queue is destroyed.
A queued copy therefore waits for every copy ahead of it and for the
completion callback each of those copies invokes synchronously on the
worker (`finish_copy` / `on_done` runs the notification callback before the next
copy starts). No hard bound on that wait is established: it grows with
queue depth, copy sizes and callback duration. Synchronous pixel
engines run the copy on the submitting caller instead. Do not add priorities
or extra workers without measurements showing this blocking matters.

## State authority and backend op side effects

Authority is divided by duty, not layered so that an upper level
overrides a lower one. Each level below is authoritative only inside
its own scope, and specifically cannot decide the things listed.

| Scope | Authoritative for | Must not decide |
|---|---|---|
| Backend-private state (one instance per presenter; includes ISR-side changes made under the backend's own lock) | REGION draw/TX slots, FB candidate/scanout buffers, TE compose/send stages | That hardware has stopped merely because work was logically cancelled |
| `present_frame_core` (one instance per backend, not a shared global) | Frame records, pending/leased bookkeeping, terminal flags, the first fault | That a scanout buffer is reusable: frame terminal does not imply the panel has finished reading it |
| Engine completion tracker | Receipts awaiting observation, terminal snapshots, counters, error projection | Pixel-buffer reuse: a cached terminal snapshot grants no ownership |
| Facade | Public generation, compatibility state, the success watermark | Hardware completion: the watermark is a publication view updated from engine/backend results; it judges nothing independently and grants no buffer reuse |

The common backend logic already lives in `present_frame_core`. What
remains in each backend is a thin op wrapper, and the wrappers differ
in side effects, not just in lines:

| Op | Actual per-backend behavior | Disposition |
|---|---|---|
| `get_fault` | All three are the same one-line delegation to `present_frame_core_get_fault` | Keep the thin wrappers |
| `query` | FB/TE run `service` first; REGION observes without sending. FB passes `supports_present=true`, REGION/TE pass `false` | Preserve per-backend scheduling |
| `wait` | All three share `present_frame_core_wait`, parameterized by their own query callback and the `supports_present` flag | Already shared; nothing further to extract |
| `release_receipt` | FB and TE run `service` first; REGION does not service before releasing | Must not be unified; the ordering difference is observable |
| `get_caps` | Layout, capabilities and buffer policy are computed from different per-backend state | Keep per-backend implementations |
| `begin`/`cancel`/`stop`/`destroy` | Lifecycle and resource recovery genuinely differ (draw/TX drain, candidate/scanout refs, composer/timers/sender) | Not touched |

On `query` discarding the `service` return value: that only means this
call's own return code does not carry the service error. There are
three distinct error channels — the function's return code, the
`result` recorded in a frame status, and the sticky fault — and no
promise that any given service error reaches the latter two; whether
it does depends on each backend's `service` implementation.

Further extraction from here would need an added indirection layer,
and there is currently no benefit that justifies one. Keeping these
thin wrappers and the ops boundary is a deliberate design. If a future
change does extract an op, acceptance requires host tests that cover
error codes, service-call ordering, early completions and receipt
release across the affected backends, with the full host suite passing
in the configuration under test; a passing total by itself does not
substitute for those behavior checks.

## LCD IO completion ordering (SPI/QSPI)

The LCD IO adapter maps an untagged `on_color_trans_done` to the oldest
outstanding cookie. This is a transport precondition, not a way to detect
lost, duplicated or foreign callbacks. Its scope is one exclusively owned
IO handle, serialized submit calls, and a panel driver whose successful
`draw_bitmap` issues exactly one `esp_lcd_panel_io_tx_color`. It does not
establish ordering across IO handles, nor support a panel that emits one
color transfer per row without aggregating completion itself.

Implementation findings in ESP-IDF 6.x (`components/esp_lcd/spi/esp_lcd_panel_io_spi.c`):

- `panel_io_spi_tx_color` acquires the SPI device's bus, splits large color
  payloads into queued transactions, clears each descriptor before reuse,
  and sets `en_trans_done_cb` only on the final chunk.
- `lcd_spi_post_trans_color_cb` calls `on_color_trans_done` only for that
  marked chunk, with no transaction identifier (`event_data` is NULL).
  Command transfers do not set that flag. SPI and QSPI share this code;
  quad mode changes the wire flags, not the completion scheme.

In `components/esp_driver_spi/src/gpspi/spi_master.c`,
`spi_device_queue_trans` appends to the device's FreeRTOS queue with
`xQueueSend`. The ISR takes transactions with `xQueueReceiveFromISR`,
finishes the current transaction and runs `spi_post_trans`/`post_cb` before
starting the next. This establishes FIFO completion for this device;
arbitration with other devices can delay it, but does not reorder its queue.
These are implementation findings for the audited ESP-IDF 6.x SPI/QSPI driver
implementation, not a blanket promise for other transports or future/custom
drivers.

There are two distinct levels of splitting:

1. **Driver chunks:** one successful `tx_color` produces one color-done
   callback after its last SPI chunk. The source must remain valid until
   that callback, even if `draw_bitmap` has already returned.
2. **Present staging bands:** TE selects two internal DMA slots for PSRAM
   compose images without direct DMA. NONE lazily selects the same bounded
   pair for conversion, source-stride handling or actual DMA constraint failures.
   Each instance owns its pair, sharing only the configured
   `ESP_DISPLAY_PRESENT_IO_STAGING_SLOT_BYTES` budget (default
   16 KiB), rounded down to physical whole rows. Internal images and direct PSRAM
   DMA can bypass stages. Staged output allows one logical transaction and one DMA
   band at a time; direct NONE requests may queue up to the D/channel count. The existing backend worker fills the other slot while the
   current band sends; it never rewrites a submitted slot until `draw_bitmap`
   has returned AND that band's real color-done has arrived. Final wire length
   is the actual pixel length, independent of allocation/cache alignment.
   `finish_color` only records band completion and wakes the task; it never
   copies or submits from ISR. Wakeups may coalesce: slot flags are authoritative.
   A logical cookie is published once, after submit exits and every submitted
   slot retires. This includes late completion after timeout or abort.
   A failure before any draw reservation is a clean REJECTED operation, with
   no completion and no forced closure. Once a draw is reserved, errors remain
   UNCERTAIN until genuine retirement. Submit commits its result before logical
   publication; a later abort cannot change that completed result.
   The internal `request_abort` hook closes the adapter and stops future bands;
   it neither aborts DMA nor unregisters callbacks. Engine stop calls it before
   joining the worker; transfer expiry also calls it. Ordinary producer frame
   cancel retains its existing pre-commit semantics. A pending band's timeout
   or a driver error without final callback cannot prove DMA stopped: quiesce
   returns TIMEOUT and retains buffers/context. No completion is fabricated.

The adapter also permits completion before `draw_bitmap` returns: it queues
the cookie before entering the panel driver. In direct mode the early
color-done proves DMA retirement, not successful return of the enclosing driver
call; transaction resolution still records a later submit error. Callback removal is not a DMA
drain; quiesce first waits for outstanding cookies, active callbacks and the
submit call itself to retire. Host `test_lcd_io.c` covers FIFO cookies, early
completion, two-slot prefill/reuse, exact tail lengths, abort, delayed reads
and timeout retention with a fake panel;
it does not verify the hardware driver's ordering. Recheck both the panel's
one-color-transfer contract and the IDF queue/callback path when changing
drivers or supported revisions. Untagged callbacks do not support reliable
duplicate/foreign-callback detection.

## Fault classification at the facade

The backend's first accepted-operation error is the authoritative original
error. The facade's `fault_reason` is only a projection of it, and
`esp_display_presenter_get_fault_error()` returns the original value before
classification. The first fault is latched; later observation neither clears
nor reclassifies it.

| Original error | Public `fault_reason` |
|---|---|
| none (`ESP_OK`) | `ESP_DISPLAY_PRESENT_FAULT_NONE` |
| `ESP_ERR_TIMEOUT` | `ESP_DISPLAY_PRESENT_FAULT_TRANSFER_TIMEOUT` |
| any other accepted-operation error (`ESP_FAIL`, `ESP_ERR_NO_MEM`, `ESP_ERR_NOT_SUPPORTED`, `ESP_ERR_INVALID_STATE`, `ESP_ERR_INVALID_ARG`, ...) | `ESP_DISPLAY_PRESENT_FAULT_TRANSFER_FAILED` |

`ESP_DISPLAY_PRESENT_FAULT_PRODUCER_PROTOCOL` never comes from this
projection. It is latched only by the facade's own protocol checks (currently
a non-timeout failure while finishing a producer cancellation). Direct API
misuse returns its error to the caller without latching a fault. This is an
observable classification contract: a non-timeout transfer failure must not
be reported as a timeout, because the two suggest different recovery.

Host regressions in `tests/host/test_legacy_facade.c` cover one/two exhausted
GRAM tiles, independent admission/transfer deadlines, and STOP reaching the
facade mutex after acquire enters its event wait. Test-only linker wrappers
establish that ordering with condition variables. They do not change firmware.
`tests/host/test_transfer_timeout.c` uses a controlled clock to exercise DONE
at deadline minus one microsecond, exactly at deadline, and plus one microsecond,
with task observation before/after DONE and cancellation/failed STOP before DONE.
It also covers cancellation after only one of two transfers completes. Tests
check source contents, invalidated leases, unchanged submission counts, retained
callbacks, sticky results and successful explicit retirement after real DONE.

A missing callback is held back through repeated failed teardown attempts and
then supplied to clean up the fixture. This verifies retention during the test;
it is not an infinite-duration test, a hard driver-call deadline, a target-IDF
compatibility test, or proof of physical DMA/scanout behavior.

### Output worker priority

For background backend presenters (FB, concurrent TE, and deferred-submit
`REGION`), the backend worker priority comes from
`CONFIG_ESP_DISPLAY_PRESENT_BACKEND_TASK_PRIORITY` (default `0`). When `0`, it
snapshots the creating task's priority at creation and updates to the new
producer task's priority on `rebind_producer` / session bind (`worker_priority`
is fixed at the configured nonzero value otherwise). No priority changes occur
on `begin`, `submit`, `commit`, completion, or scene changes.

Dedicated pixel copy workers (`present_copy_queue`) start at priority `5`,
inherit the producer priority snapshot at presenter creation and
`rebind_producer` / `start` when published, or adopt the first accepted
submitter's priority otherwise. Single-tile FB and single-image TE
(`copy_on_backend_worker`) share pixel processing on the backend worker and
retain the backend worker's priority.

The priority selection affects scheduling order only, not gate ownership,
callback, or cancellation rules. It adds no task, stack, or pixel buffer, and
makes no timing guarantee under arbitrary application priorities or memory/bus
contention.
