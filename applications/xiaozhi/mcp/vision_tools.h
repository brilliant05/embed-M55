/*
 * Copyright (c) 2006-2026, RT-Thread Development Team
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef VISION_TOOLS_H__
#define VISION_TOOLS_H__

class McpServer;

#ifdef BSP_USING_DEEPCRAFT_AI
void AddVisionMcpTools(McpServer &server);
#endif

#endif /* VISION_TOOLS_H__ */
