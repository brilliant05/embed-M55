/*
 * Copyright (c) 2006-2026, RT-Thread Development Team
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Change Logs:
 * Date           Author       Notes
 * 2026-06-13     RT-Thread    Add battery level query API
 */

#ifndef __XIAOZHI_ADC_H__
#define __XIAOZHI_ADC_H__

#ifdef __cplusplus
extern "C" {
#endif

int xiaozhi_adc_get_battery_level(void);

#ifdef __cplusplus
}
#endif

#endif /* __XIAOZHI_ADC_H__ */
