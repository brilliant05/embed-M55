/*
 * Copyright (c) 2006-2026, RT-Thread Development Team
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Change Logs:
 * Date           Author       Notes
 * 2026-06-02     RT-Thread    Guardian notification service
 */

#ifndef __GUARDIAN_NOTIFICATION_SERVICE_H__
#define __GUARDIAN_NOTIFICATION_SERVICE_H__

#include <rtthread.h>

#ifdef __cplusplus
extern "C" {
#endif

int guardian_notification_send(const char *message, const char *transcript, const char *session_id);
rt_bool_t guardian_notification_handle_voice_text(const char *text, const char *session_id);

#ifdef __cplusplus
}
#endif

#endif /* __GUARDIAN_NOTIFICATION_SERVICE_H__ */
