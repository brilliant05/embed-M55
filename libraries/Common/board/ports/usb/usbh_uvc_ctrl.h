/*
 * Copyright (c) 2006-2026, RT-Thread Development Team
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Change Logs:
 * Date           Author       Notes
 * 2026-05-19     RT-Thread    UVC start/stop API for vision service and MCP
 */

#ifndef USBH_UVC_CTRL_H__
#define USBH_UVC_CTRL_H__

#include <stdint.h>
#include <rtdef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Start UVC host stream and AI overlay pipeline.
 * @param fmt  USBH_VIDEO_FORMAT_UNCOMPRESSED (0) or USBH_VIDEO_FORMAT_MJPEG (1)
 * @param width  Stream width (e.g. 320)
 * @param height Stream height (e.g. 240)
 * @return 0 on success, negative on error
 */
int uvc_app_start(uint8_t fmt, uint16_t width, uint16_t height);

/**
 * @brief Start UVC host stream for frame capture only.
 * @return 0 on success, negative on error
 */
int uvc_app_start_capture_only(uint8_t fmt, uint16_t width, uint16_t height);

/**
 * @brief Stop UVC stream and AI pipeline.
 * @return 0 on success
 */
int uvc_app_stop(void);

/**
 * @brief Query whether UVC consumer threads are active.
 */
rt_bool_t uvc_app_is_running(void);

/**
 * @brief Query whether the active UVC stream is only capturing one frame.
 */
rt_bool_t uvc_app_is_capture_only(void);

/**
 * @brief Capture the next YUYV frame from the active stream.
 * @return 0 on success, negative on error
 */
int uvc_app_capture_yuyv(uint8_t *buffer,
                         rt_size_t buffer_len,
                         rt_size_t *captured_len,
                         uint16_t *width,
                         uint16_t *height,
                         rt_int32_t timeout_ms);

/**
 * @brief Reset per-session UVC display flags (clear letterbox / LVGL overlap).
 */
void uvc_display_session_begin(void);

#ifdef __cplusplus
}
#endif

#endif /* USBH_UVC_CTRL_H__ */
