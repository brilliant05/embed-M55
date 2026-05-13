/*
 * Copyright (c) 2025, RT-Thread Development Team
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Ethos-U middleware (mtb_ml_ethosu.c) expects mtb_ml_mutex_* / mtb_ml_sem_* when
 * CY_RTOS_AWARE is set. Infineon SDK ships stubs for cyabs_rtos; RT-Thread maps here.
 */

#include <rtthread.h>
#include <stdint.h>

void *mtb_ml_mutex_create(void)
{
    return (void *)rt_mutex_create("eu55", RT_IPC_FLAG_PRIO);
}

int mtb_ml_mutex_lock(void *mutex)
{
    if (mutex == RT_NULL)
    {
        return -1;
    }

    return rt_mutex_take((rt_mutex_t)mutex, RT_WAITING_FOREVER) == RT_EOK ? 0 : -1;
}

int mtb_ml_mutex_unlock(void *mutex)
{
    if (mutex == RT_NULL)
    {
        return -1;
    }

    return rt_mutex_release((rt_mutex_t)mutex) == RT_EOK ? 0 : -1;
}

void mtb_ml_mutex_destroy(void *mutex)
{
    if (mutex != RT_NULL)
    {
        rt_mutex_delete((rt_mutex_t)mutex);
    }
}

void *mtb_ml_sem_create(void)
{
    return (void *)rt_sem_create("eu55s", 0, RT_IPC_FLAG_PRIO);
}

int mtb_ml_sem_take(void *sem, uint64_t timeout)
{
    rt_int32_t t;

    if (sem == RT_NULL)
    {
        return -1;
    }

    if (timeout == (uint64_t)-1)
    {
        t = RT_WAITING_FOREVER;
    }
    else
    {
        rt_uint32_t ms;

        if (timeout > 0x7FFFFFFFULL)
        {
            ms = 0x7FFFFFFFu;
        }
        else
        {
            ms = (rt_uint32_t)timeout;
        }

        t = (rt_int32_t)rt_tick_from_millisecond(ms);
        if (t < 0)
        {
            t = RT_WAITING_FOREVER;
        }
    }

    return rt_sem_take((rt_sem_t)sem, t) == RT_EOK ? 0 : -1;
}

void mtb_ml_sem_destroy(void *sem)
{
    if (sem != RT_NULL)
    {
        rt_sem_delete((rt_sem_t)sem);
    }
}
