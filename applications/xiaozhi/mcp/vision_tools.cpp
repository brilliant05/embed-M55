/*
 * Copyright (c) 2006-2026, RT-Thread Development Team
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Change Logs:
 * Date           Author       Notes
 * 2026-05-19     RT-Thread    MCP tools for vision + XiaoZhi voice control
 */

#include "vision_tools.h"
#include "mcp_server.h"

#ifdef BSP_USING_DEEPCRAFT_AI

#include "vision_service.h"
#include <string>
#include <stdio.h>

static std::string vision_build_status_json(void)
{
    vision_status_t st;
    char buf[192];

    vision_service_get_status(&st);
    snprintf(buf, sizeof(buf),
             "{\"camera_enabled\":%s,\"auto_announce\":%s,"
             "\"detection\":\"%s\",\"confidence\":%.2f,\"label\":\"%s\"}",
             st.camera_enabled ? "true" : "false",
             st.auto_announce ? "true" : "false",
             vision_detection_to_string(st.stable_detection),
             (double)st.confidence,
             st.label[0] ? st.label : "");
    return std::string(buf);
}

void AddVisionMcpTools(McpServer &server)
{
    server.AddTool("self.vision.set_camera_enabled",
                   "Open or close the UVC camera and traffic-light AI vision. "
                   "MUST call with enabled=true when user says 打开摄像头/开启摄像头/打开相机/开始识别; "
                   "enabled=false for 关闭摄像头/停止识别. "
                   "Pauses local wake word while camera is on.",
                   PropertyList({Property("enabled", kPropertyTypeBoolean)}),
                   [](const PropertyList &properties) -> ReturnValue
    {
        bool enabled = properties["enabled"].value<bool>();
        int ret;

        if (enabled)
        {
            ret = vision_service_start_camera_sync();
        }
        else
        {
            ret = vision_service_stop_camera_sync();
        }

        if (ret != RT_EOK)
        {
            char err[96];
            snprintf(err, sizeof(err),
                     "{\"ok\":false,\"error\":\"vision_start_stop_failed\",\"code\":%d}",
                     ret);
            return std::string(err);
        }

        return vision_build_status_json();
    });

    server.AddTool("self.vision.get_status",
                   "Get vision pipeline status: camera on/off, auto announce, latest stable detection.",
                   PropertyList(),
                   [](const PropertyList &) -> ReturnValue
    {
        return vision_build_status_json();
    });

    server.AddTool("self.vision.get_latest_detection",
                   "Return latest stable traffic-light detection for user queries "
                   "(red_light, green_light, or none).",
                   PropertyList(),
                   [](const PropertyList &) -> ReturnValue
    {
        vision_status_t st;

        vision_service_get_status(&st);
        if (!st.camera_enabled)
        {
            return std::string("{\"detection\":\"none\",\"reason\":\"camera_off\"}");
        }

        return std::string("{\"detection\":\"") +
               vision_detection_to_string(st.stable_detection) +
               "\",\"confidence\":" + std::to_string(st.confidence) +
               ",\"label\":\"" + (st.label[0] ? st.label : "") + "\"}";
    });

    server.AddTool("self.vision.set_auto_announce",
                   "Enable or disable automatic local audio prompts when red/green light is detected.",
                   PropertyList({Property("enabled", kPropertyTypeBoolean)}),
                   [](const PropertyList &properties) -> ReturnValue
    {
        bool enabled = properties["enabled"].value<bool>();

        vision_service_set_auto_announce(enabled ? RT_TRUE : RT_FALSE);
        return vision_build_status_json();
    });
}

#endif /* BSP_USING_DEEPCRAFT_AI */
