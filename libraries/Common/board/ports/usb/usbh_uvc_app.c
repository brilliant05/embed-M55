/*
 * CherryUSB UVC Host Application Layer
 * FPS monitoring, msh commands, video device callbacks, frame processing.
 */

#include <rtthread.h>
#include <rtdevice.h>
#include <string.h>
#include "usbh_uvc_stream.h"
#include "usbh_uvc_ctrl.h"

#ifdef BSP_USING_DEEPCRAFT_AI
#include "uvc_ai_app.h"

static int uvc_ensure_usb_host_init(void)
{
    (void)0;
    return 0;
}
#else
static void uvc_ai_app_enforce_mode(uint8_t *fmt, uint16_t *width, uint16_t *height)
{
    (void)fmt;
    (void)width;
    (void)height;
}

static int uvc_ai_app_start(uint16_t src_width, uint16_t src_height)
{
    (void)src_width;
    (void)src_height;
    return 0;
}

static void uvc_ai_app_process_frame(const struct usbh_videoframe *frame)
{
    (void)frame;
}

static void uvc_ai_app_stop(void)
{
}

static int uvc_ensure_usb_host_init(void)
{
    return 0;
}
#endif

#undef  USB_DBG_TAG
#define USB_DBG_TAG "uvc_app"
#include "usb_log.h"

#if defined(BSP_USING_XiaoZhi) && defined(BSP_USING_LVGL)
#include "xiaozhi/ui/xiaozhi_ui.h"
#endif /* BSP_USING_XiaoZhi && BSP_USING_LVGL */

int uvc_display_init(void);
void uvc_display_frame(struct usbh_videoframe *frame, uint16_t src_w, uint16_t src_h);
int uvc_app_stop(void);

/* ---------- frame buffers ---------- */

/*
 * Use one raw-sized backing store for both YUYV and MJPEG.
 * This keeps MJPEG safe even when the camera uses a larger-than-expected
 * compressed frame, while preserving the existing YUYV path.
 */
#define UVC_FRAME_BUF_SIZE  (640 * 480 * 2)
#define UVC_FRAME_BUF_COUNT 4

static USB_MEM_ALIGNX uint8_t frame_buffer[UVC_FRAME_BUF_COUNT][UVC_FRAME_BUF_SIZE]
    __attribute__((section(".m33_m55_shared_hyperram")));
static struct usbh_videoframe frame_pool[UVC_FRAME_BUF_COUNT];

#define UVC_FRAME_THREAD_STACK_SIZE  (65536U)
#define UVC_FPS_THREAD_STACK_SIZE    (1024U)
#define UVC_FRAME_STACK_SECTION      __attribute__((section(".cy_socmem_data")))

static volatile uint8_t uvc_app_running;
static volatile rt_bool_t uvc_ai_enabled = RT_TRUE;
static volatile uint32_t g_uvc_display_fps;
static volatile uint32_t g_uvc_display_drop_count;
static struct rt_thread uvc_frame_tcb;
static struct rt_thread uvc_fps_tcb;
static UVC_FRAME_STACK_SECTION rt_uint8_t uvc_frame_stack[UVC_FRAME_THREAD_STACK_SIZE];
static rt_uint8_t uvc_fps_stack[UVC_FPS_THREAD_STACK_SIZE];
static rt_bool_t uvc_frame_thread_active;
static rt_bool_t uvc_fps_thread_active;
static volatile rt_bool_t uvc_stop_busy;
static rt_sem_t uvc_fps_stopped;
static rt_sem_t uvc_frame_stopped;

typedef struct
{
    rt_bool_t pending;
    uint8_t *buffer;
    rt_size_t buffer_len;
    rt_size_t captured_len;
    uint16_t width;
    uint16_t height;
    int result;
} uvc_snapshot_request_t;

static rt_mutex_t uvc_snapshot_lock;
static rt_sem_t uvc_snapshot_done;
static uvc_snapshot_request_t uvc_snapshot_request;

/*
 * Static threads must NOT call rt_thread_detach after exit: idle already runs
 * rt_object_detach on the TCB. Re-detach corrupts the object and asserts.
 */
static void uvc_clear_stale_thread_active(void)
{
    if (rt_object_get_type((rt_object_t)&uvc_frame_tcb) != RT_Object_Class_Thread)
    {
        uvc_frame_thread_active = RT_FALSE;
    }

    if (rt_object_get_type((rt_object_t)&uvc_fps_tcb) != RT_Object_Class_Thread)
    {
        uvc_fps_thread_active = RT_FALSE;
    }
}

/*
 * Wait until idle has detached the static TCB (type cleared). Do NOT return
 * early on RT_THREAD_CLOSE only — rt_thread_init fails if object still exists.
 */
static rt_bool_t uvc_wait_thread_object_idle(struct rt_thread *tcb, const char *name)
{
    uint32_t wait_ms = 2000U;

    while (wait_ms > 0U)
    {
        if (rt_object_get_type((rt_object_t)tcb) != RT_Object_Class_Thread)
        {
            return RT_TRUE;
        }

        rt_thread_mdelay(10);
        if (wait_ms >= 10U)
        {
            wait_ms -= 10U;
        }
        else
        {
            wait_ms = 0U;
        }
    }

    USB_LOG_WRN("%s TCB not idle (type=%u stat=%u)\r\n",
                name,
                (unsigned)rt_object_get_type((rt_object_t)tcb),
                (unsigned)(tcb->stat & RT_THREAD_STAT_MASK));
    return RT_FALSE;
}

static void uvc_filter_empty_formats(struct usbh_video *video_class)
{
    uint8_t read_idx;
    uint8_t write_idx;

    if (video_class == RT_NULL)
    {
        return;
    }

    /*
     * Some cameras expose an extra VS format entry with zero frames.
     * Keep CherryUSB core unchanged and compact valid entries here,
     * so usbh_video_open() does not pick an empty format.
     */
    write_idx = 0U;
    for (read_idx = 0U; read_idx < video_class->num_of_formats; read_idx++)
    {
        if (video_class->format[read_idx].num_of_frames == 0U)
        {
            continue;
        }

        if (write_idx != read_idx)
        {
            video_class->format[write_idx] = video_class->format[read_idx];
        }
        write_idx++;
    }

    if (write_idx != video_class->num_of_formats)
    {
        USB_LOG_WRN("UVC filter empty format: %u -> %u\r\n",
                    video_class->num_of_formats, write_idx);
        video_class->num_of_formats = write_idx;
    }
}

/* ---------- CherryUSB video class callbacks ---------- */

void usbh_video_run(struct usbh_video *video_class)
{
    uvc_filter_empty_formats(video_class);
    USB_LOG_INFO("UVC device connected\r\n");
    usbh_video_list_info(video_class);
}

void usbh_video_stop(struct usbh_video *video_class)
{
    (void)video_class;
    USB_LOG_INFO("UVC device disconnected\r\n");
    if (uvc_app_running || uvc_frame_thread_active || uvc_fps_thread_active)
    {
        (void)uvc_app_stop();
    }
}

/* ---------- FPS print thread ---------- */

extern volatile uint32_t g_uvc_fps;
extern volatile uint32_t uvc_transfer_count;
extern volatile uint32_t video_complete_count;

static void uvc_display_fps_record(void)
{
    static uint32_t frame_count;
    static rt_tick_t tick_last;
    rt_tick_t tick_now;
    rt_tick_t tick_delta;

    frame_count++;
    if ((frame_count % 10U) != 0U)
    {
        return;
    }

    tick_now = rt_tick_get();
    if (tick_last == 0U)
    {
        tick_last = tick_now;
        return;
    }

    tick_delta = tick_now - tick_last;
    if (tick_delta > 0U)
    {
        g_uvc_display_fps = (10U * RT_TICK_PER_SECOND) / tick_delta;
    }
    tick_last = tick_now;
}

static void uvc_frame_keep_latest(struct usbh_videoframe **frame)
{
    struct usbh_videoframe *latest = *frame;
    struct usbh_videoframe *queued;

    while (usbh_video_stream_dequeue(&queued, 0) == 0)
    {
        usbh_video_stream_enqueue(latest);
        latest = queued;
        g_uvc_display_drop_count++;
    }

    *frame = latest;
}

static int uvc_snapshot_sync_init(void)
{
    if (uvc_snapshot_lock == RT_NULL)
    {
        uvc_snapshot_lock = rt_mutex_create("uvc_snap", RT_IPC_FLAG_FIFO);
        if (uvc_snapshot_lock == RT_NULL)
        {
            return -RT_ENOMEM;
        }
    }

    if (uvc_snapshot_done == RT_NULL)
    {
        uvc_snapshot_done = rt_sem_create("uvc_snap", 0, RT_IPC_FLAG_FIFO);
        if (uvc_snapshot_done == RT_NULL)
        {
            return -RT_ENOMEM;
        }
    }

    return RT_EOK;
}

static void uvc_snapshot_drain_done(void)
{
    if (uvc_snapshot_done == RT_NULL)
    {
        return;
    }

    while (rt_sem_take(uvc_snapshot_done, 0) == RT_EOK)
    {
        continue;
    }
}

static rt_bool_t uvc_snapshot_try_capture(struct usbh_videoframe *frame, uint16_t width, uint16_t height)
{
    rt_bool_t captured = RT_FALSE;

    if ((uvc_snapshot_lock == RT_NULL) || (uvc_snapshot_done == RT_NULL) ||
        (frame == RT_NULL))
    {
        return RT_FALSE;
    }

    rt_mutex_take(uvc_snapshot_lock, RT_WAITING_FOREVER);
    if (!uvc_snapshot_request.pending)
    {
        rt_mutex_release(uvc_snapshot_lock);
        return RT_FALSE;
    }

    if ((frame->frame_format != USBH_VIDEO_FORMAT_UNCOMPRESSED) ||
        (frame->frame_buf == RT_NULL) ||
        (frame->frame_size == 0U))
    {
        rt_mutex_release(uvc_snapshot_lock);
        return RT_FALSE;
    }

    if (frame->frame_size > uvc_snapshot_request.buffer_len)
    {
        uvc_snapshot_request.result = -RT_ENOMEM;
    }
    else
    {
        memcpy(uvc_snapshot_request.buffer, frame->frame_buf, frame->frame_size);
        uvc_snapshot_request.captured_len = frame->frame_size;
        uvc_snapshot_request.width = width;
        uvc_snapshot_request.height = height;
        uvc_snapshot_request.result = RT_EOK;
        captured = RT_TRUE;
    }

    uvc_snapshot_request.pending = RT_FALSE;
    rt_sem_release(uvc_snapshot_done);
    rt_mutex_release(uvc_snapshot_lock);
    return captured;
}

static void uvc_snapshot_abort_pending(int result)
{
    if ((uvc_snapshot_lock == RT_NULL) || (uvc_snapshot_done == RT_NULL))
    {
        return;
    }

    rt_mutex_take(uvc_snapshot_lock, RT_WAITING_FOREVER);
    if (uvc_snapshot_request.pending)
    {
        uvc_snapshot_request.pending = RT_FALSE;
        uvc_snapshot_request.result = result;
        rt_sem_release(uvc_snapshot_done);
    }
    rt_mutex_release(uvc_snapshot_lock);
}

static void uvc_fps_thread_entry(void *arg)
{
    while (uvc_app_running)
    {
        USB_LOG_INFO("UVC fps:%d disp:%d drop:%u urb:%d\r\n",
                     (int)g_uvc_fps, (int)g_uvc_display_fps,
                     (unsigned)g_uvc_display_drop_count,
                     (int)video_complete_count);
        for (uint8_t i = 0U; (i < 30U) && uvc_app_running; i++)
        {
            rt_thread_mdelay(100);
        }
    }

    if (uvc_fps_stopped != RT_NULL)
    {
        rt_sem_release(uvc_fps_stopped);
    }
}

/* ---------- frame consumer thread ---------- */

static uint16_t uvc_cam_w, uvc_cam_h;

static void uvc_frame_thread_entry(void *arg)
{
    struct usbh_videoframe *frame;
    uint32_t frame_count = 0;
    int ret;
    uint16_t stream_w;
    uint16_t stream_h;
    rt_bool_t snapshot_captured;

    uvc_display_init();
    if (uvc_ai_enabled)
    {
        (void)uvc_ai_app_start(uvc_cam_w, uvc_cam_h);
    }

    while (uvc_app_running)
    {
        ret = usbh_video_stream_dequeue(&frame, RT_TICK_PER_SECOND);
        if (ret < 0)
        {
            continue;
        }

        if ((frame == RT_NULL) || (frame->frame_buf == RT_NULL) ||
            (frame->frame_bufsize == 0U) || (frame->frame_size == 0U) ||
            (frame->frame_size > frame->frame_bufsize))
        {
            USB_LOG_WRN("UVC bogus frame, skip\r\n");
            continue;
        }

        uvc_frame_keep_latest(&frame);

        if ((frame == RT_NULL) || (frame->frame_buf == RT_NULL) ||
            (frame->frame_size > frame->frame_bufsize))
        {
            continue;
        }

        frame_count++;
        if ((frame_count % 30) == 1)
        {
            USB_LOG_INFO("frame #%d  size=%u fmt=%s\r\n",
                         (int)frame_count, (unsigned)frame->frame_size,
                         frame->frame_format == USBH_VIDEO_FORMAT_MJPEG ?
                             "mjpeg" : "yuyv");
        }

        usbh_video_stream_get_info(&stream_w, &stream_h, RT_NULL);

        snapshot_captured = uvc_snapshot_try_capture(frame,
                                                     stream_w ? stream_w : uvc_cam_w,
                                                     stream_h ? stream_h : uvc_cam_h);

        if (uvc_ai_enabled || snapshot_captured)
        {
            /* Capture-only mode draws exactly the frame copied for upload. */
            uvc_display_frame(frame,
                              stream_w ? stream_w : uvc_cam_w,
                              stream_h ? stream_h : uvc_cam_h);
            uvc_display_fps_record();
        }

        if (uvc_ai_enabled)
        {
            uvc_ai_app_process_frame(frame);
        }

        usbh_video_stream_enqueue(frame);
    }

    if (uvc_ai_enabled)
    {
        uvc_ai_app_stop();
    }
    if (uvc_frame_stopped != RT_NULL)
    {
        rt_sem_release(uvc_frame_stopped);
    }
}

/* ---------- UVC control API ---------- */

rt_bool_t uvc_app_is_running(void)
{
    return uvc_app_running ? RT_TRUE : RT_FALSE;
}

rt_bool_t uvc_app_is_capture_only(void)
{
    return (uvc_app_running && !uvc_ai_enabled) ? RT_TRUE : RT_FALSE;
}

static int uvc_app_start_internal(uint8_t fmt, uint16_t w, uint16_t h, rt_bool_t enable_ai)
{
    uint32_t frame_bufsize = UVC_FRAME_BUF_SIZE;
    int ret;

    ret = uvc_ensure_usb_host_init();
    if (ret != 0)
    {
        return ret;
    }

    if (uvc_app_running)
    {
        USB_LOG_WRN("UVC already running, stop first\r\n");
        return -1;
    }

    uvc_clear_stale_thread_active();

    if (uvc_frame_thread_active || uvc_fps_thread_active)
    {
        USB_LOG_WRN("UVC previous session is still stopping\r\n");
        return -RT_EBUSY;
    }

    if (!uvc_wait_thread_object_idle(&uvc_fps_tcb, "uvc_fps") ||
        !uvc_wait_thread_object_idle(&uvc_frame_tcb, "uvc_frm"))
    {
        return -RT_EBUSY;
    }

    uvc_ai_enabled = enable_ai;
    if (uvc_ai_enabled)
    {
        uvc_ai_app_enforce_mode(&fmt, &w, &h);
    }

    USB_LOG_INFO("UVC start: %ux%u format=%s\r\n", w, h,
                 fmt == USBH_VIDEO_FORMAT_MJPEG ? "mjpeg" : "yuyv");

    if (fmt == USBH_VIDEO_FORMAT_UNCOMPRESSED)
    {
        uint32_t yuyv_size = (uint32_t)w * (uint32_t)h * 2U;

        if ((w == 0U) || (h == 0U) || (yuyv_size > UVC_FRAME_BUF_SIZE))
        {
            USB_LOG_ERR("Invalid YUYV frame size: %ux%u (%lu)\r\n",
                        w, h, (unsigned long)yuyv_size);
            return -RT_EINVAL;
        }
        frame_bufsize = yuyv_size;
    }

    memset(frame_pool, 0, sizeof(frame_pool));
    for (uint32_t i = 0; i < UVC_FRAME_BUF_COUNT; i++)
    {
        frame_pool[i].frame_buf = frame_buffer[i];
        frame_pool[i].frame_bufsize = frame_bufsize;
        frame_pool[i].frame_format = fmt;
        frame_pool[i].frame_size = 0U;
    }

    uvc_cam_w = w;
    uvc_cam_h = h;
    g_uvc_display_fps = 0;
    g_uvc_display_drop_count = 0;

    uvc_fps_stopped = rt_sem_create("uvc_fps_done", 0, RT_IPC_FLAG_FIFO);
    if (uvc_fps_stopped == RT_NULL)
    {
        return -RT_ENOMEM;
    }

    uvc_frame_stopped = rt_sem_create("uvc_frm_done", 0, RT_IPC_FLAG_FIFO);
    if (uvc_frame_stopped == RT_NULL)
    {
        rt_sem_delete(uvc_fps_stopped);
        uvc_fps_stopped = RT_NULL;
        return -RT_ENOMEM;
    }

    ret = usbh_video_stream_create(frame_pool, UVC_FRAME_BUF_COUNT);
    if (ret < 0)
    {
        USB_LOG_ERR("UVC frame pool create failed: %d\r\n", ret);
        rt_sem_delete(uvc_frame_stopped);
        rt_sem_delete(uvc_fps_stopped);
        uvc_frame_stopped = RT_NULL;
        uvc_fps_stopped = RT_NULL;
        return ret;
    }

#if defined(BSP_USING_XiaoZhi) && defined(BSP_USING_LVGL)
    if (xiaozhi_ui_set_camera_preview_sync(RT_TRUE, rt_tick_from_millisecond(3000)) != RT_EOK)
    {
        USB_LOG_WRN("UI camera preview prepare timeout\r\n");
    }
#endif

    usbh_video_stream_start(w, h, fmt);

    uvc_app_running = 1;

    if (rt_thread_init(&uvc_fps_tcb, "uvc_fps", uvc_fps_thread_entry, RT_NULL,
                       uvc_fps_stack, sizeof(uvc_fps_stack), 20, 10) != RT_EOK)
    {
        USB_LOG_ERR("UVC fps thread init failed\r\n");
        uvc_app_running = 0;
        usbh_video_stream_stop();
#if defined(BSP_USING_XiaoZhi) && defined(BSP_USING_LVGL)
        (void)xiaozhi_ui_set_camera_preview_sync(RT_FALSE, rt_tick_from_millisecond(3000));
#endif
        rt_sem_delete(uvc_frame_stopped);
        rt_sem_delete(uvc_fps_stopped);
        uvc_frame_stopped = RT_NULL;
        uvc_fps_stopped = RT_NULL;
        return -RT_ENOMEM;
    }

    uvc_fps_thread_active = RT_TRUE;
    rt_thread_startup(&uvc_fps_tcb);

    if (rt_thread_init(&uvc_frame_tcb, "uvc_frm", uvc_frame_thread_entry, RT_NULL,
                       uvc_frame_stack, sizeof(uvc_frame_stack), 22, 10) != RT_EOK)
    {
        USB_LOG_ERR("UVC frame thread init failed\r\n");
        uvc_app_running = 0;
        usbh_video_stream_stop();
        if (uvc_fps_stopped != RT_NULL)
        {
            (void)rt_sem_take(uvc_fps_stopped, rt_tick_from_millisecond(500));
        }
        uvc_wait_thread_object_idle(&uvc_fps_tcb, "uvc_fps");
        uvc_fps_thread_active = RT_FALSE;
#if defined(BSP_USING_XiaoZhi) && defined(BSP_USING_LVGL)
        (void)xiaozhi_ui_set_camera_preview_sync(RT_FALSE, rt_tick_from_millisecond(3000));
#endif
        rt_sem_delete(uvc_frame_stopped);
        rt_sem_delete(uvc_fps_stopped);
        uvc_frame_stopped = RT_NULL;
        uvc_fps_stopped = RT_NULL;
        return -RT_ENOMEM;
    }

    uvc_frame_thread_active = RT_TRUE;
    rt_thread_startup(&uvc_frame_tcb);

    return 0;
}

int uvc_app_start(uint8_t fmt, uint16_t w, uint16_t h)
{
    return uvc_app_start_internal(fmt, w, h, RT_TRUE);
}

int uvc_app_start_capture_only(uint8_t fmt, uint16_t w, uint16_t h)
{
    return uvc_app_start_internal(fmt, w, h, RT_FALSE);
}

int uvc_app_capture_yuyv(uint8_t *buffer,
                         rt_size_t buffer_len,
                         rt_size_t *captured_len,
                         uint16_t *width,
                         uint16_t *height,
                         rt_int32_t timeout_ms)
{
    rt_tick_t timeout;
    int result;

    if ((buffer == RT_NULL) || (buffer_len == 0U))
    {
        return -RT_EINVAL;
    }

    if (!uvc_app_running)
    {
        return -RT_EBUSY;
    }

    result = uvc_snapshot_sync_init();
    if (result != RT_EOK)
    {
        return result;
    }

    uvc_snapshot_drain_done();

    rt_mutex_take(uvc_snapshot_lock, RT_WAITING_FOREVER);
    if (uvc_snapshot_request.pending)
    {
        rt_mutex_release(uvc_snapshot_lock);
        return -RT_EBUSY;
    }

    memset(&uvc_snapshot_request, 0, sizeof(uvc_snapshot_request));
    uvc_snapshot_request.pending = RT_TRUE;
    uvc_snapshot_request.buffer = buffer;
    uvc_snapshot_request.buffer_len = buffer_len;
    uvc_snapshot_request.result = -RT_ETIMEOUT;
    rt_mutex_release(uvc_snapshot_lock);

    timeout = rt_tick_from_millisecond(timeout_ms > 0 ? timeout_ms : 5000);
    if (rt_sem_take(uvc_snapshot_done, timeout) != RT_EOK)
    {
        uvc_snapshot_abort_pending(-RT_ETIMEOUT);
        return -RT_ETIMEOUT;
    }

    rt_mutex_take(uvc_snapshot_lock, RT_WAITING_FOREVER);
    result = uvc_snapshot_request.result;
    if (result == RT_EOK)
    {
        if (captured_len != RT_NULL)
        {
            *captured_len = uvc_snapshot_request.captured_len;
        }
        if (width != RT_NULL)
        {
            *width = uvc_snapshot_request.width;
        }
        if (height != RT_NULL)
        {
            *height = uvc_snapshot_request.height;
        }
    }
    rt_mutex_release(uvc_snapshot_lock);

    return result;
}

int uvc_app_stop(void)
{
    rt_bool_t frame_done = RT_TRUE;
    rt_bool_t fps_done = RT_TRUE;

    if (uvc_stop_busy)
    {
        return 0;
    }

    if ((!uvc_app_running) && (!uvc_frame_thread_active) && (!uvc_fps_thread_active))
    {
        return 0;
    }

    uvc_stop_busy = RT_TRUE;
    uvc_app_running = 0;
    uvc_snapshot_abort_pending(-RT_ERROR);
    usbh_video_stream_stop();

    if (uvc_frame_thread_active && (uvc_frame_stopped != RT_NULL))
    {
        frame_done = (rt_sem_take(uvc_frame_stopped, rt_tick_from_millisecond(3000)) == RT_EOK);
    }

    if (uvc_fps_thread_active && (uvc_fps_stopped != RT_NULL))
    {
        fps_done = (rt_sem_take(uvc_fps_stopped, rt_tick_from_millisecond(500)) == RT_EOK);
    }

    if (!frame_done || !fps_done)
    {
        USB_LOG_WRN("UVC stop timeout: frame=%d fps=%d (threads still running)\r\n",
                    frame_done ? 1 : 0, fps_done ? 1 : 0);
        uvc_stop_busy = RT_FALSE;
        return -RT_ETIMEOUT;
    }

#if defined(BSP_USING_XiaoZhi) && defined(BSP_USING_LVGL)
    (void)xiaozhi_ui_set_camera_preview_sync(RT_FALSE, rt_tick_from_millisecond(3000));
#endif

    if (uvc_frame_thread_active)
    {
        (void)uvc_wait_thread_object_idle(&uvc_frame_tcb, "uvc_frm");
        uvc_frame_thread_active = RT_FALSE;
    }

    if (uvc_fps_thread_active)
    {
        (void)uvc_wait_thread_object_idle(&uvc_fps_tcb, "uvc_fps");
        uvc_fps_thread_active = RT_FALSE;
    }

    uvc_clear_stale_thread_active();

    if (uvc_frame_stopped != RT_NULL)
    {
        rt_sem_delete(uvc_frame_stopped);
        uvc_frame_stopped = RT_NULL;
    }

    if (uvc_fps_stopped != RT_NULL)
    {
        rt_sem_delete(uvc_fps_stopped);
        uvc_fps_stopped = RT_NULL;
    }

    uvc_stop_busy = RT_FALSE;
    uvc_ai_enabled = RT_TRUE;
    USB_LOG_INFO("UVC stopped\r\n");
    return 0;
}

/* ---------- msh commands ---------- */

static int cmd_usbh_uvc_start(int argc, char **argv)
{
    uint8_t fmt = USBH_VIDEO_FORMAT_UNCOMPRESSED;
    uint16_t w = 320;
    uint16_t h = 240;

    if (argc >= 2)
    {
        fmt = (uint8_t)atoi(argv[1]);
    }
    if (argc >= 4)
    {
        w = (uint16_t)atoi(argv[2]);
        h = (uint16_t)atoi(argv[3]);
    }

    return uvc_app_start(fmt, w, h);
}
MSH_CMD_EXPORT_ALIAS(cmd_usbh_uvc_start, usbh_uvc_start,
                     Start UVC stream: usbh_uvc_start [fmt] [w] [h]);

static int cmd_usbh_uvc_stop(int argc, char **argv)
{
    int ret;

    (void)argc;
    (void)argv;

    ret = uvc_app_stop();
    if (ret == 0)
    {
        rt_kprintf("uvc: stopped\n");
    }
    else if (ret == -RT_ETIMEOUT)
    {
        rt_kprintf("uvc: stop timeout (threads still exiting)\n");
    }
    else
    {
        rt_kprintf("uvc: stop failed (%d)\n", ret);
    }

    return ret;
}
MSH_CMD_EXPORT_ALIAS(cmd_usbh_uvc_stop, usbh_uvc_stop, Stop UVC stream);
