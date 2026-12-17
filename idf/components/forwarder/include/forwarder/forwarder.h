/**
 * @file forwarder.h
 * @brief 短信转发策略层：黑名单过滤、管理员命令、邮件/推送分发。
 *
 * 位于 modem（只负责收发）与 notify（只负责发出去）之间，是唯一的业务策略位置。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "notify/push.h"

/** 启动转发任务，并接管 modem 收到的完整短信。 */
void forwarder_init(void);

/* ---- 最后一条短信状态（供 OLED 状态屏等只读展示用）---- */

typedef struct {
    bool valid;         /* 本次开机是否收到过短信 */
    char sender[40];    /* 发件人号码（或字母数字发送方名称） */
    char timestamp[32]; /* 短信时间戳，形如 "26/12/17 09:41:00" */
    uint32_t total;     /* 本次开机累计收到的短信数（含黑名单/管理员命令） */
    uint32_t today;     /* 按短信时间戳日期统计的今日条数，跨日清零 */
} forwarder_last_sms_t;

/** 读取最后一条短信状态（任意任务可调，内部临界区保护）。 */
void forwarder_last_sms_info(forwarder_last_sms_t *out);

/** 发送带设备地址的通知邮件（启动通知、配置变更通知）。 */
void forwarder_notify_device(const char *title, const char *detail, const char *device_url);

/** 同上，但只发符合 filter 的通道（启动时加签通道要等 NTP，先用它把其余通道发掉）。 */
void forwarder_notify_device_ex(const char *title, const char *detail, const char *device_url,
                                push_time_filter_t filter);
