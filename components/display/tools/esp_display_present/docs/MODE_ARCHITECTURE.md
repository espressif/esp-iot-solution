# Present 模式、缓冲策略与输出适配

RGB/MIPI 统一走 scanout，并要求至少两张驱动 framebuffer。非防撕裂 NONE 更新路径及其专用 `lcd_fb_update` 模块已移除；Panel IO 的 NONE 和 TE 继续使用 PARTITION 输入合同。

## 三层各管什么

| 层 | 名称 | 职责 |
|---|---|---|
| 前端输入合同 | PARTITION / FULL / DIRECT | 前端每次交付 tile、完整帧或整帧缓冲内的脏区域 |
| backend 策略 | region / FB / TE | 决定像素如何排队、合成和提交，以及何时归还资源 |
| LCD adapter | lcd_io / lcd_fb_scanout | 调用具体驱动、注册回调，并把驱动完成转换为内部事件 |

PARTITION 输入不等于 region backend：FB PARTIAL 和 TE 同样接收 PARTITION。PARTIAL 也不表示区域被直接发送到屏幕；在 FB backend 中，它先参与完整 candidate framebuffer 的构建。

```mermaid
flowchart LR
    R[region backend: 区域提交] --> S[lcd_io: panel IO 传输]
    S --> G[面板 GRAM]
    F[FB backend: 构帧和轮转] --> O[lcd_fb_scanout: 整帧切换及退休]
    O --> D[RGB / DPI 驱动 framebuffer]
    T[TE backend: 合成及 TE 窗口调度] --> S
```

region 管 tile 租用、传输排队和源回收；lcd_io 的 emit 负责直传判断和有界转换分片，不假设硬件有 GRAM。FB 管完整图像、脏区补全及 framebuffer 轮转。TE 管图像合成、TE 窗口和发送预算；其策略不能简单合并为 region 加一个等待 GPIO。

## 公开模式实际走向

| 面板 | 公开模式 | 输入合同 | backend → adapter | 完整缓冲与显示策略 |
|---|---|---|---|---|
| RGB / DSI | DOUBLE_FULL / TRIPLE_FULL | FULL | FB → lcd_fb_scanout | 2/3张 FB；提交完整新帧并等待扫描交接 |
| RGB / DSI | DOUBLE_DIRECT | DIRECT | FB → lcd_fb_scanout | 2张完整 FB；直接绘制脏区并做必要的图像补全 |
| RGB / DSI | DOUBLE_PARTIAL / TRIPLE_PARTIAL | PARTITION | FB → lcd_fb_scanout | tile 写入 candidate，补全未更新区域，再切换2/3张完整 FB |
| Panel IO | NONE | PARTITION | region → lcd_io | 逐区域传输到面板；不承诺防撕裂 |
| Panel IO + 有效 TE | TE_SYNC | PARTITION | TE → lcd_io | 合成图像并按 TE 时序准入发送；效果取决于面板时序和传输预算 |

RGB / DSI 不支持 TE_SYNC；Panel IO 不支持这些 FB FULL / DIRECT / PARTIAL 模式。AUTO 在公开目标解析中，RGB / DSI 根据实际驱动池优先选 TRIPLE_PARTIAL（三张）或 DOUBLE_PARTIAL（两张），一张明确报不支持；未提供驱动句柄的预算查询默认建议三张，具备有效 TE 配置的 IO 选 TE_SYNC，其他 IO 选 NONE。AUTO 是解析策略，没有第四种 backend。

公开和内部 engine 均拒绝 scanout NONE；GRAM 的 NONE、TE 及其 AUTO 解析保留。创建时核对真实驱动资源，AUTO 不分配额外 FB，也不在运行时轮流测分或切换 backend。

## 两种完成绝不能混用

| adapter | 完成依据 | 可以归还什么 | 不表示什么 |
|---|---|---|---|
| lcd_io | IO color transfer done | 本次传输的源像素 | 面板已经扫描显示完整图像 |
| lcd_fb_scanout | 经验证的 framebuffer 完成协议 | 在 backend 确认交接后退休的旧 FB | 不能用普通源拷贝完成或任意 VSYNC 替代 |

FB PARTIAL 的单 tile、0°/180° 路径在当前执行器明确为 CPU 时直接完成 tile 复制，避免无法形成绘制重叠的任务往返。执行器按运行时选择查询；硬件或未知执行器、90°/270° 转置、双 tile 仍走原复制队列。repair 与 framebuffer 退休协议不变。

FULL 180° 在执行器明确为 CPU 时内联整帧转换：逻辑画布在转换结束前不能用于下一轮绘制，避免没有绘制重叠收益的 worker 交接。其他转换及 repair 的异步策略保留。

FB 路径中 tile 可以在复制完成后归还，但 framebuffer 仍必须留到扫描退休。RGB bounce、S31 请求式切链与 DSI 的具体协议由 scanout 适配器内部解析，用户不选择 `rgb.scanout`；详见 [扫描交接与锁域](../STATE_MACHINE.md)。

## 图像补全记录

跨帧记录按物理图像保存缺失区域，不再常驻八代历史。FULL 与单 C TE 不分配跨帧区域表；多 F / 双 C 的表仅记录应用成功发布的修改，预填和 repair 不重复计入。新候选发布后清空自身缺失表，并给其他图像追加本帧修改；候选取消或失效后，下次复用按未知内容处理。

历史范围允许保守扩大，当前帧 writes / exact / seeded 仍保留精确覆盖保护。区域表溢出时，repair 按完整候选检查并跳过本帧已有效的像素，不可直接覆盖整帧。TE 写票据按配置的在途 D 数量分配；资源预算包含这些动态管理数组，内部覆盖位图仍按原有碎片回退策略延迟分配。

## 命名边界

region 与 FB、TE 的职责保持分离；输出适配器分为 `lcd_io` 和 `lcd_fb_scanout`。

Panel-IO `NONE` 的任务分配见下文“Panel IO NONE 输出收敛”。LCD 适配器的内部命名统一为 `lcd_io` 和 `lcd_fb_scanout`，不改变对外硬件支持范围。

## 平台模块分组与 TE 边界

```text
platform/
├── lcd/
│   ├── present_lcd_io          panel IO 区域传输（目前 SPI/QSPI）
│   ├── present_lcd_fb_scanout  RGB/DPI framebuffer 扫描交接
│   └── present_lcd_rgb_info    RGB 实际配置与能力事实解析
├── te/
│   ├── present_te_sync        GPIO 测量、准入及唤醒协调
│   ├── present_te_timing      发送窗口计算
│   └── present_te_timer       平台定时器及回调生命周期
└── present_os                 通用 OS 抽象
```

TE sync 是同步服务，与两个 LCD 输出适配器不并列。TE backend 使用 lcd_io 输出像素，另用 TE 服务决定发送时机。

te_timing 与 te_timer 保留分离：前者是纯函数，根据周期、扫描时长、传输时长和当前相位计算允许窗口及下一次开放时间，不分配资源、不操作 GPIO 或 OS 定时器；后者封装 IDF esp_timer / Host pthread，负责 deadline、唤醒及带超时的回调退出等待。合并会让纯窗口计算引入平台和生命周期依赖，减少文件数但没有消除重复职责。

te_sync 和 TE backend 均调用这两个模块：前者协调真实 GPIO 测量，后者也可处理直接提供的时序模型。它们不是仅供 te_sync 使用的私有实现。窗口计算和定时器销毁分别验证，保留测试及错误处理边界。

## LVGL 借用缓冲

FULL 零拷贝及 DIRECT（含原生双缓冲及旋转／字节交换的单逻辑画布）先取得租约，再挂载 LVGL 描述符，不再分配全屏占位像素（兼容布局支持原生 B,G,R 的 RGB565 与 RGB888）。LVGL 9.5 及以上版本通过构建时生成的刷新编译单元，在 layout 完成后、脏区合并和 DIRECT 历史像素同步之前准入；仅这些借用缓冲的显示器延后入口像素地址检查，其他显示器保持 LVGL 原有检查及事件顺序。生成器检查源码锚点，遇到不支持的刷新结构时构建失败，不修改 LVGL 原始依赖文件。提交/取消前撤销借用像素地址，保留描述符和 DIRECT 同步历史；错误时暂停刷新。

确认无脏区时直接完成刷新生命周期，不借缓冲、不做历史同步，也不提交帧；同步区域留到下一次实际绘制时处理。有脏区时 FULL 使用阻塞准入，DIRECT 使用非阻塞准入。无可写画布／FB 时暂停显示刷新定时器，保留 invalid areas，以仅在 pending 时启用的 1 ms LVGL 定时器在 owner task 重试；动画及后续失效区域收集继续运行。取得真实 lease 后才执行历史区域求差、像素同步和绘制；旋转或字节交换的单逻辑画布 DIRECT 会在末次 flush 合并重叠脏区并按区域提交后端转换，不额外分配第二张全屏画布。

重试在刷新之外成功时恢复刷新定时器并立即调度待绘制帧；若当前刷新内已成功准入，则本轮继续绘制，不再立即调度下一轮。启用 perf monitor 时恢复正常周期采样，兼容刷新定时器暂停期间的手动 lv_refr_now()。REFR_READY 包含无脏区及准入延期的轮次，不能把其增长当作实际提交吞吐增长。

总准入时限从首次等待开始，后续失效请求不重置；超时进入 sticky fault，晚到的完成事件不能恢复绘图。关闭先暂停/删除重试定时器；旋转先暂停重试，失败时保留原准入时限，成功后取消旧请求。显式 lv_refr_now() 也可能延后，应用仍须在 owner task 持续调用 lv_timer_handler()。内部 poll 不修改公共等待预算，短暂背压不是一次阻塞等待超时；buffer_wait 指标仍统计实际阻塞调用，非空 FPS 的 elapsed 计入所有延后时间。

PARTIAL 的小块回退 tile 保留用于帧中途准入失败；LVGL 的 FLUSH_WAIT_START 回调失败不能中断当前绘图分段，因此不能按 FULL 的方式直接置空该存储。仅非兼容布局（如 stride/对齐不满足 LVGL 约束）会回退到复制路径；运行时旋转在借用范围内按当前角度重查缓冲池并刷新尺寸，关闭先撤销 LVGL 引用再取消租约。

## PPA 请求准入

执行器选择仍先 probe，再执行。P4 SRM 多宏块请求若尾部载荷等于 192-byte FIFO 边界，probe 返回不支持，由既有 CPU fallback 执行；已经交给硬件的任务不做 CPU 重试（在 `131×352` RGB565 修补复制中确认该边界会触发挂起，邻近宽度正常）。宏块高度由当前编译的 P4 版本决定，Host 覆盖 16/32 两种情形；其他目标沿用原准入规则。没有新增配置、后台任务或像素存储。

## Panel IO NONE 输出收敛

D1 为 CALLER（零后台任务），D2 默认为 BACKGROUND/WORKER（一个 backend）。
启用 `CONFIG_ESP_DISPLAY_PRESENT_REGION_INLINE` 后，D2 也由调用任务提交，DMA 完成仍可异步返回。
自动 D2 分配失败降至 D1 时重算任务与预算。
D 的内部／PSRAM 位置仍可独立选择；swap、旋转不创建 pixel 任务。

0°、行连续且实际地址／长度满足 DMA 条件时，直接发送 D，需要时原地 swap16。
其他请求由 lcd_io.emit 读取 D，融合旋转、swap 和源 stride，填入两块有界内部 S。
S 默认每块不超过 16 KiB，按物理整行分片，尾部不补线上数据；首次需要时才分配。
NONE 与 TE 共享 IO_STAGING_SLOT_BYTES 配置，各实例持有自己的缓冲，不分配等容量 X。

REGION 的 acquire/query 不推进发送；后台正常发送仅由 worker 的 service 执行。
D 从提交起保留至整个逻辑 TRANSFER_DONE；READY 被取消可立即释放，已进入驱动的传输必须等真实完成或 quiesce。
调用任务收到 REJECTED 时保留原租约和原像素；后台已接收的 READY 仅在内部 ESP_ERR_NOT_FINISHED（通道背压）时保持 FIFO 排队，等待真实完成唤醒；S 分配失败 ESP_ERR_NO_MEM 和其他预检错误记为失败并安全释放，不自唤醒重试。CALLER 的背压对外仍返回 ESP_ERR_NO_MEM，并保留原租约供显式重试。
PSRAM 整屏 D 使用相同 PARTITION 路径，不能把租用缓冲当作内容持久的 FULL 画布。
