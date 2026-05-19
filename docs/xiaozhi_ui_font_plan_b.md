# 小智 UI 字体精简方案（Plan B）与显示修复说明

> 项目：`Edgi_Talk_M55_XiaoZhi`  
> 日期：2026-05  
> 状态：已在硬件上验证，WiFi 配网文案、状态栏、电量百分比显示正常。

## 1. 背景与目标

M55 固件需控制在官方 **8 MB** `m55_nvm` 分区以内。原实现将完整 TTF 嵌入 `applications/xiaozhi/ui/xiaozhi_font.c`（约 **3.9 MB**），通过 LVGL TinyTTF 运行时 rasterize 显示 UI 文字。

**Plan B 目标：**

- 删除嵌入式 TTF，改用 **子集位图字体**（仅包含固定 UI 文案所需汉字 + ASCII）。
- 保留配网、状态机、电量等 **预设短句** 的屏幕显示。
- 关闭 **云端 TTS 长句字幕** 上屏（语音播报不受影响，仅 LCD 不滚动显示任意长文本）。

预计 Flash 节省约 **3 MB+**（与删除 TTF 及关闭 TinyTTF 相关）。

## 2. 方案概览

| 项目 | 改前 | 改后 |
|------|------|------|
| 字体来源 | `xiaozhi_font.c` + `lv_tiny_ttf_create_data()` | `xiaozhi_ui_font_22/28/36.c` 位图字体 |
| LVGL 配置 | `LV_USE_TINY_TTF 1` | `LV_USE_TINY_TTF 0` |
| 顶部状态栏字号 | TTF 28×scale | `xiaozhi_ui_font_28` |
| 底部输出/配网字号 | TTF 22×scale | `xiaozhi_ui_font_22` |
| ADC 提示字号 | TTF 36×scale | `xiaozhi_ui_font_36` |
| TTS 字幕 | `xiaozhi_ui_chat_output()` 显示 | 仅 `LOG_I`，不上屏 |

## 3. 文件变更清单

### 3.1 删除

| 文件 | 说明 |
|------|------|
| `applications/xiaozhi/ui/xiaozhi_font.c` | 约 3.94 MB 嵌入式 TTF 数据 |

### 3.2 新增

| 文件 | 说明 |
|------|------|
| `applications/xiaozhi/ui/xiaozhi_ui_font.h` | 三档字体声明 |
| `applications/xiaozhi/ui/xiaozhi_ui_font_22.c` | 22px，底部 output / 配网 / 电量 `%` |
| `applications/xiaozhi/ui/xiaozhi_ui_font_28.c` | 28px，顶部 status |
| `applications/xiaozhi/ui/xiaozhi_ui_font_36.c` | 36px，ADC 提示（如「请充电」） |
| `tools/gen_xiaozhi_ui_font.py` | 从 SimHei 生成上述字体的脚本 |
| `tools/check_ui_font_chars.py` | 检查源码字符串是否落在 `UI_SYMBOLS` 子集内 |

字体由 `applications/xiaozhi/ui/SConscript` 中 `Glob('*.c')` 自动参与编译，无需改 SConscript。

### 3.3 修改

| 文件 | 变更要点 |
|------|----------|
| `applications/xiaozhi/ui/xiaozhi_ui.c` | `#include "xiaozhi_ui_font.h"`；`lv_style_set_text_font` 指向三档位图字体；电量标签 `lv_obj_move_foreground` 避免被绿色电量条遮挡 |
| `applications/xiaozhi/xiaozhi.cpp` | `sentence_start` 不再调用 `xiaozhi_ui_chat_output` 显示 TTS 文本 |
| `libraries/Common/board/ports/lvgl/lv_conf.h` | `#define LV_USE_TINY_TTF 0` |

## 4. 字库子集（UI_SYMBOLS）

生成脚本 `tools/gen_xiaozhi_ui_font.py` 中 `UI_SYMBOLS` 覆盖以下场景（合并去重后的汉字 + 符号）：

- **启动 / 配网**：初始化中、连接中、使用手机或电脑连接热点、正在连接已保存的 WiFi、SSID / 密码 / IP 等
- **状态机**：唤醒、聆听中、就绪、休眠中、待命中、说话中、连接失败、等待网络、请重试、请稍后再试、检查网络并重试、充电中等
- **ASCII**：`0x20–0x7E`（含数字、`%`、`:`、`-`、`Retrying` 等）

**新增固定 UI 文案时：**

1. 将新字符串中的**所有汉字**加入 `UI_SYMBOLS`；
2. 运行 `python tools/gen_xiaozhi_ui_font.py` 重新生成三个 `.c`；
3. 可选运行 `python tools/check_ui_font_chars.py <项目根目录>` 做子集校验；
4. 重新编译、烧录 M55。

未纳入子集的字符在屏幕上会显示为 **空方框**（`LV_USE_FONT_PLACEHOLDER`）。

## 5. 仍能 / 不能显示的内容

### 5.1 正常显示（已验证）

- 顶部状态：`连接中`、`聆听中`、`就绪`、`休眠中`、`待命中`、`说话中`、`连接失败`、`等待网络` 等（`xiaozhi_ui_chat_status` → `s_label_status`）
- 底部说明：`正在连接...`、`聆听中...`、`请稍后再试`、`检查网络连接...` 等（`xiaozhi_ui_chat_output` → `s_label_output`）
- WiFi AP 配网三行：SSID / 密码 / IP 及「使用手机或电脑连接热点」
- 电量：`100%` 等（`s_battery_label`）
- 低电量：`请充电`（`xiaozhi_ui_update_adc`）

### 5.2 不再上屏

- 云端 `sentence_start` 下发的 **任意长 TTS 文本**（仅在串口/日志中 `LOG_I("tts:...")`）

## 6. 字体生成命令（重要）

依赖：**Node.js `npx`**、**lv_font_conv**、系统 TTF（默认 `C:\Windows\Fonts\simhei.ttf`，可通过环境变量 `XIAOZHI_UI_FONT_TTF` 覆盖）。

```powershell
cd D:\Users\24551\Desktop\file\rttDemo\Edgi_Talk_M55_XiaoZhi
python tools\gen_xiaozhi_ui_font.py
```

脚本固定使用参数：

```text
lv_font_conv --bpp 4 --format lvgl --no-compress --force-fast-kern-format
             --symbols <UI_SYMBOLS> -r 0x20-0x7E
```

生成后自动：

- 在 `.c` 文件头部注入 `LV_LVGL_H_INCLUDE_SIMPLE`，保证 `#include "lvgl.h"` 与 BSP 一致；
- 检查输出中是否为 **`bitmap_format = 0`**（非压缩位图）。

### 6.1 切勿使用的组合（踩坑记录）

| 错误做法 | 现象 | 原因 |
|----------|------|------|
| 默认 `lv_font_conv`（带 RLE 压缩），且 `LV_USE_FONT_COMPRESSED 0` | 全部文字为 **空方框** | `bitmap_format = 1/2`，LVGL 不解压 |
| 仅把 `bitmap_format` 手工改为 `0`，数据仍为压缩格式 | 文字为 **花屏噪点** | 按未压缩 4bpp 解析压缩数据 |
| 使用 `--no-prefilter` 且未开压缩 | 可能得到 `bitmap_format = 2` | 同上 |

**正确做法：** 生成时加 **`--no-compress`**，使 `bitmap_format = 0` 且 glyph 数据为明文 4bpp；**不要**在压缩数据上改 format 字段。

当前工程 `lv_conf.h`：

```c
#define LV_USE_FONT_COMPRESSED 0
#define LV_FONT_FMT_TXT_LARGE  1
```

若将来希望缩小字体体积，可改为开启 `LV_USE_FONT_COMPRESSED 1` 并保留 `lv_font_conv` 默认压缩输出（**不要**再手工改 `bitmap_format`）。

## 7. UI 代码引用关系

```
xiaozhi.cpp / webnet_wifi.c / adc.c
        │  xiaozhi_ui_chat_status / chat_output / show_ap_config / update_battery
        ▼
xiaozhi_ui.c (UI 线程)
        │  s_label_status  → s_style_24 → xiaozhi_ui_font_28
        │  s_label_output  → s_style_20 → xiaozhi_ui_font_22
        │  s_label_info    → s_style_20 → xiaozhi_ui_font_22
        │  s_battery_label → s_style_20 → xiaozhi_ui_font_22
        │  s_label_adc     → s_style_30 → xiaozhi_ui_font_36
        ▼
LVGL label 绘制（需 bitmap_format=0 的 fmt_txt 字体）
```

电量条：`s_battery_fill` 为绿色矩形，`s_battery_label` 在创建及 `update_battery_display()` 时调用 `lv_obj_move_foreground()`，保证百分比文字绘于电量条之上。

## 8. 编译与烧录

```powershell
Set-Location "D:\Users\24551\Desktop\file\rttDemo\Edgi_Talk_M55_XiaoZhi"
$env:RTT_EXEC_PATH = "D:\RT-ThreadStudio\repo\Extract\ToolChain_Support_Packages\ARM\GNU_Tools_for_ARM_Embedded_Processors\13.3\bin"
& "D:\RT-ThreadStudio\platform\env_released\env-new\.venv\Scripts\scons.exe" -j8
```

产物：`Debug/rtthread.hex`。

多核烧录顺序（必须）：**M33_S → M33_NS → M55**。仅重烧 M55 即可验证 UI 字体；若 CM55 无法启动，先确认 M33 已开启 CM55 并烧录正常。

Plan B 完成后典型 `arm-none-eabi-size`（仅供参考）：

- Flash（text+data）约 **4.5 MB**，低于 8 MB `m55_nvm` 上限。

## 9. 故障排查

| 现象 | 检查项 |
|------|--------|
| 空方框 | 字符串含未收录汉字 → 扩展 `UI_SYMBOLS` 并重新生成字体 |
| 花屏噪点 | `bitmap_format` 与数据格式不一致 → 使用 `--no-compress` 全量重生字体 |
| 电量数字被挡 | 确认 `xiaozhi_ui.c` 中 `lv_obj_move_foreground(s_battery_label)` 存在 |
| 配网正常、状态异常 | 对比 `xiaozhi.cpp` 中 `xiaozhi_ui_chat_status` 字符串是否在子集内 |
| 修改字体后无变化 | 确认已烧录最新 `rtthread.hex`，非旧缓存 |

## 10. 相关文档

- 多核烧录与内存布局：仓库根目录 `CLAUDE.md` / `AGENTS.md`
- M55 NVM 8 MB 恢复（若曾扩展 Flash 分区）：`docs/M55_NVM_8MB_recovery_plan.md`（若存在）

---

**维护提示：** 任何新增面向用户的**固定**中文 UI 文案，都应同步更新 `UI_SYMBOLS` 并执行 `gen_xiaozhi_ui_font.py`，避免上线后方框或花屏。
