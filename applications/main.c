/*
 * Copyright (c) 2006-2024, RT-Thread Development Team
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Change Logs:
 * Date           Author       Notes
 * 2024-01-01     RT-Thread    First version
 */

#include <rtthread.h>
#include <rtdevice.h>
#include <board.h>
/*****************************************************************************
 * Macro Definitions
 *****************************************************************************/
#define DBG_TAG    "main"
#define DBG_LVL    DBG_INFO
#include <rtdbg.h>

/* LED Pin */
#define LED_PIN_GREEN       GET_PIN(16, 6)

/* UI initialization timeout (ms) */
#define UI_INIT_TIMEOUT_MS  5000

#define M55_BOOT_TRACE_ADDR     ((volatile rt_uint32_t *)0x261FF000UL)
#define M55_BOOT_TRACE_MAGIC    0x4D353542UL

static void m55_boot_trace(rt_uint32_t stage)
{
    M55_BOOT_TRACE_ADDR[0] = M55_BOOT_TRACE_MAGIC;
    M55_BOOT_TRACE_ADDR[1] = stage;
    M55_BOOT_TRACE_ADDR[2]++;
    M55_BOOT_TRACE_ADDR[3] = (rt_uint32_t)__builtin_return_address(0);
}

/*****************************************************************************
 * External Function Declarations
 *****************************************************************************/
extern void xiaozhi_ui_init(void);
extern rt_err_t xiaozhi_ui_wait_ready(rt_int32_t timeout);
extern void wifi_manager_init(void);
extern int device_status_reporter_init(void);
extern int scene_snapshot_client_init(void);
#ifdef BSP_USING_DEEPCRAFT_AI
#include "cy_device_headers_ns.h"
#include "usbh_core.h"
#include "uvc_ai/vision_service.h"
#endif

/*****************************************************************************
 * Main Entry
 *****************************************************************************/

int main(void)
{
    m55_boot_trace(0x40);
    LOG_I("Cortex-M55 started");
#ifdef BSP_USING_XiaoZhi
    /* Initialize UI subsystem */
    xiaozhi_ui_init();

    /* Wait for UI initialization to complete */
    if (xiaozhi_ui_wait_ready(rt_tick_from_millisecond(UI_INIT_TIMEOUT_MS)) != RT_EOK)
    {
        LOG_W("UI initialization timeout");
    }

    /* Initialize WiFi manager */
    wifi_manager_init();
#ifdef BSP_USING_DEEPCRAFT_AI
    if (usbh_initialize(0, USBHS_BASE, RT_NULL) != 0)
    {
        LOG_W("usbh_initialize failed");
    }
    if (vision_service_init() != RT_EOK)
    {
        LOG_W("vision_service_init failed");
    }
#endif
    if (device_status_reporter_init() != RT_EOK)
    {
        LOG_W("device_status_reporter_init failed");
    }
    if (scene_snapshot_client_init() != RT_EOK)
    {
        LOG_W("scene_snapshot_client_init failed");
    }
#endif
    return 0;
}
