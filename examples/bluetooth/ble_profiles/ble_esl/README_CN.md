# BLE ESL Profile 示例

[English](README.md) | **中文**

两个工程使用 iot-solution 的 `esp_ble_eslp_*` 和 `ble_conn_mgr`。手机连接 AP，再由 AP 管理 Tag。

| 工程 | 作用 | 支持的芯片 |
| --- | --- | --- |
| [`ble_esl_ap`](#接入点ble_esl_ap) | 接入点，通过 NUS JSONL 与 ESP BLE App 通信 | ESP32-H2、ESP32-H21、ESP32-H4、ESP32-C5、ESP32-C6、ESP32-C61、ESP32-S31 |
| [`ble_esl_tag`](#tagble_esl_tag) | Tag，在 ESP32-C6/H4 上使用 SSD1680 电子纸 | ESP32-H2、ESP32-H21、ESP32-H4、ESP32-C6 |

## 接入点（`ble_esl_ap`）

本示例基于 iot-solution 的 `esp_ble_eslp_*` 与 `ble_conn_mgr`（不是 ESP-IDF `ble_esl_*`）。请与 `ble_esl_tag` 配对。

### 环境要求

- ESP-IDF **v6.1 及以上**
- 选用上表中 AP 支持的开发板。如果当前 ESP-IDF 版本将该芯片列为预览目标，请用 `idf.py --preview set-target <target>`。
- 一块运行 `ble_esl_tag` 的 Tag（H4/C6 接 SSD1680 电子纸）
- Android 12 及以上手机安装 [ESP BLE App](https://github.com/EspressifApps/esp-ble-app) 的 [app-debug.apk](https://github.com/EspressifApps/esp-ble-app/releases/download/v0.1.0/app-debug.apk)；安装包来自 [v0.1.0 发布页](https://github.com/EspressifApps/esp-ble-app/releases/tag/v0.1.0)

### 使用方法

```bash
cd examples/bluetooth/ble_profiles/ble_esl/ble_esl_ap
idf.py set-target esp32c6    # 或: idf.py --preview set-target esp32h4
idf.py erase-flash
idf.py build flash monitor
```

`erase-flash` 会清除整片 Flash。以上命令仅用于可清空的测试板；已有设备先备份必要数据并解除旧关联。

#### 128 个 Tag 的容量与升级

- 示例 AP 的 Inventory 和 Profile 各有 128 个槽位，NimBLE 可保存 132 个 Bond（与手机等设备共用）。满表时拒绝新增配对，需主动解除不再使用的配对。128 是管理容量，不是并发连接数、IRK 解析表大小或单次 PAwR 响应数。查询完整库存请分页调用 `list_tags`。
- 新 AP 分区表保留 `factory` 在 `0x10000`，将默认 NVS 移到 `0x110000`，大小为 256 KiB。库存每 8 条为一块，先写变更块再提交目录。旧分区中的 8 槽库存和 Bond 不迁移，更新分区表也不会物理擦除旧数据。**必须烧录分区表及应用，不能只用 `app-flash`**。AP 初始化 NVS 失败时不会自动擦除。
- 升级 AP 和 Tag 时请用新默认配置重新生成各自的 `sdkconfig`，核对 AP 的 `BT_NIMBLE_MAX_BONDS=132`、`BLE_ESL_PROFILE_AP_MAX_TAGS=128` 和 `BLE_CONN_MGR_SM_REJECT_STORE_OVERFLOW=y`。固定公开地址 Tag 的 `BLE_CONN_MGR_SM_KEY_DIST=1`，AP 保持 `3` 和 Privacy。新配对保留加密和 Bond，不交换双方 IRK；不适用于依赖轮换私有地址识别的 Tag。旧 Bond 不会因更新固件而改变，需在两端清除旧配对后重新配网。
- 实机先用 5 个 Tag 重新配网，分别重启 AP 和 Tag，检查无 `failed to configure restored IRK`、加密重连成功且 5 个 Tag 均经 Ping 确认为 `ONLINE`，再验证手机连接。扩至 128 个后检查断电读回、末槽位恢复、拒绝第 129 个、删除复用以及堆、任务栈和 NVS 余量。

#### 排查 `failed to configure restored IRK`

已使用上述 256 KiB NVS 分区的 AP，先保留现场，只更新 AP 应用并重启，**不要执行 `erase-flash` 或解除配对**。收集启动时的 `SMP AP`、`Bond[...]` 和 `Bond summary`。诊断读取 NimBLE 恢复 IRK 使用的 `PEER_SEC` 记录，不打印密钥内容。

- `Bond[n]` 中 `n` 是遍历序号，不是库存槽位或控制器表项。`slot` 按身份地址和地址类型匹配，`-1` 表示不在库存中（也可能是手机）。`inventory_with_irk` 和 `orphan_with_irk` 分别统计两类记录中带 IRK 的数量，不代表控制器加载成功数。`Bond diagnostics incomplete` 表示遍历失败，不能将缺失的汇总视为零。
- 如需验证新配对，在保存启动日志后使用一块未配对的测试 Tag。核对 `SMP AP` 双向掩码为 `0x03`、`SMP TAG` 为 `0x01`，两端 `sm_bonding=1 sm_sc=1`。这些是运行时配置，不是协商结果。对比同一地址的 `Bond before` 和 `Bond configured`：预期从 `peer_sec=absent` 变为 `ltk_present=1 irk_present=0`，再重启 AP 核对是否保持一致。

AP 为每个新配网的 Tag 随机生成独立的 ESL Response Key 和 IV，并保存在 NVS 中。配网重试和重启会复用这组密钥，AP Sync Key 仍由所有 Tag 共享。若从使用固定 Response Key 的旧固件升级，请逐个解除关联并重新配网；仅升级 AP 不会更改已关联 Tag 的密钥。

默认配置（`sdkconfig.defaults` 和 Kconfig 默认值）包括：

| 配置项 | 值 |
| --- | --- |
| AP 模式 | AP + 手机 App（`ESL_AP_MODE_WITH_APP`） |
| PAwR 子事件数 | 4 |
| 扩展广播实例数 | 2（PAwR 实例 0，NUS 实例 1） |
| NimBLE 动态 GATT | 开启（`CONFIG_BT_NIMBLE_DYNAMIC_SERVICE`） |
| BLE 最大连接数 | 连接管理器 3（手机和 Tag 共用），NimBLE 4 |

手机网关在 BLE host 启动之后注册 NUS，必须使用动态 GATT；关闭该选项时编译失败。

### App 预期流程

授予 App 蓝牙权限后，打开 **ESL → Connect → Scan AP**。手机连接 AP，再由 AP 管理 Tag。

1. 手机连接 **ESP-ESL-AP**（NUS）
2. `provision_tag` → Tag 入网并 PAST 同步
3. `upload_image_*`（4736 字节 1bpp SSD1680 帧）→ `transfer_image_to_tag`
4. `display_image` / `refresh_display`

配网和重新配网时，`accepted` 表示 AP 已受理请求。App 会显示连接、配置、等待 PAST 同步等阶段。AP 重试连接时也会更新进度。同步成功并保存库存后，AP 才发送 `provision_complete`。失败时 `provision_failed` 携带原因。手机断线后可重新连接并刷新列表，通过 `provision_stage` 查看仍在执行的阶段。

Ping、LED、显示、刷新、传图到 Tag 和解除关联均等待对应的 `command_result`。组播提交成功只表示 AP 已提交广播，无法逐个确认 Tag 是否执行。

省略 `display_index` 时，显示和刷新命令使用 `CONFIG_ESL_AP_DEFAULT_DISPLAY_INDEX`。省略 `image_index` 时，`upload_image_end` 和 `display_image` 使用 `CONFIG_ESL_AP_DEFAULT_IMAGE_INDEX`。两个索引均从 0 开始。内置图片 ID 为 1 至 4。

读取 `list_tags` 和 `tag_recovery_changed` 中的 Tag 信息时，请区分以下状态。

- `capability_known_mask` 的位 0 至 3 依次对应 `has_display`、`has_led`、`has_sensor`、`has_image`。位为 1 时，对应布尔值有效。位为 0 时，能力未知。旧版库存中的占位值会在加载时标为未知，AP 在配网或下次为传图建立连接时补读，无需清空 NVS。
- `has_image` 表示 Tag 支持图像功能。`image_known` 为真时，`current_image_index`、`image_version`、`image_length` 记录最近一次成功的 OTS 传输。仅完成同步不会更新这些字段，实际显示内容取决于显示命令。

通过 NUS 上传 JSONL 图像只是演示用的传输方式（`max_chunk:192`）。

#### Tag 擦除 NVS 后重新配网

Tag 擦除 NVS 后会重新发送未关联广播，AP 仍保留原记录。让 Tag 保持上电，在 App 的 **Tags** 页面启动扫描。等待 AP 日志出现 `QUARANTINED tag_unassociated`，或通过 `list_tags` 确认该设备的 `product_state` 为 `quarantined` 且 `quarantine_reason` 为 `tag_unassociated`。

**保留组号和 ESL ID**。使用支持 `reprovision_tag` 的 AP 固件和新版 App，在原 Tag 卡片中点击 **重新配网（保留组号和 ESL ID）**。无需解除关联、重新扫描或选择分组。AP 验证 BLE 地址、地址类型、组号和 ESL ID，在原槽位清理旧 Bond 并生成新的 Response Key 和 IV。只在同步并保存成功后显示完成。图片状态重置为未知，需要时可重新传图。

如果操作中断，重新连接 AP 并刷新列表。`reprovision_state=running` 表示 AP 仍在处理，`retry` 表示可点击 **重试配网**，继续使用已保留的 ID 和本次生成的密钥。**取消配网并移除** 会释放 ID。普通离线或失步不会触发重配。

**放弃保留 ID 或使用旧版 App** 时，可按以下步骤清理原记录。

1. 核对地址，选中原 Tag，在 **控制 → 解除 AP 关联** 中确认解除关联。
2. AP 打印 `Unassociate: path=local tag_unassociated`，直接释放该 Tag 的 Profile 槽位，删除旧 Bond 和库存记录。等待 `command_result` 返回 `ok`、列表刷新后，再次扫描并配网。新分配的 ESL ID 可能变化。
3. 如果本地清理返回 `error`，检查 AP 日志，排除错误后再次解除关联。无需清空 AP 的 NVS。

直接发送 `unassociate` 命令时必须提供 `group_id` 和单播 `esl_id`。

### App 界面截图

在 App 主界面选择 **ESL**，通过 **Connect** 搜索并连接 `ESP-ESL-AP`。**Dashboard** 查看 AP/Tag 状态，**Tags** 扫描 Tag 并列出已配置的 Tag，**Controls** 对选定目标发送命令，**Image** 选择图像槽并准备照片上传及传输到 Tag。截图展示的是尚未连接 BLE 时的界面，并不表示传输已完成。

| App 主界面 | Connect：扫描 AP | Dashboard：AP/Tag 状态 |
| --- | --- | --- |
| <img src="ble_esl_ap/image/main_page.png" alt="ESP BLE App 主界面" width="200"> | <img src="ble_esl_ap/image/esl_ap_00.png" alt="ESL AP 连接界面" width="200"> | <img src="ble_esl_ap/image/esl_ap_01.png" alt="ESL AP 状态界面" width="200"> |

| Tags：扫描/选择 Tag | Controls：控制界面 | Image：图像槽与照片选项 |
| --- | --- | --- |
| <img src="ble_esl_ap/image/esl_ap_02.png" alt="ESL AP Tag 列表界面" width="200"> | <img src="ble_esl_ap/image/esl_ap_03.png" alt="ESL AP 控制界面" width="200"> | <img src="ble_esl_ap/image/esl_ap_04.png" alt="ESL AP 图像界面" width="200"> |

### 测试说明

验证多 Tag 恢复时，同时重启同组的 A、B。若 A 完成 PAST 并断链时，B 的可连接失步广播仍在 45 秒有效期内且不在退避，B 的 `Recovery ACL connect` 应出现在 A 的 `Recovery ACL done` 之后，无需等待 A 的 `ONLINE`。`acl_ms` 从发起连接计至 PAST 成功且断链，`confirm_ms` 包含排队和重试，`total_ms` 仅统计本次 ACL 尝试至确认结束。整轮耗时用同一次 AP 启动内首条 `Recovery ACL connect` 到最后一个目标 Tag `ONLINE` 的毫秒时间戳之差，包含失败尝试。

验证建连失败时，在 `Recovery ACL connect` 后关闭目标 Tag，检查 `adv_age_ms` 和 `Recovery GAP failure`。收到匹配的 GAP 失败后应立即释放 ACL，不能再等待同一次尝试的 60 秒兜底定时器。若同组有已提交的 Ping，保护其响应，交接下一条恢复 Ping 时重新检查能否恢复扫描。目标 Tag 再次上电后，必须有新广播且退避结束才能重连。

手机配网指定的 `group_id` 直接对应 PAwR 子事件，默认 4 个子事件只接受组号 0–3。AP 不自动均衡或迁移已有 Tag。不同组可复用 `esl_id`。建议按业务组播需求分组；若没有组播约束，尽量均分设备。

`provision_tag` 只接受 `addr_type=0`（公开地址）或 `addr_type=1`（随机地址）。重试未完成的配网时，显式指定的组号和 ID 必须与原记录一致。省略 `addr_type` 时，AP 沿用原记录中的地址类型。如果旧版固件保存了无效类型，重试时需显式传入正确的地址类型来修正记录。

`cancel_provision` 必须同时提供 `group_id` 和单播 `esl_id`。如果库存中有当前配置不支持的组，AP 打印 `PAwR group mismatch`，仅在本次运行中隔离该记录，保留 NVS 数据。

Auto Ping 每 3 个 PAI 触发一轮在线健康检查。每组独立推进，上一批收到全部响应或超时后继续下一批，未结束的轮次不会被定时器重置。最近 1 个 PAI 有有效响应的 Tag 跳过本轮；优先恢复建连、扫描和首轮发现。每批使用 `min(响应槽数, 3)` 个槽或更少。只有控制器已接受而未收到有效响应的成员才计漏答。使用 3 个响应槽且所有 Tag 均正常应答时，128 个 Tag 均分 4 组每组需要 11 批，集中在同一组需要 43 批。批次数不等于实际 PAI 数。

实机先将 3 个 Tag 配到组 0、2 个配到组 1，跨组复用一个 `esl_id`。待全部在线且最近 1 个 PAI 内没有其他响应，检查每组的 `Health Ping staged` 具有相同 `batch`、不同 `rsp_slot`，再核对 `Health Ping submitted` 和 `Response` 的组号、批次、槽位和目标。关掉其中一个 Tag，确认只有该设备记录 `Ping missed`，另一组继续轮询。再验证组号 4 的配网请求被拒绝且库存不变。

同组 PAST 后的恢复 Ping 不等待凑批。控制器接收前，最多合并 `min(CONFIG_ESL_AP_PAWR_NUM_RESPONSE_SLOTS, 3)` 个不同 Tag 的单播 Ping；已提交的报文不再修改。检查 `Recovery Ping staged` 中相同 `batch`、不同 `rsp_slot`，以及 `Response` 中相应的 `request` 和 `rsp_slot`。仅收到有效 Basic State 的 Tag 上线，漏答只重试相应成员。普通应用命令、健康探测和关联检查不与恢复 Ping 混批。

恢复 Ping 排队不计超时。获得发送机会后等待控制器接收的期限为 `2 × PAI + 5 s`，超时按本地失败重试，不计漏答。从 `Recovery Ping submitted` 起另计 `PAI + 5 s` 等待响应（PAI 为 60 秒时为 65 秒）。提交并不等于已在空口发送。实机应检查最晚响应是否落在该窗口内，并确认单次漏答不触发 ACL 重连。

验证无缓存广播的场景时，等 AP 开始连接 A 后再重启 B。若没有其他可立即连接的 Tag、扫描已停止且所有 PAwR 组空闲，A 的 `Recovery ACL done` 和 `Recovery Ping queued` 之间应出现 `Recovery scan resumed before Ping`。等待响应期间不应每 10 秒重启扫描。若此时收到 B 的有效广播，AP 应停止扫描并连接 B。检查 A 的响应是否仍能正确归属，并对比多轮测试的 `Ping missed` 次数及所有 Tag 上线总耗时。

验证同组多 Ping 排队时，让 B 断链时 A 的恢复 Ping 仍处于活动状态，且还有待发现的失步 Tag C。若其他组空闲且没有可立即连接的 Tag，检查 `Recovery scan resumed before Ping` 中的 `active_request`：若 AP 尚未收到控制器对 A 的提交确认，应在 B 断链时恢复扫描，记录 A 的请求 ID；若已收到提交确认，应先记录 `Recovery scan deferred`，等 B 的 Ping 获得发送机会时重新检查条件。比较 B 的 `Recovery ACL done` 到恢复扫描的时间，并确认连接 C 不会导致 A、B 漏答或重复建连。

硬件验证时，将同组的两个 Tag 配网，仅重启其中一个。AP 应在收到该 Tag 的有效可连接失步广播后才发起恢复 ACL，另一个 Tag 应继续同步。若控制器已接受的 Ping 连续三次未获响应，AP 将该 Tag 标为 `OFFLINE`，保留协议同步状态并退避重试 Ping；没有新的广播时不应因此建立 ACL。另请验证 AP 重启、配网、传图、显示及已同步时重复 `transfer_image_to_tag`。

验证响应归属时，将两个 Tag 配到同一组，分别发送单播 Ping，检查 AP 日志中 `Response esl_id` 是否与每次 Ping 的目标一致。重启 AP 并恢复同步后重复测试。

验证广播完成时机时，开启 Auto Ping，在有 Ping 排队时向该组广播 `display_image`（`esl_id=255`），选择两个 Tag 都已存储的图片。AP 应先打印 `PAwR broadcast submitted to controller`，再向 App 报告成功。该日志仅表示 Controller 已接受数据，广播没有 Tag 响应。检查两个 Tag 的日志，确认都先收到 `PAwR display_image esl_id=255`，再收到下一条 Ping。

## Tag（`ble_esl_tag`）

**ESP32-C6** 与 **ESP32-H4** 默认使用 SSD1680 电子纸、关闭 LED 后端，并将关联信息写入 NVS。**ESP32-H2** 和 **ESP32-H21** 默认使用模拟显示后端。请与 `ble_esl_ap` 配对，并通过 [ESP BLE App](https://github.com/EspressifApps/esp-ble-app) 连接 AP 来调试 Tag。从 [v0.1.0 发布页](https://github.com/EspressifApps/esp-ble-app/releases/tag/v0.1.0)安装 [app-debug.apk](https://github.com/EspressifApps/esp-ble-app/releases/download/v0.1.0/app-debug.apk)，再打开 **ESL → Connect → Scan AP**。

协议栈：iot-solution `esp_ble_eslp_*` + `ble_conn_mgr`。

手机通过 AP 控制此 Tag，不会直接连接 Tag。在 App 主界面选择 **ESL**，连接 `ESP-ESL-AP`，再通过 AP Controller 的 **Image** 页面准备要传输到 Tag 的图像。

连接、控制和图像页面见[上文的 AP 界面截图](#app-界面截图)。

### 环境要求

- ESP-IDF **v6.1 及以上**
- 选用上表中 Tag 支持、且至少有 4 MB Flash 的开发板。在 ESP-IDF v6.1 上选择 ESP32-H21 或 ESP32-H4 时使用 `idf.py --preview`。
- ESP32-H4 和 ESP32-C6 默认需要外接 SSD1680 电子纸（128×296，4736 字节 1bpp 帧）。ESP32-H2 和 ESP32-H21 默认无需外接屏幕。

### 使用方法

```bash
cd examples/bluetooth/ble_profiles/ble_esl/ble_esl_tag
idf.py set-target esp32c6    # 或: idf.py --preview set-target esp32h4
idf.py erase-flash
idf.py build flash monitor
```

`sdkconfig.defaults` 选择广播名 `ESP_ESL_TAG`、4 个图像槽、`MAX_IMAGE_SIZE=4736`、4MB Flash、NimBLE 绑定持久化，以及 `partitions.csv`（`images`，data 子类型 `0x40`，`0x210000` 处 64 KB）。`sdkconfig.defaults.esp32c6` 与 `sdkconfig.defaults.esp32h4` 选择 SSD1680 后端并关闭 LED。ESP32-H2 和 ESP32-H21 的模拟显示后端使用相同的图像槽、对象大小和 `images` 分区。分区表变更后需要先执行 `idf.py erase-flash` 再烧录。NimBLE 连接重试已关闭（`CONFIG_BT_NIMBLE_ENABLE_CONN_REATTEMPT=n`）；断开连接后的重新广播由 `ble_conn_mgr` 负责。

### 低功耗

默认开启 **自动 light sleep**（`CONFIG_PM_ENABLE` + tickless idle + `esp_pm_configure`）和 **BLE 控制器休眠**（`CONFIG_BT_LE_SLEEP_ENABLE`，ESP32-H4 使用 `CONFIG_BT_CTRL_SLEEP_ENABLE`）。默认 CPU 动态调频范围为 ESP32-H2 和 ESP32-H21 **32–96 MHz**、ESP32-H4 **16–32 MHz**、ESP32-C6 **10–80 MHz**。

系统 RTC 慢时钟默认使用**外部 32.768 kHz 晶振**，BLE 控制器的低功耗时钟也使用同一时钟。若板子未装这颗晶振，可在 `menuconfig` 中将系统 RTC 慢时钟设为内部 RC 振荡器，并将 BLE 低功耗时钟设为主晶振。

light sleep 外设掉电默认开启。若休眠后电子纸刷新或串口异常，可关闭 `CONFIG_PM_POWER_DOWN_PERIPHERAL_IN_LIGHT_SLEEP` 进行排查。

### 电子纸默认引脚

| 项目 | ESP32-H4 | ESP32-C6 |
|------|----------|----------|
| 电源 GPIO | 37（高有效） | 8（低有效） |
| DC / RST / CS / BUSY | 1 / 16 / 0 / 17 | 20 / 19 / 21 / 22 |
| MOSI / SCLK | 38 / 39 | 18 / 15 |
| 帧大小 | 128 × 296 / 8 = **4736** 字节，线性 1bpp | 同左 |

电子纸与模拟后端均按屏幕规格向 App 报告 **296×128** 黑白横屏。`CONFIG_BLE_ESL_MAX_IMAGES=4` 与 Flash 的 4 个图像槽对应，可用索引为 0 至 3。

ESP32-C6 和 ESP32-H4 的新配置默认关闭 `CONFIG_BLE_ESL_LED_INFO`。已有 `sdkconfig` 若保留该选项，且 LED 后端为 None，Tag 会上报模拟 RGB LED，并通过日志输出控制结果。关闭该选项即可隐藏 LED 特征。模拟环境温度（属性 `0x004F`）为 25 °C，按 Temperature 8 编码为单字节 `0x32`。
