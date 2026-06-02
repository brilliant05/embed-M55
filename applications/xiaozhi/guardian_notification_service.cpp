/*
 * Copyright (c) 2006-2026, RT-Thread Development Team
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Change Logs:
 * Date           Author       Notes
 * 2026-06-02     RT-Thread    Guardian notification service
 */

#include "guardian_notification_service.h"
#include "device_status_reporter.h"
#include "webnet/wifi_manager.h"
#include "xiaozhi.h"

extern xiaozhi_app_t g_app;

#include <cJSON.h>
#include <string.h>
#include <webclient.h>
#include <wlan_mgnt.h>

#define DBG_TAG "guardian.ntf"
#define DBG_LVL DBG_INFO
#include <rtdbg.h>

#define NOTIFICATION_URL_LEN      224
#define GUARDIAN_MSG_LEN          192
#define GUARDIAN_TRANSCRIPT_LEN   192
#define GUARDIAN_SESSION_LEN      16
#define GUARDIAN_THREAD_STACK     4096
#define GUARDIAN_THREAD_PRIO      24

typedef struct
{
    char message[GUARDIAN_MSG_LEN];
    char transcript[GUARDIAN_TRANSCRIPT_LEN];
    char session_id[GUARDIAN_SESSION_LEN];
} guardian_notification_request_t;

static void guardian_copy_field(char *dst, rt_size_t dst_len, const char *src)
{
    if ((dst == RT_NULL) || (dst_len == 0))
    {
        return;
    }

    if ((src == RT_NULL) || (src[0] == '\0'))
    {
        dst[0] = '\0';
        return;
    }

    rt_strncpy(dst, src, dst_len - 1);
    dst[dst_len - 1] = '\0';
}

static char *guardian_notification_build_payload(const char *message, const char *transcript, const char *session_id)
{
    cJSON *root;
    char *payload;
    const char *device_code = device_status_reporter_get_device_code();

    if ((message == RT_NULL) || (message[0] == '\0'))
    {
        return RT_NULL;
    }

    root = cJSON_CreateObject();
    if (root == RT_NULL)
    {
        return RT_NULL;
    }

    cJSON_AddStringToObject(root, "deviceCode", device_code);
    cJSON_AddStringToObject(root, "content", message);
    cJSON_AddStringToObject(root, "transcript", ((transcript != RT_NULL) && (transcript[0] != '\0')) ? transcript : message);
    if ((session_id != RT_NULL) && (session_id[0] != '\0'))
    {
        cJSON_AddStringToObject(root, "sessionId", session_id);
    }

    payload = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return payload;
}

static int guardian_notification_send_now(const char *message, const char *transcript, const char *session_id)
{
    struct webclient_session *session;
    char url[NOTIFICATION_URL_LEN];
    char *payload;
    int status;
    int ret;

    if ((message == RT_NULL) || (message[0] == '\0'))
    {
        return -RT_EINVAL;
    }

    if (!(wifi_manager_is_connected() || rt_wlan_is_connected()))
    {
        LOG_W("skip notification: wifi disconnected");
        return -RT_ERROR;
    }

    ret = device_status_reporter_build_notification_url(url, sizeof(url));
    if (ret != RT_EOK)
    {
        LOG_W("notification url unavailable (%d)", ret);
        return ret;
    }

    payload = guardian_notification_build_payload(message, transcript, session_id);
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
        LOG_I("guardian notification sent");
    }
    else
    {
        LOG_W("guardian notification failed, http=%d", status);
    }

    webclient_close(session);
    cJSON_free(payload);
    return (status == 200) ? RT_EOK : -RT_ERROR;
}

static void guardian_notification_thread(void *parameter)
{
    guardian_notification_request_t *request = (guardian_notification_request_t *)parameter;

    if (request == RT_NULL)
    {
        return;
    }

    (void)guardian_notification_send_now(request->message,
                                         request->transcript,
                                         request->session_id);
    rt_free(request);
}

static int guardian_notification_send_async(const char *message, const char *transcript, const char *session_id)
{
    guardian_notification_request_t *request;
    rt_thread_t thread;

    if ((message == RT_NULL) || (message[0] == '\0'))
    {
        return -RT_EINVAL;
    }

    if (!(wifi_manager_is_connected() || rt_wlan_is_connected()))
    {
        LOG_W("skip notification: wifi disconnected");
        return -RT_ERROR;
    }

    request = (guardian_notification_request_t *)rt_calloc(1, sizeof(guardian_notification_request_t));
    if (request == RT_NULL)
    {
        return -RT_ENOMEM;
    }

    guardian_copy_field(request->message, sizeof(request->message), message);
    guardian_copy_field(request->transcript, sizeof(request->transcript),
                        ((transcript != RT_NULL) && (transcript[0] != '\0')) ? transcript : message);
    guardian_copy_field(request->session_id, sizeof(request->session_id), session_id);

    thread = rt_thread_create("guard_ntf",
                              guardian_notification_thread,
                              request,
                              GUARDIAN_THREAD_STACK,
                              GUARDIAN_THREAD_PRIO,
                              10);
    if (thread == RT_NULL)
    {
        rt_free(request);
        return -RT_ENOMEM;
    }

    rt_thread_startup(thread);
    return RT_EOK;
}

int guardian_notification_send(const char *message, const char *transcript, const char *session_id)
{
    return guardian_notification_send_async(message, transcript, session_id);
}

static const char *guardian_skip_separators(const char *pos)
{
    while (pos != RT_NULL && *pos != '\0')
    {
        if ((*pos == ' ') || (*pos == ',') || (*pos == ':'))
        {
            pos++;
            continue;
        }

        if (((rt_uint8_t)pos[0] == 0xEF) &&
                ((rt_uint8_t)pos[1] == 0xBC) &&
                ((rt_uint8_t)pos[2] == 0x8C))
        {
            pos += 3;
            continue;
        }

        break;
    }

    return pos;
}

static const char *guardian_strip_wake_prefix(const char *text)
{
    static const char *const prefixes[] =
    {
        "你好小智",
        "嘿小智",
        "小智小智",
        "小智",
    };
    rt_size_t i;
    const char *cursor = text;

    if (cursor == RT_NULL)
    {
        return text;
    }

    while (*cursor != '\0')
    {
        cursor = guardian_skip_separators(cursor);
        for (i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]); i++)
        {
            rt_size_t prefix_len = rt_strlen(prefixes[i]);

            if (rt_strncmp(cursor, prefixes[i], prefix_len) == 0)
            {
                cursor += prefix_len;
                break;
            }
        }

        if (i >= sizeof(prefixes) / sizeof(prefixes[0]))
        {
            break;
        }
    }

    return cursor;
}

static const char *guardian_after_comma(const char *text)
{
    const char *comma;

    comma = rt_strstr(text, ",");
    if (comma == RT_NULL)
    {
        comma = rt_strstr(text, "\xEF\xBC\x8C");
    }

    if (comma == RT_NULL)
    {
        return RT_NULL;
    }

    comma += (comma[0] == ',') ? 1 : 3;
    return guardian_skip_separators(comma);
}

static const char *guardian_extract_message(const char *text, const char *key)
{
    const char *pos;

    pos = rt_strstr(text, key);
    if (pos == RT_NULL)
    {
        return RT_NULL;
    }

    pos += rt_strlen(key);
    pos = guardian_skip_separators(pos);
    if ((pos == RT_NULL) || (*pos == '\0'))
    {
        return RT_NULL;
    }

    return pos;
}

static rt_bool_t guardian_try_exact_trigger(const char *text, const char **message_out, const char **matched_key_out)
{
    static const char *const trigger_keys[] =
    {
        /* Longest phrases first for stable message extraction. */
        "帮我把消息发给看护者",
        "帮我把消息发给看护人",
        "给看护者发送消息",
        "给看护人发送消息",
        "给看护者发个消息",
        "给看护人发个消息",
        "给看护者发消息",
        "给看护人发消息",
        "通知看护者",
        "告诉看护者",
        "提醒看护者",
        "发给看护者",
        "通知看护人",
        "告诉看护人",
        "提醒看护人",
        "发给看护人",
        "给看护者发",
        "给看护人发",
        "通知看护",
        "告诉看护",
        "提醒看护",
        "发给看护",
        "报平安给看护",
        /* Common ASR variants */
        "通知看户者",
        "告诉看户者",
        "通知看管者",
        "告诉看管者",
        "通知护工",
        "告诉护工",
        "发给护工",
        "通知监护人",
        "告诉监护人",
    };
    rt_size_t i;
    const char *message;

    for (i = 0; i < sizeof(trigger_keys) / sizeof(trigger_keys[0]); i++)
    {
        if (rt_strstr(text, trigger_keys[i]) == RT_NULL)
        {
            continue;
        }

        message = guardian_extract_message(text, trigger_keys[i]);
        if ((message == RT_NULL) || (message[0] == '\0'))
        {
            message = guardian_after_comma(text);
        }

        if ((message == RT_NULL) || (message[0] == '\0'))
        {
            message = guardian_strip_wake_prefix(text);
        }

        *message_out = message;
        *matched_key_out = trigger_keys[i];
        return RT_TRUE;
    }

    return RT_FALSE;
}

static rt_bool_t guardian_try_fuzzy_trigger(const char *text, const char **message_out)
{
    static const char *const action_keys[] =
    {
        "通知", "告诉", "提醒", "转告", "发给", "发送", "传话", "报平安",
    };
    static const char *const target_keys[] =
    {
        "看护者", "看护人", "看户者", "看管者", "监护人", "护工", "照护", "看护", "监护",
    };
    rt_bool_t has_action = RT_FALSE;
    rt_bool_t has_target = RT_FALSE;
    const char *target_pos = RT_NULL;
    rt_size_t target_len = 0;
    rt_size_t i;
    const char *message;

    for (i = 0; i < sizeof(action_keys) / sizeof(action_keys[0]); i++)
    {
        if (rt_strstr(text, action_keys[i]) != RT_NULL)
        {
            has_action = RT_TRUE;
            break;
        }
    }

    for (i = 0; i < sizeof(target_keys) / sizeof(target_keys[0]); i++)
    {
        const char *pos = rt_strstr(text, target_keys[i]);

        if (pos != RT_NULL)
        {
            has_target = RT_TRUE;
            if ((target_pos == RT_NULL) || (pos < target_pos))
            {
                target_pos = pos;
                target_len = rt_strlen(target_keys[i]);
            }
        }
    }

    if (!has_action || !has_target || (target_pos == RT_NULL))
    {
        return RT_FALSE;
    }

    message = guardian_skip_separators(target_pos + target_len);
    if ((message == RT_NULL) || (message[0] == '\0'))
    {
        message = guardian_after_comma(text);
    }

    if ((message == RT_NULL) || (message[0] == '\0'))
    {
        message = guardian_strip_wake_prefix(text);
    }

    *message_out = message;
    return RT_TRUE;
}

static const char *guardian_pick_message(const char *text, const char *preferred)
{
    if ((preferred != RT_NULL) && (preferred[0] != '\0') && (rt_strcmp(preferred, text) != 0))
    {
        return preferred;
    }

    if (guardian_after_comma(text) != RT_NULL)
    {
        return guardian_after_comma(text);
    }

    return text;
}

rt_bool_t guardian_notification_handle_voice_text(const char *text, const char *session_id)
{
    static char s_last_transcript[128];
    static rt_tick_t s_last_sent_tick;
    const char *message = RT_NULL;
    const char *matched_key = RT_NULL;
    rt_bool_t matched = RT_FALSE;
    int ret;

    if ((text == RT_NULL) || (text[0] == '\0'))
    {
        return RT_FALSE;
    }

    if (guardian_try_exact_trigger(text, &message, &matched_key))
    {
        matched = RT_TRUE;
        LOG_I("guardian trigger exact: %s", matched_key);
    }
    else if (guardian_try_fuzzy_trigger(text, &message))
    {
        matched = RT_TRUE;
        LOG_I("guardian trigger fuzzy");
    }

    if (!matched)
    {
        return RT_FALSE;
    }

    message = guardian_pick_message(text, message);
    if ((message == RT_NULL) || (message[0] == '\0'))
    {
        message = text;
    }

    if ((s_last_transcript[0] != '\0') &&
            (rt_strcmp(s_last_transcript, text) == 0) &&
            ((rt_tick_get() - s_last_sent_tick) < rt_tick_from_millisecond(5000)))
    {
        LOG_I("guardian voice dedup skip");
        return RT_TRUE;
    }

    ret = guardian_notification_send_async(message, text, session_id);
    if (ret == RT_EOK)
    {
        rt_strncpy(s_last_transcript, text, sizeof(s_last_transcript) - 1);
        s_last_transcript[sizeof(s_last_transcript) - 1] = '\0';
        s_last_sent_tick = rt_tick_get();
        LOG_I("guardian voice notification queued");
        return RT_TRUE;
    }

    LOG_W("guardian voice notification queue failed (%d)", ret);
    return RT_FALSE;
}

#ifdef RT_USING_FINSH
#include <finsh.h>

static int cmd_guardian_send(int argc, char **argv)
{
    if (argc < 2)
    {
        rt_kprintf("usage: guardian_send <message>\n");
        return -RT_EINVAL;
    }

    return guardian_notification_send(argv[1], argv[1], g_app.ws.session_id);
}
MSH_CMD_EXPORT_ALIAS(cmd_guardian_send, guardian_send, send guardian notification test);
#endif
