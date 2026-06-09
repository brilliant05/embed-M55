/*
 * Copyright (c) 2006-2026, RT-Thread Development Team
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Change Logs:
 * Date           Author       Notes
 * 2026-06-09     RT-Thread    Scene snapshot command client
 */

#ifndef __SCENE_SNAPSHOT_CLIENT_H__
#define __SCENE_SNAPSHOT_CLIENT_H__

#include <rtthread.h>

#ifdef __cplusplus
extern "C" {
#endif

int scene_snapshot_client_init(void);
int scene_snapshot_capture_and_upload(const char *query_text);

#ifdef __cplusplus
}
#endif

#endif /* __SCENE_SNAPSHOT_CLIENT_H__ */
