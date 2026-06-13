/*
 * Copyright (c) 2006-2026, RT-Thread Development Team
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Change Logs:
 * Date           Author       Notes
 * 2026-05-26     RT-Thread    Device status reporter
 */

#include "device_status_reporter.h"
#include "xiaozhi.h"
#include "adc/adc.h"
#include "webnet/wifi_manager.h"

#include <cJSON.h>
#include <fcntl.h>
#include <lwip/ip_addr.h>
#include <netdev.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <webclient.h>
#include <wlan_mgnt.h>

#ifdef BSP_USING_DEEPCRAFT_AI
#include "vision_service.h"
#endif

#define DBG_TAG "dev.status"
#define DBG_LVL DBG_INFO
#include <rtdbg.h>

#ifndef DEVICE_STATUS_REPORT_URL
#define DEVICE_STATUS_REPORT_URL ""
#endif

#define DEVICE_STATUS_REPORT_INTERVAL_MS 30000
#define DEVICE_STATUS_REPORT_THREAD_STACK 8192
#define DEVICE_STATUS_REPORT_THREAD_PRIO 23
#define DEVICE_STATUS_REPORT_URL_LEN 192
#define DEVICE_STATUS_REPORT_CODE_LEN 64
#define DEVICE_STATUS_CONFIG_FILE "/flash/device_status_config.json"
#define DEVICE_STATUS_CONFIG_BUF_LEN 384

extern xiaozhi_app_t g_app;

static char s_report_url[DEVICE_STATUS_REPORT_URL_LEN] = DEVICE_STATUS_REPORT_URL;
static char s_device_code[DEVICE_STATUS_REPORT_CODE_LEN];
static rt_thread_t s_report_thread = RT_NULL;

static rt_err_t device_status_config_save(void)
{
    cJSON *root;
    char *json;
    int fd;
    int len;
    rt_err_t ret = -RT_ERROR;

    root = cJSON_CreateObject();
    if (root == RT_NULL)
    {
        return -RT_ENOMEM;
    }

    cJSON_AddStringToObject(root, "reportUrl", s_report_url);
    cJSON_AddStringToObject(root, "deviceCode", s_device_code);

    json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (json == RT_NULL)
    {
        return -RT_ENOMEM;
    }

    fd = open(DEVICE_STATUS_CONFIG_FILE, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0)
    {
        LOG_W("open config file failed: %s", DEVICE_STATUS_CONFIG_FILE);
        cJSON_free(json);
        return -RT_ERROR;
    }

    len = rt_strlen(json);
    if (write(fd, json, len) == len)
    {
        ret = RT_EOK;
        LOG_I("config saved: %s", DEVICE_STATUS_CONFIG_FILE);
    }
    else
    {
        LOG_W("write config file failed");
    }

    close(fd);
    cJSON_free(json);
    return ret;
}

static rt_err_t device_status_config_load(void)
{
    char buffer[DEVICE_STATUS_CONFIG_BUF_LEN];
    cJSON *root;
    cJSON *url;
    cJSON *code;
    int fd;
    int len;

    fd = open(DEVICE_STATUS_CONFIG_FILE, O_RDONLY);
    if (fd < 0)
    {
        return -RT_ENOSYS;
    }

    len = read(fd, buffer, sizeof(buffer) - 1);
    close(fd);
    if (len <= 0)
    {
        return -RT_ERROR;
    }
    buffer[len] = '\0';

    root = cJSON_Parse(buffer);
    if (root == RT_NULL)
    {
        return -RT_ERROR;
    }

    url = cJSON_GetObjectItem(root, "reportUrl");
    if ((url != RT_NULL) && cJSON_IsString(url) && (url->valuestring != RT_NULL))
    {
        rt_strncpy(s_report_url, url->valuestring, sizeof(s_report_url) - 1);
        s_report_url[sizeof(s_report_url) - 1] = '\0';
    }

    code = cJSON_GetObjectItem(root, "deviceCode");
    if ((code != RT_NULL) && cJSON_IsString(code) && (code->valuestring != RT_NULL))
    {
        rt_strncpy(s_device_code, code->valuestring, sizeof(s_device_code) - 1);
        s_device_code[sizeof(s_device_code) - 1] = '\0';
    }

    cJSON_Delete(root);
    LOG_I("config loaded: url=%s code=%s",
          s_report_url[0] ? s_report_url : "-",
          s_device_code[0] ? s_device_code : "-");
    return RT_EOK;
}

static const char *device_state_to_string(enum DeviceState state)
{
    switch (state)
    {
    case kDeviceStateStarting:
        return "starting";
    case kDeviceStateWifiConfiguring:
        return "wifi_configuring";
    case kDeviceStateIdle:
        return "idle";
    case kDeviceStateConnecting:
        return "connecting";
    case kDeviceStateListening:
        return "listening";
    case kDeviceStateSpeaking:
        return "speaking";
    case kDeviceStateUpgrading:
        return "upgrading";
    case kDeviceStateActivating:
        return "activating";
    case kDeviceStateFatalError:
        return "fatal_error";
    case kDeviceStateUnknown:
    default:
        return "unknown";
    }
}

static const char *device_status_get_code(void)
{
    if (s_device_code[0] != '\0')
    {
        return s_device_code;
    }

    return get_mac_address();
}

static void device_status_get_ip(char *buffer, rt_size_t buffer_len)
{
    struct netdev *netdev;

    if ((buffer == RT_NULL) || (buffer_len == 0))
    {
        return;
    }

    buffer[0] = '\0';
    netdev = netdev_get_by_name("w0");
    if (netdev == RT_NULL)
    {
        return;
    }

    (void)ipaddr_ntoa_r(&netdev->ip_addr, buffer, buffer_len);
}

static void device_status_add_heap(cJSON *root)
{
    rt_size_t total = 0;
    rt_size_t used = 0;
    rt_size_t max_used = 0;

    rt_memory_info(&total, &used, &max_used);
    cJSON_AddNumberToObject(root, "totalHeap", (double)total);
    cJSON_AddNumberToObject(root, "freeHeap", (double)(total > used ? total - used : 0));
    (void)max_used;
}

static void device_status_add_vision(cJSON *root)
{
#ifdef BSP_USING_DEEPCRAFT_AI
    vision_status_t status;
    float confidence;

    if (vision_service_get_status(&status) != RT_EOK)
    {
        cJSON_AddBoolToObject(root, "cameraEnabled", false);
        cJSON_AddBoolToObject(root, "autoAnnounce", false);
        cJSON_AddStringToObject(root, "visionDetection", "none");
        cJSON_AddNumberToObject(root, "visionConfidence", 0);
        return;
    }

    confidence = status.confidence;
    if (confidence <= 1.0f)
    {
        confidence *= 100.0f;
    }

    cJSON_AddBoolToObject(root, "cameraEnabled", status.camera_enabled ? true : false);
    cJSON_AddBoolToObject(root, "autoAnnounce", status.auto_announce ? true : false);
    cJSON_AddStringToObject(root, "visionDetection", vision_detection_to_string(status.stable_detection));
    cJSON_AddNumberToObject(root, "visionConfidence", confidence);
#else
    cJSON_AddBoolToObject(root, "cameraEnabled", false);
    cJSON_AddBoolToObject(root, "autoAnnounce", false);
    cJSON_AddStringToObject(root, "visionDetection", "none");
    cJSON_AddNumberToObject(root, "visionConfidence", 0);
#endif
}

static char *device_status_build_json(void)
{
    cJSON *root;
    char ip_address[32];
    const char *device_code;
    char *payload;
    int battery_level;
    rt_bool_t wifi_connected;

    root = cJSON_CreateObject();
    if (root == RT_NULL)
    {
        return RT_NULL;
    }

    device_code = device_status_get_code();
    wifi_connected = wifi_manager_is_connected() || rt_wlan_is_connected();
    device_status_get_ip(ip_address, sizeof(ip_address));

    cJSON_AddStringToObject(root, "deviceCode", device_code);
    cJSON_AddStringToObject(root, "onlineStatus", wifi_connected ? "online" : "offline");
    cJSON_AddStringToObject(root, "firmwareVersion", "m55-xiaozhi-vision-0.1");
    cJSON_AddStringToObject(root, "deviceType", "xiaozhi-vision");
    cJSON_AddStringToObject(root, "runtimeState", device_state_to_string(g_app.state));
    cJSON_AddBoolToObject(root, "wifiConnected", wifi_connected ? true : false);
    cJSON_AddBoolToObject(root, "websocketConnected", g_app.ws.is_connected ? true : false);
    cJSON_AddStringToObject(root, "ipAddress", ip_address);
    if (wifi_connected)
    {
        cJSON_AddNumberToObject(root, "signalStrength", rt_wlan_get_rssi());
    }
    battery_level = xiaozhi_adc_get_battery_level();
    if (battery_level >= 0)
    {
        cJSON_AddNumberToObject(root, "batteryLevel", battery_level);
    }
    cJSON_AddNumberToObject(root, "uptimeSeconds", (double)(rt_tick_get() / RT_TICK_PER_SECOND));

    device_status_add_heap(root);
    device_status_add_vision(root);

    payload = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return payload;
}

int device_status_report_now(void)
{
    struct webclient_session *session;
    char *payload;
    int status;

    if (s_report_url[0] == '\0')
    {
        LOG_D("report url is empty");
        return -RT_EEMPTY;
    }

    payload = device_status_build_json();
    if (payload == RT_NULL)
    {
        return -RT_ENOMEM;
    }

    session = webclient_session_create(1024);
    if (session == RT_NULL)
    {
        cJSON_free(payload);
        return -RT_ENOMEM;
    }

    webclient_set_timeout(session, 5000);
    webclient_header_fields_add(session, "Content-Type: application/json\r\n");
    webclient_header_fields_add(session, "Content-Length: %d\r\n", rt_strlen(payload));

    status = webclient_post(session, s_report_url, payload, rt_strlen(payload));
    if (status == 200)
    {
        LOG_D("status reported");
    }
    else
    {
        LOG_W("status report failed, http=%d", status);
    }

    webclient_close(session);
    cJSON_free(payload);
    return (status == 200) ? RT_EOK : -RT_ERROR;
}

void device_status_reporter_set_url(const char *url)
{
    if (url == RT_NULL)
    {
        return;
    }

    rt_strncpy(s_report_url, url, sizeof(s_report_url) - 1);
    s_report_url[sizeof(s_report_url) - 1] = '\0';
    LOG_I("report url: %s", s_report_url);
    (void)device_status_config_save();
}

void device_status_reporter_set_device_code(const char *device_code)
{
    if (device_code == RT_NULL)
    {
        return;
    }

    rt_strncpy(s_device_code, device_code, sizeof(s_device_code) - 1);
    s_device_code[sizeof(s_device_code) - 1] = '\0';
    LOG_I("device code: %s", s_device_code);
    (void)device_status_config_save();
}

const char *device_status_reporter_get_url(void)
{
    return s_report_url;
}

const char *device_status_reporter_get_device_code(void)
{
    return device_status_get_code();
}

int device_status_reporter_build_profile_url(char *buffer, rt_size_t buffer_len)
{
    const char *marker;
    const char *device_code;
    rt_size_t prefix_len;
    int written;

    if ((buffer == RT_NULL) || (buffer_len == 0))
    {
        return -RT_EINVAL;
    }

    buffer[0] = '\0';
    if (s_report_url[0] == '\0')
    {
        return -RT_EEMPTY;
    }

    marker = rt_strstr(s_report_url, "/status/report");
    if (marker == RT_NULL)
    {
        return -RT_ERROR;
    }

    device_code = device_status_get_code();
    prefix_len = (rt_size_t)(marker - s_report_url);
    written = rt_snprintf(buffer, buffer_len, "%.*s/profile?deviceCode=%s",
                          (int)prefix_len,
                          s_report_url,
                          device_code);
    if ((written < 0) || ((rt_size_t)written >= buffer_len))
    {
        buffer[0] = '\0';
        return -RT_ENOMEM;
    }

    return RT_EOK;
}

int device_status_reporter_build_event_url(char *buffer, rt_size_t buffer_len)
{
    const char *marker;
    rt_size_t prefix_len;
    int written;

    if ((buffer == RT_NULL) || (buffer_len == 0))
    {
        return -RT_EINVAL;
    }

    buffer[0] = '\0';
    if (s_report_url[0] == '\0')
    {
        return -RT_EEMPTY;
    }

    marker = rt_strstr(s_report_url, "/status/report");
    if (marker == RT_NULL)
    {
        return -RT_ERROR;
    }

    prefix_len = (rt_size_t)(marker - s_report_url);
    written = rt_snprintf(buffer, buffer_len, "%.*s/event/report",
                          (int)prefix_len,
                          s_report_url);
    if ((written < 0) || ((rt_size_t)written >= buffer_len))
    {
        buffer[0] = '\0';
        return -RT_ENOMEM;
    }

    return RT_EOK;
}

int device_status_reporter_build_notification_url(char *buffer, rt_size_t buffer_len)
{
    const char *marker;
    rt_size_t prefix_len;
    int written;

    if ((buffer == RT_NULL) || (buffer_len == 0))
    {
        return -RT_EINVAL;
    }

    buffer[0] = '\0';
    if (s_report_url[0] == '\0')
    {
        return -RT_EEMPTY;
    }

    marker = rt_strstr(s_report_url, "/device/status/report");
    if (marker == RT_NULL)
    {
        marker = rt_strstr(s_report_url, "/status/report");
    }
    if (marker == RT_NULL)
    {
        return -RT_ERROR;
    }

    prefix_len = (rt_size_t)(marker - s_report_url);
    written = rt_snprintf(buffer, buffer_len, "%.*s/notification/device/send",
                          (int)prefix_len,
                          s_report_url);
    if ((written < 0) || ((rt_size_t)written >= buffer_len))
    {
        buffer[0] = '\0';
        return -RT_ENOMEM;
    }

    return RT_EOK;
}

static int device_status_reporter_build_device_api_url(char *buffer,
                                                       rt_size_t buffer_len,
                                                       const char *device_path,
                                                       const char *legacy_device_path)
{
    const char *marker;
    const char *path;
    rt_size_t prefix_len;
    int written;

    if ((buffer == RT_NULL) || (buffer_len == 0) || (device_path == RT_NULL) ||
        (legacy_device_path == RT_NULL))
    {
        return -RT_EINVAL;
    }

    buffer[0] = '\0';
    if (s_report_url[0] == '\0')
    {
        return -RT_EEMPTY;
    }

    marker = rt_strstr(s_report_url, "/device/status/report");
    path = device_path;
    if (marker == RT_NULL)
    {
        marker = rt_strstr(s_report_url, "/status/report");
        path = legacy_device_path;
    }
    if (marker == RT_NULL)
    {
        return -RT_ERROR;
    }

    prefix_len = (rt_size_t)(marker - s_report_url);
    written = rt_snprintf(buffer, buffer_len, "%.*s%s",
                          (int)prefix_len,
                          s_report_url,
                          path);
    if ((written < 0) || ((rt_size_t)written >= buffer_len))
    {
        buffer[0] = '\0';
        return -RT_ENOMEM;
    }

    return RT_EOK;
}

int device_status_reporter_build_command_poll_url(char *buffer, rt_size_t buffer_len)
{
    char base_url[DEVICE_STATUS_REPORT_URL_LEN];
    const char *device_code;
    int ret;
    int written;

    if ((buffer == RT_NULL) || (buffer_len == 0))
    {
        return -RT_EINVAL;
    }
    buffer[0] = '\0';

    ret = device_status_reporter_build_device_api_url(base_url,
                                                      sizeof(base_url),
                                                      "/device/command/poll",
                                                      "/command/poll");
    if (ret != RT_EOK)
    {
        return ret;
    }

    device_code = device_status_get_code();
    written = rt_snprintf(buffer, buffer_len, "%s?deviceCode=%s", base_url, device_code);
    if ((written < 0) || ((rt_size_t)written >= buffer_len))
    {
        buffer[0] = '\0';
        return -RT_ENOMEM;
    }

    return RT_EOK;
}

int device_status_reporter_build_command_result_url(char *buffer, rt_size_t buffer_len)
{
    return device_status_reporter_build_device_api_url(buffer,
                                                       buffer_len,
                                                       "/device/command/result",
                                                       "/command/result");
}

int device_status_reporter_build_scene_snapshot_url(char *buffer, rt_size_t buffer_len)
{
    return device_status_reporter_build_device_api_url(buffer,
                                                       buffer_len,
                                                       "/device/vision/snapshot",
                                                       "/vision/snapshot");
}

static void device_status_report_thread(void *parameter)
{
    (void)parameter;

    while (1)
    {
        if ((s_report_url[0] != '\0') &&
                (g_app.state != kDeviceStateSpeaking) &&
                (wifi_manager_is_connected() || rt_wlan_is_connected()))
        {
            (void)device_status_report_now();
        }

        rt_thread_mdelay(DEVICE_STATUS_REPORT_INTERVAL_MS);
    }
}

int device_status_reporter_init(void)
{
    if (s_report_thread != RT_NULL)
    {
        return RT_EOK;
    }

    (void)device_status_config_load();

    s_report_thread = rt_thread_create("dev_stat",
                                       device_status_report_thread,
                                       RT_NULL,
                                       DEVICE_STATUS_REPORT_THREAD_STACK,
                                       DEVICE_STATUS_REPORT_THREAD_PRIO,
                                       10);
    if (s_report_thread == RT_NULL)
    {
        return -RT_ENOMEM;
    }

    rt_thread_startup(s_report_thread);
    LOG_I("device status reporter ready");
    return RT_EOK;
}

#ifdef RT_USING_FINSH
#include <finsh.h>

static int device_status_url_cmd(int argc, char **argv)
{
    if (argc < 2)
    {
        rt_kprintf("report url: %s\n", s_report_url[0] ? s_report_url : "-");
        rt_kprintf("usage: device_status_url <http://host:8080/api/device/status/report>\n");
        return 0;
    }

    device_status_reporter_set_url(argv[1]);
    return 0;
}
MSH_CMD_EXPORT_ALIAS(device_status_url_cmd, device_status_url, set device status report url);

static int device_status_code_cmd(int argc, char **argv)
{
    if (argc < 2)
    {
        rt_kprintf("device code: %s\n", device_status_get_code());
        return 0;
    }

    device_status_reporter_set_device_code(argv[1]);
    return 0;
}
MSH_CMD_EXPORT_ALIAS(device_status_code_cmd, device_status_code, set device status code);

static int device_status_report_cmd(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    return device_status_report_now();
}
MSH_CMD_EXPORT_ALIAS(device_status_report_cmd, device_status_report, report device status now);
#endif
