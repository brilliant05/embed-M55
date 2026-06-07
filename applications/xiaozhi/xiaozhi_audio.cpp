/*
 * Copyright (c) 2006-2025, RT-Thread Development Team
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Change Logs:
 * Date           Author       Notes
 * 2025-12-14     RT-Thread    First version
 */
#include <rtdevice.h>
#include <rtconfig.h>
#include <rtthread.h>
#include "board.h"
#include "lwip/api.h"
#include "lwip/dns.h"
#include "lwip/tcpip.h"
#include "xiaozhi.h"

/* Device name configurations */
#ifndef BSP_XIAOZHI_SOUND_DEVICE_NAME
#define BSP_XIAOZHI_SOUND_DEVICE_NAME "sound0"
#endif

#ifndef BSP_XIAOZHI_MIC_DEVICE_NAME
#define BSP_XIAOZHI_MIC_DEVICE_NAME "mic0"
#endif

/* Include opus heap functions */
#ifdef __cplusplus
extern "C"
{
#endif
    extern void *opus_heap_malloc(uint32_t size);
    extern void opus_heap_free(void *p);
#ifdef __cplusplus
}
#endif

#define DBG_TAG "xz.audio"
#define DBG_LVL DBG_INFO
#include <rtdbg.h>

#define XZ_MIC_RINGBUF_FRAMES       8
#define XZ_AUDIO_LOG_INTERVAL_MS    1000

/* Global Variables */
static xz_audio_t xz_audio;
static rt_event_t mic_event = RT_NULL;
static volatile rt_uint32_t s_mic_read_packets = 0;
static volatile rt_uint32_t s_mic_read_bytes = 0;
static volatile rt_uint32_t s_mic_read_empty = 0;
static volatile rt_uint32_t s_mic_ring_overflow = 0;
static volatile rt_uint32_t s_opus_packets = 0;
static volatile rt_uint32_t s_binary_packets = 0;
static volatile rt_uint32_t s_binary_bytes = 0;
static volatile rt_uint32_t s_binary_fail = 0;
static volatile rt_uint32_t s_binary_busy = 0;
static volatile rt_uint32_t s_mic_peak = 0;
static volatile rt_uint32_t s_mic_avg_abs = 0;
static rt_tick_t s_last_no_data_tick = 0;
static rt_tick_t s_last_overflow_log_tick = 0;
static rt_tick_t s_last_speaker_busy_log_tick = 0;

void mic_thread_entry(void *param);
void xz_opus_thread_entry(void *p);

static void xz_audio_update_signal_stats(const rt_int16_t *samples, int bytes)
{
    int sample_count = bytes / (int)sizeof(rt_int16_t);
    rt_uint32_t peak = 0;
    rt_uint32_t sum_abs = 0;
    int i;

    if (samples == RT_NULL || sample_count <= 0)
    {
        return;
    }

    for (i = 0; i < sample_count; i++)
    {
        rt_int32_t sample = samples[i];
        rt_uint32_t abs_sample = (sample < 0) ? (rt_uint32_t)(-sample) : (rt_uint32_t)sample;

        if (abs_sample > peak)
        {
            peak = abs_sample;
        }

        sum_abs += abs_sample;
    }

    s_mic_peak = peak;
    s_mic_avg_abs = sum_abs / (rt_uint32_t)sample_count;
}

static int xz_audio_extract_mono(const rt_int16_t *input,
                                 int input_bytes,
                                 rt_int16_t *output,
                                 int output_bytes)
{
#ifdef ENABLE_STEREO_INPUT_FEED
    int input_samples = input_bytes / (int)sizeof(rt_int16_t);
    int mono_samples = input_samples / 2;
    int max_samples = output_bytes / (int)sizeof(rt_int16_t);
    int i;

    if (mono_samples > max_samples)
    {
        mono_samples = max_samples;
    }

    for (i = 0; i < mono_samples; i++)
    {
        output[i] = input[(i * 2) + 1];
    }

    return mono_samples * (int)sizeof(rt_int16_t);
#else
    int copy_bytes = input_bytes;

    if (copy_bytes > output_bytes)
    {
        copy_bytes = output_bytes;
    }

    rt_memcpy(output, input, copy_bytes);
    return copy_bytes;
#endif
}

/* Audio Initialization */
void xz_sound_init(void)
{
    xz_audio_t *thiz = &xz_audio;
    thiz->rt_audio_dev = rt_device_find(BSP_XIAOZHI_SOUND_DEVICE_NAME);
    struct rt_audio_caps sound_dev_arg;
    sound_dev_arg.main_type = AUDIO_TYPE_OUTPUT;
    sound_dev_arg.sub_type = AUDIO_DSP_PARAM;
    sound_dev_arg.udata.value = 30;
    struct rt_audio_configure audio_configure;
    audio_configure.channels = 1;
    audio_configure.samplebits = 16;
    audio_configure.samplerate = 16000;
    sound_dev_arg.udata.config = audio_configure;
    rt_device_control(thiz->rt_audio_dev, AUDIO_CTL_CONFIGURE, &sound_dev_arg);

    rt_device_open(thiz->rt_audio_dev, RT_DEVICE_OFLAG_WRONLY);
}

int xz_mic_init(void)
{
    xz_audio_t *thiz = &xz_audio;
    thiz->rt_mic_dev = rt_device_find(BSP_XIAOZHI_MIC_DEVICE_NAME);
    if (thiz->rt_mic_dev == RT_NULL)
    {
        LOG_E("Audio: microphone device %s not found", BSP_XIAOZHI_MIC_DEVICE_NAME);
        return -RT_ERROR;
    }

    thiz->is_rx_enable = 0;  /* Initialize as disabled */

    struct rt_audio_caps mic_dev_arg;
    mic_dev_arg.main_type = AUDIO_TYPE_MIXER;
    mic_dev_arg.sub_type = AUDIO_MIXER_VOLUME;
    mic_dev_arg.udata.value = 30;
    rt_device_control(thiz->rt_mic_dev, AUDIO_CTL_CONFIGURE, &mic_dev_arg);

    mic_event = rt_event_create("mic_evt", RT_IPC_FLAG_FIFO);
    RT_ASSERT(mic_event != RT_NULL);
    LOG_I("xz_mic_init");

    rt_thread_t tid = rt_thread_create("mic_thread", mic_thread_entry,
                                       RT_NULL, 1024 * 2, 6, 10);
    RT_ASSERT(tid != RT_NULL);
    rt_thread_startup(tid);

    return RT_EOK;
}

/* Microphone Functions */
void xz_mic_open(xz_audio_t *thiz)
{
    if (!thiz->is_rx_enable)
    {
        if (rt_device_open(thiz->rt_mic_dev, RT_DEVICE_OFLAG_RDONLY) == RT_EOK)
        {
            if (thiz->rb_opus_encode_input != RT_NULL)
            {
                rt_ringbuffer_reset(thiz->rb_opus_encode_input);
            }
            s_last_overflow_log_tick = 0;
            s_mic_read_packets = 0;
            s_mic_read_bytes = 0;
            s_mic_read_empty = 0;
            s_mic_ring_overflow = 0;
            s_opus_packets = 0;
            s_binary_packets = 0;
            s_binary_bytes = 0;
            s_binary_fail = 0;
            s_binary_busy = 0;
            s_mic_peak = 0;
            s_mic_avg_abs = 0;
            s_last_no_data_tick = 0;
            rt_event_send(mic_event, MIC_EVENT_OPEN);
            LOG_I("Audio: Microphone opened successfully");
            thiz->is_rx_enable = 1;
        }
        else
        {
            LOG_E("Audio: Failed to open microphone device");
        }
    }
    else
    {
        LOG_D("Microphone already enabled");
    }
}

void xz_mic_close(xz_audio_t *thiz)
{
    if (thiz->is_rx_enable)
    {
        rt_event_send(mic_event, MIC_EVENT_CLOSE);
        rt_device_close(thiz->rt_mic_dev);
        LOG_I("Audio: Microphone closed");
        thiz->is_rx_enable = 0;
    }
    else
    {
        LOG_D("Audio: Microphone already disabled");
    }
}

void xz_mic(int on)
{
    xz_audio_t *thiz = &xz_audio;
    if (on)
    {
        xz_mic_open(thiz);
    }
    else
    {
        xz_mic_close(thiz);
    }
}

/* Get microphone enable status */
int xz_mic_is_enabled(void)
{
    return xz_audio.is_rx_enable ? 1 : 0;
}

/* Speaker Functions */
void xz_speaker_open(xz_audio_t *thiz)
{
    thiz->is_tx_enable = 1;
}

void xz_speaker_close(xz_audio_t *thiz)
{
    LOG_D("speaker off");
    LOG_D("\u5f85\u547d\u4e2d...");
    thiz->is_tx_enable = 0;
    rt_slist_t *idle;
    rt_enter_critical();
    while (1)
    {
        idle = rt_slist_first(&thiz->downlink_decode_busy);
        if (idle)
        {
            rt_slist_remove(&thiz->downlink_decode_busy, idle);
            rt_slist_append(&thiz->downlink_decode_idle, idle);
        }
        else
        {
            break;
        }
    }
    rt_exit_critical();
}

void xz_speaker(int on)
{
    xz_audio_t *thiz = &xz_audio;
    if (on)
    {
        xz_speaker_open(thiz);
    }
    else
    {
        xz_speaker_close(thiz);
    }
}

/* Audio Processing */
void mic_thread_entry(void *param)
{
    rt_uint32_t evt = 0;
    rt_int16_t buffer[512] = {0};
    rt_int16_t mono_buffer[256] = {0};
    int length = 0;

    while (1)
    {
        if (rt_event_recv(mic_event, MIC_EVENT_OPEN,
                          RT_EVENT_FLAG_OR | RT_EVENT_FLAG_CLEAR,
                          RT_WAITING_FOREVER, &evt) == RT_EOK)
        {
            while (1)
            {
                rt_event_recv(mic_event, MIC_EVENT_CLOSE,
                              RT_EVENT_FLAG_OR | RT_EVENT_FLAG_CLEAR,
                              RT_WAITING_NO, &evt);
                if (evt & MIC_EVENT_CLOSE)
                {
                    break;
                }
                length = rt_device_read(xz_audio.rt_mic_dev, 0, buffer, sizeof(buffer));
                if (length > 0)
                {
                    rt_size_t put_len;
                    int mono_length;

                    mono_length = xz_audio_extract_mono(buffer, length,
                                                        mono_buffer,
                                                        sizeof(mono_buffer));
                    if (mono_length <= 0)
                    {
                        continue;
                    }

                    xz_audio_update_signal_stats(mono_buffer, mono_length);
                    s_mic_read_packets++;
                    s_mic_read_bytes += (rt_uint32_t)mono_length;
                    put_len = rt_ringbuffer_put(xz_audio.rb_opus_encode_input,
                                                (uint8_t *)mono_buffer, mono_length);
                    if (put_len < (rt_size_t)mono_length)
                    {
                        rt_tick_t now = rt_tick_get();

                        s_mic_ring_overflow++;
                        if ((s_last_overflow_log_tick == 0) ||
                            (now - s_last_overflow_log_tick) >=
                            rt_tick_from_millisecond(XZ_AUDIO_LOG_INTERVAL_MS))
                        {
                            LOG_W("Audio: mic ringbuffer overflow, put=%u len=%d rb=%u",
                                  (unsigned int)put_len, mono_length,
                                  (unsigned int)rt_ringbuffer_data_len(xz_audio.rb_opus_encode_input));
                            s_last_overflow_log_tick = now;
                        }
                        rt_thread_mdelay(5);
                    }

                    if (rt_ringbuffer_data_len(xz_audio.rb_opus_encode_input) >= XZ_MIC_FRAME_LEN)
                    {
                        rt_event_send(xz_audio.event, XZ_EVENT_MIC_RX);
                    }
                }
                else
                {
                    rt_tick_t now = rt_tick_get();

                    s_mic_read_empty++;
                    if ((s_last_no_data_tick == 0) ||
                        ((now - s_last_no_data_tick) > RT_TICK_PER_SECOND))
                    {
                        LOG_W("Audio: mic read no data, empty=%u enabled=%d",
                              s_mic_read_empty, xz_audio.is_rx_enable);
                        s_last_no_data_tick = now;
                    }
                    rt_thread_mdelay(1);
                }
            }
        }
    }
}

void xz_opus_thread_entry(void *p)
{
    int err;
    xz_audio_t *thiz = &xz_audio;
    thiz->decoder = opus_decoder_create(24000, 1, &err);
    RT_ASSERT(thiz->decoder);
    thiz->encoder = opus_encoder_create(16000, 1, OPUS_APPLICATION_VOIP, &err);
    RT_ASSERT(thiz->encoder);

    opus_encoder_ctl(thiz->encoder, OPUS_SET_EXPERT_FRAME_DURATION(OPUS_FRAMESIZE_60_MS));
    opus_encoder_ctl(thiz->encoder, OPUS_SET_VBR(1));
    opus_encoder_ctl(thiz->encoder, OPUS_SET_VBR_CONSTRAINT(1));
    opus_encoder_ctl(thiz->encoder, OPUS_SET_BITRATE(16000));
    opus_encoder_ctl(thiz->encoder, OPUS_SET_SIGNAL(OPUS_SIGNAL_VOICE));
    opus_encoder_ctl(thiz->encoder, OPUS_SET_COMPLEXITY(0));
    opus_encoder_ctl(thiz->encoder, OPUS_SET_LSB_DEPTH(16));
    opus_encoder_ctl(thiz->encoder, OPUS_SET_DTX(0));
    opus_encoder_ctl(thiz->encoder, OPUS_SET_INBAND_FEC(0));
    opus_encoder_ctl(thiz->encoder, OPUS_SET_PACKET_LOSS_PERC(0));
    opus_encoder_ctl(thiz->encoder, OPUS_SET_PREDICTION_DISABLED(0));
    opus_encoder_ctl(thiz->encoder, OPUS_SET_MAX_BANDWIDTH(OPUS_BANDWIDTH_WIDEBAND));
    opus_encoder_ctl(thiz->encoder, OPUS_SET_BANDWIDTH(OPUS_AUTO));

    while (!thiz->is_exit)
    {
        rt_uint32_t evt = 0;
        rt_event_recv(thiz->event, XZ_EVENT_ALL,
                      RT_EVENT_FLAG_OR | RT_EVENT_FLAG_CLEAR,
                      RT_WAITING_FOREVER, &evt);

        if ((evt & XZ_EVENT_MIC_RX) && thiz->is_rx_enable)
        {
            rt_ringbuffer_get(thiz->rb_opus_encode_input, (uint8_t *)&thiz->encode_in[0], XZ_MIC_FRAME_LEN);
            opus_int32 len = opus_encode(thiz->encoder, (const opus_int16 *)thiz->encode_in,
                                         XZ_MIC_FRAME_SAMPLES, thiz->encode_out, XZ_MIC_FRAME_LEN);
            if (len < 0 || len > XZ_MIC_FRAME_LEN)
            {
                LOG_E("opus_encode len=%d", len);
                RT_ASSERT(0);
            }
            s_opus_packets++;
            xz_audio_send_using_websocket(thiz->encode_out, len);
        }

        if ((evt & XZ_EVENT_DOWNLINK) && thiz->is_tx_enable)
        {
            rt_slist_t *decode;
            rt_enter_critical();
            decode = rt_slist_first(&thiz->downlink_decode_busy);
            rt_exit_critical();
            xz_decode_queue_t *queue = rt_container_of(decode, xz_decode_queue_t, node);
            opus_int32 res = opus_decode(thiz->decoder, (const uint8_t *)queue->data,
                                         queue->data_len, thiz->downlink_decode_out,
                                         XZ_SPK_FRAME_LEN / 2, 0);
            if (res < 0)
            {
                LOG_E("Opus decode error: %d", res);
            }
            rt_device_write(thiz->rt_audio_dev, 0, (char *)thiz->downlink_decode_out, XZ_SPK_FRAME_LEN);

            uint8_t need_decode_again = 0;
            rt_enter_critical();
            rt_slist_remove(&thiz->downlink_decode_busy, decode);
            rt_slist_append(&thiz->downlink_decode_idle, decode);
            if (rt_slist_first(&thiz->downlink_decode_busy))
            {
                need_decode_again = true;
            }
            rt_exit_critical();

            if (need_decode_again)
                rt_event_send(thiz->event, XZ_EVENT_DOWNLINK);
        }
    }

    if (thiz->encoder)
        opus_encoder_destroy(thiz->encoder);
    if (thiz->decoder)
        opus_decoder_destroy(thiz->decoder);

    LOG_D("---xz thread exit---");
}

void xz_audio_decoder_encoder_open(uint8_t is_websocket)
{
    xz_audio_t *thiz = &xz_audio;
    if (!thiz->inited)
    {
        thiz->is_websocket = is_websocket;
        thiz->event = rt_event_create("xzaudio", RT_IPC_FLAG_FIFO);
        RT_ASSERT(thiz->event);
        rt_slist_init(&thiz->downlink_decode_idle);
        rt_slist_init(&thiz->downlink_decode_busy);
        for (int i = 0; i < XZ_DOWNLINK_QUEUE_NUM; i++)
        {
            thiz->downlink_queue[i].size = 256;
            thiz->downlink_queue[i].data =
                (uint8_t *)opus_heap_malloc(thiz->downlink_queue[i].size);
            RT_ASSERT(thiz->downlink_queue[i].data);

            // 将新分配的队列节点添加到空闲队列中
            rt_slist_append(&thiz->downlink_decode_idle,
                            &thiz->downlink_queue[i].node);
        }

        thiz->rb_opus_encode_input = rt_ringbuffer_create(XZ_MIC_FRAME_LEN * XZ_MIC_RINGBUF_FRAMES);
        RT_ASSERT(thiz->rb_opus_encode_input);

        thiz->thread = rt_thread_create("opus", xz_opus_thread_entry, NULL,
                                        1024 * 35, 8, 10);
        RT_ASSERT(thiz->thread != RT_NULL);
        rt_thread_startup(thiz->thread);

        thiz->inited = 1;
    }
}

void xz_audio_decoder_encoder_close(void)
{
    xz_audio_t *thiz = &xz_audio;
    thiz->is_exit = 1;
    while (rt_thread_find("opus"))
    {
        LOG_D("wait thread opus exit");
        rt_thread_mdelay(100);
    }

    rt_ringbuffer_destroy(thiz->rb_opus_encode_input);
    rt_event_delete(thiz->event);

    for (int i = 0; i < XZ_DOWNLINK_QUEUE_NUM; i++)
    {
        if (thiz->downlink_queue[i].data)
        {
            opus_heap_free(thiz->downlink_queue[i].data);
            thiz->downlink_queue[i].data = NULL;
        }
    }
}

/* Downlink Handling */
void xz_audio_downlink(uint8_t *data, uint32_t size, uint32_t *aes_value, uint8_t need_aes)
{
    xz_audio_t *thiz = &xz_audio;
    rt_slist_t *idle;
    int try_times = 0;

    if (!thiz->inited || !thiz->is_tx_enable)
        return;

wait_speaker:
    rt_enter_critical();
    idle = rt_slist_first(&thiz->downlink_decode_idle);
    if (!idle)
    {
        rt_tick_t now = rt_tick_get();

        rt_exit_critical();
        if ((s_last_speaker_busy_log_tick == 0) ||
            (now - s_last_speaker_busy_log_tick) >=
            rt_tick_from_millisecond(XZ_AUDIO_LOG_INTERVAL_MS))
        {
            LOG_D("speaker busy");
            s_last_speaker_busy_log_tick = now;
        }
        try_times++;
        if (try_times < 20)
        {
            rt_thread_mdelay(5);
            goto wait_speaker;
        }
        return;
    }
    rt_slist_remove(&thiz->downlink_decode_idle, idle);
    rt_exit_critical();

    xz_decode_queue_t *queue = rt_container_of(idle, xz_decode_queue_t, node);
    if (queue->size < size + 16)
    {
        if (queue->data)
            opus_heap_free(queue->data);
        queue->size = size + 16;
        queue->data = (uint8_t *)opus_heap_malloc(queue->size);
        if (queue->data == RT_NULL)
        {
            LOG_E("malloc failed");
            rt_enter_critical();
            rt_slist_append(&thiz->downlink_decode_idle, idle);
            rt_exit_critical();
            return;
        }
    }
    queue->data_len = size;
    rt_memcpy(queue->data, data, size);

    rt_enter_critical();
    rt_slist_append(&thiz->downlink_decode_busy, idle);
    rt_exit_critical();
    rt_event_send(thiz->event, XZ_EVENT_DOWNLINK);
}

void xz_audio_diag_note_binary_tx(int len)
{
    s_binary_packets++;
    s_binary_bytes += (rt_uint32_t)len;
}

void xz_audio_diag_note_binary_fail(void)
{
    s_binary_fail++;
}

void xz_audio_diag_note_binary_busy(void)
{
    s_binary_busy++;
}

rt_bool_t xz_audio_wait_downlink_idle(rt_uint32_t timeout_ms)
{
    xz_audio_t *thiz = &xz_audio;
    rt_tick_t deadline = rt_tick_get() + rt_tick_from_millisecond(timeout_ms);

    if (!thiz->inited)
    {
        return RT_TRUE;
    }

    while ((rt_int32_t)(deadline - rt_tick_get()) > 0)
    {
        rt_slist_t *busy;
        rt_bool_t has_busy;

        rt_enter_critical();
        busy = rt_slist_first(&thiz->downlink_decode_busy);
        has_busy = (busy != RT_NULL) ? RT_TRUE : RT_FALSE;
        rt_exit_critical();

        if (!has_busy)
        {
            return RT_TRUE;
        }

        rt_thread_mdelay(10);
    }

    LOG_W("downlink still busy after %u ms", timeout_ms);
    return RT_FALSE;
}

static void xz_audio_diag(int argc, char **argv)
{
    (void)argc;
    (void)argv;

    rt_kprintf("pcm_packets=%u pcm_bytes=%u empty=%u rb_overflow=%u peak=%u avg=%u\r\n",
               s_mic_read_packets, s_mic_read_bytes,
               s_mic_read_empty, s_mic_ring_overflow,
               s_mic_peak, s_mic_avg_abs);
    rt_kprintf("opus_packets=%u binary_packets=%u binary_bytes=%u fail=%u busy=%u enabled=%d\r\n",
               s_opus_packets, s_binary_packets, s_binary_bytes,
               s_binary_fail, s_binary_busy, xz_mic_is_enabled());
}
MSH_CMD_EXPORT(xz_audio_diag, Show XiaoZhi audio uplink diagnostics);
