/**
 ****************************************************************************************************
 * @file        atk_mo301_uart.h
 * @author      正点原子团队(ALIENTEK)
 * @version     V1.0
 * @date        2022-06-21
 * @brief       ATK-MO301模块UART接口驱动代码
 * @license     Copyright (c) 2020-2032, 广州市星翼电子科技有限公司
 ****************************************************************************************************
 * @attention
 *
 * 实验平台:正点原子 MiniSTM32 V4开发板
 * 在线视频:www.yuanzige.com
 * 技术论坛:www.openedv.com
 * 公司网址:www.alientek.com
 * 购买地址:openedv.taobao.com
 *
 ****************************************************************************************************
 */

#ifndef __ATK_MO301_UART_H
#define __ATK_MO301_UART_H

#include "main.h"

/* 引脚定义 */
#define ATK_MO301_UART_TX_GPIO_PORT         GPIOB
#define ATK_MO301_UART_TX_GPIO_PIN          GPIO_PIN_10
#define ATK_MO301_UART_TX_GPIO_CLK_ENABLE() do{ __HAL_RCC_GPIOB_CLK_ENABLE(); }while(0)
                                            
#define ATK_MO301_UART_RX_GPIO_PORT         GPIOB
#define ATK_MO301_UART_RX_GPIO_PIN          GPIO_PIN_11
#define ATK_MO301_UART_RX_GPIO_CLK_ENABLE() do{ __HAL_RCC_GPIOB_CLK_ENABLE(); }while(0)
                                            
#define ATK_MO301_UART_INTERFACE            USART3
#define ATK_MO301_UART_IRQn                 USART3_IRQn

#define ATK_MO301_UART_CLK_ENABLE()         do{ __HAL_RCC_USART3_CLK_ENABLE(); }while(0)

/* UART收发缓冲大小 */
#define ATK_MO301_UART_RX_BUF_SIZE          128
#define ATK_MO301_UART_TX_BUF_SIZE          64

/* 操作函数 */
void atk_mo301_uart_printf(char *fmt, ...);             /* ATK-MO301 UART printf */
void atk_mo301_uart_send(uint8_t *dat, uint16_t len);   /* ATK-MO301 UART发送数据 */
void atk_mo301_uart_rx_restart(void);                   /* ATK-MO301 UART重新开始接收数据 */
uint8_t *atk_mo301_uart_rx_get_frame(void);             /* 获取ATK-MO301 UART接收到的一帧数据 */
uint16_t atk_mo301_uart_rx_get_frame_len(void);         /* 获取ATK-MO301 UART接收到的一帧数据的长度 */
void atk_mo301_uart_init(uint32_t baudrate);            /* ATK-MO301 UART初始化 */

void atk_mo301_uart_irq_handler(void);   /* wired into USART3_IRQHandler (stm32f1xx_it.c) */

/* 调试：把当前接收缓冲的内容快照成 hex 打印到调试串口（USART1）。
   用于"模块到底回没回话"的裁决——AUTOENROLL/AUTOIDENTIFY 超时时调用，
   缓冲有字节 = 模块回了但解析层丢帧；缓冲空 = 模块真没回话。 */
void atk_mo301_uart_rx_dump(const char *tag);
#endif
