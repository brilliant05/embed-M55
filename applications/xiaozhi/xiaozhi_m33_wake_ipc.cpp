#include <rtthread.h>
#include <rtdevice.h>
#include <string.h>

#define LOG_TAG "xz.m33wake"
#define LOG_LVL LOG_LVL_DBG
#include <rtdbg.h>

#include "xiaozhi.h"
#include "wake_word/xiaozhi_wakeword.h"
#include "drv_ipc.h"

#define XZ_IPC_TAG       0x585AU     /* XZ */
#define XZ_IPC_WAKE      0x574BU     /* WK */
#define XZ_IPC_RESUME    0x5253U     /* RS */
#define XZ_IPC_PAUSE     0x5053U     /* PS */
#define XZ_IPC_RESUME_ACK 0x5241U    /* RA */
#define XZ_IPC_PAUSE_ACK 0x5041U     /* PA */

#define M33_WAKE_EVT_PAUSE_ACK  (1U << 0)
#define M33_WAKE_EVT_RESUME_ACK (1U << 1)
#define M33_WAKE_ACK_TIMEOUT_MS 600

static rt_device_t s_ipc_dev = RT_NULL;
static rt_thread_t s_ipc_thread = RT_NULL;
static rt_event_t s_ack_event = RT_NULL;
static rt_uint32_t s_seq = 0;
static volatile rt_bool_t s_waiting_resume = RT_FALSE;

static int m33_wake_ipc_open(void)
{
    s_ipc_dev = edge_ipc_device_find();
    if (s_ipc_dev == RT_NULL)
    {
        if (edge_ipc_device_register() != RT_EOK)
        {
            LOG_E("IPC register failed");
            return -RT_ERROR;
        }

        s_ipc_dev = edge_ipc_device_find();
    }

    if (s_ipc_dev == RT_NULL)
    {
        LOG_E("IPC device not found");
        return -RT_ERROR;
    }

    if (rt_device_open(s_ipc_dev, RT_DEVICE_OFLAG_RDWR) != RT_EOK)
    {
        LOG_E("IPC open failed");
        return -RT_ERROR;
    }

    return RT_EOK;
}

static int m33_wake_ipc_send(rt_uint16_t event)
{
    edge_rc_frame_t frame;

    if (s_ipc_dev == RT_NULL)
    {
        return -RT_ERROR;
    }

    memset(&frame, 0, sizeof(frame));
    frame.client_id = CM33_IPC_PIPE_CLIENT_ID;
    frame.role = RC_ROLE_M55_ECHO;
    frame.magic = RC_MAGIC_WORD;
    frame.seq = ++s_seq;
    frame.channel[0] = XZ_IPC_TAG;
    frame.channel[1] = event;
    frame.checksum = edge_rc_checksum(&frame);

    if (rt_device_write(s_ipc_dev, 0, &frame, 1) != 1)
    {
        LOG_W("IPC send failed event=0x%04x", event);
        return -RT_ERROR;
    }

    LOG_D("IPC send event=0x%04x seq=%lu", event, s_seq);
    return RT_EOK;
}

static void m33_wake_ipc_clear_ack(rt_uint32_t ack_event)
{
    rt_uint32_t evt;

    if (s_ack_event != RT_NULL)
    {
        (void)rt_event_recv(s_ack_event,
                            ack_event,
                            RT_EVENT_FLAG_OR | RT_EVENT_FLAG_CLEAR,
                            RT_WAITING_NO,
                            &evt);
    }
}

static int m33_wake_ipc_wait_ack(rt_uint32_t ack_event,
                                 rt_uint32_t timeout_ms,
                                 const char *name)
{
    rt_uint32_t evt;

    if (s_ack_event == RT_NULL)
    {
        return -RT_ERROR;
    }

    if (rt_event_recv(s_ack_event,
                      ack_event,
                      RT_EVENT_FLAG_OR | RT_EVENT_FLAG_CLEAR,
                      rt_tick_from_millisecond(timeout_ms),
                      &evt) == RT_EOK)
    {
        LOG_D("M33 wake %s ack received", name);
        return RT_EOK;
    }

    LOG_W("M33 wake %s ack timeout after %u ms", name, timeout_ms);
    return -RT_ETIMEOUT;
}

int xz_m33_wake_ipc_resume(void)
{
    if (!s_waiting_resume)
    {
        return 1;
    }

    m33_wake_ipc_clear_ack(M33_WAKE_EVT_RESUME_ACK);
    int ret = m33_wake_ipc_send(XZ_IPC_RESUME);
    if (ret == RT_EOK)
    {
        if (rt_thread_self() == s_ipc_thread)
        {
            s_waiting_resume = RT_FALSE;
            LOG_D("M33 wake resume sent from IPC thread, skip ack wait");
        }
        else
        {
            ret = m33_wake_ipc_wait_ack(M33_WAKE_EVT_RESUME_ACK,
                                        M33_WAKE_ACK_TIMEOUT_MS,
                                        "resume");
            if (ret == RT_EOK)
            {
                s_waiting_resume = RT_FALSE;
            }
        }
    }

    return ret;
}

int xz_m33_wake_ipc_pause(void)
{
    if (s_waiting_resume)
    {
        LOG_D("M33 wake listener already paused");
        return RT_EOK;
    }

    m33_wake_ipc_clear_ack(M33_WAKE_EVT_PAUSE_ACK);
    int ret = m33_wake_ipc_send(XZ_IPC_PAUSE);
    if (ret == RT_EOK)
    {
        ret = m33_wake_ipc_wait_ack(M33_WAKE_EVT_PAUSE_ACK,
                                    M33_WAKE_ACK_TIMEOUT_MS,
                                    "pause");
        if (ret == RT_EOK)
        {
            s_waiting_resume = RT_TRUE;
        }
    }

    return ret;
}

static rt_bool_t m33_wake_is_valid_frame(const edge_rc_frame_t *frame)
{
    if (frame->magic != RC_MAGIC_WORD ||
        frame->role != RC_ROLE_M33 ||
        edge_rc_checksum(frame) != frame->checksum)
    {
        return RT_FALSE;
    }

    return (frame->channel[0] == XZ_IPC_TAG);
}

static void m33_wake_ipc_thread_entry(void *parameter)
{
    edge_rc_frame_t frame;

    (void)parameter;

    if (m33_wake_ipc_open() != RT_EOK)
    {
        return;
    }

    LOG_I("M33 wake IPC listener started");

    while (1)
    {
        if (rt_device_read(s_ipc_dev, 0, &frame, 1) == 1)
        {
            if (!m33_wake_is_valid_frame(&frame))
            {
                continue;
            }

            if (frame.channel[1] == XZ_IPC_WAKE)
            {
                LOG_I("Wake event received from M33 seq=%lu", frame.seq);
                s_waiting_resume = RT_TRUE;
                xz_wakeword_detected_callback("m33-xiaozhi", 1.0f);
            }
            else if (frame.channel[1] == XZ_IPC_PAUSE_ACK)
            {
                LOG_I("Pause ack received from M33 seq=%lu", frame.seq);
                if (s_ack_event != RT_NULL)
                {
                    rt_event_send(s_ack_event, M33_WAKE_EVT_PAUSE_ACK);
                }
            }
            else if (frame.channel[1] == XZ_IPC_RESUME_ACK)
            {
                LOG_I("Resume ack received from M33 seq=%lu", frame.seq);
                if (s_ack_event != RT_NULL)
                {
                    rt_event_send(s_ack_event, M33_WAKE_EVT_RESUME_ACK);
                }
            }
        }

        rt_thread_mdelay(10);
    }
}

int xz_m33_wake_ipc_init(void)
{
    if (s_ipc_thread != RT_NULL)
    {
        return RT_EOK;
    }

    if (s_ack_event == RT_NULL)
    {
        s_ack_event = rt_event_create("m33wake_ack", RT_IPC_FLAG_FIFO);
        if (s_ack_event == RT_NULL)
        {
            LOG_E("create ACK event failed");
            return -RT_ENOMEM;
        }
    }

    s_ipc_thread = rt_thread_create("m33_wake_ipc",
                                    m33_wake_ipc_thread_entry,
                                    RT_NULL,
                                    2048,
                                    20,
                                    10);
    if (s_ipc_thread == RT_NULL)
    {
        LOG_E("create IPC listener failed");
        return -RT_ENOMEM;
    }

    rt_thread_startup(s_ipc_thread);
    return RT_EOK;
}
INIT_APP_EXPORT(xz_m33_wake_ipc_init);

static int m33_wake_resume_cmd(void)
{
    int ret = m33_wake_ipc_send(XZ_IPC_RESUME);
    if (ret == RT_EOK)
    {
        s_waiting_resume = RT_FALSE;
    }

    return ret;
}
MSH_CMD_EXPORT(m33_wake_resume_cmd, send resume event to M33 wake listener);
