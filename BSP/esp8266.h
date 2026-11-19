/**
 * @file    esp8266.h
 * @brief   ESP8266 AT 客户端（自研，第 3 步：能同时等两个关键字，失败立刻报出来）
 *
 * 分层计划，每一步只加一件东西，且每一步单独都能跑：
 *   第 1 步  发字节 / 收字节 / 等关键字
 *   第 2 步  ESP8266_Cmd()      发一条命令并等结果
 *   第 3 步  ESP8266_WaitAny()  同时等"成功"和"失败"两个关键字
 */

#ifndef __ESP8266_H
#define __ESP8266_H

#include <stdint.h>

/** 启动 USART2 的单字节中断接收。进主循环前调用一次。 */
void ESP8266_Init(void);

/** 发送一段纯文本。结尾的 "\r\n" 要调用方自己加。
 *  函数返回时最后一个停止位已经发完，所以连着调两次不会粘帧。 */
void ESP8266_Send(const char *text);

/** 把已收到的字节全部丢弃。发命令前调用，避免上一条的残留造成误判。 */
void ESP8266_ClearRx(void);

/** 在 timeout_ms 内等待 key 出现在接收字节流里。
 *  @return 1 = 等到  0 = 超时 */
uint8_t ESP8266_WaitFor(const char *key, uint32_t timeout_ms);

/** 同时等两个关键字，谁先出现就返回谁。
 *  @return 1 = key1 先出现   2 = key2 先出现   0 = 两个都没等到（超时）
 *  典型用法：key1 = "OK"，key2 = "ERROR"，这样失败时不用干等超时。 */
uint8_t ESP8266_WaitAny(const char *key1, const char *key2, uint32_t timeout_ms);

/** 发送一条完整 AT 命令（内部自动补 "\r\n"），然后等待 expected。
 *  @return 1 = 等到  0 = 超时 */
uint8_t ESP8266_Cmd(const char *cmd, const char *expected, uint32_t timeout_ms);

/** 发送命令，同时盯住成功和失败两个关键字。
 *  @return 1 = ok_key 出现   0 = err_key 出现或超时
 *  err_key 传 NULL 时退化成 ESP8266_Cmd。 */
uint8_t ESP8266_CmdCheck(const char *cmd, const char *ok_key,
                         const char *err_key, uint32_t timeout_ms);

/** 明确丢弃接收缓冲里的全部旧字节（含还没被任务取走的）。
 *  只在"准备发新命令、旧响应一律不要"的场景使用。 */
void ESP8266_SyncTail(void);

/** 最近一次等待期间收到的原始文本，已补 '\0'。 */
const char *ESP8266_LastResp(void);

/* ================= 模组主动上报（URC）的接收 ================= */

/* 这两个尺寸先定义，下面的结构体要用它们声明数组 */
#define ESP_EVT_TOPIC_MAX       128U   /* ESP-AT 规定 topic 最长 128 字节 */
#define ESP_EVT_PAYLOAD_MAX     128U   /* 够放我们的 JSON；超过会被截断（见实现） */

/** 一条模组主动上报事件的描述。目前只有 MQTT 下发会用。
 *  payload 语义随 kind 不同：kind=MQTT_RECV 时是消息体（不保证 '\0' 结尾，
 *  以 len 为准！），以后加别的 kind 时再定义各自字段。 */
typedef struct
{
    uint8_t  kind;                                  /* ESP8266_EVT_* */
    uint8_t  link_id;                               /* MQTT_RECV: 链路号 */
    char     topic[ESP_EVT_TOPIC_MAX];              /* MQTT_RECV: 主题，'\0' 结尾 */
    uint8_t  payload[ESP_EVT_PAYLOAD_MAX];          /* MQTT_RECV: 消息体原始字节 */
    uint16_t payload_len;                           /* MQTT_RECV: 消息体字节数 */
} esp8266_event_t;

#define ESP_EVT_KIND_NONE        0U   /* 没有事件 */
#define ESP_EVT_KIND_MQTT_RECV   1U   /* 收到一帧 MQTT 下发消息 */
#define ESP_EVT_KIND_MQTT_AUTOCONN 2U /* 模组自动重连 MQTT 成功（+MQTTCONNECTED） */
#define ESP_EVT_KIND_MQTT_LOST   3U   /* MQTT 链路断开（+MQTTDISCONNECTED） */

/** 扫描接收缓冲，取出一条模组主动上报（URC）。
 *
 *  为什么需要专门的接口而不是拿 LastResp() 找字符串：
 *  URC 和命令响应混在同一个字节流里，等 "OK" 的同时 "+MQTTSUBRECV:"
 *  可能已经到了；LastResp() 只保留"最近一次等待"看到的文本，更早到的
 *  URC 会被冲掉。PollEvent 直接按 URC 的固定格式解析并把它从缓冲里
 *  摘走，不依赖任何等待调用的时机。
 *
 *  @param evt  输出参数。没有事件时填 kind=NONE。
 *  @return 1 = 取到一条事件，0 = 缓冲里没有完整事件。
 *  @note  非阻塞。轮询周期建议 100~200ms（task_net 的节奏正合适）。 */
uint8_t ESP8266_PollEvent(esp8266_event_t *evt);

#endif /* __ESP8266_H */
