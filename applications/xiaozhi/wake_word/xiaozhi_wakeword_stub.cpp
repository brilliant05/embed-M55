/*
 * Wake word stub when BSP_USING_DEEPCRAFT_AI is enabled (no Edge Impulse / second TFLM).
 */

#include "xiaozhi_wakeword.h"
#include <rtthread.h>
#include <rtdbg.h>

#define DBG_TAG "xz.wakeword"
#define DBG_LVL DBG_INFO

int xz_wakeword_init(void)
{
    LOG_I("Wake word disabled (DEEPCRAFT AI build)");
    return 0;
}

int xz_wakeword_deinit(void)
{
    return 0;
}

int xz_wakeword_start(void)
{
    return 0;
}

int xz_wakeword_stop(void)
{
    return 0;
}

rt_bool_t xz_wakeword_is_enabled(void)
{
    return RT_FALSE;
}

void xz_wakeword_info(void)
{
    LOG_I("Wake word: stub (DEEPCRAFT AI)");
}
