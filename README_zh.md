# Edgi_Talk_M55_XiaoZhi — 盲人辅助系统 M55 主控

**中文** | [**English**](./README.md)

CM55 应用固件：在 **Edgi-Talk (PSoC Edge E84)** 上运行 **小智语音**、**DeepCraft 红绿灯识别**、**SOS**、**设备状态/场景抓拍上报**，并通过 **HTTP** 对接 [`Blind_Assistance_System_Backend`](../Blind_Assistance_System_Backend/)。唤醒词由 [`Edgi_Talk_M33_Audio`](../Edgi_Talk_M33_Audio/) 经 **IPC** 触发。

```
M33 XZ_IPC_WAKE ──► 小智 WebSocket/Opus ──► 小智云
                         │
                    MCP Gateway（本地 PC）──► 后端 REST
                         │
                    WiFi HTTP ──► 状态 / 事件 / 场景抓拍
                         │
                    Vue 看护前端 ◄── WebSocket


---

## 在系统中的位置

| 工程 | 核心 | 职责 |
|------|------|------|
| [`Edgi_Talk_M33_Audio`](../Edgi_Talk_M33_Audio/) | CM33 | Edge Impulse 唤醒 + IPC |
| **本工程** | CM55 | 语音主控、视觉、SOS、上报、LVGL |
| [`Blind_Assistance_MCP_Gateway`](../Blind_Assistance_MCP_Gateway/) | 本地 PC | 小智 MCP → 后端（通知/SOS/环境识别） |
| [`Blind_Assistance_System_Backend`](../Blind_Assistance_System_Backend/) | 云端 | Spring Boot + MySQL + WebSocket |
| [`Blind_Assistance_System_Fornt`](../Blind_Assistance_System_Fornt/) | 浏览器 | Vue 3 看护端 |

---

## 主要能力

### 语音（小智云）

| 能力 | 关键文件 | 说明 |
|------|----------|------|
| WebSocket + Opus | `applications/xiaozhi/xiaozhi.cpp`, `xiaozhi_audio.cpp` | `api.tenclass.net`，path `/xiaozhi/v1/` |
| 状态机 | `xiaozhi.h` | Idle / Connecting / Listening / Speaking / WifiConfiguring 等 |
| M33 唤醒 | `xiaozhi_m33_wake_ipc.cpp` | 收 `XZ_IPC_WAKE` → `xz_wakeword_detected_callback()` |
| 设备端 MCP | `mcp/mcp_server.cpp`, `mcp/vision_tools.cpp` | 音量、表情、LED、摄像头开关等 |
| 云端 MCP | 经小智云 → MCP Gateway | SOS、看护通知、环境识别（**主业务路径**） |

**说明**：`xiaozhi.cpp` 中 STT 文本当前 **仅 `LOG_I` 打印**，不调用本地 guardian/vision/sos 语音 handler。

### 视觉（两类任务，报告须区分）

| 类型 | 实现 | 说明 |
|------|------|------|
| **红绿灯本地识别** | `uvc_ai/vision_service.c` + DeepCraft | UVC YUYV 320×240 → RGB 320×320；`red_light` / `green_light`；离线 wav 播报 |
| **开放环境描述** | `scene_snapshot_client.cpp` + 后端 Qwen-VL | 抓拍上传 → 云端分析 → 前端/MCP 读取 |

### 设备侧 HTTP 上报

| 模块 | 周期/触发 | 接口 |
|------|-----------|------|
| 状态上报 | 30 s | `POST /device/status/report` |
| 命令轮询 | 5 s | `GET /device/command/poll`（场景抓拍） |
| SOS | 长按按键 | `POST /device/event/report` |
| 看护通知 | MCP / MSH 联调 | `POST /notification/device/send` |

配置：`/flash/device_status_config.json`（`reportUrl`、`deviceCode`）。

### 其它

| 能力 | 说明 |
|------|------|
| WiFi 配网 | AP `192.168.169.1`，凭据 `/flash/wifi_config.json` |
| LVGL UI | 状态、TTS、3D 表情、配网、摄像头预览、SOS 覆盖层 |
| 按键 SW2 | 短按：语音/重连；双击：UVC 红绿灯；长按：SOS |

---

## 启动顺序（`applications/main.c`）

1. `xiaozhi_ui_init()` / `xiaozhi_ui_wait_ready()`
2. `wifi_manager_init()`（无配置则 AP 配网）
3. WiFi STA 成功后 `ws_xiaozhi_init()`
4. `[DEEPCRAFT]` `usbh_initialize()` + `vision_service_init()`
5. `device_status_reporter_init()`
6. `scene_snapshot_client_init()`

---

## 编译与烧录

### 环境

- RT-Thread Studio **2.2.9+**
- `arm-none-eabi-gcc`（推荐 GNU Arm 13.x）

### 编译

```powershell
cd Edgi_Talk_M55_XiaoZhi
$env:RTT_EXEC_PATH = "<GNU-Arm-toolchain-bin>"
scons -j8
```

### 烧录顺序（必须）

```
CM33 Secure → CM33 Non-Secure（M33_Audio）→ CM55（本工程）
```

M33 须开启 **Enable CM55 Core** 与 **BSP_USING_IPC**。详见 [`Edgi_Talk_M33_Audio/README_zh.md`](../Edgi_Talk_M33_Audio/README_zh.md)。

---

## 首次使用

### 1. WHD 资源（WiFi 首次必做）

WHD 从 FAL 读取 `whd_firmware`、`whd_clm`、`whd_nvram`。重烧应用固件**不会**更新它们。

```text
whd_res_download whd_firmware
whd_res_download whd_clm
whd_res_download whd_nvram
```

YMODEM 上传 `resources/` 下对应文件。三者成功后重启。

![wifi](figures/wifi.gif)

### 2. AP 配网

1. 上电进入 AP，连接热点（密码见屏幕）
2. 浏览器打开 **192.168.169.1** 配网
3. 屏幕显示 **待命中** 后可对话

![配网](figures/4.png)

### 3. 小智账号绑定

首次使用访问 [小智官网](https://xiaozhi.me/) 绑定设备；按 **SW2** 显示验证码。

![绑定](figures/2.png)

### 4. 唤醒方式

- **语音唤醒**：对设备说「小睿/小智」（M33 Edge Impulse，≥80%）
- **按键**：短按 SW2 进入聆听（`GET_PIN(8,3)`）

### 5. 后端联调（可选）

写入 `/flash/device_status_config.json` 后，设备才会周期上报并响应场景抓拍命令。前端与 MCP 见后端 README。

---

## 按键与视觉

| 手势 | 行为 |
|------|------|
| 短按 SW2 | 语音交互 / 重连；SOS 激活时取消 SOS |
| 双击 SW2 | 开关 UVC 红绿灯识别 |
| 长按 ~2s | `sos_service_trigger` → 高危事件上报 |

视觉参数（源码常量）：

- 输入：YUYV **320×240**
- 模型输入：RGB **320×320**（底部 80 行补零）
- 置信度 **≥ 0.60**，连续 **3** 帧稳定后播报
- 摄像头默认可 **45 s** 自动停（30–60 s 可配）

---

## 常用 MSH 命令

| 命令 | 说明 |
|------|------|
| `device_status_url` / `device_status_code` | 配置上报地址与设备编码 |
| `device_status_report` | 立即上报一次 |
| `vision_start` / `vision_stop` / `vision_status` | 红绿灯识别 |
| `usbh_uvc_start 0 320 240` / `usbh_uvc_stop` | UVC 底层控制 |
| `scene_snapshot_now [query]` | 手动场景抓拍上传 |
| `sos_trigger` / `sos_cancel` / `sos_status` | SOS 联调 |
| `guardian_send` | HTTP 看护通知（联调，非语音主路径） |
| `m33_wake_resume_cmd` | 通知 M33 恢复唤醒监听 |

---

## 设备端 MCP 工具（给小智云）

| 工具 | 模块 |
|------|------|
| `self.audio_speaker.set_volume` / `.get_volume` | `mcp/mcp_server.cpp` |
| `self.screen.set_emoji` / `.set_brightness` | 同上 |
| `self.led.set` | 同上 |
| `self.vision.set_camera_enabled` 等 | `mcp/vision_tools.cpp` |

语音触发的 SOS / 看护通知 / 环境识别走 **MCP Gateway**，不是设备本地 STT 关键词。

---

## 关键目录

| 路径 | 说明 |
|------|------|
| `applications/xiaozhi/` | 小智状态机、音频、UI、WiFi、SOS、上报 |
| `applications/uvc_ai/` | 视觉服务与防抖播报 |
| `libraries/Common/deepcraft_ai/` | DeepCraft 模型 `IMAI_*` |
| `libraries/Common/board/ports/usb/` | CherryUSB UVC Host |
| `packages/` | opus、mbedTLS、webclient 等 |

DeepCraft 模型：ImagiNet Compiler 5.10，输入 `uint8_t[320,320,3]`，类别 `red_light` / `green_light`。

---

## 硬件与配置

- 开发板：**KIT_PSE84_EVAL_EPC2**
- 调试串口：**uart2** 115200
- 用户键：**SW2** `P8_3`；LED：**USER_LED3** 蓝
- 图形/引脚：`tools/device-configurator/device-configurator.exe`

---


## 许可证

RT-Thread 组件：Apache-2.0。第三方包（Opus、mbedTLS 等）遵循各自许可。
