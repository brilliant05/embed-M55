/*
 * Copyright (c) 2006-2026, RT-Thread Development Team
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Change Logs:
 * Date           Author       Notes
 * 2026-05-26     RT-Thread    Device status reporter
 */

#ifndef __DEVICE_STATUS_REPORTER_H__
#define __DEVICE_STATUS_REPORTER_H__

#include <rtthread.h>

#ifdef __cplusplus
extern "C" {
#endif

int device_status_reporter_init(void);
int device_status_report_now(void);
void device_status_reporter_set_url(const char *url);
void device_status_reporter_set_device_code(const char *device_code);
const char *device_status_reporter_get_url(void);
const char *device_status_reporter_get_device_code(void);
int device_status_reporter_build_profile_url(char *buffer, rt_size_t buffer_len);
int device_status_reporter_build_event_url(char *buffer, rt_size_t buffer_len);
int device_status_reporter_build_notification_url(char *buffer, rt_size_t buffer_len);
int device_status_reporter_build_command_poll_url(char *buffer, rt_size_t buffer_len);
int device_status_reporter_build_command_result_url(char *buffer, rt_size_t buffer_len);
int device_status_reporter_build_scene_snapshot_url(char *buffer, rt_size_t buffer_len);

#ifdef __cplusplus
}
#endif

#endif /* __DEVICE_STATUS_REPORTER_H__ */
