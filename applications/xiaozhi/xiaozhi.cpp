/*
 * Copyright (c) 2006-2025, RT-Thread Development Team
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Change Logs:
 * Date           Author       Notes
 * 2025-12-14     RT-Thread    First version
 * 2026-05-12     integration  Reconnect: always wsock_close when pcb set; check wsock_init; no tcp_pcb cast on TLS pcb.
 */

#include "xiaozhi.h"
#include "sos_service.h"
#include "wake_word/xiaozhi_wakeword.h"
#include <lwip/apps/websocket_client.h>
#include <cJSON.h>
#include <netdev.h>
#include <webclient.h>
#include <wavplayer.h>
#include <string.h>

#define DBG_TAG "xz.ws"
#define DBG_LVL DBG_LOG
#include <rtdbg.h>

/* Configuration constants */
#define MAX_CLIENT_ID_LEN 40
#define MAX_MAC_ADDR_LEN 20
#define WEBSOCKET_RECONNECT_DELAY_MS 5000
#define WEBSOCKET_CONNECTION_TIMEOUT_MS 5000
#define NETWORK_CHECK_DELAY_MS 500
#define RETRY_DELAY_BASE_MS 1000
#define RETRY_DELAY_INCREMENT_MS 200
#define TTS_STOP_DELAY_MS 500
#define BUTTON_DEBOUNCE_MS 20
#define WAKEWORD_INIT_FLAG_RESET 0
#define TTS_SENTENCE_END_IDLE_MS 6000
#define TTS_SENTENCE_END_FALLBACK_MS 4000
#define TTS_QUESTION_FALLBACK_MS 3000
#define TTS_MEDIA_SOFT_IDLE_MS 30000
#define TTS_MEDIA_HARD_TIMEOUT_MS 120000
#define TTS_STOP_DRAIN_TIMEOUT_MS 1500
#define TTS_STOP_DRAIN_SETTLE_MS 80
#define SOS_SHORT_CANCEL_GUARD_MS 1500
#define BUTTON_DOUBLE_CLICK_MS 500

/* Global application state */
xiaozhi_app_t g_app =
    {
        .xiaozhi_tid = RT_NULL,
        .client_id = "af7ac552-9991-4b31-b660-683b210ae95f",
        .websocket_reconnect_flag = 0,
        .iot_initialized = 0,
        .last_reconnect_time = 0,
        .mac_address_string = {0},
        .client_id_string = {0},
        .ws = {0},
        .state = kDeviceStateUnknown,
        .button_event = RT_NULL,
        .wakeword_initialized_session = 0,
        .multi_turn_conversation_enabled = RT_TRUE,
        .tts_sentence_end_timer = RT_NULL,
        .tts_stop_workqueue = RT_NULL,
        .pending_listen_start = RT_FALSE,
        .pending_play_wake_sound = RT_FALSE};

static rt_timer_t s_button_long_timer = RT_NULL;
static rt_timer_t s_button_click_timer = RT_NULL;
static rt_bool_t s_button_pressed = RT_FALSE;
static rt_bool_t s_button_long_handled = RT_FALSE;
static rt_uint8_t s_button_click_count = 0;
static volatile rt_tick_t s_tts_last_activity_tick = 0;
static volatile rt_uint32_t s_tts_idle_timeout_ms = TTS_SENTENCE_END_IDLE_MS;
static volatile rt_bool_t s_tts_media_guard_enabled = RT_FALSE;
static volatile rt_tick_t s_tts_media_guard_start_tick = 0;
static volatile rt_bool_t s_tts_local_abort_active = RT_FALSE;
static volatile rt_bool_t s_tts_last_sentence_prompt = RT_FALSE;
static volatile rt_tick_t s_listen_start_tick = 0;
static volatile rt_tick_t s_sos_last_trigger_tick = 0;

#include "ui/xiaozhi_ui.h"
#include "iot/iot_c_api.h"
#include "mcp/mcp_api.h"
#ifdef BSP_USING_DEEPCRAFT_AI
#include "vision_service.h"
#endif

#ifdef BSP_USING_IPC
extern int xz_m33_wake_ipc_resume(void);
extern int xz_m33_wake_ipc_pause(void);
#endif

static void xz_wait_wake_sound_idle(const char *reason)
{
    int waited_ms = 0;

    while (wavplayer_state_get() == PLAYER_STATE_PLAYING && waited_ms < 800)
    {
        rt_thread_mdelay(20);
        waited_ms += 20;
    }

    if (waited_ms > 0)
    {
        LOG_D("Wake sound idle wait %d ms: %s", waited_ms, reason);
    }

    if (wavplayer_state_get() == PLAYER_STATE_PLAYING)
    {
        LOG_W("Wake sound still playing, stop before microphone start: %s", reason);
        (void)wavplayer_stop();
    }
}

static rt_bool_t xz_m33_wake_pause_listening(const char *reason)
{
#ifdef BSP_USING_IPC
    int ret = xz_m33_wake_ipc_pause();
    if (ret == RT_EOK)
    {
        LOG_D("M33 wake listener paused: %s", reason);
        return RT_TRUE;
    }
    else
    {
        LOG_W("M33 wake pause failed (%d): %s", ret, reason);
        return RT_FALSE;
    }
#else
    (void)reason;
    return RT_TRUE;
#endif
}

static void xz_m33_wake_resume_listening(const char *reason)
{
#ifdef BSP_USING_IPC
    int ret = xz_m33_wake_ipc_resume();
    if (ret == RT_EOK)
    {
        LOG_D("M33 wake listener resumed: %s", reason);
    }
    else if (ret > 0)
    {
        LOG_D("M33 wake resume not needed: %s", reason);
    }
    else
    {
        LOG_W("M33 wake resume failed (%d): %s", ret, reason);
    }
#else
    (void)reason;
#endif
}

static rt_bool_t xz_start_mic_for_listening(const char *reason)
{
    xz_speaker(0);
    xz_audio_wait_downlink_idle(500);
    if (!xz_m33_wake_pause_listening(reason))
    {
        rt_thread_mdelay(120);
    }
    xz_wait_wake_sound_idle(reason);
    xz_mic(1);

    if (!xz_mic_is_enabled())
    {
        LOG_W("Microphone start failed: %s", reason);
        xz_m33_wake_resume_listening("microphone start failed");
        return RT_FALSE;
    }

    return RT_TRUE;
}

/* Wake word detection callback - optimized for quick response */
void xz_wakeword_detected_callback(const char *wake_word, float confidence)
{
    LOG_D("Wake word detected: %s (confidence: %.2f%%)", wake_word, confidence * 100);

    /* Update UI to show wake word detection */
    xiaozhi_ui_chat_status("   唤醒");
    xiaozhi_ui_chat_output("我在，请说...");

    (void)xz_m33_wake_pause_listening("wake sound");

    /* Play wake sound */
    xz_play_wake_sound();

    /* Handle interruption if currently speaking */
    if (g_app.state == kDeviceStateSpeaking)
    {
        LOG_D("Wake word detected during speaking - interrupting");
        xz_speaker(0);
        rt_bool_t in_listening = (g_app.state == kDeviceStateListening) || xz_mic_is_enabled();
        if (!in_listening && g_app.state != kDeviceStateSpeaking)
        {
            g_app.state = kDeviceStateIdle;
        }
    }
    else if (g_app.state == kDeviceStateListening)
    {
        LOG_D("Wake word detected during listening - restarting");
        /* Stop current listening session */
        xz_mic(0);
        ws_send_listen_stop(&g_app.ws.clnt, g_app.ws.session_id);
        g_app.state = kDeviceStateIdle;
    }

    /* Ensure we have a WebSocket connection */
    if (!g_app.ws.is_connected)
    {
        LOG_D("Wake word detected but not connected, initiating connection...");
        xiaozhi_ui_chat_status("   连接中");
        xiaozhi_ui_chat_output("正在连接...");
        g_app.pending_listen_start = RT_TRUE;
        g_app.pending_play_wake_sound = RT_FALSE;
        reconnect_websocket();

        /* Use a shorter wait time with periodic checks for better responsiveness */
        int wait_count = 0;
        while (!g_app.ws.is_connected && wait_count < 20) // Max 2 seconds
        {
            rt_thread_mdelay(100);
            wait_count++;
        }

        if (!g_app.ws.is_connected)
        {
            LOG_E("Failed to connect after wake word detection");
            g_app.pending_listen_start = RT_FALSE;
            g_app.pending_play_wake_sound = RT_FALSE;
            xiaozhi_ui_chat_status("   连接失败");
            xiaozhi_ui_chat_output("请稍后再试");
            xz_m33_wake_resume_listening("wake connect failed");
            return;
        }
    }

    /* Ensure session is ready before starting listening */
    if (g_app.ws.session_id[0] == '\0')
    {
        LOG_D("Session not ready after wake word detection, deferring listen start");
        g_app.pending_listen_start = RT_TRUE;
        g_app.pending_play_wake_sound = RT_FALSE;
        if (xz_wakeword_is_enabled())
        {
            xz_wakeword_stop();
        }
        return;
    }

    /* Start listening mode */
    LOG_D("Starting conversation after wake word detection");
    g_app.state = kDeviceStateListening;
    g_app.pending_listen_start = RT_FALSE;
    g_app.pending_play_wake_sound = RT_FALSE;

    /* Completely stop wake word detection during conversation to avoid mic0 conflict */
    if (xz_wakeword_is_enabled())
    {
        LOG_D("Stopping wake word detection during conversation to free mic0");
        xz_wakeword_stop();
    }

    /* Enable microphone */
    if (!xz_start_mic_for_listening("wake word conversation"))
    {
        g_app.state = kDeviceStateIdle;
        xiaozhi_ui_chat_status("   就绪");
        xiaozhi_ui_chat_output("麦克风启动失败");
        return;
    }

    /* Send listen start message to server */
    if (ws_send_listen_start(&g_app.ws.clnt, g_app.ws.session_id, kListeningModeAutoStop))
    {
        /* Update UI */
        xiaozhi_ui_chat_status("   聆听中");
        xiaozhi_ui_chat_output("聆听中...");
    }
    else
    {
        LOG_W("Listen start failed after wake word detection");
        g_app.state = kDeviceStateIdle;
        xz_mic(0);
        xiaozhi_ui_chat_status("   就绪");
        xiaozhi_ui_chat_output("就绪");
        if (!xz_wakeword_is_enabled())
        {
            xz_wakeword_start();
        }
        xz_m33_wake_resume_listening("listen start failed after wake");
    }
}

/* TTS sentence end timeout handler */
static void tts_sentence_end_timeout(void *parameter)
{
    uint32_t tick = rt_tick_get();
    LOG_D("TTS sentence idle timeout at tick=%u", tick);

    /* Send event to button thread to handle the restart in non-ISR context */
    rt_err_t ev_ret = rt_event_send(g_app.button_event, TIMEOUT_EVENT);
    if (ev_ret != RT_EOK)
    {
        LOG_W("rt_event_send returned %d from timer callback", ev_ret);
    }
}

static rt_uint32_t xz_elapsed_ms_since(rt_tick_t tick)
{
    if (tick == 0)
    {
        return 0xFFFFFFFFU;
    }

    return (rt_tick_get() - tick) * 1000 / RT_TICK_PER_SECOND;
}

static rt_uint32_t xz_listen_elapsed_ms(void)
{
    if (s_listen_start_tick == 0)
    {
        return 0;
    }

    return xz_elapsed_ms_since(s_listen_start_tick);
}

static rt_bool_t xz_tts_text_is_music_hint(const char *text)
{
    if (text == RT_NULL)
    {
        return RT_FALSE;
    }

    if (strstr(text, "% play_music") != RT_NULL ||
        strstr(text, "% search_music") != RT_NULL ||
        strstr(text, "play_music") != RT_NULL ||
        strstr(text, "search_music") != RT_NULL)
    {
        return RT_TRUE;
    }

    if (strstr(text, "《") != RT_NULL && strstr(text, "》") != RT_NULL)
    {
        return RT_TRUE;
    }

    return RT_FALSE;
}

static rt_bool_t xz_tts_text_is_user_prompt(const char *text)
{
    if (text == RT_NULL)
    {
        return RT_FALSE;
    }

    return (strstr(text, "?") != RT_NULL) ||
           (strstr(text, "？") != RT_NULL) ||
           (strstr(text, "想听什么") != RT_NULL) ||
           (strstr(text, "要不要") != RT_NULL) ||
           (strstr(text, "需要我") != RT_NULL) ||
           (strstr(text, "可以吗") != RT_NULL);
}

static rt_bool_t xz_tts_text_is_media_finish(const char *text)
{
    if (text == RT_NULL)
    {
        return RT_FALSE;
    }

    return (strstr(text, "希望你喜欢") != RT_NULL) ||
           (strstr(text, "放完") != RT_NULL) ||
           (strstr(text, "播放结束") != RT_NULL) ||
           (strstr(text, "听完") != RT_NULL);
}

static void xz_tts_media_guard_enter(const char *reason)
{
    if (!s_tts_media_guard_enabled)
    {
        s_tts_media_guard_start_tick = rt_tick_get();
        LOG_I("TTS media guard enabled: %s", reason);
    }

    s_tts_media_guard_enabled = RT_TRUE;
}

static void xz_tts_media_guard_reset(const char *reason)
{
    if (s_tts_media_guard_enabled)
    {
        LOG_D("TTS media guard disabled: %s", reason);
    }

    s_tts_media_guard_enabled = RT_FALSE;
    s_tts_media_guard_start_tick = 0;
}

static void xz_restart_tts_idle_timer(rt_uint32_t timeout_ms, const char *reason)
{
    rt_tick_t timeout_tick;
    rt_err_t ret;

    if (g_app.tts_sentence_end_timer == RT_NULL)
    {
        return;
    }

    s_tts_last_activity_tick = rt_tick_get();
    s_tts_idle_timeout_ms = timeout_ms;
    timeout_tick = rt_tick_from_millisecond(timeout_ms);
    rt_timer_stop(g_app.tts_sentence_end_timer);
    rt_timer_control(g_app.tts_sentence_end_timer,
                     RT_TIMER_CTRL_SET_TIME,
                     &timeout_tick);

    ret = rt_timer_start(g_app.tts_sentence_end_timer);
    if (ret == RT_EOK)
    {
        LOG_D("Started TTS idle timer (%u ms): %s", timeout_ms, reason);
    }
    else
    {
        LOG_W("Failed to start TTS idle timer (%u ms): %s ret=%d",
              timeout_ms, reason, ret);
    }
}

static rt_uint32_t xz_current_tts_fallback_ms(void)
{
    return s_tts_media_guard_enabled ? TTS_MEDIA_SOFT_IDLE_MS :
           TTS_SENTENCE_END_FALLBACK_MS;
}

static void xz_stop_tts_idle_timer(const char *reason)
{
    if (g_app.tts_sentence_end_timer != RT_NULL)
    {
        rt_err_t ret = rt_timer_stop(g_app.tts_sentence_end_timer);
        if (ret == RT_EOK)
        {
            LOG_D("Stopped TTS idle timer: %s", reason);
        }
    }
}

static void xz_abort_local_playback(const char *reason)
{
    LOG_I("Abort local playback: %s", reason);
    s_tts_local_abort_active = RT_TRUE;
    xz_stop_tts_idle_timer(reason);
    s_tts_last_activity_tick = 0;
    s_tts_last_sentence_prompt = RT_FALSE;
    xz_tts_media_guard_reset(reason);
    xz_speaker(0);
    if (xz_mic_is_enabled())
    {
        xz_mic(0);
    }
    g_app.state = kDeviceStateIdle;
    xiaozhi_ui_chat_status("   已停止");
    xiaozhi_ui_chat_output("播放已停止");
}

/* TTS stop delayed restart work function */
static void tts_stop_restart_listening(struct rt_work *work, void *work_data)
{
    LOG_D("TTS stop delayed restart: restarting listening mode");

    /* Multi-turn conversation: keep listening without restarting wake word detection */
    g_app.state = kDeviceStateListening;
    if (!xz_start_mic_for_listening("tts delayed restart"))
    {
        g_app.state = kDeviceStateIdle;
        xiaozhi_ui_chat_status("   就绪");
        xiaozhi_ui_chat_output("麦克风启动失败");
        return;
    }

    /* Try to send listen start */
    if (ws_send_listen_start(&g_app.ws.clnt, g_app.ws.session_id, kListeningModeAutoStop))
    {
        xiaozhi_ui_chat_status("   聆听中");
        xiaozhi_ui_chat_output("聆听中...");
    }
    else
    {
        LOG_W("Listen start failed in TTS stop delayed restart");
        /* Reset state if failed */
        g_app.state = kDeviceStateIdle;
        xz_mic(0);
        xiaozhi_ui_chat_status("   就绪");
        xiaozhi_ui_chat_output("就绪");
        xz_m33_wake_resume_listening("tts delayed listen restart failed");
    }
}

/* Static work item for TTS stop restart */
static struct rt_work tts_stop_work;

/* Static timer for TTS stop delay */
static rt_timer_t tts_stop_delay_timer = RT_NULL;

/* TTS stop delay timer callback */
static void tts_stop_delay_timeout(void *parameter)
{
    LOG_D("TTS stop delay timeout, submitting work to restart listening");

    /* Submit work to restart listening */
    if (g_app.tts_stop_workqueue)
    {
        rt_workqueue_submit_work(g_app.tts_stop_workqueue, &tts_stop_work, 0);
    }
    else
    {
        LOG_W("Workqueue not available in timer callback");
        /* Fallback */
        tts_stop_restart_listening(&tts_stop_work, RT_NULL);
    }
}

/* State consistency check function */
static void ensure_state_consistency(void)
{
    /* If listening but disconnected, handle multi-turn logic */
    if (g_app.state == kDeviceStateListening && !g_app.ws.is_connected)
    {
        LOG_W("Inconsistent state detected: Listening but disconnected, fixing...\n");
        xz_mic(0);

        if (g_app.multi_turn_conversation_enabled)
        {
            /* Multi-turn: try reconnect instead of restarting wake word */
            LOG_D("Multi-turn conversation enabled, attempting to reconnect after disconnection");
            g_app.state = kDeviceStateIdle;
            xiaozhi_ui_chat_status("   连接中");
            xiaozhi_ui_chat_output("重新连接中...");
            reconnect_websocket();
        }
        else
        {
            /* Single-turn: reset to idle and restart wake word */
            g_app.state = kDeviceStateIdle;
            xiaozhi_ui_chat_status("   就绪");
            xiaozhi_ui_chat_output("就绪");

            /* Restart wake word detection after state reset */
            if (!xz_wakeword_is_enabled())
            {
                LOG_D("Restarting wake word detection after connection loss during listening");
                xz_wakeword_start();
            }
            xz_m33_wake_resume_listening("connection lost during listening");
        }
    }

    /* If speaking but disconnected, reset too */
    if (g_app.state == kDeviceStateSpeaking && !g_app.ws.is_connected)
    {
        LOG_W("Inconsistent state detected: Speaking but disconnected, fixing...\n");
        xz_speaker(0);
        xz_mic(0);
        g_app.state = kDeviceStateUnknown;
        xiaozhi_ui_chat_status("   休眠中");
        xiaozhi_ui_chat_output("等待唤醒");

        /* Keep wake word detection running in sleep mode */
        if (!xz_wakeword_is_enabled())
        {
            LOG_D("Starting wake word detection for sleep mode");
            xz_wakeword_start();
        }
        xz_m33_wake_resume_listening("connection lost during speaking");
    }

    /* Optimize: if connected but state unknown, set to idle */
    if (g_app.state == kDeviceStateUnknown && g_app.ws.is_connected && g_app.ws.session_id[0] != '\0')
    {
        LOG_D("WebSocket connected with valid session, updating state to Idle\n");
        g_app.state = kDeviceStateIdle;
        xiaozhi_ui_chat_status("   就绪");
        xiaozhi_ui_chat_output("就绪");

        /* Ensure wake word detection is running when going to idle */
        if (!xz_wakeword_is_enabled())
        {
            LOG_D("Starting wake word detection when entering idle state");
            xz_wakeword_start();
        }
        xz_m33_wake_resume_listening("idle after websocket ready");
    }
}

/* Helper functions */
char *get_mac_address(void)
{
    struct netdev *netdev = netdev_get_by_name("w0");
    if (netdev == RT_NULL)
    {
        LOG_E("Cannot find netdev w0");
        return "";
    }

    if (netdev->hwaddr_len != 6)
    {
        LOG_E("Invalid MAC address length: %d", netdev->hwaddr_len);
        return "";
    }

    rt_snprintf(g_app.mac_address_string, sizeof(g_app.mac_address_string),
                "%02x:%02x:%02x:%02x:%02x:%02x",
                netdev->hwaddr[0], netdev->hwaddr[1], netdev->hwaddr[2],
                netdev->hwaddr[3], netdev->hwaddr[4], netdev->hwaddr[5]);
    return g_app.mac_address_string;
}

char *get_client_id(void)
{
    if (g_app.client_id_string[0] == '\0')
    {
        uint32_t tick = rt_tick_get();
        uint8_t hash_input[64];
        uint8_t hash_output[32];
        int input_len = rt_snprintf((char *)hash_input, sizeof(hash_input),
                                    "%s%u", g_app.client_id, tick);

        for (int i = 0; i < 32; i++)
        {
            hash_output[i] = (uint8_t)(hash_input[i % input_len] ^ (tick >> (i % 32)));
        }

        int j = 0;
        for (int i = 0; i < 16; i++)
        {
            if (i == 4 || i == 6 || i == 8 || i == 10)
            {
                g_app.client_id_string[j++] = '-';
            }
            g_app.client_id_string[j++] = "0123456789abcdef"[hash_output[i] >> 4];
            g_app.client_id_string[j++] = "0123456789abcdef"[hash_output[i] & 0xF];
        }
        g_app.client_id_string[j] = '\0';
        LOG_D("Generated Client ID: %s", g_app.client_id_string);
    }
    return g_app.client_id_string;
}

static void xz_button_long_press_timeout(void *parameter)
{
    (void)parameter;

    if (g_app.button_event != RT_NULL)
    {
        rt_event_send(g_app.button_event, BUTTON_EVENT_LONG_PRESS);
    }
}

static void xz_button_single_click_timeout(void *parameter)
{
    (void)parameter;

    if (g_app.button_event != RT_NULL)
    {
        rt_event_send(g_app.button_event, BUTTON_EVENT_SINGLE_CLICK_TIMEOUT);
    }
}

static void xz_stop_listening_for_local_action(const char *reason)
{
    char message[256];

    if ((g_app.state != kDeviceStateListening) && !xz_mic_is_enabled())
    {
        return;
    }

    if (xz_mic_is_enabled())
    {
        xz_mic(0);
    }

    if (g_app.ws.is_connected && g_app.ws.ws_write_mutex)
    {
        rt_snprintf(message,
                    sizeof(message),
                    "{\"session_id\":\"%s\",\"type\":\"listen\",\"state\":\"stop\"}",
                    g_app.ws.session_id);

        if (rt_mutex_take(g_app.ws.ws_write_mutex, rt_tick_from_millisecond(100)) == RT_EOK)
        {
            if (g_app.ws.is_connected)
            {
                err_t result = wsock_write((wsock_state_t *)&g_app.ws.clnt,
                                           message,
                                           strlen(message),
                                           OPCODE_TEXT);
                LOG_D("local action listen stop result=%d: %s", result, reason);
            }
            rt_mutex_release(g_app.ws.ws_write_mutex);
        }
        else
        {
            LOG_W("listen stop mutex busy for local action: %s", reason);
        }
    }

    g_app.state = kDeviceStateIdle;
    s_listen_start_tick = 0;
}

static void xz_handle_button_double_click(void)
{
#ifdef BSP_USING_DEEPCRAFT_AI
    int ret;

    if (sos_service_is_active())
    {
        (void)sos_service_cancel();
        return;
    }

    g_app.pending_listen_start = RT_FALSE;
    g_app.pending_play_wake_sound = RT_FALSE;

    if (vision_service_camera_enabled())
    {
        ret = vision_service_stop_camera_sync();
        LOG_I("button double click: stop camera ret=%d", ret);
        xiaozhi_ui_chat_status("   就绪");
        if (ret == RT_EOK)
        {
            xiaozhi_ui_chat_output("VISION OFF");
        }
        else
        {
            xiaozhi_ui_chat_output("VISION FAIL");
        }
        return;
    }

    xz_stop_listening_for_local_action("button double click vision");

    ret = vision_service_start_camera_sync();
    LOG_I("button double click: start camera ret=%d", ret);
    xiaozhi_ui_chat_status("   VISION");
    if (ret == RT_EOK)
    {
        xiaozhi_ui_chat_output("VISION ON");
    }
    else
    {
        xiaozhi_ui_chat_output("VISION FAIL");
    }
#else
    xiaozhi_ui_chat_status("   就绪");
    xiaozhi_ui_chat_output("VISION N/A");
#endif
}

static void xz_handle_button_short_press(void)
{
    if (sos_service_is_active())
    {
        if ((s_sos_last_trigger_tick != 0) &&
            (xz_elapsed_ms_since(s_sos_last_trigger_tick) < SOS_SHORT_CANCEL_GUARD_MS))
        {
            LOG_D("Ignore short press cancel just after SOS trigger");
            return;
        }

        (void)sos_service_cancel();
        return;
    }

    if (!g_app.ws.is_connected)
    {
        g_app.pending_listen_start = RT_TRUE;
        g_app.pending_play_wake_sound = RT_TRUE;

        if (g_app.websocket_reconnect_flag == 1)
        {
            LOG_D("Reconnection already in progress, ignoring button press\n");
            xiaozhi_ui_chat_status("   连接中");
            xiaozhi_ui_chat_output("仍在连接中...");
            return;
        }

        LOG_D("Device not connected, initiating wake up...\n");
        xiaozhi_ui_chat_status("   连接中");
        xiaozhi_ui_chat_output("正在连接小智...");
        reconnect_websocket();
        return;
    }

    if (g_app.state == kDeviceStateSpeaking)
    {
        xz_abort_local_playback("button short press");
    }

    if (g_app.state != kDeviceStateListening)
    {
        LOG_D("Starting listening mode - short button press\n");

        g_app.pending_listen_start = RT_FALSE;
        g_app.pending_play_wake_sound = RT_FALSE;

        (void)xz_m33_wake_pause_listening("button wake sound");

        xz_play_wake_sound();

        xiaozhi_ui_chat_status("   聆听中");
        xiaozhi_ui_chat_output("聆听中...");
#ifdef LX_LITEGFX_VGLITE_ENABLE
        extern void qday_show_emoji_by_rtt_info(int index);
        qday_show_emoji_by_rtt_info(100);
#endif
        if (xz_wakeword_is_enabled())
        {
            LOG_D("Temporarily pausing wake word detection for button recording");
            xz_wakeword_stop();
        }

        if (!xz_start_mic_for_listening("button short press"))
        {
            g_app.state = kDeviceStateIdle;
            xiaozhi_ui_chat_status("   就绪");
            xiaozhi_ui_chat_output("麦克风启动失败");
            return;
        }

        if (!ws_send_listen_start(&g_app.ws.clnt, g_app.ws.session_id,
                                  kListeningModeAutoStop))
        {
            xz_mic(0);
            g_app.state = kDeviceStateIdle;
            xiaozhi_ui_chat_status("   就绪");
            xiaozhi_ui_chat_output("聆听启动失败");
            xz_m33_wake_resume_listening("button listen start failed");
        }
    }
    else
    {
        LOG_D("Already in listening mode\n");
    }
}

void xz_button_callback(void *arg)
{
    if (CYBSP_BTN_PRESSED == Cy_GPIO_Read(CYBSP_USER_BTN_PORT, CYBSP_USER_BTN_PIN))
    {
        rt_event_send(g_app.button_event, BUTTON_EVENT_PRESSED);
    }
#ifndef ExBoard_Voice
    else
    {
        rt_event_send(g_app.button_event, BUTTON_EVENT_RELEASED);
    }
#endif
}

void xz_event_thread_entry(void *param)
{
    rt_uint32_t evt;
    while (1)
    {
        rt_event_recv(g_app.button_event,
                      BUTTON_EVENT_PRESSED | BUTTON_EVENT_RELEASED |
                      BUTTON_EVENT_LONG_PRESS | BUTTON_EVENT_SINGLE_CLICK_TIMEOUT |
                      TIMEOUT_EVENT,
                      RT_EVENT_FLAG_OR | RT_EVENT_FLAG_CLEAR,
                      RT_WAITING_FOREVER, &evt);

        /* First ensure state consistency */
        ensure_state_consistency();

        if (evt & BUTTON_EVENT_PRESSED)
        {
            s_button_pressed = RT_TRUE;
            s_button_long_handled = RT_FALSE;
            if (s_button_long_timer != RT_NULL)
            {
                rt_timer_stop(s_button_long_timer);
                rt_timer_start(s_button_long_timer);
            }
        }

        if (evt & BUTTON_EVENT_LONG_PRESS)
        {
            if (s_button_pressed && !s_button_long_handled)
            {
                s_button_long_handled = RT_TRUE;
                s_button_click_count = 0;
                if (s_button_click_timer != RT_NULL)
                {
                    rt_timer_stop(s_button_click_timer);
                }
                g_app.pending_listen_start = RT_FALSE;
                g_app.pending_play_wake_sound = RT_FALSE;
                s_sos_last_trigger_tick = rt_tick_get();
                (void)sos_service_trigger(SOS_TRIGGER_BUTTON_LONG_PRESS);
            }
        }

        if (evt & BUTTON_EVENT_RELEASED)
        {
            if (s_button_long_timer != RT_NULL)
            {
                rt_timer_stop(s_button_long_timer);
            }

            if (s_button_pressed && !s_button_long_handled)
            {
                if (s_button_click_count < 2)
                {
                    s_button_click_count++;
                }

                LOG_D("button click count=%u", (unsigned)s_button_click_count);

                if (s_button_click_count >= 2)
                {
                    s_button_click_count = 0;
                    if (s_button_click_timer != RT_NULL)
                    {
                        rt_timer_stop(s_button_click_timer);
                    }
                    xz_handle_button_double_click();
                }
                else if (s_button_click_timer != RT_NULL)
                {
                    rt_timer_stop(s_button_click_timer);
                    rt_timer_start(s_button_click_timer);
                }
            }

            s_button_pressed = RT_FALSE;
        }

        if (evt & BUTTON_EVENT_SINGLE_CLICK_TIMEOUT)
        {
            if ((s_button_click_count > 0) && !s_button_pressed)
            {
                rt_uint8_t click_count = s_button_click_count;

                s_button_click_count = 0;
                if (click_count >= 2)
                {
                    xz_handle_button_double_click();
                }
                else
                {
                    xz_handle_button_short_press();
                }
            }
        }

        if (evt & TIMEOUT_EVENT)
        {
            LOG_I("Processing TTS fallback idle timeout event");

            if (g_app.state == kDeviceStateSpeaking &&
                g_app.multi_turn_conversation_enabled &&
                g_app.ws.is_connected)
            {
                rt_tick_t elapsed_tick = rt_tick_get() - s_tts_last_activity_tick;
                rt_tick_t timeout_tick = rt_tick_from_millisecond(s_tts_idle_timeout_ms);

                if (s_tts_last_activity_tick != 0 && elapsed_tick < timeout_tick)
                {
                    LOG_D("Ignoring stale TTS idle timeout, elapsed=%u ms expected=%u ms",
                          (unsigned int)(elapsed_tick * 1000 / RT_TICK_PER_SECOND),
                          (unsigned int)s_tts_idle_timeout_ms);
                    xz_restart_tts_idle_timer(s_tts_idle_timeout_ms,
                                              "stale idle event");
                    continue;
                }

                if (s_tts_media_guard_enabled)
                {
                    rt_uint32_t media_elapsed_ms = xz_elapsed_ms_since(s_tts_media_guard_start_tick);
                    rt_uint32_t idle_elapsed_ms = xz_elapsed_ms_since(s_tts_last_activity_tick);

                    if (media_elapsed_ms < TTS_MEDIA_HARD_TIMEOUT_MS)
                    {
                        if (!xz_audio_wait_downlink_idle(1200))
                        {
                            LOG_D("TTS media downlink still busy, postpone listening restart");
                            xz_restart_tts_idle_timer(xz_current_tts_fallback_ms(),
                                                      "media downlink busy");
                            continue;
                        }

                        LOG_D("TTS media guard idle, elapsed=%u ms idle=%u ms",
                              (unsigned int)media_elapsed_ms,
                              (unsigned int)idle_elapsed_ms);
                    }
                    else
                    {
                        LOG_W("TTS media guard hard timeout, elapsed=%u ms",
                              (unsigned int)media_elapsed_ms);
                    }

                    xz_tts_media_guard_reset("media timeout");
                }

                if (!xz_audio_wait_downlink_idle(1200))
                {
                    LOG_D("TTS downlink still busy, postpone listening restart");
                    xz_restart_tts_idle_timer(xz_current_tts_fallback_ms(),
                                              "downlink busy");
                    continue;
                }

                g_app.state = kDeviceStateListening;
                if (!xz_start_mic_for_listening("tts fallback idle timeout"))
                {
                    g_app.state = kDeviceStateIdle;
                    xiaozhi_ui_chat_status("   就绪");
                    xiaozhi_ui_chat_output("麦克风启动失败");
                    continue;
                }

                if (ws_send_listen_start(&g_app.ws.clnt,
                                         g_app.ws.session_id,
                                         kListeningModeAutoStop))
                {
                    xiaozhi_ui_chat_status("   聆听中");
                    xiaozhi_ui_chat_output("聆听中...");
                    LOG_D("Listen start successful after TTS fallback idle timeout");
                }
                else
                {
                    LOG_W("Listen start failed after TTS fallback idle timeout");
                    g_app.state = kDeviceStateIdle;
                    xz_mic(0);
                    xiaozhi_ui_chat_status("   就绪");
                    xiaozhi_ui_chat_output("就绪");
                    xz_m33_wake_resume_listening("sentence idle listen restart failed");
                }
            }
            else if (!g_app.ws.is_connected)
            {
                LOG_D("Skipping sentence idle timeout - WebSocket disconnected");
            }
            else
            {
                LOG_D("Skipping sentence idle timeout - state=%d multi_turn=%d",
                      g_app.state, g_app.multi_turn_conversation_enabled);
            }
        }
    }
}

void xz_button_init(void)
{
    rt_pin_mode(BUTTON_PIN, PIN_MODE_INPUT_PULLUP);
    rt_pin_write(BUTTON_PIN, PIN_HIGH);
    g_app.button_event = rt_event_create("btn_evt", RT_IPC_FLAG_FIFO);
    RT_ASSERT(g_app.button_event != RT_NULL);

    s_button_long_timer = rt_timer_create("btn_long",
                                          xz_button_long_press_timeout,
                                          RT_NULL,
                                          rt_tick_from_millisecond(BUTTON_LONG_PRESS_MS),
                                          RT_TIMER_FLAG_ONE_SHOT);
    RT_ASSERT(s_button_long_timer != RT_NULL);

    s_button_click_timer = rt_timer_create("btn_click",
                                           xz_button_single_click_timeout,
                                           RT_NULL,
                                           rt_tick_from_millisecond(BUTTON_DOUBLE_CLICK_MS),
                                           RT_TIMER_FLAG_ONE_SHOT);
    RT_ASSERT(s_button_click_timer != RT_NULL);

    rt_pin_attach_irq(BUTTON_PIN, PIN_IRQ_MODE_RISING_FALLING,
                      xz_button_callback, NULL);
    rt_pin_irq_enable(BUTTON_PIN, RT_TRUE);
    LOG_D("[Init] Button handler ready\n");
}

void xz_event_init(void)
{
    rt_thread_t tid = rt_thread_create("event_thread",
                                       xz_event_thread_entry,
                                       RT_NULL, 3 * 1024, 7, 10);
    RT_ASSERT(tid != RT_NULL);
    if (rt_thread_startup(tid) != RT_EOK)
    {
        LOG_E("Button thread startup failed\n");
        return;
    }
}

/* WebSocket communication functions */
rt_bool_t ws_send_listen_start(void *ws, char *session_id, enum ListeningMode mode)
{
    static const char *mode_str[] = {"auto_stop", "manual_stop", "always_on"};
    static char message[256];
    rt_snprintf(message, 256,
                "{\"session_id\":\"%s\",\"type\":\"listen\",\"state\":\"start\","
                "\"mode\":\"%s\"}",
                session_id, mode_str[mode]);

    if (g_app.ws.is_connected && g_app.ws.ws_write_mutex)
    {
        if (rt_mutex_take(g_app.ws.ws_write_mutex, RT_WAITING_NO) == RT_EOK)
        {
            if (g_app.ws.is_connected)
            {
                err_t result = wsock_write((wsock_state_t *)ws, message, strlen(message), OPCODE_TEXT);
                LOG_D("ws_send_listen_start result: %d\n", result);
                if (result == ERR_OK)
                {
                    /* Update state only on success, keep sync */
                    g_app.state = kDeviceStateListening;
                    s_listen_start_tick = rt_tick_get();
                    LOG_D("State updated to Listening after successful send\n");
                    rt_mutex_release(g_app.ws.ws_write_mutex);
                    return RT_TRUE;
                }
                else
                {
                    LOG_E("Failed to send listen start message: %d\n", result);
                    if (result == ERR_CLSD || result == ERR_RST)
                    {
                        g_app.ws.is_connected = 0;
                    }
                    rt_mutex_release(g_app.ws.ws_write_mutex);
                    return RT_FALSE;
                }
            }
            rt_mutex_release(g_app.ws.ws_write_mutex);
            return RT_FALSE;
        }
        else
        {
            LOG_D("WebSocket write busy, cannot send listen start\n");
            return RT_FALSE;
        }
    }
    else
    {
        LOG_E("WebSocket not connected, cannot send listen start\n");
        return RT_FALSE;
    }
}

void ws_send_listen_stop(void *ws, char *session_id)
{
    static char message[256];
    rt_snprintf(message, 256,
                "{\"session_id\":\"%s\",\"type\":\"listen\",\"state\":\"stop\"}",
                session_id);

    if (g_app.ws.is_connected && g_app.ws.ws_write_mutex)
    {
        if (rt_mutex_take(g_app.ws.ws_write_mutex, RT_WAITING_NO) == RT_EOK)
        {
            if (g_app.ws.is_connected)
            {
                err_t result = wsock_write((wsock_state_t *)ws, message, strlen(message), OPCODE_TEXT);
                LOG_D("ws_send_listen_stop result: %d\n", result);
                if (result == ERR_OK)
                {
                    /* Update state only on success, keep sync */
                    g_app.state = kDeviceStateIdle;
                    s_listen_start_tick = 0;
                    LOG_D("State updated to Idle after successful send\n");

                    /* Restart wake word detection after listen stop */
                    if (!xz_wakeword_is_enabled())
                    {
                        LOG_D("Restarting wake word detection after listen stop");
                        xz_wakeword_start();
                    }
                    xz_m33_wake_resume_listening("listen stop");
                }
                else
                {
                    LOG_E("Failed to send listen stop message: %d\n", result);
                    if (result == ERR_CLSD || result == ERR_RST)
                    {
                        g_app.ws.is_connected = 0;
                    }
                }
            }
            rt_mutex_release(g_app.ws.ws_write_mutex);
        }
        else
        {
            LOG_D("WebSocket write busy, cannot send listen stop\n");
        }
    }
    else
    {
        LOG_D("WebSocket not connected, cannot send listen stop\n");
        /* Even if disconnected, ensure correct state */
        g_app.state = kDeviceStateIdle;
        xz_m33_wake_resume_listening("listen stop while disconnected");
    }
}

void ws_send_hello(void *ws)
{
    if (g_app.ws.is_connected && g_app.ws.ws_write_mutex)
    {
        if (rt_mutex_take(g_app.ws.ws_write_mutex, RT_WAITING_NO) == RT_EOK)
        {
            if (g_app.ws.is_connected)
            {
                wsock_write((wsock_state_t *)ws, HELLO_MESSAGE,
                            strlen(HELLO_MESSAGE), OPCODE_TEXT);
            }
            rt_mutex_release(g_app.ws.ws_write_mutex);
        }
    }
    else
    {
        // LOG_E("websocket is not connected\n");
    }
}

void xz_audio_send_using_websocket(uint8_t *data, int len)
{
    if (g_app.ws.is_connected)
    {
        // Get mutex to prevent concurrent writes
        if (g_app.ws.ws_write_mutex && rt_mutex_take(g_app.ws.ws_write_mutex, RT_WAITING_NO) == RT_EOK)
        {
            // Check connection again, prevent disconnect during lock wait
            if (g_app.ws.is_connected)
            {
                err_t err = wsock_write(&g_app.ws.clnt, (const char *)data, len, OPCODE_BINARY);
                if (err != ERR_OK)
                {
                    xz_audio_diag_note_binary_fail();
                    LOG_D("wsock_write failed: %d, connection may be closing\n", err);
                    // Write failed, mark connection as disconnected
                    if (err == ERR_CLSD || err == ERR_RST)
                    {
                        g_app.ws.is_connected = 0;
                    }
                }
                else
                {
                    xz_audio_diag_note_binary_tx(len);
                }
            }
            rt_mutex_release(g_app.ws.ws_write_mutex);
        }
        else
        {
            /* Cannot get lock or not initialized, skip this send */
            xz_audio_diag_note_binary_busy();
            static rt_tick_t s_last_busy_log_tick;
            rt_tick_t now = rt_tick_get();

            if ((now - s_last_busy_log_tick) >= rt_tick_from_millisecond(1000))
            {
                s_last_busy_log_tick = now;
                LOG_D("WebSocket write busy, skip audio data\n");
            }
        }
    }
}

err_t my_wsapp_fn(int code, char *buf, size_t len)
{
    switch (code)
    {
    case WS_CONNECT:
        LOG_D("websocket connected\n");
        if ((uint16_t)(uint32_t)buf == 101)
        {
            g_app.ws.is_connected = 1;
            rt_sem_release(g_app.ws.sem);
        }
        break;
    case WS_DISCONNECT:
    {
        enum DeviceState state_before_disconnect = g_app.state;
        rt_uint32_t listen_elapsed_ms = xz_listen_elapsed_ms();

        // Get write lock to ensure no ongoing writes
        if (g_app.ws.ws_write_mutex)
        {
            rt_mutex_take(g_app.ws.ws_write_mutex, RT_WAITING_FOREVER);
        }

        /* Ignore disconnect callback during reconnection to avoid state confusion */
        if (g_app.websocket_reconnect_flag == 1)
        {
            LOG_D("Ignore disconnect during reconnect\n");
            if (g_app.ws.ws_write_mutex)
            {
                rt_mutex_release(g_app.ws.ws_write_mutex);
            }
            break;
        }
        /* Ignore disconnect callback if already disconnected */
        if (!g_app.ws.is_connected)
        {
            LOG_D("Ignore disconnect when not connected\n");
            if (g_app.ws.ws_write_mutex)
            {
                rt_mutex_release(g_app.ws.ws_write_mutex);
            }
            break;
        }

        /* Stop mic and speaker on disconnect */
        if (g_app.state == kDeviceStateListening)
        {
            xz_mic(0);
            LOG_D("Stopped microphone recording due to disconnection\n");
        }
        else if (g_app.state == kDeviceStateSpeaking)
        {
            xz_speaker(0);
            LOG_D("Stopped speaker due to disconnection\n");
        }

        /* Ensure mic is closed when entering sleep */
        xz_mic(0);

        /* Stop TTS sentence end timer if running */
        if (g_app.tts_sentence_end_timer)
        {
            rt_err_t stop_ret = rt_timer_stop(g_app.tts_sentence_end_timer);
            LOG_D("rt_timer_stop returned %d when stopping timer due to disconnection", stop_ret);
            if (stop_ret == RT_EOK)
            {
                LOG_D("Stopped TTS sentence end timer due to disconnection");
            }
        }

        xiaozhi_ui_chat_status("   休眠中");
        xiaozhi_ui_chat_output("等待唤醒");
        xiaozhi_ui_update_emoji("sleepy");
        LOG_I("WebSocket closed, state=%d mic=%d listen_elapsed=%u ms\n",
              state_before_disconnect, xz_mic_is_enabled(),
              (unsigned int)listen_elapsed_ms);
        g_app.ws.is_connected = 0;
        g_app.state = kDeviceStateUnknown;
        s_listen_start_tick = 0;

        /* Ensure wake word detection is running in sleep mode */
        if (!xz_wakeword_is_enabled())
        {
            LOG_I("Starting wake word detection after disconnection");
            xz_wakeword_start();
        }
        xz_m33_wake_resume_listening("websocket disconnected");

        /* Release write lock */
        if (g_app.ws.ws_write_mutex)
        {
            rt_mutex_release(g_app.ws.ws_write_mutex);
        }

        /* Clear reconnect timestamp for immediate retry */
        g_app.last_reconnect_time = 0;
        break;
    }
    case WS_TEXT:
        Message_handle((const uint8_t *)buf, len);
        break;
    case WS_DATA:
        xz_audio_downlink((uint8_t *)buf, len, NULL, 0);
        break;
    default:
        LOG_E("Unknown error\n");
        break;
    }
    return 0;
}

void reconnect_websocket(void)
{
    err_t result;
    uint32_t retry = 10;
    uint32_t current_time = rt_tick_get();

    /* Prevent frequent reconnects: at least 5s since last */
    if (g_app.websocket_reconnect_flag == 1)
    {
        LOG_D("Reconnection already in progress, ignoring duplicate request\n");
        return;
    }

    if (current_time - g_app.last_reconnect_time < rt_tick_from_millisecond(WEBSOCKET_RECONNECT_DELAY_MS))
    {
        LOG_D("Reconnection too frequent, ignoring request\n");
        return;
    }

    g_app.last_reconnect_time = current_time;

    /* Set reconnect flag to ignore disconnect callbacks during reconnection */
    g_app.websocket_reconnect_flag = 1;

    while (retry-- > 0)
    {
        /* With TLS, pws->pcb is altcp (not raw tcp_pcb): casting to tcp_pcb for ->state is UB and
         * produced garbage "state" values. If pcb was CLOSED/CLOSE_WAIT we skipped wsock_close,
         * then memset leaked the PCB and wsock_init could fail → wsock_connect asserted pcb!=NULL. */
        if (g_app.ws.clnt.pcb != RT_NULL)
        {
            g_app.ws.is_connected = 0;
            err_t close_result = wsock_close(&g_app.ws.clnt, WSOCK_RESULT_LOCAL_ABORT, ERR_OK);
            LOG_D("wsock_close before reconnect: %d\n", close_result);
            rt_thread_mdelay(500);
        }

        /* Ensure connection state reset */
        g_app.ws.is_connected = 0;

        if (!g_app.ws.sem)
        {
            g_app.ws.sem = rt_sem_create("xz_ws", 0, RT_IPC_FLAG_FIFO);
        }
        else
        {
            /* Reset semaphore to avoid stale signals */
            while (rt_sem_trytake(g_app.ws.sem) == RT_EOK)
                ;
        }

        char *client_id = get_client_id();

        /* Ensure WebSocket struct fully cleaned */
        memset(&g_app.ws.clnt, 0, sizeof(wsock_state_t));

        result = wsock_init(&g_app.ws.clnt, 1, 1, my_wsapp_fn);
        if (result != ERR_OK)
        {
            LOG_E("wsock_init failed: %d, retry %u\n", result, (unsigned)retry);
            uint32_t delay_ms = RETRY_DELAY_BASE_MS + (10 - retry) * RETRY_DELAY_INCREMENT_MS;
            rt_thread_mdelay(delay_ms);
            continue;
        }
        result = wsock_connect(&g_app.ws.clnt, MAX_WSOCK_HDR_LEN,
                               XIAOZHI_HOST, XIAOZHI_WSPATH,
                               LWIP_IANA_PORT_HTTPS, XIAOZHI_TOKEN, NULL,
                               "Protocol-Version: 1\r\nDevice-Id: %s\r\nClient-Id: %s\r\n",
                               get_mac_address(), client_id);
        LOG_I("Web socket connection attempt %d: %d\n", 10 - retry, result);
        if (result == 0)
        {
            /* Use longer timeout, follow best practices */
            if (rt_sem_take(g_app.ws.sem, WEBSOCKET_CONNECTION_TIMEOUT_MS) == RT_EOK)
            {
                if (g_app.ws.is_connected)
                {
                    /* Reconnection successful, clear reconnect flag */
                    g_app.websocket_reconnect_flag = 0;
                    result = wsock_write(&g_app.ws.clnt, HELLO_MESSAGE,
                                         strlen(HELLO_MESSAGE), OPCODE_TEXT);
                    LOG_I("Web socket write %d\r\n", result);
                    if (result == ERR_OK)
                    {
                        LOG_I("WebSocket reconnection successful\n");
                        return;
                    }
                    else
                    {
                        LOG_E("Failed to send hello message: %d, retrying...\n", result);
                    }
                }
                else
                {
                    LOG_E("Web socket connection established but not properly initialized, retrying...\n");
                }
            }
            else
            {
                LOG_E("Web socket connection timeout after 50 seconds, retrying...\n");
            }
        }
        else
        {
            LOG_E("Web socket connect failed: %d, retry %d remaining...\n", result, retry);
        }

        /* Optimized retry interval - reduced for faster reconnection */
        uint32_t delay_ms = RETRY_DELAY_BASE_MS + (10 - retry) * RETRY_DELAY_INCREMENT_MS; // 1s-2.8s递增
        LOG_D("Waiting %d ms before next retry...\n", delay_ms);
        rt_thread_mdelay(delay_ms);
    }

    /* Reconnection failed, clear reconnect flag */
    g_app.websocket_reconnect_flag = 0;
    LOG_E("Web socket reconnect failed after all retries\n");

    // Reset state
    g_app.state = kDeviceStateUnknown;
    xiaozhi_ui_chat_status("   连接失败");
    xiaozhi_ui_chat_output("请重试");
}

void xz_ws_audio_init(void)
{
    static uint8_t init_flag = 1;
    if (init_flag)
    {
        xz_audio_decoder_encoder_open(1);
        xz_mic_init();
        xz_button_init();
        xz_event_init();
        xz_sound_init();
        if (sos_service_init() != RT_EOK)
        {
            LOG_W("sos_service_init failed");
        }

        /* Wake word detection will be initialized after WebSocket connection */
        LOG_I("Audio system initialized successfully");

        /* Create TTS sentence end timer once here to avoid race conditions
         * Timer is one-shot and will be started on TTS start/sentence_end events */
        if (!g_app.tts_sentence_end_timer)
        {
            g_app.tts_sentence_end_timer = rt_timer_create("tts_end_timer",
                                                           tts_sentence_end_timeout,
                                                           RT_NULL,
                                                           rt_tick_from_millisecond(TTS_SENTENCE_END_IDLE_MS),
                                                           RT_TIMER_FLAG_ONE_SHOT);
            if (g_app.tts_sentence_end_timer)
            {
                LOG_D("Created TTS sentence end timer (%d ms)", TTS_SENTENCE_END_IDLE_MS);
            }
            else
            {
                LOG_E("Failed to create TTS sentence end timer");
            }
        }

        /* Create workqueue for TTS stop delayed restart */
        if (!g_app.tts_stop_workqueue)
        {
            g_app.tts_stop_workqueue = rt_workqueue_create("tts_stop_wq", 2048, RT_THREAD_PRIORITY_MAX - 1);
            if (g_app.tts_stop_workqueue)
            {
                LOG_D("Created TTS stop workqueue");
                /* Initialize the work item */
                rt_work_init(&tts_stop_work, tts_stop_restart_listening, RT_NULL);
            }
            else
            {
                LOG_E("Failed to create TTS stop workqueue");
            }
        }

        /* Create TTS stop delay timer */
        if (!tts_stop_delay_timer)
        {
            tts_stop_delay_timer = rt_timer_create("tts_stop_delay",
                                                   tts_stop_delay_timeout,
                                                   RT_NULL,
                                                   rt_tick_from_millisecond(TTS_STOP_DELAY_MS),
                                                   RT_TIMER_FLAG_ONE_SHOT);
            if (tts_stop_delay_timer)
            {
                LOG_D("Created TTS stop delay timer (%d ms)", TTS_STOP_DELAY_MS);
            }
            else
            {
                LOG_E("Failed to create TTS stop delay timer");
            }
        }

        init_flag = 0;
    }
}

/* IoT device management functions */
void send_iot_states(void)
{
    const char *state = iot_get_states_json();
    if (state == NULL)
    {
        LOG_E("Failed to get IoT states");
        return;
    }

    // Dynamically allocate buffer since state may be long
    int state_len = strlen(state);
    int msg_size = state_len + 256; // Extra space for session_id etc.
    char *msg = (char *)rt_malloc(msg_size);
    if (msg == NULL)
    {
        LOG_E("Failed to allocate memory for IoT states");
        return;
    }

    snprintf(msg, msg_size,
             "{\"session_id\":\"%s\",\"type\":\"iot\",\"update\":true,"
             "\"states\":%s}",
             g_app.ws.session_id, state);
    LOG_D("Sending IoT states:\n%s\n", msg);
    if (g_app.ws.is_connected)
    {
        wsock_write(&g_app.ws.clnt, msg, strlen(msg), OPCODE_TEXT);
    }
    else
    {
        LOG_W("websocket is not connected");
    }
    rt_free(msg);
}

void send_iot_descriptors(void)
{
    const char *desc = iot_get_descriptors_json();
    if (desc == NULL)
    {
        LOG_E("Failed to get IoT descriptors");
        return;
    }

    // Dynamically allocate buffer since descriptor may be long
    int desc_len = strlen(desc);
    int msg_size = desc_len + 256; // Extra space for session_id etc.
    char *msg = (char *)rt_malloc(msg_size);
    if (msg == NULL)
    {
        LOG_E("Failed to allocate memory for IoT descriptors");
        return;
    }

    snprintf(msg, msg_size,
             "{\"session_id\":\"%s\",\"type\":\"iot\",\"update\":true,"
             "\"descriptors\":%s}",
             g_app.ws.session_id, desc);
    LOG_D("Sending IoT descriptors:\n%s", msg);
    if (g_app.ws.is_connected)
    {
        wsock_write(&g_app.ws.clnt, msg, strlen(msg), OPCODE_TEXT);
    }
    else
    {
        LOG_W("websocket is not connected");
    }
    rt_free(msg);
}

/* Message processing functions */
char *my_json_string(cJSON *json, char *key)
{
    cJSON *item = cJSON_GetObjectItem(json, key);
    if (item && cJSON_IsString(item))
    {
        return item->valuestring;
    }
    return "";
}

void Message_handle(const uint8_t *data, uint16_t len)
{
    cJSON *root = cJSON_Parse((const char *)data);
    if (!root)
    {
        LOG_E("Error before: [%s]\n", cJSON_GetErrorPtr());
        return;
    }

    char *type = my_json_string(root, "type");

    if (strcmp(type, "hello") == 0)
    {
        char *session_id = cJSON_GetObjectItem(root, "session_id")->valuestring;
        cJSON *audio_param = cJSON_GetObjectItem(root, "audio_params");
        g_app.ws.sample_rate = cJSON_GetObjectItem(audio_param, "sample_rate")->valueint;
        g_app.ws.frame_duration = cJSON_GetObjectItem(audio_param, "frame_duration")->valueint;
        strncpy(g_app.ws.session_id, session_id, 9);
        rt_bool_t in_listening = (g_app.state == kDeviceStateListening) || xz_mic_is_enabled();
        if (!in_listening && g_app.state != kDeviceStateSpeaking)
        {
            g_app.state = kDeviceStateIdle;
        }
        xz_ws_audio_init();

        /* Initialize only on first connection */
        if (!g_app.iot_initialized)
        {
            LOG_I("Initializing IoT devices for first time\n");
            extern void iot_initialize(void);
            iot_initialize();
            g_app.iot_initialized = 1;
        }
        else
        {
            LOG_D("IoT already initialized, skipping repeated initialization\n");
        }

        /* Resend device info after each reconnect */
        send_iot_descriptors();
        send_iot_states();
        rt_bool_t pending_listen = g_app.pending_listen_start;
        if (!pending_listen && !in_listening)
        {
            xiaozhi_ui_chat_status("   等待唤醒");
            xiaozhi_ui_chat_output(" ");
            xiaozhi_ui_update_emoji("neutral");
            LOG_I("Waiting...\n");
        }
        else
        {
            LOG_I("Pending wake-up detected on hello, preparing to listen\n");
        }

        /* Initialize wake word detection once */
        if (!g_app.wakeword_initialized_session)
        {
            LOG_I("Initializing wake word detection...");
            if (xz_wakeword_init() == 0)
            {
                g_app.wakeword_initialized_session = 1;

                /* Start detection only if no pending listen */
                if (!pending_listen && !in_listening)
                {
                    if (xz_wakeword_start() == 0)
                    {
                        LOG_D("Wake word detection started successfully");
                    }
                    else
                    {
                        LOG_E("Failed to start wake word detection");
                    }
                }
            }
            else
            {
                LOG_E("Failed to initialize wake word detection");
            }
        }
        else
        {
            if (pending_listen)
            {
                if (xz_wakeword_is_enabled())
                {
                    LOG_D("Stopping wake word detection before pending listen start");
                    xz_wakeword_stop();
                }
            }
            else
            {
                /* Just ensure wake word is running */
                if (!xz_wakeword_is_enabled() && !in_listening)
                {
                    LOG_D("Restarting wake word detection");
                    xz_wakeword_start();
                }
            }
        }

        if (pending_listen)
        {
            if (g_app.state == kDeviceStateListening || g_app.state == kDeviceStateSpeaking)
            {
                g_app.pending_listen_start = RT_FALSE;
                g_app.pending_play_wake_sound = RT_FALSE;
                return;
            }

            g_app.pending_listen_start = RT_FALSE;

            if (g_app.pending_play_wake_sound)
            {
                (void)xz_m33_wake_pause_listening("pending wake sound");
                xz_play_wake_sound();
            }
            g_app.pending_play_wake_sound = RT_FALSE;

            if (xz_wakeword_is_enabled())
            {
                xz_wakeword_stop();
            }

            g_app.state = kDeviceStateListening;
            if (!xz_start_mic_for_listening("pending listen on hello"))
            {
                g_app.state = kDeviceStateIdle;
                xiaozhi_ui_chat_status("   就绪");
                xiaozhi_ui_chat_output("麦克风启动失败");
                return;
            }

            if (ws_send_listen_start(&g_app.ws.clnt, g_app.ws.session_id, kListeningModeAutoStop))
            {
                xiaozhi_ui_chat_status("   聆听中");
                xiaozhi_ui_chat_output("聆听中...");
            }
            else
            {
                LOG_W("Listen start failed after hello, falling back to idle");
                g_app.state = kDeviceStateIdle;
                xz_mic(0);
                xiaozhi_ui_chat_status("   就绪");
                xiaozhi_ui_chat_output("就绪");
                if (!xz_wakeword_is_enabled())
                {
                    xz_wakeword_start();
                }
                xz_m33_wake_resume_listening("listen start failed after hello");
            }
        }
    }
    else if (strcmp(type, "goodbye") == 0)
    {
        LOG_I("session ended, state=%d mic=%d listen_elapsed=%u ms\n",
              g_app.state, xz_mic_is_enabled(),
              (unsigned int)xz_listen_elapsed_ms());

        /* Ensure mic is closed when entering sleep */
        xz_mic(0);
        xiaozhi_ui_chat_status("   休眠中");
        xiaozhi_ui_chat_output("等待唤醒");
        xiaozhi_ui_update_emoji("sleepy");
        g_app.state = kDeviceStateUnknown;
        LOG_I("session ended\n");

        /* Reset the initialization flag for next session */
        g_app.wakeword_initialized_session = 0;
        s_listen_start_tick = 0;
        /* Keep wake word detection running in sleep mode for wake-up */
        if (!xz_wakeword_is_enabled())
        {
            LOG_I("Starting wake word detection for sleep mode");
            xz_wakeword_start();
        }
        xz_m33_wake_resume_listening("session goodbye");
    }
    else if (strcmp(type, "tts") == 0)
    {
        char *state = my_json_string(root, "state");
        if (s_tts_local_abort_active && strcmp(state, "stop") != 0)
        {
            LOG_D("Ignore TTS %s after local playback abort", state);
            cJSON_Delete(root);
            return;
        }

        if (strcmp(state, "start") == 0)
        {
            rt_bool_t was_speaking = (g_app.state == kDeviceStateSpeaking);

            if (!was_speaking)
            {
                xz_tts_media_guard_reset("tts start");
            }

            s_tts_last_activity_tick = rt_tick_get();
            s_tts_idle_timeout_ms = TTS_SENTENCE_END_IDLE_MS;
            s_tts_last_sentence_prompt = RT_FALSE;
            if (g_app.tts_sentence_end_timer)
            {
                rt_timer_stop(g_app.tts_sentence_end_timer);
            }

            if (g_app.state == kDeviceStateIdle || g_app.state == kDeviceStateListening)
            {
                /* Ensure mic off before TTS starts */
                if (g_app.state == kDeviceStateListening)
                {
                    xz_mic(0);
                }

                g_app.state = kDeviceStateSpeaking;
                s_listen_start_tick = 0;
                xiaozhi_ui_chat_status("   说话中");
                xz_speaker(1);
                LOG_D("State transitioned to Speaking, microphone stopped\n");
            }
            else
            {
                LOG_D("Already in Speaking state, ignoring duplicate start\n");
            }
        }
        else if (strcmp(state, "stop") == 0)
        {
            rt_bool_t local_abort = s_tts_local_abort_active;
            rt_bool_t was_speaking = (g_app.state == kDeviceStateSpeaking);
            s_tts_local_abort_active = RT_FALSE;
            xz_stop_tts_idle_timer("tts stop");
            s_tts_last_activity_tick = 0;
            s_tts_last_sentence_prompt = RT_FALSE;
            xz_tts_media_guard_reset("tts stop");

            if (local_abort && (g_app.state == kDeviceStateListening || xz_mic_is_enabled()))
            {
                LOG_D("Ignore TTS stop side effects after local playback abort");
                cJSON_Delete(root);
                return;
            }

            if (!was_speaking)
            {
                LOG_D("Ignore duplicate TTS stop, state=%d", g_app.state);
                cJSON_Delete(root);
                return;
            }

            rt_thread_mdelay(TTS_STOP_DRAIN_SETTLE_MS);
            if (!xz_audio_wait_downlink_idle(TTS_STOP_DRAIN_TIMEOUT_MS))
            {
                LOG_W("TTS stop before downlink drained, closing speaker anyway");
            }

            g_app.state = kDeviceStateIdle;
            xz_speaker(0);

            /* Ensure microphone is closed when conversation ends */
            if (xz_mic_is_enabled())
            {
                xz_mic(0);
            }

            /* Microphone recording should have been stopped already */
            LOG_D("TTS stopped: mic enabled=%d, wakeword enabled=%d",
                  xz_mic_is_enabled(), xz_wakeword_is_enabled());

            xiaozhi_ui_chat_status("   就绪");
            xiaozhi_ui_chat_output("就绪");
            LOG_D("TTS stopped, state reset to Idle\n");

#ifdef LX_LITEGFX_VGLITE_ENABLE
            qday_show_emoji_by_rtt_info(12);
#endif
            /* Check if multi-turn conversation is enabled */
            if (g_app.multi_turn_conversation_enabled)
            {
                /* Multi-turn conversation: start delay timer to restart listening after audio finishes */
                if (tts_stop_delay_timer)
                {
                    LOG_D("Starting TTS stop delay timer (%d ms)", TTS_STOP_DELAY_MS);
                    rt_timer_start(tts_stop_delay_timer);
                }
                else
                {
                    LOG_W("Delay timer not available, restarting listening immediately");
                    /* Fallback: restart immediately */
                    g_app.state = kDeviceStateListening;
                    if (!xz_start_mic_for_listening("tts stop restart"))
                    {
                        g_app.state = kDeviceStateIdle;
                        xiaozhi_ui_chat_status("   就绪");
                        xiaozhi_ui_chat_output("麦克风启动失败");
                        return;
                    }

                    if (ws_send_listen_start(&g_app.ws.clnt, g_app.ws.session_id, kListeningModeAutoStop))
                    {
                        xiaozhi_ui_chat_status("   聆听中");
                        xiaozhi_ui_chat_output("聆听中...");
                    }
                    else
                    {
                        LOG_W("Listen start failed in TTS stop handler");
                        g_app.state = kDeviceStateIdle;
                        xz_mic(0);
                        xiaozhi_ui_chat_status("   就绪");
                        xiaozhi_ui_chat_output("就绪");
                        xz_m33_wake_resume_listening("tts stop listen restart failed");
                    }
                }
            }
            else
            {
                /* Single-turn conversation: restart wake word detection after conversation ends */
                if (!xz_wakeword_is_enabled())
                {
                    LOG_I("Restarting wake word detection after conversation ends");
                    if (xz_wakeword_start() == 0)
                    {
                        LOG_I("Wake word detection re-enabled successfully after conversation");
                    }
                    else
                    {
                        LOG_E("Failed to re-enable wake word detection after conversation");
                    }
                }
                xz_m33_wake_resume_listening("single-turn conversation ended");
            }
        }
        else if (strcmp(state, "sentence_start") == 0)
        {
            char *tts_text = my_json_string(root, "text");
            rt_bool_t is_music_hint = xz_tts_text_is_music_hint(tts_text);
            rt_bool_t is_prompt = xz_tts_text_is_user_prompt(tts_text);
            rt_bool_t is_media_finish = xz_tts_text_is_media_finish(tts_text);

            LOG_I("tts:%s", tts_text);
            s_tts_last_sentence_prompt = is_prompt;
            if (is_media_finish)
            {
                xz_tts_media_guard_reset("media finish sentence");
            }
            else if (is_music_hint)
            {
                xz_tts_media_guard_enter("music hint");
            }

            if (g_app.multi_turn_conversation_enabled &&
                g_app.state == kDeviceStateSpeaking)
            {
                if (s_tts_media_guard_enabled)
                {
                    xz_restart_tts_idle_timer(TTS_MEDIA_SOFT_IDLE_MS,
                                              is_music_hint ? "media sentence_start" :
                                              "media sentence activity");
                }
                else
                {
                    xz_restart_tts_idle_timer(is_prompt ? TTS_QUESTION_FALLBACK_MS :
                                              TTS_SENTENCE_END_IDLE_MS,
                                              is_prompt ? "prompt sentence_start fallback" :
                                              "sentence_start fallback");
                }
            }
            /* Voice-only: do not render long TTS text on LCD */
        }
        else if (strcmp(state, "sentence_end") == 0)
        {
            /* sentence_end indicates the end of a sentence */
            LOG_D("TTS sentence ended");

            if (g_app.multi_turn_conversation_enabled &&
                g_app.state == kDeviceStateSpeaking &&
                g_app.tts_sentence_end_timer)
            {
                if (s_tts_media_guard_enabled)
                {
                    xz_restart_tts_idle_timer(TTS_MEDIA_SOFT_IDLE_MS,
                                              "media sentence_end");
                }
                else
                {
                    xz_restart_tts_idle_timer(s_tts_last_sentence_prompt ?
                                              TTS_QUESTION_FALLBACK_MS :
                                              TTS_SENTENCE_END_FALLBACK_MS,
                                              s_tts_last_sentence_prompt ?
                                              "prompt sentence_end fallback" :
                                              "sentence_end fallback");
                }
            }
        }
        else
        {
            LOG_E("Unknown tts state: %s\n", state);
        }
    }
    else if (strcmp(type, "llm") == 0)
    {
        LOG_I("llm emotion: %s", cJSON_GetObjectItem(root, "emotion")->valuestring);
        xiaozhi_ui_update_emoji(
            cJSON_GetObjectItem(root, "emotion")->valuestring);
    }
    else if (strcmp(type, "stt") == 0)
    {
        cJSON *text_item = cJSON_GetObjectItem(root, "text");

        if (text_item != RT_NULL && cJSON_IsString(text_item))
        {
            const char *stt_text = text_item->valuestring;

            LOG_I("stt:%s", stt_text);
        }
    }
    else if (strcmp(type, "iot") == 0)
    {
        LOG_D("iot command");
        cJSON *commands = cJSON_GetObjectItem(root, "commands");
        for (int i = 0; i < cJSON_GetArraySize(commands); i++)
        {
            cJSON *cmd = cJSON_GetArrayItem(commands, i);
            char *cmd_str = cJSON_PrintUnformatted(cmd);
            if (cmd_str)
            {
                iot_invoke((uint8_t *)cmd_str, strlen(cmd_str));
                send_iot_states();
                cJSON_free(cmd_str);
            }
        }
    }
    else if (strcmp(type, "mcp") == 0)
    {
        LOG_D("mcp command");
        cJSON *payload = cJSON_GetObjectItem(root, "payload");
        if (payload && cJSON_IsObject(payload))
        {
            // extern void McpServer_ParseMessage(const char *message);
            char *payload_str = cJSON_PrintUnformatted(payload);
            if (payload_str)
            {
                McpServer_ParseMessage(payload_str);
                cJSON_free(payload_str);
            }
        }
    }
    else if (strcmp(type, "error") == 0)
    {
        cJSON *message = cJSON_GetObjectItem(root, "message");
        if (message && cJSON_IsString(message))
        {
            LOG_E("Server error: %s\n", message->valuestring);
        }
        else
        {
            LOG_E("Server returned error\n");
        }
    }
    else
    {
        LOG_E("Unknown type: %s\n", type);
    }
    cJSON_Delete(root);
}

/* Network utility functions */
void svr_found_callback(const char *name, const ip_addr_t *ipaddr, void *callback_arg)
{
    if (ipaddr != NULL)
    {
        LOG_D("DNS lookup succeeded, IP: %s\n", ipaddr_ntoa(ipaddr));
    }
}

int check_internet_access(void)
{
    const char *hostname = XIAOZHI_HOST;
    ip_addr_t addr = {0};
    err_t err = dns_gethostbyname(hostname, &addr, svr_found_callback, NULL);
    return (err == ERR_OK || err == ERR_INPROGRESS) ? 1 : 0;
}

char *get_xiaozhi_ws(void)
{
    char *buffer = RT_NULL;
    int resp_status;
    struct webclient_session *session = RT_NULL;
    char *xiaozhi_url = RT_NULL;
    int content_length = -1, bytes_read = 0, content_pos = 0;

    if (!check_internet_access())
    {
        return buffer;
    }

    int size = strlen(OTA_VERSION) + MAX_CLIENT_ID_LEN +
               MAX_MAC_ADDR_LEN * 2 + 16;
    char *ota_formatted = (char *)rt_malloc(size);
    if (!ota_formatted)
    {
        goto __exit;
    }

    rt_snprintf(ota_formatted, size, OTA_VERSION, get_mac_address(),
                get_client_id(), get_mac_address());
    xiaozhi_url = (char *)rt_calloc(1, GET_URL_LEN_MAX);
    if (!xiaozhi_url)
    {
        LOG_E("No memory for xiaozhi_url!\n");
        goto __exit;
    }

    rt_snprintf(xiaozhi_url, GET_URL_LEN_MAX, GET_URI, XIAOZHI_HOST);
    session = webclient_session_create(1024);
    if (!session)
    {
        LOG_E("No memory for get header!\n");
        goto __exit;
    }

    webclient_header_fields_add(session, "Device-Id: %s \r\n", get_mac_address());
    webclient_header_fields_add(session, "Client-Id: %s \r\n", get_client_id());
    webclient_header_fields_add(session, "Content-Type: application/json \r\n");
    webclient_header_fields_add(session, "Content-length: %d \r\n",
                                strlen(ota_formatted));

    if ((resp_status = webclient_post(session, xiaozhi_url, ota_formatted,
                                      strlen(ota_formatted))) != 200)
    {
        LOG_E("webclient Post request failed, response(%d) error.\n", resp_status);
    }

    buffer = (char *)rt_calloc(1, GET_RESP_BUFSZ);
    if (!buffer)
    {
        LOG_E("No memory for data receive buffer!\n");
        goto __exit;
    }

    content_length = webclient_content_length_get(session);
    if (content_length > 0)
    {
        do
        {
            bytes_read = webclient_read(session, buffer + content_pos,
                                        content_length - content_pos > GET_RESP_BUFSZ
                                            ? GET_RESP_BUFSZ
                                            : content_length - content_pos);
            if (bytes_read <= 0)
            {
                break;
            }
            content_pos += bytes_read;
        } while (content_pos < content_length);
    }
    else
    {
        rt_free(buffer);
        buffer = NULL;
    }

__exit:
    if (xiaozhi_url)
        rt_free(xiaozhi_url);
    if (session)
        webclient_close(session);
    if (ota_formatted)
        rt_free(ota_formatted);
    return buffer;
}

int http_xiaozhi_data_parse_ws(char *json_data)
{
    cJSON *root = cJSON_Parse(json_data);
    if (!root)
    {
        LOG_E("Error before: [%s]\n", cJSON_GetErrorPtr());
        return -1;
    }

    xiaozhi_ws_connect();
    cJSON_Delete(root);
    return 0;
}

void xiaozhi_ws_connect(void)
{
    err_t err;
    uint32_t retry = 10;

    while (retry-- > 0)
    {
        /* Check network connection status */
        if (!check_internet_access())
        {
            LOG_I("Waiting internet ready... (%d retries remaining)\n", retry);
            xiaozhi_ui_chat_status("   等待网络");
            xiaozhi_ui_chat_output("检查网络连接...");
            rt_thread_mdelay(500); /* Reduced network check delay */
            continue;
        }

        /* With TLS, pcb is altcp — do not cast to tcp_pcb for ->state. Always close if set. */
        if (g_app.ws.clnt.pcb != RT_NULL)
        {
            LOG_D("Cleaning up existing WebSocket connection\n");
            wsock_close(&g_app.ws.clnt, WSOCK_RESULT_LOCAL_ABORT, ERR_OK);
            rt_thread_mdelay(200);
        }

        if (!g_app.ws.sem)
        {
            g_app.ws.sem = rt_sem_create("xz_ws", 0, RT_IPC_FLAG_FIFO);
        }

        // Create WebSocket write mutex
        if (!g_app.ws.ws_write_mutex)
        {
            g_app.ws.ws_write_mutex = rt_mutex_create("xz_ws_write", RT_IPC_FLAG_FIFO);
            if (!g_app.ws.ws_write_mutex)
            {
                LOG_E("Failed to create WebSocket write mutex\n");
                continue;
            }
        }

        err = wsock_init(&g_app.ws.clnt, 1, 1, my_wsapp_fn);
        if (err != ERR_OK)
        {
            LOG_E("wsock_init failed: %d\n", err);
            rt_thread_mdelay(500);
            continue;
        }
        char *client_id = get_client_id();
        err = wsock_connect(&g_app.ws.clnt, MAX_WSOCK_HDR_LEN,
                            XIAOZHI_HOST, XIAOZHI_WSPATH,
                            LWIP_IANA_PORT_HTTPS, XIAOZHI_TOKEN, NULL,
                            "Protocol-Version: 1\r\nDevice-Id: %s\r\nClient-Id: %s\r\n",
                            get_mac_address(), client_id);
        LOG_I("Web socket connection attempt %d: %d\n", 10 - retry, err);

        if (err == 0)
        {
            /* Connection successful, wait for handshake */
            if (rt_sem_take(g_app.ws.sem, WEBSOCKET_CONNECTION_TIMEOUT_MS) == RT_EOK)
            {
                LOG_I("WebSocket handshake completed, connected=%d\n", g_app.ws.is_connected);
                if (g_app.ws.is_connected)
                {
                    err = wsock_write(&g_app.ws.clnt, HELLO_MESSAGE,
                                      strlen(HELLO_MESSAGE), OPCODE_TEXT);
                    if (err == ERR_OK)
                    {
                        LOG_I("Initial WebSocket connection established successfully\n");
                        return;
                    }
                    else
                    {
                        LOG_E("Failed to send hello message: %d\n", err);
                    }
                }
                else
                {
                    LOG_E("WebSocket connected but not properly initialized\n");
                }
            }
            else
            {
                LOG_E("WebSocket connection timeout after 50 seconds\n");
            }
        }
        else
        {
            LOG_E("WebSocket connection failed: %d, %d retries remaining\n", err, retry);
        }

        /* Connection failed, update UI status */
        if (retry > 0)
        {
            xiaozhi_ui_chat_status("   连接失败");
            char retry_msg[64];
            rt_snprintf(retry_msg, sizeof(retry_msg), "Retrying... (%d)", 10 - retry);
            xiaozhi_ui_chat_output(retry_msg);
            rt_thread_mdelay(1000); /* Reduced retry delay for better responsiveness */
        }
    }

    /* All retries failed */
    LOG_E("WebSocket connection failed after all attempts\n");
    xiaozhi_ui_chat_status("   连接失败");
    xiaozhi_ui_chat_output("请检查网络并重试");
}

/* Application entry point */
void xiaozhi_entry(void *p)
{
    char *my_ota_version;
    while (1)
    {
        my_ota_version = get_xiaozhi_ws();
        if (my_ota_version)
        {
            http_xiaozhi_data_parse_ws(my_ota_version);
            rt_free(my_ota_version);
            break;
        }
        else
        {
            LOG_E("Waiting internet... \n");
            rt_thread_mdelay(1000);
        }
    }
}

int ws_xiaozhi_init(void)
{
    g_app.xiaozhi_tid = rt_thread_create("xiaozhi_thread", xiaozhi_entry,
                                         (void *)0x01, 1024 * 30, 15, 5);
    if (!g_app.xiaozhi_tid)
    {
        LOG_E("[%s] Create failed!\n", __FUNCTION__);
        return -RT_ENOMEM;
    }

    if (rt_thread_startup(g_app.xiaozhi_tid) != RT_EOK)
    {
        LOG_E("[%s] Startup failed!\n", __FUNCTION__);
        return -RT_ERROR;
    }

    LOG_I("[%s] Created successfully\n", __FUNCTION__);
    return RT_EOK;
}

/* Multi-turn conversation control functions */
void xz_enable_multi_turn_conversation(rt_bool_t enable)
{
    g_app.multi_turn_conversation_enabled = enable;
    LOG_I("Multi-turn conversation %s", enable ? "enabled" : "disabled");
}

rt_bool_t xz_is_multi_turn_conversation_enabled(void)
{
    return g_app.multi_turn_conversation_enabled;
}

/* Audio notification functions */
void xz_play_power_on_sound(void)
{
    LOG_I("Playing power-on sound");
    if (wavplayer_play("/webnet/power_on.wav") != 0)
    {
        LOG_W("Failed to play power-on sound");
    }
}

void xz_play_wake_sound(void)
{
    LOG_D("Playing wake sound");
    if (wavplayer_play("/webnet/ding.wav") != 0)
    {
        LOG_W("Failed to play wake sound");
    }
}

extern "C" {

rt_bool_t xiaozhi_allow_vision_auto_announce(void)
{
#ifdef BSP_USING_DEEPCRAFT_AI
    extern rt_bool_t vision_service_camera_enabled(void);

    if (!vision_service_camera_enabled())
    {
        return RT_FALSE;
    }

  /* Allow detection wav during Listening; block only cloud TTS / provisioning. */
    if ((g_app.state == kDeviceStateSpeaking) ||
        (g_app.state == kDeviceStateWifiConfiguring))
    {
        return RT_FALSE;
    }

    return RT_TRUE;
#else
    return (g_app.state == kDeviceStateIdle) ? RT_TRUE : RT_FALSE;
#endif
}

}
