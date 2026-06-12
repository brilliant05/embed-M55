/*
 * Copyright (c) 2006-2026, RT-Thread Development Team
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Change Logs:
 * Date           Author       Notes
 * 2026-05-26     RT-Thread    Local SOS service
 */

#include "sos_service.h"
#include "device_status_reporter.h"
#include "xiaozhi.h"
#include "webnet/wifi_manager.h"
#include "ui/xiaozhi_ui.h"

#include <cJSON.h>
#include <string.h>
#include <webclient.h>
#include <wlan_mgnt.h>
#include <wavplayer.h>

#ifdef BSP_USING_DEEPCRAFT_AI
#include "vision_service.h"
#endif

#define DBG_TAG "sos"
#define DBG_LVL DBG_INFO
#include <rtdbg.h>

#define SOS_NAME_LEN        32
#define SOS_PHONE_LEN       24
#define SOS_ALERT_REPEAT    3
#define SOS_PROFILE_URL_LEN 224
#define SOS_EVENT_URL_LEN   224
#define SOS_PROFILE_THREAD_STACK 4096
#define SOS_PROFILE_THREAD_PRIO 24
#define SOS_EVENT_THREAD_STACK 4096
#define SOS_EVENT_THREAD_PRIO 24
#define SOS_EVENT_REPORT_COOLDOWN_MS 30000
#define SOS_PROFILE_RETRY_INTERVAL_MS 30000
#define SOS_PROFILE_FETCH_INTERVAL_MS 300000

extern xiaozhi_app_t g_app;

static rt_mutex_t s_sos_lock = RT_NULL;
static rt_bool_t s_sos_active = RT_FALSE;
static char s_sos_name[SOS_NAME_LEN] = "未配置";
static char s_sos_phone[SOS_PHONE_LEN] = "未配置";
static rt_thread_t s_profile_thread = RT_NULL;
static rt_tick_t s_last_event_report_tick = 0;

typedef struct
{
    sos_trigger_t trigger;
    char name[SOS_NAME_LEN];
    char phone[SOS_PHONE_LEN];
} sos_event_report_t;

static const char *sos_trigger_to_string(sos_trigger_t trigger)
{
    switch (trigger)
    {
    case SOS_TRIGGER_BUTTON_LONG_PRESS:
        return "button_long_press";
    case SOS_TRIGGER_VOICE_COMMAND:
        return "voice_command";
    case SOS_TRIGGER_MSH:
        return "msh";
    default:
        return "unknown";
    }
}

static rt_bool_t sos_text_has_any(const char *text, const char *const *keys, rt_size_t count)
{
    rt_size_t i;

    if (text == RT_NULL)
    {
        return RT_FALSE;
    }

    for (i = 0; i < count; i++)
    {
        if ((keys[i] != RT_NULL) && (rt_strstr(text, keys[i]) != RT_NULL))
        {
            return RT_TRUE;
        }
    }

    return RT_FALSE;
}

static rt_bool_t sos_is_printable_ascii(const char *text)
{
    const unsigned char *ptr = (const unsigned char *)text;

    if ((text == RT_NULL) || (text[0] == '\0'))
    {
        return RT_FALSE;
    }

    while (*ptr != '\0')
    {
        if ((*ptr < 0x20) || (*ptr > 0x7e))
        {
            return RT_FALSE;
        }
        ptr++;
    }

    return RT_TRUE;
}

static void sos_copy_ascii_field(char *dst, rt_size_t dst_len, const char *src, const char *fallback)
{
    const char *value = src;

    if ((dst == RT_NULL) || (dst_len == 0))
    {
        return;
    }

    if (!sos_is_printable_ascii(value))
    {
        value = fallback;
    }

    rt_snprintf(dst, dst_len, "%s", value);
}

static void sos_copy_profile(char *name, rt_size_t name_len, char *phone, rt_size_t phone_len)
{
    if (s_sos_lock != RT_NULL)
    {
        rt_mutex_take(s_sos_lock, RT_WAITING_FOREVER);
    }

    if ((name != RT_NULL) && (name_len > 0))
    {
        rt_snprintf(name, name_len, "%s", s_sos_name);
    }

    if ((phone != RT_NULL) && (phone_len > 0))
    {
        rt_snprintf(phone, phone_len, "%s", s_sos_phone);
    }

    if (s_sos_lock != RT_NULL)
    {
        rt_mutex_release(s_sos_lock);
    }
}

static void sos_stop_audio_interaction(void)
{
    if (g_app.state == kDeviceStateSpeaking)
    {
        xz_speaker(0);
    }

    if (xz_mic_is_enabled())
    {
        xz_mic(0);
        if (g_app.ws.is_connected && g_app.ws.session_id[0] != '\0')
        {
            ws_send_listen_stop(&g_app.ws.clnt, g_app.ws.session_id);
        }
    }

    g_app.pending_listen_start = RT_FALSE;
    g_app.pending_play_wake_sound = RT_FALSE;
}

static void sos_stop_camera_preview(void)
{
#ifdef BSP_USING_DEEPCRAFT_AI
    if (vision_service_camera_enabled())
    {
        (void)vision_service_stop_camera_sync();
    }
#endif
    (void)xiaozhi_ui_set_camera_preview_sync(RT_FALSE, rt_tick_from_millisecond(1000));
}

static void sos_play_alert_sound(void)
{
    int i;

    for (i = 0; i < SOS_ALERT_REPEAT; i++)
    {
        if (wavplayer_play((char *)"/webnet/ding.wav") != 0)
        {
            LOG_W("play sos alert failed");
            break;
        }
        rt_thread_mdelay(120);
    }
}

static rt_bool_t sos_event_report_ready(void)
{
    rt_tick_t now = rt_tick_get();
    rt_tick_t cooldown = rt_tick_from_millisecond(SOS_EVENT_REPORT_COOLDOWN_MS);

    if ((s_last_event_report_tick != 0) && ((now - s_last_event_report_tick) < cooldown))
    {
        return RT_FALSE;
    }

    s_last_event_report_tick = now;
    return RT_TRUE;
}

static char *sos_build_event_payload(const sos_event_report_t *report)
{
    cJSON *root;
    cJSON *raw;
    char *payload;
    const char *device_code = device_status_reporter_get_device_code();

    root = cJSON_CreateObject();
    if (root == RT_NULL)
    {
        return RT_NULL;
    }

    cJSON_AddStringToObject(root, "deviceCode", device_code);
    cJSON_AddStringToObject(root, "eventType", "sos");
    cJSON_AddStringToObject(root, "level", "critical");
    cJSON_AddNumberToObject(root, "confidence", 100);
    cJSON_AddStringToObject(root, "triggerSource", sos_trigger_to_string(report->trigger));
    cJSON_AddStringToObject(root, "message", "SOS emergency requested");

    raw = cJSON_CreateObject();
    if (raw != RT_NULL)
    {
        cJSON_AddStringToObject(raw, "displayName", report->name);
        cJSON_AddStringToObject(raw, "emergencyPhone", report->phone);
        cJSON_AddItemToObject(root, "rawData", raw);
    }

    payload = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return payload;
}

static int sos_report_event_now(const sos_event_report_t *report)
{
    struct webclient_session *session;
    char url[SOS_EVENT_URL_LEN];
    char *payload;
    int status;
    int ret;

    if (report == RT_NULL)
    {
        return -RT_EINVAL;
    }

    ret = device_status_reporter_build_event_url(url, sizeof(url));
    if (ret != RT_EOK)
    {
        LOG_W("event url unavailable (%d)", ret);
        return ret;
    }

    payload = sos_build_event_payload(report);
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

    status = webclient_post(session, url, payload, rt_strlen(payload));
    if (status == 200)
    {
        LOG_I("sos event reported");
    }
    else
    {
        LOG_W("sos event report failed, http=%d", status);
    }

    webclient_close(session);
    cJSON_free(payload);
    return (status == 200) ? RT_EOK : -RT_ERROR;
}

static void sos_event_report_thread(void *parameter)
{
    sos_event_report_t *report = (sos_event_report_t *)parameter;

    if (report == RT_NULL)
    {
        return;
    }

    if (wifi_manager_is_connected() || rt_wlan_is_connected())
    {
        (void)sos_report_event_now(report);
    }
    else
    {
        LOG_W("skip sos event report: wifi disconnected");
    }

    rt_free(report);
}

static void sos_report_event_async(sos_trigger_t trigger, const char *name, const char *phone)
{
    sos_event_report_t *report;
    rt_thread_t thread;

    if (!sos_event_report_ready())
    {
        LOG_W("skip sos event report: cooldown");
        return;
    }

    report = (sos_event_report_t *)rt_calloc(1, sizeof(sos_event_report_t));
    if (report == RT_NULL)
    {
        LOG_W("alloc sos event report failed");
        return;
    }

    report->trigger = trigger;
    rt_snprintf(report->name, sizeof(report->name), "%s", (name != RT_NULL) ? name : "未配置");
    rt_snprintf(report->phone, sizeof(report->phone), "%s", (phone != RT_NULL) ? phone : "未配置");

    thread = rt_thread_create("sos_evt",
                              sos_event_report_thread,
                              report,
                              SOS_EVENT_THREAD_STACK,
                              SOS_EVENT_THREAD_PRIO,
                              10);
    if (thread == RT_NULL)
    {
        LOG_W("create sos event thread failed");
        rt_free(report);
        return;
    }

    rt_thread_startup(thread);
}

static int sos_parse_profile_response(const char *response)
{
    cJSON *root;
    cJSON *code;
    cJSON *data;
    cJSON *name;
    cJSON *phone;
    const char *profile_name;
    const char *profile_phone;
    int ret = -RT_ERROR;

    root = cJSON_Parse(response);
    if (root == RT_NULL)
    {
        return -RT_ERROR;
    }

    code = cJSON_GetObjectItem(root, "code");
    if ((code != RT_NULL) && cJSON_IsNumber(code) && (code->valueint != 0))
    {
        goto exit;
    }

    data = cJSON_GetObjectItem(root, "data");
    if ((data == RT_NULL) || !cJSON_IsObject(data))
    {
        goto exit;
    }

    name = cJSON_GetObjectItem(data, "careUserDisplayName");
    phone = cJSON_GetObjectItem(data, "emergencyContactPhone");

    profile_name = (name != RT_NULL && cJSON_IsString(name)) ? name->valuestring : RT_NULL;
    profile_phone = (phone != RT_NULL && cJSON_IsString(phone)) ? phone->valuestring : RT_NULL;

    if ((profile_name == RT_NULL) && (profile_phone == RT_NULL))
    {
        goto exit;
    }

    sos_service_set_profile(profile_name, profile_phone);
    ret = RT_EOK;

exit:
    cJSON_Delete(root);
    return ret;
}

int sos_service_fetch_profile(void)
{
    char url[SOS_PROFILE_URL_LEN];
    void *response = RT_NULL;
    size_t response_len = 0;
    int ret;

    ret = device_status_reporter_build_profile_url(url, sizeof(url));
    if (ret != RT_EOK)
    {
        LOG_D("profile url unavailable (%d)", ret);
        return ret;
    }

    ret = webclient_request(url, RT_NULL, RT_NULL, 0, &response, &response_len);
    if (ret <= 0)
    {
        LOG_W("fetch sos profile failed, ret=%d", ret);
        if (response != RT_NULL)
        {
            web_free(response);
        }
        return -RT_ERROR;
    }

    ret = sos_parse_profile_response((const char *)response);
    web_free(response);
    if (ret == RT_EOK)
    {
        LOG_I("sos profile fetched");
    }
    else
    {
        LOG_W("parse sos profile failed");
    }

    (void)response_len;
    return ret;
}

static void sos_profile_thread_entry(void *parameter)
{
    (void)parameter;

    rt_thread_mdelay(5000);
    while (1)
    {
        if ((g_app.state != kDeviceStateSpeaking) &&
                (wifi_manager_is_connected() || rt_wlan_is_connected()))
        {
            if (sos_service_fetch_profile() == RT_EOK)
            {
                rt_thread_mdelay(SOS_PROFILE_FETCH_INTERVAL_MS);
                continue;
            }
        }

        rt_thread_mdelay(SOS_PROFILE_RETRY_INTERVAL_MS);
    }
}

int sos_service_init(void)
{
    if (s_sos_lock == RT_NULL)
    {
        s_sos_lock = rt_mutex_create("sos", RT_IPC_FLAG_PRIO);
        if (s_sos_lock == RT_NULL)
        {
            return -RT_ENOMEM;
        }
    }

    if (s_profile_thread == RT_NULL)
    {
        s_profile_thread = rt_thread_create("sos_prof",
                                            sos_profile_thread_entry,
                                            RT_NULL,
                                            SOS_PROFILE_THREAD_STACK,
                                            SOS_PROFILE_THREAD_PRIO,
                                            10);
        if (s_profile_thread != RT_NULL)
        {
            rt_thread_startup(s_profile_thread);
        }
        else
        {
            LOG_W("create sos profile thread failed");
        }
    }

    LOG_I("sos service ready");
    return RT_EOK;
}

int sos_service_trigger(sos_trigger_t trigger)
{
    char name[SOS_NAME_LEN];
    char phone[SOS_PHONE_LEN];

    sos_copy_profile(name, sizeof(name), phone, sizeof(phone));

    if (s_sos_lock != RT_NULL)
    {
        rt_mutex_take(s_sos_lock, RT_WAITING_FOREVER);
    }
    s_sos_active = RT_TRUE;
    if (s_sos_lock != RT_NULL)
    {
        rt_mutex_release(s_sos_lock);
    }

    LOG_W("SOS triggered by %s", sos_trigger_to_string(trigger));
    sos_stop_audio_interaction();
    sos_stop_camera_preview();
    xiaozhi_ui_show_sos(name, phone);
    sos_report_event_async(trigger, name, phone);
    sos_play_alert_sound();

    return RT_EOK;
}

int sos_service_cancel(void)
{
    if (s_sos_lock != RT_NULL)
    {
        rt_mutex_take(s_sos_lock, RT_WAITING_FOREVER);
    }
    s_sos_active = RT_FALSE;
    if (s_sos_lock != RT_NULL)
    {
        rt_mutex_release(s_sos_lock);
    }

    LOG_I("SOS canceled");
    xiaozhi_ui_clear_info();
    xiaozhi_ui_chat_status((char *)"   就绪");
    xiaozhi_ui_chat_output((char *)"就绪");
    return RT_EOK;
}

rt_bool_t sos_service_is_active(void)
{
    rt_bool_t active;

    if (s_sos_lock != RT_NULL)
    {
        rt_mutex_take(s_sos_lock, RT_WAITING_FOREVER);
    }
    active = s_sos_active;
    if (s_sos_lock != RT_NULL)
    {
        rt_mutex_release(s_sos_lock);
    }

    return active;
}

rt_bool_t sos_service_handle_voice_text(const char *text)
{
    static const char *const trigger_keys[] =
    {
        "紧急求助",
        "求助",
        "救命",
        "帮帮我",
        "需要帮助",
        "我需要帮助",
    };
    static const char *const cancel_keys[] =
    {
        "取消求助",
        "解除求助",
        "停止求助",
        "关闭求助",
    };

    if (sos_text_has_any(text, cancel_keys, sizeof(cancel_keys) / sizeof(cancel_keys[0])))
    {
        (void)sos_service_cancel();
        return RT_TRUE;
    }

    if (sos_text_has_any(text, trigger_keys, sizeof(trigger_keys) / sizeof(trigger_keys[0])))
    {
        (void)sos_service_trigger(SOS_TRIGGER_VOICE_COMMAND);
        return RT_TRUE;
    }

    return RT_FALSE;
}

void sos_service_set_profile(const char *name, const char *phone)
{
    rt_bool_t active;
    char display_name[SOS_NAME_LEN];
    char display_phone[SOS_PHONE_LEN];

    if (s_sos_lock != RT_NULL)
    {
        rt_mutex_take(s_sos_lock, RT_WAITING_FOREVER);
    }

    if ((name != RT_NULL) && (name[0] != '\0'))
    {
        sos_copy_ascii_field(s_sos_name, sizeof(s_sos_name), name, "未配置");
    }

    if ((phone != RT_NULL) && (phone[0] != '\0'))
    {
        sos_copy_ascii_field(s_sos_phone, sizeof(s_sos_phone), phone, "未配置");
    }

    active = s_sos_active;
    rt_snprintf(display_name, sizeof(display_name), "%s", s_sos_name);
    rt_snprintf(display_phone, sizeof(display_phone), "%s", s_sos_phone);

    if (s_sos_lock != RT_NULL)
    {
        rt_mutex_release(s_sos_lock);
    }

    LOG_I("sos profile set: name=%s phone=%s", display_name, display_phone);
    if (active)
    {
        xiaozhi_ui_show_sos(display_name, display_phone);
    }
}

void sos_service_get_profile(char *name, rt_size_t name_len, char *phone, rt_size_t phone_len)
{
    sos_copy_profile(name, name_len, phone, phone_len);
}

#ifdef RT_USING_FINSH
#include <finsh.h>

static int sos_profile_cmd(int argc, char **argv)
{
    char name[SOS_NAME_LEN];
    char phone[SOS_PHONE_LEN];

    if (argc < 3)
    {
        sos_service_get_profile(name, sizeof(name), phone, sizeof(phone));
        rt_kprintf("sos profile: name=%s phone=%s\n", name, phone);
        rt_kprintf("usage: sos_profile <name> <phone>\n");
        return 0;
    }

    sos_service_set_profile(argv[1], argv[2]);
    return 0;
}
MSH_CMD_EXPORT_ALIAS(sos_profile_cmd, sos_profile, set sos profile);

static int sos_trigger_cmd(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    return sos_service_trigger(SOS_TRIGGER_MSH);
}
MSH_CMD_EXPORT_ALIAS(sos_trigger_cmd, sos_trigger, trigger sos locally);

static int sos_cancel_cmd(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    return sos_service_cancel();
}
MSH_CMD_EXPORT_ALIAS(sos_cancel_cmd, sos_cancel, cancel sos locally);

static int sos_status_cmd(int argc, char **argv)
{
    char name[SOS_NAME_LEN];
    char phone[SOS_PHONE_LEN];

    (void)argc;
    (void)argv;

    sos_service_get_profile(name, sizeof(name), phone, sizeof(phone));
    rt_kprintf("sos active=%d name=%s phone=%s\n",
               sos_service_is_active() ? 1 : 0,
               name,
               phone);
    return 0;
}
MSH_CMD_EXPORT_ALIAS(sos_status_cmd, sos_status, show sos status);

static int sos_profile_fetch_cmd(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    return sos_service_fetch_profile();
}
MSH_CMD_EXPORT_ALIAS(sos_profile_fetch_cmd, sos_profile_fetch, fetch sos profile from backend);
#endif
