# XiaoZhi 工程 UVC + LVGL + DeepCraft AI 集成说明

本文记录在小智（`Edgi_Talk_M55_XiaoZhi`）工程中，将 CherryUSB UVC、LVGL 界面与 DeepCraft / `IMAI` 视觉推理对齐的要点，便于后续换模型或排查显示问题。

## 1. 多核烧录与运行前提

- 烧录顺序：**M33 Secure → M33 Non-Secure → M55**（详见仓库 `AGENTS.md` / `CLAUDE.md`）。
- M55 上跑 UVC/AI 前，需保证 M33 侧已按 BSP 配置 **拉起 CM55** 等前提（与纯 DEEPCRAFT 工程相同）。

## 2. UVC 与 LVGL 共用帧缓冲

### 2.1 扫出面（scanout）

- `lv_port_disp.c` 在 `disp_flush` 中记录 **`s_lv_port_last_scanout_fb`**（当前送给面板的 `disp_buf1` / `disp_buf2` 之一）。
- `usbh_uvc_display.c` 通过 **`lv_port_disp_get_scanout_fb()`** 获取与 LVGL 一致的 RGB565 缓冲，避免 UVC 画到与面板无关的 `graphics_buffer`。
- GFXSS 上下文与 **`drv_lcd_get_gfx_context()`** 对齐，保证 `Cy_GFXSS_*` 与 LCD 驱动一致。

### 2.2 UVC 运行期间暂停 LVGL 定时器

- 仅暂停 `lv_display_get_refr_timer()` **不够**：`lv_virtual3d` 等仍有独立 LVGL 定时器会触发 VG-Lite 重绘，覆盖 UVC 写入的像素。
- 在 `usbh_uvc_app.c` 中，UVC **start** 时调用 **`lv_timer_enable(false)`**，**stop / 断连 / 建线程失败** 时 **`lv_timer_enable(true)`** 恢复。
- LVGL 9 中 **`lv_task_handler()` 即 `lv_timer_handler()`**，上述开关对 UI 线程有效。

### 2.3 首帧清屏（消除小智 UI 残影）

- XiaoZhi + LVGL 路径下，原先若不清 **整块 scanout**，letterbox 区域会残留暂停前的 LVGL 像素。
- 在 `usbh_uvc_display.c` 的 **`uvc_display_sync_background`** 中，首次绘制前对 **`lcd_fb` 全屏 `memset` + `uvc_display_flush`**，再开始送 YUV 图像带。

## 3. DeepCraft AI（`uvc_ai`）与生成模型

### 3.1 与 BSP / DEEPCRAFT 例程对齐

- **`IMAI_compute(const uint8_t *datain, float *dataout)`**：输入为 **`uint8_t[320,320,3]`**（YUYV 经 `uvc_ai_yuyv_to_rgb888_320x320_u8` 填上 240 行 + 底部 letterbox）。
- 输出形状、类别数、最大检测数以 **`IMAI_api()`** 元数据为准解析，**不再**手写 6300×7 的 float YOLO 解码（与旧 float 入口模型脱钩）。
- **`uvc_ai_sync_model_blob_from_flash`**：在 runtime 与 load 镜像不一致时从 Flash 拷入；**不再**写死 TLV 魔数，避免换 `model.c` 后误判。

### 3.2 `uvc_ai.h` 与当前模型一致

以仓库内 **`model.c` 中 `IMAI_api` 的 labels** 为准维护：

- **`UVC_AI_NUM_CLASSES`**：类别维数 = 标签中 **`x,y,width,height` 之后** 的个数（当前红绿灯模型为 **2**：`red_light`、`green_light`）。
- **`UVC_AI_MAX_CLASS_LEN`**：需 **≥ 最长类名字符串 + 1**（例如 `green_light`）。
- **`UVC_AI_MAX_PREDICTIONS`**：与 `dataout` 的 **max_detections**（`shape[0].size`）一致。

换模型（如 BSP 石头剪刀布）后，应重新核对上述宏与 **`uvc_ai_app.c` 中 `g_uvc_ai_class_colors` 元素个数**。

### 3.3 推理频率

- 与官方例程相同：`uvc_ai_app.c` 使用 **`UVC_AI_FRAMES_TO_SKIP`**（默认 4），**并非每帧都调用 `IMAI_compute`**；异步 worker 忙时还会额外跳过提交。

## 4. 性能与模型差异

- **`model.h` 中 Memory（Buffers / State / Readonly）** 仅表示 **资源档位接近**，**不**代表 NPU 耗时相同。
- 实测 **`npu xxx ms`** 由 **嵌入的 TFLite / imunit 整图结构** 决定；换 `mtb_init` 的 `model_size` 与名称即换图，延迟可差一个数量级。
- 减轻卡顿可从：**加大 `UVC_AI_FRAMES_TO_SKIP`、换更小模型、显示与推理解耦** 等方面着手（见对话结论）。

## 5. 涉及的主要文件

| 路径 | 说明 |
|------|------|
| `libraries/Common/board/ports/lvgl/lv_port_disp.c` | scanout 记录、GFX 上下文 |
| `libraries/Common/board/ports/lvgl/lv_port_disp.h` | 声明整理（如去除未定义 `flush_sem`） |
| `libraries/HAL_Drivers/drv_lcd.c` | `drv_lcd_get_gfx_context()` |
| `libraries/Common/board/ports/usb/usbh_uvc_display.c` | LVGL scanout、首帧清屏、GFX 上下文 |
| `libraries/Common/board/ports/usb/usbh_uvc_app.c` | `lv_timer_enable` 与 UVC 启停 |
| `libraries/Common/deepcraft_ai/src/uvc_ai.c` | uint8 输入、`IMAI_api` 解析、blob 同步 |
| `libraries/Common/deepcraft_ai/include/uvc_ai.h` | 类数、缓冲长度等与模型一致 |
| `applications/uvc_ai/uvc_ai_app.c` | 叠加绘制、类别颜色表 |
| `libraries/Common/deepcraft_ai/model/model.{c,h}` | **由工具链生成**，替换模型时整体替换并全量重编 |

## 6. 编译

在工程目录执行（工具链路径按本机 `RTT_EXEC_PATH` 配置）：

```bash
scons -j8
```

---

*文档随代码演进更新；`docs/` 目录在 `.gitignore` 中忽略，本说明置于工程根目录以便纳入版本库。*
