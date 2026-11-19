/**
 ******************************************************************************
 * @file    DHT11.h
 * @brief   DHT11 温湿度传感器驱动（单总线，DQ = PA8）
 *
 * 接口约定：所有函数返回 dht11_status_t，0 == 成功。
 * 调用方必须检查返回值 —— 校验和失败时不会写 *temp / *humi。
 ******************************************************************************
 */

#ifndef __DHT11_H
#define __DHT11_H

#include "main.h"
#include <stdint.h>

/* DQ 引脚操作。写成函数式宏而不是裸表达式，
   避免调用方漏掉括号把 "DHT11_LOW;" 变成一条无参数语句。 */
#define DHT11_HIGH()        HAL_GPIO_WritePin(DHT11_GPIO_Port, DHT11_Pin, GPIO_PIN_SET)
#define DHT11_LOW()         HAL_GPIO_WritePin(DHT11_GPIO_Port, DHT11_Pin, GPIO_PIN_RESET)
#define DHT11_DQ_READ()     HAL_GPIO_ReadPin(DHT11_GPIO_Port, DHT11_Pin)

/* 返回码。分开定义的原因是这四种失败的处理策略完全不同：
   NO_RESPONSE -> 接线/供电/传感器坏，重试无用，该报警
   TIMEOUT     -> 读位过程中被打断或时序偏差，下一轮重试即可
   CHECKSUM    -> 数据被干扰，下一轮重试即可 */
typedef enum
{
    DHT11_OK             = 0,   /* 读取成功 */
    DHT11_ERR_NO_RESPONSE = 1,  /* 传感器没有应答：没接、没供电、或已损坏 */
    DHT11_ERR_TIMEOUT     = 2,  /* 读位等待边沿超时：被中断打断或时序偏差 */
    DHT11_ERR_CHECKSUM    = 3   /* 校验和不对：数据在传输中被干扰 */
} dht11_status_t;

dht11_status_t DHT11_Init(void);
dht11_status_t DHT11_Read(uint8_t *temp, uint8_t *humi);
const char    *DHT11_ErrStr(dht11_status_t status);

/* 最近一次读到的原始 5 字节。失败时也可调用，未读到的位置是 0xEE。
   失败时把它打印出来，就能立刻分清是"位全被读成 1"、"帧错位"还是"只错了校验字节"。 */
const uint8_t *DHT11_LastFrame(void);

#endif /* __DHT11_H */
