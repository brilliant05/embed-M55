/*
 * Copyright (c) 2006-2026, RT-Thread Development Team
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Change Logs:
 * Date           Author       Notes
 * 2026-05-19     RT-Thread    Vision service: UVC control, debounce, local wav announce
 */

#include "vision_service.h"
#include "uvc_ai_app.h"
#include "usbh_uvc_ctrl.h"
#include "usbh_uvc_stream.h"

#include <rtthread.h>
#include <string.h>
#include <stdlib.h>

#ifdef BSP_USING_XiaoZhi
#include "xiaozhi_vision.h"
#include "wake_word/xiaozhi_wakeword.h"
#include <wavplayer.h>
#endif

#define DBG_TAG "vision"
#define DBG_LVL DBG_INFO
#include <rtdbg.h>

#define VISION_MQ_DEPTH           8
#define VISION_THREAD_STACK       16384
#define VISION_THREAD_PRIORITY    20
#define VISION_POLL_MS            150
#define VISION_CONF_MIN           0.60f
#define VISION_STABLE_HITS        3
#define VISION_ANNOUNCE_COOLDOWN  (RT_TICK_PER_SECOND * 5)

#define VISION_AUTO_STOP_SEC_MIN  30U
#define VISION_AUTO_STOP_SEC_MAX  60U
#define VISION_AUTO_STOP_SEC_DEF  45U

#define VISION_CMD_START          1
#define VISION_CMD_STOP           2
#define VISION_CMD_SET_AUTO       3

typedef struct
{
    rt_uint8_t cmd;
    rt_uint8_t auto_on;
} vision_cmd_msg_t;

static struct
{
    rt_thread_t thread;
    rt_mq_t mq;
    rt_mutex_t lock;
    rt_bool_t inited;
    rt_bool_t auto_announce;
    vision_detection_t stable_detection;
    vision_detection_t candidate;
    vision_detection_t last_announced;
    uint8_t stable_count;
    float confidence;
    char label[16];
    rt_tick_t last_announce_tick;
    int last_uvc_ret;
} g_vision;

static rt_mutex_t g_vision_cmd_lock;
static rt_timer_t s_auto_stop_timer;
static rt_uint32_t s_auto_stop_sec = VISION_AUTO_STOP_SEC_DEF;
static rt_bool_t s_auto_stop_armed;
static rt_tick_t s_auto_stop_deadline;
static rt_bool_t s_external_camera_adopted;
#ifdef BSP_USING_XiaoZhi
static rt_bool_t s_wakeword_paused_for_camera;
#endif

static int vision_run_cmd_locked(rt_uint8_t cmd, rt_uint8_t auto_on);

static vision_detection_t vision_det_from_label(const char *label)
{
    if (label == RT_NULL)
    {
        return VISION_DET_NONE;
    }

    if (strstr(label, "red") != RT_NULL)
    {
        return VISION_DET_RED_LIGHT;
    }

    if (strstr(label, "green") != RT_NULL)
    {
        return VISION_DET_GREEN_LIGHT;
    }

    return VISION_DET_NONE;
}

const char *vision_detection_to_string(vision_detection_t det)
{
    switch (det)
    {
    case VISION_DET_RED_LIGHT:
        return "red_light";
    case VISION_DET_GREEN_LIGHT:
        return "green_light";
    default:
        return "none";
    }
}

static vision_detection_t vision_pick_best(const uvc_ai_result_t *result, float *out_conf, char *out_label, rt_size_t label_sz)
{
    uint8_t i;
    vision_detection_t best = VISION_DET_NONE;
    float best_conf = 0.0f;

    if (out_conf)
    {
        *out_conf = 0.0f;
    }

    if (out_label && label_sz > 0)
    {
        out_label[0] = '\0';
    }

    if ((result == RT_NULL) || (!result->valid) || (result->count == 0U))
    {
        return VISION_DET_NONE;
    }

    for (i = 0; i < result->count; i++)
    {
        vision_detection_t det;
        const char *lbl = result->class_string[i];

        if (result->conf[i] < VISION_CONF_MIN)
        {
            continue;
        }

        det = vision_det_from_label(lbl);
        if (det == VISION_DET_NONE)
        {
            continue;
        }

        if (result->conf[i] >= best_conf)
        {
            best_conf = result->conf[i];
            best = det;
            if (out_label && label_sz > 0)
            {
                rt_strncpy(out_label, lbl, label_sz - 1);
                out_label[label_sz - 1] = '\0';
            }
        }
    }

    if (out_conf)
    {
        *out_conf = best_conf;
    }

    return best;
}

#ifdef BSP_USING_XiaoZhi
static void vision_stop_wav_if_playing(void)
{
    if (wavplayer_state_get() == PLAYER_STATE_PLAYING)
    {
        (void)wavplayer_stop();
    }
}

static void vision_play_camera_closed_prompt(void)
{
    const char *uri = "/webnet/camera_off.wav";

    vision_stop_wav_if_playing();

    if (wavplayer_play((char *)uri) != 0)
    {
        if (wavplayer_play("/webnet/ding.wav") == 0)
        {
            LOG_I("camera closed prompt (ding fallback)");
        }
        else
        {
            LOG_W("camera closed prompt failed");
        }
        return;
    }

    LOG_I("camera closed prompt: %s", uri);
}

static const char *vision_wav_for_detection(vision_detection_t det)
{
    switch (det)
    {
    case VISION_DET_RED_LIGHT:
        return "/webnet/red_light.wav";
    case VISION_DET_GREEN_LIGHT:
        return "/webnet/green_light.wav";
    default:
        return RT_NULL;
    }
}

static void vision_try_announce(vision_detection_t det)
{
    const char *wav;

    if (!g_vision.auto_announce || (det == VISION_DET_NONE))
    {
        return;
    }

    if (!xiaozhi_allow_vision_auto_announce())
    {
        return;
    }

    if ((det == g_vision.last_announced) &&
        ((rt_tick_get() - g_vision.last_announce_tick) < VISION_ANNOUNCE_COOLDOWN))
    {
        return;
    }

    wav = vision_wav_for_detection(det);
    if (wav == RT_NULL)
    {
        return;
    }

    vision_stop_wav_if_playing();

    if (wavplayer_play((char *)wav) == 0)
    {
        g_vision.last_announced = det;
        g_vision.last_announce_tick = rt_tick_get();
        LOG_I("announce %s -> wav %s", vision_detection_to_string(det), wav);
    }
    else
    {
        LOG_W("announce play failed: %s", wav);
    }
}
#endif

static int vision_post_cmd(rt_uint8_t cmd, rt_uint8_t auto_on)
{
    vision_cmd_msg_t msg;

    if (g_vision.mq == RT_NULL)
    {
        return -RT_ERROR;
    }

    msg.cmd = cmd;
    msg.auto_on = auto_on;
    if (rt_mq_send(g_vision.mq, &msg, sizeof(msg)) != RT_EOK)
    {
        return -RT_EFULL;
    }

    return RT_EOK;
}

static void vision_auto_stop_timer_stop(void)
{
    if (s_auto_stop_timer != RT_NULL)
    {
        (void)rt_timer_stop(s_auto_stop_timer);
    }
    s_auto_stop_armed = RT_FALSE;
    s_auto_stop_deadline = 0;
}

static void vision_auto_stop_timer_start(void)
{
    rt_tick_t ticks;

    if (s_auto_stop_timer != RT_NULL)
    {
        (void)rt_timer_stop(s_auto_stop_timer);
    }

    if (s_auto_stop_sec == 0U)
    {
        s_auto_stop_armed = RT_FALSE;
        s_auto_stop_deadline = 0;
        return;
    }

    ticks = rt_tick_from_millisecond((rt_int32_t)s_auto_stop_sec * 1000);
    s_auto_stop_deadline = rt_tick_get() + ticks;
    s_auto_stop_armed = RT_TRUE;
    LOG_I("camera auto-stop in %u s", s_auto_stop_sec);
}

static void vision_auto_stop_timeout(void *parameter)
{
    vision_cmd_msg_t msg;

    (void)parameter;

    if (!uvc_app_is_running())
    {
        return;
    }

    LOG_I("camera auto-stop timeout (%u s)", s_auto_stop_sec);
    msg.cmd = VISION_CMD_STOP;
    msg.auto_on = 0;
    if (g_vision.mq != RT_NULL)
    {
        (void)rt_mq_send(g_vision.mq, &msg, sizeof(msg));
    }
}

static void vision_auto_stop_poll(void)
{
    if (!s_auto_stop_armed)
    {
        return;
    }

    if (!uvc_app_is_running())
    {
        vision_auto_stop_timer_stop();
        s_external_camera_adopted = RT_FALSE;
        return;
    }

    if ((rt_int32_t)(rt_tick_get() - s_auto_stop_deadline) < 0)
    {
        return;
    }

    LOG_I("camera auto-stop timeout (%u s)", s_auto_stop_sec);
    (void)vision_run_cmd_locked(VISION_CMD_STOP, 0);
}

static void vision_reset_detection_state(void)
{
    rt_mutex_take(g_vision.lock, RT_WAITING_FOREVER);
    g_vision.stable_detection = VISION_DET_NONE;
    g_vision.candidate = VISION_DET_NONE;
    g_vision.stable_count = 0;
    g_vision.last_announced = VISION_DET_NONE;
    g_vision.last_announce_tick = 0;
    g_vision.confidence = 0.0f;
    g_vision.label[0] = '\0';
    rt_mutex_release(g_vision.lock);
}

static void vision_adopt_external_camera_session(void)
{
    if (s_external_camera_adopted)
    {
        return;
    }

    s_external_camera_adopted = RT_TRUE;
    g_vision.auto_announce = RT_TRUE;
    vision_reset_detection_state();
    LOG_I("adopt external UVC session");
}

static int vision_do_start(void)
{
    int ret;

    if (uvc_app_is_running())
    {
        LOG_I("camera already running");
        g_vision.auto_announce = RT_TRUE;
        vision_reset_detection_state();
        vision_auto_stop_timer_start();
        return RT_EOK;
    }

#ifdef BSP_USING_XiaoZhi
    s_wakeword_paused_for_camera = RT_FALSE;
    if (xz_wakeword_is_enabled())
    {
        LOG_I("stop wake word while camera active");
        xz_wakeword_stop();
        s_wakeword_paused_for_camera = RT_TRUE;
    }
#endif

    ret = uvc_app_start(USBH_VIDEO_FORMAT_UNCOMPRESSED, 320, 240);
    g_vision.last_uvc_ret = ret;
    if (ret != 0)
    {
        LOG_E("uvc_app_start failed: %d", ret);
#ifdef BSP_USING_XiaoZhi
        if (s_wakeword_paused_for_camera)
        {
            (void)xz_wakeword_start();
            s_wakeword_paused_for_camera = RT_FALSE;
        }
#endif
        return ret;
    }

    g_vision.auto_announce = RT_TRUE;
    s_external_camera_adopted = RT_FALSE;
    vision_reset_detection_state();

    vision_auto_stop_timer_start();
    LOG_I("camera started");
    return RT_EOK;
}

static int vision_do_stop(void)
{
    vision_auto_stop_timer_stop();
    uvc_app_stop();

#ifdef BSP_USING_XiaoZhi
    if (s_wakeword_paused_for_camera)
    {
        (void)xz_wakeword_start();
        s_wakeword_paused_for_camera = RT_FALSE;
    }
#endif

    rt_mutex_take(g_vision.lock, RT_WAITING_FOREVER);
    g_vision.stable_detection = VISION_DET_NONE;
    g_vision.candidate = VISION_DET_NONE;
    g_vision.stable_count = 0;
    g_vision.confidence = 0.0f;
    g_vision.label[0] = '\0';
    rt_mutex_release(g_vision.lock);
    s_external_camera_adopted = RT_FALSE;

    LOG_I("camera stopped");
    return RT_EOK;
}

static void vision_update_detection(void)
{
    uvc_ai_result_t result;
    vision_detection_t raw;
    vision_detection_t prev;
    vision_detection_t announce_det = VISION_DET_NONE;
    float conf = 0.0f;
    char label[16];

    if (!uvc_app_is_running())
    {
        if (s_auto_stop_armed)
        {
            vision_auto_stop_timer_stop();
        }
        s_external_camera_adopted = RT_FALSE;
        return;
    }

    if (uvc_app_is_capture_only())
    {
        return;
    }

    if (!s_auto_stop_armed)
    {
        vision_adopt_external_camera_session();
        vision_auto_stop_timer_start();
    }

    if (!uvc_ai_app_get_result(&result))
    {
        raw = VISION_DET_NONE;
        label[0] = '\0';
    }
    else
    {
        raw = vision_pick_best(&result, &conf, label, sizeof(label));
    }

    rt_mutex_take(g_vision.lock, RT_WAITING_FOREVER);

    if (raw == g_vision.candidate)
    {
        if (g_vision.stable_count < 255)
        {
            g_vision.stable_count++;
        }
    }
    else
    {
        g_vision.candidate = raw;
        g_vision.stable_count = 1;
    }

    prev = g_vision.stable_detection;

    if (g_vision.stable_count >= VISION_STABLE_HITS)
    {
        g_vision.stable_detection = g_vision.candidate;
        g_vision.confidence = conf;
        rt_strncpy(g_vision.label, label, sizeof(g_vision.label) - 1);
        g_vision.label[sizeof(g_vision.label) - 1] = '\0';
    }

    if ((g_vision.stable_detection != prev) && (g_vision.stable_detection != VISION_DET_NONE))
    {
        announce_det = g_vision.stable_detection;
    }

    rt_mutex_release(g_vision.lock);

#ifdef BSP_USING_XiaoZhi
    if (announce_det != VISION_DET_NONE)
    {
        vision_try_announce(announce_det);
    }
#endif
}

static int vision_run_cmd_locked(rt_uint8_t cmd, rt_uint8_t auto_on)
{
    int ret = RT_EOK;

    if (g_vision_cmd_lock == RT_NULL)
    {
        return -RT_ERROR;
    }

    rt_mutex_take(g_vision_cmd_lock, RT_WAITING_FOREVER);

    switch (cmd)
    {
    case VISION_CMD_START:
        ret = vision_do_start();
        break;
    case VISION_CMD_STOP:
        ret = vision_do_stop();
#ifdef BSP_USING_XiaoZhi
        if (ret == RT_EOK)
        {
            vision_play_camera_closed_prompt();
        }
#endif
        (void)auto_on;
        break;
    case VISION_CMD_SET_AUTO:
        g_vision.auto_announce = auto_on ? RT_TRUE : RT_FALSE;
        LOG_I("auto_announce=%d", g_vision.auto_announce);
        break;
    default:
        ret = -RT_EINVAL;
        break;
    }

    rt_mutex_release(g_vision_cmd_lock);
    return ret;
}

static void vision_thread_entry(void *param)
{
    vision_cmd_msg_t msg;

    (void)param;

    while (1)
    {
        if (rt_mq_recv(g_vision.mq, &msg, sizeof(msg), rt_tick_from_millisecond(VISION_POLL_MS)) == RT_EOK)
        {
            (void)vision_run_cmd_locked(msg.cmd, msg.auto_on);
        }

        vision_auto_stop_poll();
        vision_update_detection();
    }
}

int vision_service_init(void)
{
    if (g_vision.inited)
    {
        return RT_EOK;
    }

    g_vision.lock = rt_mutex_create("vision", RT_IPC_FLAG_PRIO);
    if (g_vision.lock == RT_NULL)
    {
        return -RT_ENOMEM;
    }

    g_vision_cmd_lock = rt_mutex_create("viscmd", RT_IPC_FLAG_PRIO);
    if (g_vision_cmd_lock == RT_NULL)
    {
        rt_mutex_delete(g_vision.lock);
        g_vision.lock = RT_NULL;
        return -RT_ENOMEM;
    }

    g_vision.last_uvc_ret = 0;
    g_vision.mq = rt_mq_create("vismq", sizeof(vision_cmd_msg_t), VISION_MQ_DEPTH, RT_IPC_FLAG_FIFO);
    if (g_vision.mq == RT_NULL)
    {
        rt_mutex_delete(g_vision_cmd_lock);
        g_vision_cmd_lock = RT_NULL;
        rt_mutex_delete(g_vision.lock);
        g_vision.lock = RT_NULL;
        return -RT_ENOMEM;
    }

    g_vision.auto_announce = RT_FALSE;
    g_vision.thread = rt_thread_create("vision", vision_thread_entry, RT_NULL,
                                       VISION_THREAD_STACK, VISION_THREAD_PRIORITY, 10);
    if (g_vision.thread == RT_NULL)
    {
        rt_mq_delete(g_vision.mq);
        rt_mutex_delete(g_vision_cmd_lock);
        rt_mutex_delete(g_vision.lock);
        g_vision.mq = RT_NULL;
        g_vision_cmd_lock = RT_NULL;
        g_vision.lock = RT_NULL;
        return -RT_ENOMEM;
    }

    rt_thread_startup(g_vision.thread);

    s_auto_stop_timer = rt_timer_create("vis_tmo", vision_auto_stop_timeout, RT_NULL,
                                      rt_tick_from_millisecond((rt_int32_t)VISION_AUTO_STOP_SEC_DEF * 1000),
                                      RT_TIMER_FLAG_ONE_SHOT);
    if (s_auto_stop_timer == RT_NULL)
    {
        LOG_W("camera auto-stop timer create failed");
    }

    g_vision.inited = RT_TRUE;
    LOG_I("vision service ready (auto-stop %u s)", s_auto_stop_sec);
    return RT_EOK;
}

int vision_service_set_auto_stop_seconds(rt_uint32_t sec)
{
    if (sec > 0U)
    {
        if (sec < VISION_AUTO_STOP_SEC_MIN)
        {
            sec = VISION_AUTO_STOP_SEC_MIN;
        }
        else if (sec > VISION_AUTO_STOP_SEC_MAX)
        {
            sec = VISION_AUTO_STOP_SEC_MAX;
        }
    }

    s_auto_stop_sec = sec;
    LOG_I("camera auto-stop set to %u s", s_auto_stop_sec);

    if (uvc_app_is_running() && (s_auto_stop_sec > 0U))
    {
        vision_auto_stop_timer_start();
    }
    else
    {
        vision_auto_stop_timer_stop();
    }

    return RT_EOK;
}

rt_uint32_t vision_service_get_auto_stop_seconds(void)
{
    return s_auto_stop_sec;
}

static int vision_service_ensure_init(void)
{
    if (g_vision.inited)
    {
        return RT_EOK;
    }

    return vision_service_init();
}

int vision_service_start_camera(void)
{
    int ret;

    ret = vision_service_ensure_init();
    if (ret != RT_EOK)
    {
        return ret;
    }

    if (uvc_app_is_running())
    {
        return RT_EOK;
    }

    return vision_post_cmd(VISION_CMD_START, 0);
}

int vision_service_start_camera_sync(void)
{
    int ret;

    ret = vision_service_ensure_init();
    if (ret != RT_EOK)
    {
        return ret;
    }

    if (uvc_app_is_running())
    {
        return RT_EOK;
    }

    return vision_run_cmd_locked(VISION_CMD_START, 0);
}

int vision_service_stop_camera(void)
{
    int ret;

    ret = vision_service_ensure_init();
    if (ret != RT_EOK)
    {
        return ret;
    }

    if (!uvc_app_is_running())
    {
        return RT_EOK;
    }

    return vision_post_cmd(VISION_CMD_STOP, 0);
}

int vision_service_stop_camera_sync(void)
{
    int ret;

    ret = vision_service_ensure_init();
    if (ret != RT_EOK)
    {
        return ret;
    }

    if (!uvc_app_is_running())
    {
        return RT_EOK;
    }

    return vision_run_cmd_locked(VISION_CMD_STOP, 0);
}

rt_bool_t vision_service_camera_enabled(void)
{
    return uvc_app_is_running();
}

static rt_size_t vision_skip_punct(const char *src)
{
    if (strncmp(src, "。", 3) == 0)
    {
        return 3;
    }

    if (strncmp(src, "，", 3) == 0)
    {
        return 3;
    }

    if (strncmp(src, "、", 3) == 0)
    {
        return 3;
    }

    if (strncmp(src, "！", 3) == 0)
    {
        return 3;
    }

    if (strncmp(src, "？", 3) == 0)
    {
        return 3;
    }

    if (strncmp(src, "；", 3) == 0)
    {
        return 3;
    }

    if (strncmp(src, "：", 3) == 0)
    {
        return 3;
    }

    if ((*src == '.') || (*src == ',') || (*src == '!') || (*src == '?') ||
        (*src == ';') || (*src == ':'))
    {
        return 1;
    }

    return 0;
}

static void vision_copy_normalized(char *dst, rt_size_t dst_sz, const char *src)
{
    rt_size_t di = 0;
    rt_size_t skip;

    if ((dst == RT_NULL) || (dst_sz == 0))
    {
        return;
    }

    dst[0] = '\0';
    if (src == RT_NULL)
    {
        return;
    }

    while ((*src != '\0') && (di < (dst_sz - 1)))
    {
        if ((*src == ' ') || (*src == '\t') || (*src == '\r') || (*src == '\n'))
        {
            src++;
            continue;
        }

        skip = vision_skip_punct(src);
        if (skip > 0)
        {
            src += skip;
            continue;
        }

        if ((*src & 0x80) == 0)
        {
            dst[di++] = *src++;
        }
        else
        {
            rt_size_t n = 1;

            if (((*src & 0xE0) == 0xC0) && (src[1] != '\0'))
            {
                n = 2;
            }
            else if (((*src & 0xF0) == 0xE0) && (src[1] != '\0') && (src[2] != '\0'))
            {
                n = 3;
            }
            else if (((*src & 0xF8) == 0xF0) && (src[1] != '\0') && (src[2] != '\0') && (src[3] != '\0'))
            {
                n = 4;
            }

            if ((di + n) >= (dst_sz - 1))
            {
                break;
            }

            memcpy(&dst[di], src, n);
            di += n;
            src += n;
        }
    }

    dst[di] = '\0';
}

static rt_bool_t vision_text_has_any(const char *text, const char *const *keys, rt_size_t count)
{
    char norm[192];
    rt_size_t i;

    if (text == RT_NULL)
    {
        return RT_FALSE;
    }

    vision_copy_normalized(norm, sizeof(norm), text);

    for (i = 0; i < count; i++)
    {
        if (keys[i] == RT_NULL)
        {
            continue;
        }
        if ((strstr(text, keys[i]) != RT_NULL) || (strstr(norm, keys[i]) != RT_NULL))
        {
            return RT_TRUE;
        }
    }

    return RT_FALSE;
}

rt_bool_t vision_service_handle_voice_text(const char *text)
{
    static const char *open_keys[] = {
        "打开摄像头",
        "开启摄像头",
        "打开相机",
        "开启相机",
        "打开视觉",
        "开启视觉",
        "开始识别红绿灯",
        "开始识别",
    };
    static const char *close_keys[] = {
        "关闭摄像头",
        "关掉摄像头",
        "关闭相机",
        "关掉相机",
        "关闭摄像",
        "关掉摄像",
        "关闭视觉",
        "关掉视觉",
        "停止识别",
        "停止识别红绿灯",
        "停止摄像头",
        "停止相机",
        "关闭识别",
        "关掉识别",
    };
    static const char *announce_on_keys[] = {
        "开启播报",
        "打开播报",
        "开启提示",
    };
    static const char *announce_off_keys[] = {
        "关闭播报",
        "关掉播报",
        "关闭提示",
    };
    int ret;

    if (text == RT_NULL)
    {
        return RT_FALSE;
    }

    if (vision_text_has_any(text, announce_on_keys, sizeof(announce_on_keys) / sizeof(announce_on_keys[0])))
    {
        g_vision.auto_announce = RT_TRUE;
        LOG_I("voice: auto_announce on");
        return RT_TRUE;
    }

    if (vision_text_has_any(text, announce_off_keys, sizeof(announce_off_keys) / sizeof(announce_off_keys[0])))
    {
        g_vision.auto_announce = RT_FALSE;
        LOG_I("voice: auto_announce off");
        return RT_TRUE;
    }

    if (vision_text_has_any(text, open_keys, sizeof(open_keys) / sizeof(open_keys[0])))
    {
        ret = vision_service_start_camera_sync();
        LOG_I("voice open camera: ret=%d running=%d auto=%d",
              ret, uvc_app_is_running() ? 1 : 0, g_vision.auto_announce ? 1 : 0);
        return RT_TRUE;
    }

    if (vision_text_has_any(text, close_keys, sizeof(close_keys) / sizeof(close_keys[0])))
    {
        ret = vision_service_stop_camera_sync();
        LOG_I("voice close camera: ret=%d running=%d", ret, uvc_app_is_running() ? 1 : 0);
        return RT_TRUE;
    }

    return RT_FALSE;
}

int vision_service_set_auto_announce(rt_bool_t enabled)
{
    if (!g_vision.inited)
    {
        return -RT_ERROR;
    }

    return vision_post_cmd(VISION_CMD_SET_AUTO, enabled ? 1 : 0);
}

rt_bool_t vision_service_get_auto_announce(void)
{
    return g_vision.auto_announce;
}

int vision_service_get_status(vision_status_t *status)
{
    if (status == RT_NULL)
    {
        return -RT_EINVAL;
    }

    rt_mutex_take(g_vision.lock, RT_WAITING_FOREVER);
    status->camera_enabled = uvc_app_is_running();
    status->auto_announce = g_vision.auto_announce;
    status->stable_detection = g_vision.stable_detection;
    status->last_announced = g_vision.last_announced;
    status->confidence = g_vision.confidence;
    rt_strncpy(status->label, g_vision.label, sizeof(status->label) - 1);
    status->label[sizeof(status->label) - 1] = '\0';
    rt_mutex_release(g_vision.lock);

    return RT_EOK;
}

#ifdef RT_USING_FINSH
#include <finsh.h>

static int vision_print_cmd_result(const char *action, int ret)
{
    if (ret == RT_EOK)
    {
        if (strcmp(action, "start") == 0 && uvc_app_is_running())
        {
            rt_kprintf("vision: camera on (see [uvc_app] log)\n");
        }
        else if (strcmp(action, "stop") == 0 && !uvc_app_is_running())
        {
            rt_kprintf("vision: camera off\n");
        }
        else
        {
            rt_kprintf("vision: %s ok\n", action);
        }
        return 0;
    }

    if (ret == -RT_EFULL)
    {
        rt_kprintf("vision: %s failed, command queue full\n", action);
    }
    else if (ret == -RT_ENOMEM)
    {
        rt_kprintf("vision: %s failed, out of memory\n", action);
    }
    else
    {
        rt_kprintf("vision: %s failed (%d)\n", action, ret);
    }

    return -1;
}

static int vision_status_cmd(int argc, char **argv)
{
    vision_status_t st;
    int ret;

    (void)argc;
    (void)argv;

    ret = vision_service_ensure_init();
    if (ret != RT_EOK)
    {
        rt_kprintf("vision: service not ready (%d)\n", ret);
        return -1;
    }

    ret = vision_service_get_status(&st);
    if (ret != RT_EOK)
    {
        rt_kprintf("vision: get_status failed (%d)\n", ret);
        return -1;
    }

    rt_kprintf("camera=%s auto=%s auto_stop=%us det=%s conf=%.2f label=%s",
               st.camera_enabled ? "on" : "off",
               st.auto_announce ? "on" : "off",
               (unsigned)vision_service_get_auto_stop_seconds(),
               vision_detection_to_string(st.stable_detection),
               st.confidence,
               st.label[0] ? st.label : "-");
    if (g_vision.last_uvc_ret != 0)
    {
        rt_kprintf(" last_uvc_err=%d", g_vision.last_uvc_ret);
    }
    rt_kprintf("\n");
    return 0;
}
MSH_CMD_EXPORT_ALIAS(vision_status_cmd, vision_status_cmd, vision status);
MSH_CMD_EXPORT_ALIAS(vision_status_cmd, vision_status, vision status);

static int vision_start_cmd(int argc, char **argv)
{
    int ret;

    (void)argc;
    (void)argv;

    if (vision_service_camera_enabled())
    {
        rt_kprintf("vision: camera already on\n");
        return 0;
    }

    ret = vision_service_start_camera_sync();
    return vision_print_cmd_result("start", ret);
}
MSH_CMD_EXPORT_ALIAS(vision_start_cmd, vision_start_cmd, start vision camera);
MSH_CMD_EXPORT_ALIAS(vision_start_cmd, vision_start, start vision camera);

static int vision_stop_cmd(int argc, char **argv)
{
    int ret;

    (void)argc;
    (void)argv;

    if (!vision_service_camera_enabled())
    {
        rt_kprintf("vision: camera already off\n");
        return 0;
    }

    ret = vision_service_stop_camera_sync();
    return vision_print_cmd_result("stop", ret);
}
MSH_CMD_EXPORT_ALIAS(vision_stop_cmd, vision_stop_cmd, stop vision camera);
MSH_CMD_EXPORT_ALIAS(vision_stop_cmd, vision_stop, stop vision camera);

static int vision_auto_stop_cmd(int argc, char **argv)
{
    rt_uint32_t sec;

    if (argc < 2)
    {
        rt_kprintf("camera auto-stop: %u s (range %u..%u, 0=off)\n",
                   vision_service_get_auto_stop_seconds(),
                   VISION_AUTO_STOP_SEC_MIN, VISION_AUTO_STOP_SEC_MAX);
        rt_kprintf("usage: vision_auto_stop <seconds>\n");
        return 0;
    }

    sec = (rt_uint32_t)strtoul(argv[1], RT_NULL, 10);
    vision_service_set_auto_stop_seconds(sec);
    rt_kprintf("camera auto-stop set to %u s\n", vision_service_get_auto_stop_seconds());
    return 0;
}
MSH_CMD_EXPORT_ALIAS(vision_auto_stop_cmd, vision_auto_stop, set camera auto-stop seconds);
#endif
