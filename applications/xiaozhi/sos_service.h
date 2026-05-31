/*
 * Copyright (c) 2006-2026, RT-Thread Development Team
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Change Logs:
 * Date           Author       Notes
 * 2026-05-26     RT-Thread    Local SOS service
 */

#ifndef __SOS_SERVICE_H__
#define __SOS_SERVICE_H__

#include <rtthread.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum
{
    SOS_TRIGGER_BUTTON_LONG_PRESS = 0,
    SOS_TRIGGER_VOICE_COMMAND,
    SOS_TRIGGER_MSH,
} sos_trigger_t;

int sos_service_init(void);
int sos_service_trigger(sos_trigger_t trigger);
int sos_service_cancel(void);
rt_bool_t sos_service_is_active(void);
rt_bool_t sos_service_handle_voice_text(const char *text);
void sos_service_set_profile(const char *name, const char *phone);
void sos_service_get_profile(char *name, rt_size_t name_len, char *phone, rt_size_t phone_len);
int sos_service_fetch_profile(void);

#ifdef __cplusplus
}
#endif

#endif /* __SOS_SERVICE_H__ */
