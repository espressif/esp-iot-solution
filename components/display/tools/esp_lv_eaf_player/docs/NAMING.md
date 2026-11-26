# EAF 命名规范 — Revision 2

本规范定义文件格式编号及 C、Python、CLI 和日志中的规范名称。
本修订恢复历史 EAF 的 HEATSHRINK=4、RAW=5，经典 EAF 的新增编码改为 6/7/8。
EAF4 头 byte 53 保持 0/4/5；它与经典 EAF block codec ID 是独立命名空间。

## 1. 命名空间

| 层级 | C 类型 | C 符号前缀 | Python 前缀 | 日志字段 |
| --- | --- | --- | --- | --- |
| Codec 算法类别 | `esp_eaf_codec_id_t` | `ESP_EAF_CODEC_` | `CODEC_` | `codec` |
| EAF4 头编码类别 | `eaf4_codec_t` | `EAF4_CODEC_` | `EAF4_CODEC_` | `eaf4_header_codec` |
| EAF4 帧载荷布局 | `eaf4_frame_mode_t` | `EAF4_FRAME_` | `FRAME_` | `frame_mode` |
| Bounded 块原语 | `eaf_bounded_block_t` | `BOUNDED_BLOCK_` | `BOUNDED_BLOCK_` | `block_mode` |

四个编号空间独立。经典 EAF block 首字节保存 codec ID；EAF4 头字节 53 保存其独立 codec ID；EAF4 索引字节 16
保存 frame mode；Bounded 解压后的块模式表保存 block opcode。不得仅凭一个
未标明命名空间的整数选择算法，不接受其他实验仓库编号映射。

### C 实现与文件命名

- 公共 API 和公共类型保留 `esp_eaf_` 前缀；EAF4 公共接口沿用 `eaf4_`。
- 跨文件内部符号使用 `eaf_`，仅属于 EAF4 的实现使用 `eaf4_`。
  例如 `eaf_lossless_decode`、`eaf4_lossless_decode`、`eaf_codec_ops_t`。
- 文件内 `static` 辅助函数不重复组件前缀，以职责命名。
- 内部文件由目录说明归属，例如 `codec/codec_registry.c`、
  `codec/eaf4/lossless.c`、`port/host/jpeg.c`；公共头文件名称保持不变。
- 内部实现名称不属于码流规范，不为旧内部名称保留别名或映射。

## 2. Codec ID

| ID | C 枚举 | 规范字符串 / 日志名称 | 展示名称 | 公共 CLI |
| ---: | --- | --- | --- | --- |
| `0x00` | `ESP_EAF_CODEC_RLE` | `RLE` | RLE | `—` |
| `0x01` | `ESP_EAF_CODEC_HUFFMAN_RLE` | `HUFFMAN_RLE` | Huffman + RLE | `—` |
| `0x02` | `ESP_EAF_CODEC_JPEG` | `JPEG` | JPEG | `—` |
| `0x03` | `ESP_EAF_CODEC_HUFFMAN` | `HUFFMAN` | Huffman | `—` |
| `0x04` | `ESP_EAF_CODEC_HEATSHRINK` | `HEATSHRINK` | Heatshrink (8/4) | `—` |
| `0x05` | `ESP_EAF_CODEC_RAW` | `RAW` | Raw uncompressed | `—` |
| `0x06` | `ESP_EAF_CODEC_LOSSLESS` | `LOSSLESS` | EAF Lossless | `lossless` |
| `0x07` | `ESP_EAF_CODEC_BOUNDED` | `BOUNDED` | EAF Bounded | `bounded` |
| `0x08` | `ESP_EAF_CODEC_JPEG_DELTA` | `JPEG_DELTA` | EAF JPEG Delta | `jpeg-delta` |

`HUFFMAN_RLE` 表示先解 Huffman、再解 RLE。RLE/Huffman 不限定为调色板数据；
帧色深决定解压后数据的解释方式。`JPEG` 不把关键帧角色写进算法名。
`BOUNDED` 的最大误差由参数控制，默认值 8 不属于模式名称，也不是所有配置的固定阈值。

EAF4 头的 `codec_id` 允许 `EAF4_CODEC_LOSSLESS=4`、`EAF4_CODEC_BOUNDED=5` 或 0（AUTO）。
它不是 `esp_eaf_codec_id_t`；EAF4 帧子模式 0..11 和载荷均保持不变。
这里的 AUTO=0 是容器字段的特殊值，不表示该文件使用 RLE。

## 3. EAF4 Frame Mode

| 值 | C 枚举 | 载荷含义 |
| ---: | --- | --- |
| 0 | `EAF4_FRAME_FULL` | 完整绝对像素帧（仍经 zlib 压缩） |
| 1 | `EAF4_FRAME_XOR_BGRA8888` | 整帧交错 BGRA8888 XOR |
| 2 | `EAF4_FRAME_XOR_PLANAR_BGRA8888` | 整帧 B/G/R/A 分通道 XOR |
| 3 | `EAF4_FRAME_TILE_XOR_PLANAR_BGRA8888` | 4×4 变化块位图 + 分通道 XOR |
| 4 | `EAF4_FRAME_TILE_XOR_PACKED_BGRA8888` | 4×4 变化块位图 + 交错像素 XOR |
| 5 | `EAF4_FRAME_TILE_JOINT_DELTA_BGRA8888` | 4×4 变化块 + 联合小差分、逃逸值 |
| 6 | `EAF4_FRAME_TILE_BOUNDED_BGRA8888` | 4×4 有界误差色胞、跳过块和原始块逃逸 |
| 7 | `EAF4_FRAME_TILE_DELTA_RGB565` | RGB565 颜色 XOR + 可选 A8 加法差分 |
| 8 | `EAF4_FRAME_TILE_JOINT_DELTA_RGB565` | RGB565 联合小差分 + 可选 A8、逃逸值 |
| 9 | `EAF4_FRAME_TILE_BOUNDED_RGB565` | RGB565 有界误差色胞、跳过块和原始块逃逸 |
| 10 | `EAF4_FRAME_HSUB_BGRA8888` | 整帧水平字节算术差分（支持独立关键帧） |
| 11 | `EAF4_FRAME_TILE_SUB_PACKED_BGRA8888` | 4×4 变化块位图 + 交错像素字节算术差分 |

规范字符串是去掉 `EAF4_FRAME_` 后的完整大写名称；Python 符号使用 `FRAME_` 前缀。
所有帧载荷仍有外层 zlib 压缩。`FULL` 是绝对像素帧，不能被理解为未压缩文件。
模式 7/8 的 RGB565 表示颜色布局，是否携带 A8 由 pixel_format 明确决定。
模式 6/9 归属 BOUNDED；其余归属 LOSSLESS，FULL 也允许作为 BOUNDED 独立关键帧。

## 4. Bounded Block Opcode

| 值 | C / Python 符号 | 含义 |
| ---: | --- | --- |
| 0 | `BOUNDED_BLOCK_SKIP` | 保留上一重建块 |
| 1 | `BOUNDED_BLOCK_SOLID` | 整块单色 |
| 2 | `BOUNDED_BLOCK_PALETTE2` | 两色端点 + 1-bit 索引 |
| 3 | `BOUNDED_BLOCK_PALETTE4` | 四色插值 + 2-bit 索引 |
| 4 | `BOUNDED_BLOCK_LITERAL` | 原始块像素；不做块内近似 |

## 5. 像素格式与 CLI

| 规范名称 | CLI `--format` | 字节布局 |
| --- | --- | --- |
| `RGB565` | `rgb565` | 小端 RGB565 颜色平面 |
| `RGB565A8` | `rgb565a8` | RGB565 颜色平面后接完整 A8 平面 |
| `BGRA8888` | `bgra8888` | 交错 B、G、R、A 四字节 |

Alpha 为 straight alpha。RGBA 仅可用于描述实际 RGBA 输入，不作为 BGRA8888 输出别名。
公共输出说明不得用 565/8888 简写替代精确像素格式。

CLI codec 仅接受 `lossless`、`bounded`、`jpeg-delta`。
最大误差选项仅使用 `--max-error`。不保留 `video`、`btc-safe`、`quad-jpeg`、
`--btc-max-error` 或旧像素格式简写作为兼容入口。

| Codec | BGRA8888 | RGB565 | RGB565A8 |
| --- | --- | --- | --- |
| Lossless / EAF4 | 支持 | 支持 | 支持 |
| Bounded / EAF4 | 支持连续 Alpha 的有界误差 | 支持 | 不支持 |
| JPEG Delta / EAF | 不支持 | 支持 | 不支持 |

经典 EAF Lossless 编码入口使用 RGB565A8。

经典 EAF 的旧编号冲突及资源迁移要求见[编码指南](ENCODING.md#classic-eaf-compatibility-correction)。
