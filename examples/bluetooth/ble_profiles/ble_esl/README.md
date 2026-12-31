# BLE ESL profile examples

**English** | [中文](README_CN.md)

The two projects use iot-solution `esp_ble_eslp_*` and `ble_conn_mgr`. The phone connects to the AP; the AP manages the Tag.

| Project | Role | Supported Targets |
| --- | --- | --- |
| [`ble_esl_ap`](#access-point-ble_esl_ap) | Access Point with an NUS JSONL gateway for the ESP BLE App | ESP32-H2, ESP32-H21, ESP32-H4, ESP32-C5, ESP32-C6, ESP32-C61, ESP32-S31 |
| [`ble_esl_tag`](#tag-ble_esl_tag) | Tag with SSD1680 e-paper on ESP32-C6/H4 | ESP32-H2, ESP32-H21, ESP32-H4, ESP32-C6 |

## Access Point (`ble_esl_ap`)

This example sits on iot-solution `esp_ble_eslp_*` + `ble_conn_mgr` (not ESP-IDF `ble_esl_*`). Pair with [`ble_esl_tag`](#tag-ble_esl_tag).

### Requirements

- ESP-IDF **v6.1 or newer**
- A board from the AP target list above. If your ESP-IDF version lists the chip as a preview target, use `idf.py --preview set-target <target>`.
- One Tag board running `ble_esl_tag` (SSD1680 e-paper on H4/C6)
- [ESP BLE App](https://github.com/EspressifApps/esp-ble-app) on an Android 12 or newer phone; install [app-debug.apk](https://github.com/EspressifApps/esp-ble-app/releases/download/v0.1.0/app-debug.apk) from the [v0.1.0 release](https://github.com/EspressifApps/esp-ble-app/releases/tag/v0.1.0)

### How to use

```bash
cd examples/bluetooth/ble_profiles/ble_esl/ble_esl_ap
idf.py set-target esp32c6    # or: idf.py --preview set-target esp32h4
idf.py erase-flash
idf.py build flash monitor
```

`erase-flash` clears the entire chip. Use the sequence above only on disposable test boards. Back up necessary data and unassociate deployed Tags first.

#### Capacity and upgrade to 128 Tags

- The example AP tracks 128 Tags in both Inventory and Profile. Its 132 NimBLE bonds are shared with phones and other peers. A full store rejects new pairings; explicitly remove unused peers to free space. Management capacity is independent of concurrent connections, resolving-list entries and PAwR response slots. Use paginated `list_tags` requests for the full inventory.
- The AP keeps `factory` at `0x10000` and moves the default 256 KiB NVS to `0x110000`. Inventory writes stage changed eight-record blocks before publishing the manifest. The old eight-slot inventory and bonds are not migrated. Changing the partition table does not physically erase the old data. **Flash the partition table and application together, not `app-flash` alone.** The AP does not automatically erase NVS on initialization failure.
- Regenerate both `sdkconfig` files from the new defaults. Check AP `BT_NIMBLE_MAX_BONDS=132`, `BLE_ESL_PROFILE_AP_MAX_TAGS=128` and `BLE_CONN_MGR_SM_REJECT_STORE_OVERFLOW=y`. Fixed public-address Tags use `BLE_CONN_MGR_SM_KEY_DIST=1`; the AP retains `3` and privacy support. New pairs retain encryption and bonding without exchanging IRKs in either direction. Do not use this strategy for Tags that rely on rotating private addresses. Firmware updates do not change existing bonds; clear the previous pairing on both sides and reprovision.
- On hardware, reprovision five Tags, reboot AP and Tags separately, check for no `failed to configure restored IRK`, verify encrypted reconnection and Ping-confirmed `ONLINE` for all five, then test phone connectivity. At 128 Tags verify power-cycle persistence, last-slot recovery, rejection of a 129th Tag, slot reuse, heap, task stack margins and free NVS space.

#### Diagnosing `failed to configure restored IRK`

On an AP already using the 256 KiB NVS layout above, update only the application and reboot. **Do not erase flash or unpair peers before capturing the logs.** Collect `SMP AP`, `Bond[...]` and `Bond summary` at boot. These diagnostics read the same NimBLE `PEER_SEC` records used for IRK restoration without logging key material.

- `Bond[n]` is an iteration index, not an inventory or controller slot. `slot` matches the identity address and type; `-1` means no inventory match (possibly a phone). `inventory_with_irk` and `orphan_with_irk` count stored IRKs, not successful controller insertions. `Bond diagnostics incomplete` indicates a read error; a missing summary does not mean zero.
- To check fresh pairing after capturing the baseline, use an unpaired test Tag. Expect both distribution masks to be `0x03` on `SMP AP` and `0x01` on `SMP TAG`, with `sm_bonding=1 sm_sc=1` on both. These are runtime preferences, not negotiated results. For the same address, expect `Bond before` to report `peer_sec=absent` and `Bond configured` to report `ltk_present=1 irk_present=0`. Reboot the AP to confirm persistence.

The AP generates a random ESL Response Key and IV for each new Tag and saves them in NVS for provisioning retries and reboots. Tags still share the AP Sync Key. When upgrading from firmware that used a fixed Response Key, unassociate and reprovision each Tag. Updating the AP alone does not change the keys on associated Tags.

#### Configure

The default configuration (`sdkconfig.defaults` and Kconfig defaults) selects:

| Option | Value |
|--------|--------|
| AP operation mode | AP + phone app (`ESL_AP_MODE_WITH_APP`) |
| PAwR subevents | 4 |
| Ext-adv instances | 2 (PAwR instance 0, NUS instance 1) |
| NimBLE dynamic GATT | on (`CONFIG_BT_NIMBLE_DYNAMIC_SERVICE`; required so NUS can be registered after the host starts) |
| Max BLE connections | 3 in the connection manager (shared by phone and Tags), 4 in NimBLE |

### Expected App flow

Grant the app Bluetooth permissions and open **ESL → Connect → Scan AP**. The phone connects to the AP, which manages the Tag.

1. Phone connects to **ESP-ESL-AP** (NUS)
2. `provision_tag` → Tag associates and PAST-syncs
3. `upload_image_*` (4736-byte 1bpp SSD1680 frame) → `transfer_image_to_tag`
4. `display_image` / `refresh_display`

For both initial provisioning and reprovisioning, `accepted` acknowledges the request. The app shows connection attempts, retries, configuration and the wait for PAST synchronization. The AP sends `provision_complete` after synchronization and inventory persistence succeed, or `provision_failed` with a reason. Reconnect and refresh the list to read the current `provision_stage` of an ongoing operation.

Ping, LED control, display, refresh, image transfer to a Tag and unassociation wait for the matching `command_result`. A successful group result confirms broadcast submission only. Individual Tags do not acknowledge it.

When `display_index` is omitted, display and refresh commands use `CONFIG_ESL_AP_DEFAULT_DISPLAY_INDEX`. When `image_index` is omitted, `upload_image_end` and `display_image` use `CONFIG_ESL_AP_DEFAULT_IMAGE_INDEX`. Both indices start at 0. Built-in image IDs run from 1 to 4.

When reading Tag records in `list_tags` and `tag_recovery_changed`, check the following fields.

- Bits 0 through 3 of `capability_known_mask` correspond to `has_display`, `has_led`, `has_sensor`, and `has_image`, respectively. A set bit means the corresponding boolean is valid. A clear bit means the capability is unknown. The AP marks legacy placeholders as unknown on load and reads missing capabilities during provisioning or the next connection for image transfer. No NVS reset is required.
- `has_image` indicates image support. When `image_known` is true, `current_image_index`, `image_version`, and `image_length` describe the last successful OTS transfer. Synchronization alone leaves these fields unchanged. Display commands determine which image is visible.

JSONL image upload over NUS is a demo transport (`max_chunk:192`).

#### Reprovision a Tag after erasing its NVS

After an NVS erase, the Tag advertises as unassociated while the AP retains its original record. Keep the Tag powered on and start a scan in **Tags**. Wait for the AP to log `QUARANTINED tag_unassociated`, or check that `list_tags` reports both `product_state=quarantined` and `quarantine_reason=tag_unassociated` for this Tag.

**Keep the group and ESL ID** by tapping **Reprovision with original IDs** on the original Tag card in an app and AP build supporting `reprovision_tag`. The AP checks the BLE address, address type, group and ESL ID. It clears the stale bond and generates a new Response Key and IV in the same slot. Completion requires successful synchronization and storage. Image status returns to unknown. Transfer images again as needed.

After an interruption, reconnect and refresh the list. When `reprovision_state=running`, wait for the AP to finish. When it is `retry`, select **Retry provisioning** to reuse the reserved IDs and new keys. **Cancel and remove** releases the IDs. Offline or unsynchronized Tags alone do not qualify for reprovisioning.

**To release the IDs or use an older app**, follow these steps.

1. Verify the address, select the original Tag and confirm **Controls → Unassociate from AP**.
2. The AP logs `Unassociate: path=local tag_unassociated`, releases the Tag's Profile slot and removes its bond and inventory record locally. Once `command_result` reports `ok` and the list refreshes, scan and provision the Tag again. The new ESL ID may differ.
3. If local cleanup returns `error`, check the AP log, resolve the error and retry unassociation. Keep the AP's NVS intact.

When sending `unassociate` directly, include both `group_id` and a unicast `esl_id`.

### App screenshots

Select **ESL** from the app launcher, then use **Connect** to scan for `ESP-ESL-AP`. **Dashboard** shows AP/Tag status; **Tags** scans for Tags and lists provisioned ones; **Controls** acts on the selected target; **Image** selects a slot and prepares a photo for upload and transfer to a Tag. These screenshots show the UI before a BLE connection, not a completed transfer.

| App launcher | Connect: scan for AP | Dashboard: AP/Tag status |
| --- | --- | --- |
| <img src="ble_esl_ap/image/main_page.png" alt="ESP BLE App launcher" width="200"> | <img src="ble_esl_ap/image/esl_ap_00.png" alt="ESL AP connection screen" width="200"> | <img src="ble_esl_ap/image/esl_ap_01.png" alt="ESL AP Dashboard status" width="200"> |

| Tags: scan/select a Tag | Controls: selected target | Image: slot and photo options |
| --- | --- | --- |
| <img src="ble_esl_ap/image/esl_ap_02.png" alt="ESL AP Tags screen" width="200"> | <img src="ble_esl_ap/image/esl_ap_03.png" alt="ESL AP Controls screen" width="200"> | <img src="ble_esl_ap/image/esl_ap_04.png" alt="ESL AP Image screen" width="200"> |

### Testing

To test overlapping recovery, reboot two Tags A and B in the same group together. If B's connectable Unsynchronized advertisement is still fresh (under 45 s) and B is not in backoff, B's `Recovery ACL connect` should follow A's `Recovery ACL done` without waiting for A to go `ONLINE`. `acl_ms` measures connection initiation through successful PAST and disconnect. `confirm_ms` includes queueing and retries. `total_ms` covers only this ACL attempt and confirmation. For a complete run, subtract the first `Recovery ACL connect` timestamp from the last target Tag's `ONLINE` timestamp within the same AP boot, including failed attempts.

To test connection failure, power off a Tag after `Recovery ACL connect`. Check `adv_age_ms` and `Recovery GAP failure`. A matching GAP failure should release the ACL immediately without waiting for the 60 s watchdog. If a submitted Ping is awaiting a response, protect it and check discovery again at the next recovery Ping handoff. Reconnection requires a fresh advertisement and expired backoff.

The phone's `group_id` selects the PAwR subevent directly. The default four subevents accept groups 0–3. The AP does not redistribute Tags or migrate existing records. Different groups can reuse an `esl_id`. Choose groups for broadcast targeting, or spread Tags evenly when there are no broadcast constraints.

`provision_tag` accepts only `addr_type=0` (public) or `addr_type=1` (random). When resuming incomplete provisioning, explicit group and Tag IDs must match the saved record. If you omit `addr_type`, the AP reuses the saved type. If older firmware saved an invalid type, specify the correct type when retrying to repair the record.

`cancel_provision` requires both `group_id` and a unicast `esl_id`. If a stored group is outside the configured range, the AP logs `PAwR group mismatch` and quarantines that record in RAM, preserving its NVS data.

Auto Ping triggers a health sweep every three PAIs. Each group advances independently after all replies arrive or the batch times out. A new timer event does not restart an unfinished sweep. Tags that replied within the last PAI are skipped. Recovery connections, scan restart and initial discovery take priority. Each batch uses up to `min(response slots, 3)` slots. Only unanswered members of controller-accepted batches count as misses. With three slots and all Tags responding, 128 Tags need 11 batches per group if evenly distributed across four groups, or 43 batches in one group. Batch counts are not elapsed PAIs.

On hardware, provision three Tags in group 0 and two in group 1, reusing an `esl_id` across groups. Once all are online and have not replied for one PAI, check for a shared `batch` and distinct `rsp_slot` values within each group's `Health Ping staged` logs. Match `Health Ping submitted` and `Response` by group, batch, slot and target. Turn one Tag off and verify only that Tag logs `Ping missed` while the other group continues. Provisioning in group 4 should fail without changing the inventory.

Post-PAST recovery Pings do not wait to fill a batch. Before controller acceptance, up to `min(CONFIG_ESL_AP_PAWR_NUM_RESPONSE_SLOTS, 3)` different unicast targets in one group can share a payload. Submitted payloads are immutable. Check for the same `batch` and distinct `rsp_slot` values in `Recovery Ping staged`, then match them to `request` and `rsp_slot` in `Response`. Only Tags with valid Basic State responses go online; retry only missing members. App commands, health probes and association checks remain separate.

Queue residence does not count toward timeouts. After dispatch, allow `2 × PAI + 5 s` for controller acceptance; expiry is a local retry, not a missed reply. `Recovery Ping submitted` starts a separate `PAI + 5 s` response window (65 s at 60 s PAI). Submission is not proof of transmission. On hardware, check that the latest reply fits this window and that a single miss does not trigger an ACL reconnect.

To test discovery without a cached report, reboot B only after the AP starts connecting to A. If no other Tag is ready to connect, discovery is stopped and all PAwR groups are idle, expect `Recovery scan resumed before Ping` between A's `Recovery ACL done` and `Recovery Ping queued`. Discovery should not restart every 10 s while waiting for the response. A valid advertisement from B during that wait should cause the AP to stop scanning and connect to B. Check that A's response is still attributed to A. Compare `Ping missed` counts and time until all Tags are online across multiple runs.

To test queued Pings in one group, let B disconnect while A's recovery Ping is active and an unsynchronized Tag C still needs discovery. With other groups idle and no Tag ready to connect, check `active_request` in `Recovery scan resumed before Ping`. If the AP has not yet received controller acceptance for A, expect discovery to resume at B's disconnect with A's request ID. Otherwise expect `Recovery scan deferred` and another check when B's Ping gets its turn. Measure the gap from B's `Recovery ACL done` to scan resumption and check that connecting C does not cause missed responses or duplicate connections for A or B.

On hardware, provision two Tags in one group and reboot only one. The AP should initiate a recovery ACL only after a valid connectable Unsynchronized advertisement from that Tag. The other Tag should stay synchronized. Three unanswered controller-accepted Pings mark a Tag `OFFLINE` without changing its protocol sync state. The AP retries Pings with backoff and should not open a recovery ACL without fresh advertising. Also test AP reboot, provisioning, image transfer, display and repeated `transfer_image_to_tag` while synchronized.

To verify response attribution, provision two Tags in the same group. Send a unicast Ping to each and check that the AP logs `Response esl_id` matching the target of each Ping. Repeat after rebooting the AP and restoring synchronization.

To check broadcast timing, enable Auto Ping and broadcast `display_image` (`esl_id=255`) for an image stored on both Tags while Pings are queued. The AP should log `PAwR broadcast submitted to controller` before reporting success to the app. This confirms controller submission only. Check both Tag logs for `PAwR display_image esl_id=255` followed by the next Ping; broadcasts have no Tag response.

## Tag (`ble_esl_tag`)

On **ESP32-C6** and **ESP32-H4**, the default build uses SSD1680 e-paper, LED backend **none**, and persistent association NVS. **ESP32-H2** and **ESP32-H21** use the mock display by default. Pair with [`ble_esl_ap`](#access-point-ble_esl_ap) and use the [ESP BLE App](https://github.com/EspressifApps/esp-ble-app) to debug the Tag through the AP. Install [app-debug.apk](https://github.com/EspressifApps/esp-ble-app/releases/download/v0.1.0/app-debug.apk) from the [v0.1.0 release](https://github.com/EspressifApps/esp-ble-app/releases/tag/v0.1.0), then open **ESL → Connect → Scan AP**.

Stack: iot-solution `esp_ble_eslp_*` + `ble_conn_mgr`.

The phone controls this Tag through the AP; it does not connect to the Tag directly. Select **ESL** on the app launcher, connect to `ESP-ESL-AP`, then use the AP Controller's **Image** screen to prepare an image for the Tag.

See the [AP screenshots](#app-screenshots) for the connection, control, and Image screens.

### Requirements

- ESP-IDF **v6.1 or newer**
- A board from the Tag target list above with at least 4 MB of flash. Use `idf.py --preview` for ESP32-H21 and ESP32-H4 on ESP-IDF v6.1.
- For the default ESP32-H4 and ESP32-C6 builds, connect an SSD1680 panel (128×296, 4736-byte 1bpp frame). ESP32-H2 and ESP32-H21 can run without a panel.

### How to use

```bash
cd examples/bluetooth/ble_profiles/ble_esl/ble_esl_tag
idf.py set-target esp32c6    # or: idf.py --preview set-target esp32h4
idf.py erase-flash
idf.py build flash monitor
```

`sdkconfig.defaults` selects the `ESP_ESL_TAG` name, 4 image slots, `MAX_IMAGE_SIZE=4736`, 4MB flash, NimBLE bond persistence, and `partitions.csv` (`images`, data subtype `0x40`, 64 KB at `0x210000`). `sdkconfig.defaults.esp32c6` and `sdkconfig.defaults.esp32h4` select the SSD1680 backend and LED none. The mock display on ESP32-H2 and ESP32-H21 uses the same slots, object size, and `images` partition. A partition-table change needs `idf.py erase-flash` before the next flash. NimBLE connection reattempt is disabled (`CONFIG_BT_NIMBLE_ENABLE_CONN_REATTEMPT=n`); `ble_conn_mgr` restarts advertising after a disconnect.

### Power save

Defaults enable **auto light sleep** (`CONFIG_PM_ENABLE` + tickless idle + `esp_pm_configure`) and **BLE controller sleep** (`CONFIG_BT_LE_SLEEP_ENABLE`, or `CONFIG_BT_CTRL_SLEEP_ENABLE` on ESP32-H4). The default CPU frequency ranges are **32–96 MHz** on ESP32-H2 and ESP32-H21, **16–32 MHz** on ESP32-H4, and **10–80 MHz** on ESP32-C6.

By default, the system RTC slow clock uses the **external 32.768 kHz crystal**, and the BLE controller uses that same clock as its low-power clock. For boards without this crystal, use `menuconfig` to select the internal RC oscillator for the system RTC and the main crystal for the BLE low-power clock.

Peripheral power-down in light sleep is on by default. If e-paper refresh or UART misbehaves after sleep, try disabling `CONFIG_PM_POWER_DOWN_PERIPHERAL_IN_LIGHT_SLEEP`.

### E-paper pins (Kconfig defaults)

| Item | ESP32-H4 | ESP32-C6 |
|------|----------|----------|
| Power GPIO | 37 (active-high) | 8 (active-low) |
| DC / RST / CS / BUSY | 1 / 16 / 0 / 17 | 20 / 19 / 21 / 22 |
| MOSI / SCLK | 38 / 39 | 18 / 15 |
| Frame | 128 × 296 / 8 = **4736** bytes, linear 1bpp | same |

Both display backends derive the **296×128** monochrome landscape view from the panel dimensions. `CONFIG_BLE_ESL_MAX_IMAGES=4` matches the four flash slots, indexed 0 through 3.

New ESP32-C6 and ESP32-H4 configurations disable `CONFIG_BLE_ESL_LED_INFO` by default. If an existing `sdkconfig` enables this option with the LED backend set to None, the Tag advertises a simulated RGB LED and logs control commands. Disable the option to omit the LED characteristic. The mock ambient temperature (property `0x004F`) is 25 °C, encoded as a single Temperature 8 byte (`0x32`).
