# Edgi_Talk_M55_XiaoZhi — Blind Assistance M55 Application

[**中文**](./README_zh.md) | **English**

CM55 firmware for the **Blind Assistance System** on **Edgi-Talk (PSoC Edge E84)**. It runs **XiaoZhi voice** (WebSocket/Opus), **DeepCraft traffic-light vision**, **SOS**, **status/scene snapshot HTTP reporting**, and **LVGL UI**. Wake-word detection lives on [`Edgi_Talk_M33_Audio`](../Edgi_Talk_M33_Audio/) and reaches M55 via **IPC** .

```
M33 XZ_IPC_WAKE ──► XiaoZhi WebSocket/Opus ──► XiaoZhi cloud
                         │
                    MCP Gateway (local PC) ──► Backend REST
                         │
                    WiFi HTTP ──► status / events / snapshots
                         │
                    Vue caregiver UI ◄── WebSocket
```

---

## System Role

| Project | Core | Role |
|---------|------|------|
| [`Edgi_Talk_M33_Audio`](../Edgi_Talk_M33_Audio/) | CM33 | Edge Impulse wake + IPC |
| **This repo** | CM55 | Voice app, vision, SOS, reporting, LVGL |
| [`Blind_Assistance_MCP_Gateway`](../Blind_Assistance_MCP_Gateway/) | Local PC | XiaoZhi MCP → backend APIs |
| [`Blind_Assistance_System_Backend`](../Blind_Assistance_System_Backend/) | Cloud | Spring Boot + MySQL + WebSocket |
| [`Blind_Assistance_System_Fornt`](../Blind_Assistance_System_Fornt/) | Browser | Vue 3 caregiver UI |

---

## Features

### Voice (XiaoZhi cloud)

| Feature | Key files | Notes |
|---------|-----------|-------|
| WebSocket + Opus | `xiaozhi/xiaozhi.cpp`, `xiaozhi_audio.cpp` | `api.tenclass.net`, `/xiaozhi/v1/` |
| State machine | `xiaozhi.h` | Idle / Connecting / Listening / Speaking / … |
| M33 wake | `xiaozhi_m33_wake_ipc.cpp` | `XZ_IPC_WAKE` → `xz_wakeword_detected_callback()` |
| On-device MCP | `mcp/mcp_server.cpp`, `mcp/vision_tools.cpp` | Volume, emoji, LED, camera tools |
| Cloud MCP | Via XiaoZhi → MCP Gateway | SOS, notifications, environment ( **primary business path** ) |

STT text in `xiaozhi.cpp` is **log-only** today — no local guardian/vision/sos voice handlers.

### Vision (two distinct tasks)

| Task | Implementation | Notes |
|------|----------------|-------|
| **Local traffic lights** | `uvc_ai/vision_service.c` + DeepCraft | YUYV 320×240 → RGB 320×320; offline wav announce |
| **Open-scene description** | `scene_snapshot_client.cpp` + backend Qwen-VL | Upload JPEG → cloud analysis → frontend/MCP |

### HTTP to backend

| Module | Interval / trigger | API |
|--------|-------------------|-----|
| Status reporter | 30 s | `POST /device/status/report` |
| Command poll | 5 s | `GET /device/command/poll` |
| SOS | Long-press button | `POST /device/event/report` |
| Caregiver notify | MCP / MSH test | `POST /notification/device/send` |

Config file: `/flash/device_status_config.json` (`reportUrl`, `deviceCode`).

### Other

| Feature | Notes |
|---------|-------|
| WiFi provisioning | AP mode, web UI at `192.168.169.1` |
| LVGL UI | Status, TTS, 3D emoji, provisioning, camera preview, SOS overlay |
| Button SW2 | Short: voice/reconnect; double: UVC vision; long: SOS |

---

## Boot Sequence (`applications/main.c`)

1. `xiaozhi_ui_init()` / `xiaozhi_ui_wait_ready()`
2. `wifi_manager_init()`
3. After STA up: `ws_xiaozhi_init()`
4. `usbh_initialize()` + `vision_service_init()`
5. `device_status_reporter_init()`
6. `scene_snapshot_client_init()`

---

## Build & Flash

### Requirements

- RT-Thread Studio **2.2.9+**
- `arm-none-eabi-gcc` (GNU Arm 13.x recommended)

### Build

```powershell
cd Edgi_Talk_M55_XiaoZhi
$env:RTT_EXEC_PATH = "<GNU-Arm-toolchain-bin>"
scons -j8
```

Optional: run `python build_libs.py` after a full build to cache `libopus.a` / `libedge_impulse.a`.

### Flash order (mandatory)

```
CM33 Secure → CM33 Non-Secure (M33_Audio) → CM55 (this project)
```

M33 must enable **CM55 Core** and **BSP_USING_IPC**. See [`Edgi_Talk_M33_Audio/README.md`](../Edgi_Talk_M33_Audio/README.md).

---

## First-Time Setup

### 1. WHD WiFi blobs (required once)

```text
whd_res_download whd_firmware
whd_res_download whd_clm
whd_res_download whd_nvram
```

YMODEM upload files from `resources/`. Reflash app firmware does **not** refresh these partitions.

![wifi](figures/wifi.gif)

### 2. AP provisioning

Connect to device AP → browse **192.168.169.1** → join 2.4 GHz WiFi → wait for **Standby** on screen.

### 3. XiaoZhi account

Bind at [xiaozhi.me](https://xiaozhi.me/); press **SW2** to show verification code.

### 4. Wake sources

- **Voice**: say wake phrase (M33 Edge Impulse, ≥80% confidence)
- **Button**: short-press SW2 (`GET_PIN(8,3)`)

### 5. Backend (optional)

Write `/flash/device_status_config.json` before status reporting and scene snapshots work with the caregiver stack.

---

## Button & Vision

| Gesture | Action |
|---------|--------|
| Short SW2 | Voice session / reconnect; cancel SOS if active |
| Double SW2 | Toggle UVC traffic-light vision |
| Long ~2 s | SOS → critical event to backend |

Vision constants: conf **≥ 0.60**, **3** stable frames, UVC **320×240**, model **320×320** RGB.

---

## Common MSH Commands

`device_status_url` · `device_status_code` · `device_status_report` · `vision_start/stop/status` · `usbh_uvc_start/stop` · `scene_snapshot_now` · `sos_*` · `guardian_send` · `m33_wake_resume_cmd`

---

## On-Device MCP Tools

`self.audio_speaker.*` · `self.screen.*` · `self.led.set` · `self.vision.*` — see `applications/xiaozhi/mcp/`.

Voice-driven SOS / notifications / environment use **MCP Gateway**, not local STT keyword routing.

---

## Key Directories

| Path | Purpose |
|------|---------|
| `applications/xiaozhi/` | Voice stack, UI, WiFi, SOS, reporters |
| `applications/uvc_ai/` | Vision service |
| `libraries/Common/deepcraft_ai/` | DeepCraft `IMAI_*` model |
| `libraries/Common/board/ports/usb/` | CherryUSB UVC host |

Model classes: `red_light`, `green_light` only.

---



## License

RT-Thread: Apache-2.0. Third-party packages under their own licenses.
