/*
 * Copyright (c) 2006-2024, RT-Thread Development Team
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Change Logs:
 * Date           Author       Notes
 * 2024-01-01     RT-Thread    First version
 */

#ifndef __XIAOZHI_UI_H__
#define __XIAOZHI_UI_H__

#include <rtthread.h>
#include <rtdef.h>
#include <stdlib.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * UI Initialization and Synchronization
 */

/**
 * @brief Initialize UI subsystem
 *
 * This function creates the UI thread and initializes message queue.
 * Call wait_ui_ready() after this to ensure UI is fully initialized.
 */
void xiaozhi_ui_init(void);

/**
 * @brief Wait for UI initialization to complete
 * @param timeout Timeout in OS ticks, RT_WAITING_FOREVER for infinite wait
 * @return RT_EOK on success, -RT_ETIMEOUT on timeout
 */
rt_err_t xiaozhi_ui_wait_ready(rt_int32_t timeout);

/*
 * UI Update Functions
 */

/**
 * @brief Update chat status label
 * @param status Status string to display
 */
void xiaozhi_ui_set_status(const char *status);

/**
 * @brief Update chat output label
 * @param output Output string to display
 */
void xiaozhi_ui_set_output(const char *output);

/**
 * @brief Update emoji display
 * @param emoji Emoji name (e.g., "happy", "sad", "neutral")
 */
void xiaozhi_ui_set_emoji(const char *emoji);

/**
 * @brief Update ADC display label
 * @param adc_str ADC value string to display
 */
void xiaozhi_ui_set_adc(const char *adc_str);

/**
 * @brief Clear info label (label2)
 */
void xiaozhi_ui_clear_info(void);

/**
 * @brief Show AP config mode info on screen
 * @param ap_info AP info text, e.g. "SSID: xxx 密码: xxx IP:192.168.169.1"
 */
void xiaozhi_ui_show_ap_config(const char *ap_info);

/**
 * @brief Show connecting status (for auto-connect from saved config)
 */
void xiaozhi_ui_show_connecting(void);

/**
 * @brief Update battery level display
 * @param level Battery level (0-100)
 */
void xiaozhi_ui_update_battery(int level);

/**
 * @brief Update charging status display
 * @param is_charging True if charging, False otherwise
 */
void xiaozhi_ui_update_charging_status(bool is_charging);

/**
 * @brief Update BLE connection status icon
 * @param connected True if BLE is connected, False otherwise
 * @note Bluetooth functionality not implemented
 */
void xiaozhi_ui_update_ble_status(bool connected);

/**
 * @brief Hide or restore XiaoZhi UI overlays for UVC camera full-screen preview.
 * @param preview_on RT_TRUE: hide emoji/header/text; RT_FALSE: restore.
 */
void xiaozhi_ui_set_camera_preview(rt_bool_t preview_on);

/**
 * @brief Same as set_camera_preview but runs on xz_ui and blocks until applied.
 */
rt_err_t xiaozhi_ui_set_camera_preview_sync(rt_bool_t preview_on, rt_int32_t timeout);

/**
 * @brief Show local SOS help card.
 * @param name Care target name or fallback text
 * @param phone Emergency contact phone or fallback text
 */
void xiaozhi_ui_show_sos(const char *name, const char *phone);

/**
 * @brief Hide the local SOS overlay and restore normal XiaoZhi screen.
 */
void xiaozhi_ui_hide_sos(void);

/* Legacy API Compatibility - Keep for backward compatibility */

/**
 * @brief Legacy function: Initialize UI subsystem
 * @deprecated Use xiaozhi_ui_init() instead
 */
void init_ui(void);

/**
 * @brief Legacy function: Wait for UI initialization
 * @deprecated Use xiaozhi_ui_wait_ready() instead
 */
rt_err_t wait_ui_ready(rt_int32_t timeout);

/**
 * @brief Legacy function: Clear info label
 * @deprecated Use xiaozhi_ui_clear_info() instead
 */
void clean_info(void);

/**
 * @brief Legacy function: Update chat status
 * @deprecated Use xiaozhi_ui_set_status() instead
 */
void xiaozhi_ui_chat_status(char *string);

/**
 * @brief Legacy function: Update chat output
 * @deprecated Use xiaozhi_ui_set_output() instead
 */
void xiaozhi_ui_chat_output(char *string);

/**
 * @brief Legacy function: Update emoji display
 * @deprecated Use xiaozhi_ui_set_emoji() instead
 */
void xiaozhi_ui_update_emoji(char *string);

/**
 * @brief Legacy function: Update ADC display
 * @deprecated Use xiaozhi_ui_set_adc() instead
 */
void xiaozhi_ui_update_adc(char *string);

#ifdef __cplusplus
}
#endif

#endif /* __XIAOZHI_UI_H__ */
