/*
 * Copyright (c) 2006-2026, RT-Thread Development Team
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Change Logs:
 * Date           Author       Notes
 * 2026-05-19     RT-Thread    Vision + voice interaction service
 */

#ifndef VISION_SERVICE_H__
#define VISION_SERVICE_H__

#include <rtdef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum
{
    VISION_DET_NONE = 0,
    VISION_DET_RED_LIGHT,
    VISION_DET_GREEN_LIGHT,
} vision_detection_t;

typedef struct
{
    rt_bool_t camera_enabled;
    rt_bool_t auto_announce;
    vision_detection_t stable_detection;
    vision_detection_t last_announced;
    float confidence;
    char label[16];
} vision_status_t;

int vision_service_init(void);
int vision_service_start_camera(void);
int vision_service_start_camera_sync(void);
int vision_service_stop_camera(void);
int vision_service_stop_camera_sync(void);
rt_bool_t vision_service_camera_enabled(void);
int vision_service_set_auto_announce(rt_bool_t enabled);
rt_bool_t vision_service_get_auto_announce(void);
int vision_service_get_status(vision_status_t *status);
const char *vision_detection_to_string(vision_detection_t det);
rt_bool_t vision_service_handle_voice_text(const char *text);

/** Auto-close camera after N seconds (30..60). 0 disables the timer. */
int vision_service_set_auto_stop_seconds(rt_uint32_t sec);
rt_uint32_t vision_service_get_auto_stop_seconds(void);

#ifdef __cplusplus
}
#endif

#endif /* VISION_SERVICE_H__ */
