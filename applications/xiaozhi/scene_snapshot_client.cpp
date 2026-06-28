/*
 * Copyright (c) 2006-2026, RT-Thread Development Team
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Change Logs:
 * Date           Author       Notes
 * 2026-06-09     RT-Thread    Scene snapshot command client
 */

#include "scene_snapshot_client.h"

#include "device_status_reporter.h"
#include "usbh_uvc_ctrl.h"
#include "usbh_uvc_stream.h"
#include "webnet/wifi_manager.h"

#include <cJSON.h>
#include <stdarg.h>
#include <string.h>
#include <webclient.h>
#include <wlan_mgnt.h>

#define DBG_TAG "scene.snap"
#define DBG_LVL DBG_INFO
#include <rtdbg.h>

#define SCENE_SNAPSHOT_THREAD_STACK       12288
#define SCENE_SNAPSHOT_THREAD_PRIO        24
#define SCENE_SNAPSHOT_POLL_MS            5000
#define SCENE_SNAPSHOT_HTTP_TIMEOUT_MS    20000
#define SCENE_SNAPSHOT_UPLOAD_TIMEOUT_MS  65000
#define SCENE_SNAPSHOT_URL_LEN            256
#define SCENE_SNAPSHOT_JSON_BUF_LEN       2048
#define SCENE_SNAPSHOT_QUERY_LEN          160
#define SCENE_SNAPSHOT_COMMAND_ID_LEN     32
#define SCENE_SNAPSHOT_FRAME_WIDTH        320
#define SCENE_SNAPSHOT_FRAME_HEIGHT       240
#define SCENE_SNAPSHOT_FRAME_BYTES        (SCENE_SNAPSHOT_FRAME_WIDTH * SCENE_SNAPSHOT_FRAME_HEIGHT * 2)
#define SCENE_SNAPSHOT_MULTIPART_EXTRA    2048
#define SCENE_SNAPSHOT_BOUNDARY_LEN       48
#define SCENE_SNAPSHOT_CAPTURE_TIMEOUT_MS 10000
#define SCENE_SNAPSHOT_PREVIEW_MS         1500

typedef struct
{
    char command_id[SCENE_SNAPSHOT_COMMAND_ID_LEN];
    char query_text[SCENE_SNAPSHOT_QUERY_LEN];
} scene_snapshot_command_t;

static rt_thread_t s_snapshot_thread;
static rt_mutex_t s_snapshot_lock;

static rt_bool_t scene_snapshot_network_ready(void)
{
    return (wifi_manager_is_connected() || rt_wlan_is_connected()) ? RT_TRUE : RT_FALSE;
}

static int scene_snapshot_http_get(const char *url, char *buffer, rt_size_t buffer_len)
{
    struct webclient_session *session;
    rt_size_t used = 0;
    int status;

    if ((url == RT_NULL) || (buffer == RT_NULL) || (buffer_len == 0))
    {
        return -RT_EINVAL;
    }

    buffer[0] = '\0';
    session = webclient_session_create(1024);
    if (session == RT_NULL)
    {
        return -RT_ENOMEM;
    }

    webclient_set_timeout(session, SCENE_SNAPSHOT_HTTP_TIMEOUT_MS);
    status = webclient_get(session, url);
    if (status != 200)
    {
        webclient_close(session);
        return -RT_ERROR;
    }

    while (used < buffer_len - 1)
    {
        int bytes_read = webclient_read(session, buffer + used, buffer_len - used - 1);

        if (bytes_read <= 0)
        {
            break;
        }
        used += (rt_size_t)bytes_read;
    }

    buffer[used] = '\0';
    webclient_close(session);
    return RT_EOK;
}

static int scene_snapshot_extract_json_literal(const char *json,
                                               const char *field,
                                               char *buffer,
                                               rt_size_t buffer_len)
{
    const char *pos;
    const char *end;
    rt_size_t len;
    char pattern[32];

    if ((json == RT_NULL) || (field == RT_NULL) || (buffer == RT_NULL) || (buffer_len == 0))
    {
        return -RT_EINVAL;
    }

    buffer[0] = '\0';
    rt_snprintf(pattern, sizeof(pattern), "\"%s\"", field);
    pos = rt_strstr(json, pattern);
    if (pos == RT_NULL)
    {
        return -RT_ERROR;
    }

    pos = strchr(pos, ':');
    if (pos == RT_NULL)
    {
        return -RT_ERROR;
    }
    pos++;

    while ((*pos == ' ') || (*pos == '\t') || (*pos == '\r') || (*pos == '\n'))
    {
        pos++;
    }

    if (*pos == '"')
    {
        pos++;
        end = strchr(pos, '"');
    }
    else
    {
        end = pos;
        while ((*end != '\0') && (*end != ',') && (*end != '}') &&
               (*end != '\r') && (*end != '\n') && (*end != ' '))
        {
            end++;
        }
    }

    if ((end == RT_NULL) || (end <= pos))
    {
        return -RT_ERROR;
    }

    len = (rt_size_t)(end - pos);
    if (len >= buffer_len)
    {
        len = buffer_len - 1;
    }
    memcpy(buffer, pos, len);
    buffer[len] = '\0';
    return RT_EOK;
}

static int scene_snapshot_parse_command(const char *json, scene_snapshot_command_t *command)
{
    cJSON *root;
    cJSON *data;
    cJSON *type;
    cJSON *payload;
    cJSON *query;
    cJSON *code;
    int ret = -RT_ERROR;

    if ((json == RT_NULL) || (command == RT_NULL))
    {
        return -RT_EINVAL;
    }

    memset(command, 0, sizeof(*command));
    root = cJSON_Parse(json);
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
    if ((data == RT_NULL) || cJSON_IsNull(data))
    {
        ret = -RT_EEMPTY;
        goto exit;
    }
    if (!cJSON_IsObject(data))
    {
        goto exit;
    }

    type = cJSON_GetObjectItem(data, "commandType");
    if ((!cJSON_IsString(type)) || (type->valuestring == RT_NULL) ||
        (rt_strcmp(type->valuestring, "scene_snapshot") != 0))
    {
        ret = -RT_EEMPTY;
        goto exit;
    }

    if (scene_snapshot_extract_json_literal(json,
                                            "id",
                                            command->command_id,
                                            sizeof(command->command_id)) != RT_EOK)
    {
        goto exit;
    }

    payload = cJSON_GetObjectItem(data, "payload");
    query = (payload != RT_NULL) ? cJSON_GetObjectItem(payload, "queryText") : RT_NULL;
    if (cJSON_IsString(query) && (query->valuestring != RT_NULL))
    {
        rt_strncpy(command->query_text, query->valuestring, sizeof(command->query_text) - 1);
        command->query_text[sizeof(command->query_text) - 1] = '\0';
    }

    ret = RT_EOK;

exit:
    cJSON_Delete(root);
    return ret;
}

static int scene_snapshot_poll_command(scene_snapshot_command_t *command)
{
    char url[SCENE_SNAPSHOT_URL_LEN];
    char response[SCENE_SNAPSHOT_JSON_BUF_LEN];
    int ret;

    if (command == RT_NULL)
    {
        return -RT_EINVAL;
    }

    ret = device_status_reporter_build_command_poll_url(url, sizeof(url));
    if (ret != RT_EOK)
    {
        return ret;
    }

    ret = scene_snapshot_http_get(url, response, sizeof(response));
    if (ret != RT_EOK)
    {
        return ret;
    }

    return scene_snapshot_parse_command(response, command);
}

static int scene_snapshot_append_fmt(char *buffer, rt_size_t buffer_len, rt_size_t *offset, const char *fmt, ...)
{
    va_list args;
    int written;

    if ((buffer == RT_NULL) || (offset == RT_NULL) || (fmt == RT_NULL) || (*offset >= buffer_len))
    {
        return -RT_EINVAL;
    }

    va_start(args, fmt);
    written = rt_vsnprintf(buffer + *offset, buffer_len - *offset, fmt, args);
    va_end(args);

    if ((written < 0) || ((rt_size_t)written >= buffer_len - *offset))
    {
        return -RT_ENOMEM;
    }

    *offset += (rt_size_t)written;
    return RT_EOK;
}

static int scene_snapshot_append_text_part(char *buffer,
                                           rt_size_t buffer_len,
                                           rt_size_t *offset,
                                           const char *boundary,
                                           const char *name,
                                           const char *value)
{
    return scene_snapshot_append_fmt(buffer,
                                     buffer_len,
                                     offset,
                                     "--%s\r\n"
                                     "Content-Disposition: form-data; name=\"%s\"\r\n\r\n"
                                     "%s\r\n",
                                     boundary,
                                     name,
                                     value ? value : "");
}

static int scene_snapshot_capture_frame(uint8_t **frame,
                                        rt_size_t *frame_len,
                                        uint16_t *width,
                                        uint16_t *height)
{
    rt_bool_t started_here = RT_FALSE;
    int ret;

    if ((frame == RT_NULL) || (frame_len == RT_NULL) || (width == RT_NULL) || (height == RT_NULL))
    {
        return -RT_EINVAL;
    }

    *frame = (uint8_t *)rt_malloc(SCENE_SNAPSHOT_FRAME_BYTES);
    if (*frame == RT_NULL)
    {
        return -RT_ENOMEM;
    }

    if (!uvc_app_is_running())
    {
        ret = uvc_app_start_capture_only(USBH_VIDEO_FORMAT_UNCOMPRESSED,
                                         SCENE_SNAPSHOT_FRAME_WIDTH,
                                         SCENE_SNAPSHOT_FRAME_HEIGHT);
        if (ret != RT_EOK)
        {
            rt_free(*frame);
            *frame = RT_NULL;
            return ret;
        }
        started_here = RT_TRUE;
        rt_thread_mdelay(300);
    }

    ret = uvc_app_capture_yuyv(*frame,
                               SCENE_SNAPSHOT_FRAME_BYTES,
                               frame_len,
                               width,
                               height,
                               SCENE_SNAPSHOT_CAPTURE_TIMEOUT_MS);
    if (started_here)
    {
        if (ret == RT_EOK)
        {
            rt_thread_mdelay(SCENE_SNAPSHOT_PREVIEW_MS);
        }
        (void)uvc_app_stop();
    }

    if (ret != RT_EOK)
    {
        rt_free(*frame);
        *frame = RT_NULL;
    }

    return ret;
}

static int scene_snapshot_upload_frame(const uint8_t *frame,
                                       rt_size_t frame_len,
                                       uint16_t width,
                                       uint16_t height,
                                       const char *query_text,
                                       const char *command_id)
{
    struct webclient_session *session;
    char url[SCENE_SNAPSHOT_URL_LEN];
    char boundary[SCENE_SNAPSHOT_BOUNDARY_LEN];
    char width_text[12];
    char height_text[12];
    char *body;
    rt_size_t body_len;
    rt_size_t offset = 0;
    int ret;
    int status;
    const char *device_code = device_status_reporter_get_device_code();

    if ((frame == RT_NULL) || (frame_len == 0))
    {
        return -RT_EINVAL;
    }

    ret = device_status_reporter_build_scene_snapshot_url(url, sizeof(url));
    if (ret != RT_EOK)
    {
        return ret;
    }

    rt_snprintf(boundary, sizeof(boundary), "----rtthread-snap-%lu", (unsigned long)rt_tick_get());
    rt_snprintf(width_text, sizeof(width_text), "%u", (unsigned)width);
    rt_snprintf(height_text, sizeof(height_text), "%u", (unsigned)height);

    body_len = frame_len + SCENE_SNAPSHOT_MULTIPART_EXTRA +
               rt_strlen(device_code) +
               rt_strlen(query_text ? query_text : "") +
               rt_strlen(command_id ? command_id : "");
    body = (char *)rt_malloc(body_len);
    if (body == RT_NULL)
    {
        return -RT_ENOMEM;
    }

    ret = scene_snapshot_append_text_part(body, body_len, &offset, boundary, "deviceCode", device_code);
    ret = (ret == RT_EOK) ? scene_snapshot_append_text_part(body, body_len, &offset, boundary, "width", width_text) : ret;
    ret = (ret == RT_EOK) ? scene_snapshot_append_text_part(body, body_len, &offset, boundary, "height", height_text) : ret;
    ret = (ret == RT_EOK) ? scene_snapshot_append_text_part(body, body_len, &offset, boundary, "pixelFormat", "yuyv") : ret;
    ret = (ret == RT_EOK) ? scene_snapshot_append_text_part(body,
                                                            body_len,
                                                            &offset,
                                                            boundary,
                                                            "queryText",
                                                            query_text ? query_text : "describe current environment") : ret;
    if ((ret == RT_EOK) && (command_id != RT_NULL) && (command_id[0] != '\0'))
    {
        ret = scene_snapshot_append_text_part(body, body_len, &offset, boundary, "commandId", command_id);
    }
    ret = (ret == RT_EOK) ? scene_snapshot_append_fmt(body,
                                                       body_len,
                                                       &offset,
                                                       "--%s\r\n"
                                                       "Content-Disposition: form-data; name=\"frame\"; filename=\"snapshot.yuyv\"\r\n"
                                                       "Content-Type: application/octet-stream\r\n\r\n",
                                                       boundary) : ret;
    if ((ret == RT_EOK) && (offset + frame_len + rt_strlen(boundary) + 8 < body_len))
    {
        memcpy(body + offset, frame, frame_len);
        offset += frame_len;
        ret = scene_snapshot_append_fmt(body, body_len, &offset, "\r\n--%s--\r\n", boundary);
    }
    else if (ret == RT_EOK)
    {
        ret = -RT_ENOMEM;
    }

    if (ret != RT_EOK)
    {
        rt_free(body);
        return ret;
    }

    session = webclient_session_create(1024);
    if (session == RT_NULL)
    {
        rt_free(body);
        return -RT_ENOMEM;
    }

    webclient_set_timeout(session, SCENE_SNAPSHOT_UPLOAD_TIMEOUT_MS);
    webclient_header_fields_add(session, "Content-Type: multipart/form-data; boundary=%s\r\n", boundary);
    webclient_header_fields_add(session, "Content-Length: %d\r\n", (int)offset);

    status = webclient_post(session, url, body, offset);
    webclient_close(session);
    rt_free(body);

    if (status != 200)
    {
        LOG_W("snapshot upload failed, http=%d", status);
        return -RT_ERROR;
    }

    LOG_I("snapshot uploaded: %u bytes", (unsigned)frame_len);
    return RT_EOK;
}

static int scene_snapshot_report_command_result(const char *command_id, rt_bool_t success, const char *error_message)
{
    struct webclient_session *session;
    char url[SCENE_SNAPSHOT_URL_LEN];
    char payload[512];
    int ret;
    int status;
    const char *device_code = device_status_reporter_get_device_code();

    if ((command_id == RT_NULL) || (command_id[0] == '\0'))
    {
        return -RT_EINVAL;
    }

    ret = device_status_reporter_build_command_result_url(url, sizeof(url));
    if (ret != RT_EOK)
    {
        return ret;
    }

    if (success)
    {
        rt_snprintf(payload,
                    sizeof(payload),
                    "{\"commandId\":%s,\"deviceCode\":\"%s\",\"status\":\"success\","
                    "\"result\":{\"uploaded\":true}}",
                    command_id,
                    device_code);
    }
    else
    {
        rt_snprintf(payload,
                    sizeof(payload),
                    "{\"commandId\":%s,\"deviceCode\":\"%s\",\"status\":\"failed\","
                    "\"result\":{\"uploaded\":false},\"errorMessage\":\"%s\"}",
                    command_id,
                    device_code,
                    error_message ? error_message : "snapshot failed");
    }

    session = webclient_session_create(1024);
    if (session == RT_NULL)
    {
        return -RT_ENOMEM;
    }

    webclient_set_timeout(session, 8000);
    webclient_header_fields_add(session, "Content-Type: application/json\r\n");
    webclient_header_fields_add(session, "Content-Length: %d\r\n", rt_strlen(payload));
    status = webclient_post(session, url, payload, rt_strlen(payload));
    webclient_close(session);

    return (status == 200) ? RT_EOK : -RT_ERROR;
}

static int scene_snapshot_execute_command(const scene_snapshot_command_t *command)
{
    uint8_t *frame = RT_NULL;
    rt_size_t frame_len = 0;
    uint16_t width = 0;
    uint16_t height = 0;
    int ret;

    if (command == RT_NULL)
    {
        return -RT_EINVAL;
    }

    if (s_snapshot_lock == RT_NULL)
    {
        return -RT_ERROR;
    }

    LOG_I("snapshot command: id=%s", command->command_id);
    rt_mutex_take(s_snapshot_lock, RT_WAITING_FOREVER);

    ret = scene_snapshot_capture_frame(&frame, &frame_len, &width, &height);
    if (ret == RT_EOK)
    {
        ret = scene_snapshot_upload_frame(frame,
                                          frame_len,
                                          width,
                                          height,
                                          command->query_text,
                                          command->command_id);
    }

    if (frame != RT_NULL)
    {
        rt_free(frame);
    }

    rt_mutex_release(s_snapshot_lock);

    if (ret != RT_EOK)
    {
        (void)scene_snapshot_report_command_result(command->command_id,
                                                   RT_FALSE,
                                                   "snapshot capture or upload failed");
    }

    return ret;
}

int scene_snapshot_capture_and_upload(const char *query_text)
{
    scene_snapshot_command_t command;
    uint8_t *frame = RT_NULL;
    rt_size_t frame_len = 0;
    uint16_t width = 0;
    uint16_t height = 0;
    int ret;

    if (s_snapshot_lock == RT_NULL)
    {
        return -RT_ERROR;
    }

    memset(&command, 0, sizeof(command));
    rt_strncpy(command.query_text,
               query_text ? query_text : "describe current environment",
               sizeof(command.query_text) - 1);
    command.query_text[sizeof(command.query_text) - 1] = '\0';

    rt_mutex_take(s_snapshot_lock, RT_WAITING_FOREVER);
    ret = scene_snapshot_capture_frame(&frame, &frame_len, &width, &height);
    if (ret == RT_EOK)
    {
        ret = scene_snapshot_upload_frame(frame,
                                          frame_len,
                                          width,
                                          height,
                                          command.query_text,
                                          RT_NULL);
    }
    if (frame != RT_NULL)
    {
        rt_free(frame);
    }
    rt_mutex_release(s_snapshot_lock);
    return ret;
}

static void scene_snapshot_thread_entry(void *parameter)
{
    (void)parameter;

    while (1)
    {
        scene_snapshot_command_t command;
        int ret;

        if (!scene_snapshot_network_ready())
        {
            rt_thread_mdelay(SCENE_SNAPSHOT_POLL_MS);
            continue;
        }

        ret = scene_snapshot_poll_command(&command);
        if (ret == RT_EOK)
        {
            (void)scene_snapshot_execute_command(&command);
        }

        rt_thread_mdelay(SCENE_SNAPSHOT_POLL_MS);
    }
}

int scene_snapshot_client_init(void)
{
    if (s_snapshot_thread != RT_NULL)
    {
        return RT_EOK;
    }

    s_snapshot_lock = rt_mutex_create("snap_cli", RT_IPC_FLAG_FIFO);
    if (s_snapshot_lock == RT_NULL)
    {
        return -RT_ENOMEM;
    }

    s_snapshot_thread = rt_thread_create("snap_cmd",
                                         scene_snapshot_thread_entry,
                                         RT_NULL,
                                         SCENE_SNAPSHOT_THREAD_STACK,
                                         SCENE_SNAPSHOT_THREAD_PRIO,
                                         10);
    if (s_snapshot_thread == RT_NULL)
    {
        rt_mutex_delete(s_snapshot_lock);
        s_snapshot_lock = RT_NULL;
        return -RT_ENOMEM;
    }

    rt_thread_startup(s_snapshot_thread);
    LOG_I("scene snapshot client ready");
    return RT_EOK;
}

#ifdef RT_USING_FINSH
#include <finsh.h>

static int scene_snapshot_now_cmd(int argc, char **argv)
{
    const char *query_text = "describe current environment";

    if (argc >= 2)
    {
        query_text = argv[1];
    }

    return scene_snapshot_capture_and_upload(query_text);
}
MSH_CMD_EXPORT_ALIAS(scene_snapshot_now_cmd, scene_snapshot_now, capture and upload one scene snapshot);
#endif
