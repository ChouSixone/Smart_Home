/**
 ****************************************************************************************************
 * @file        atk_mo301_uart.c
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

#include "atk_mo301_uart.h"
#include "usart.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

/* 复用 CubeMX 生成的 USART3 句柄（usart.c 里的 huart3）。
   旧写法自己定义私有句柄再 HAL_UART_Init 一遍：同一个外设被初始化两次，
   HAL 的锁和接收状态被翻来翻去，两套代码互相拆台 —— 这是必改项。 */
#define ATK_MO301_GET_HUART()   (&huart3)
extern UART_HandleTypeDef huart3;
static struct
{
    uint8_t buf[ATK_MO301_UART_RX_BUF_SIZE];                /* 帧接收缓冲 */
    struct
    {
        uint16_t len    : 15;                               /* 帧接收长度，sta[14:0] */
        uint16_t finsh  : 1;                                /* 帧接收完成标志，sta[15] */
    } sta;                                                  /* 帧状态信息 */
} g_uart_rx_frame = {0};                                    /* ATK-MO301 UART接收帧缓冲信息结构体 */
static uint8_t g_uart_tx_buf[ATK_MO301_UART_TX_BUF_SIZE];  /* ATK-MO301 UART发送缓冲 */

/**
 * @brief       ATK-MO301 UART printf
 * @param       fmt: 待打印的数据
 * @retval      无
 */
void atk_mo301_uart_printf(char *fmt, ...)
{
    va_list ap;
    uint16_t len;
    
    va_start(ap, fmt);
    vsprintf((char *)g_uart_tx_buf, fmt, ap);
    va_end(ap);
    
    len = strlen((const char *)g_uart_tx_buf);
    HAL_UART_Transmit(ATK_MO301_GET_HUART(), g_uart_tx_buf, len, HAL_MAX_DELAY);
}

/**
 * @brief       ATK-MO301 UART发送数据
 * @param       dat: 待发送的数据
 *              len: 待发送数据的长度
 * @retval      无
 */
void atk_mo301_uart_send(uint8_t *dat, uint16_t len)
{
    HAL_UART_Transmit(ATK_MO301_GET_HUART(), dat, len, HAL_MAX_DELAY);
}

/**
 * @brief       ATK-MO301 UART重新开始接收数据
 * @param       无
 * @retval      无
 */
void atk_mo301_uart_rx_restart(void)
{
    g_uart_rx_frame.sta.len     = 0;
    g_uart_rx_frame.sta.finsh   = 0;
}

/**
 * @brief       获取ATK-MO301 UART接收到的一帧数据
 * @param       无
 * @retval      NULL: 未接收到一帧数据
 *              其他: 接收到的一帧数据
 */
uint8_t *atk_mo301_uart_rx_get_frame(void)
{
    if (g_uart_rx_frame.sta.finsh == 1)
    {
        g_uart_rx_frame.buf[g_uart_rx_frame.sta.len] = '\0';
        return g_uart_rx_frame.buf;
    }
    else
    {
        return NULL;
    }
}

/**
 * @brief       获取ATK-MO301 UART接收到的一帧数据的长度
 * @param       无
 * @retval      0   : 未接收到一帧数据
 *              其他: 接收到的一帧数据的长度
 */
uint16_t atk_mo301_uart_rx_get_frame_len(void)
{
    if (g_uart_rx_frame.sta.finsh == 1)
    {
        return g_uart_rx_frame.sta.len;
    }
    else
    {
        return 0;
    }
}

/**
 * @brief       ATK-MO301 UART初始化
 * @param       baudrate: UART通讯波特率
 * @retval      无
 */
void atk_mo301_uart_init(uint32_t baudrate)
{
    /* USART3 已由 CubeMX 在 main() 里初始化完成（MX_USART3_UART_Init，
       57600 波特率与模块默认一致），这里只补开两个接收中断。
       注意：本驱动走“寄存器级中断”模式 —— RXNE/IDLE 标志由
       atk_mo301_uart_irq_handler() 消化，该函数已接线到
       stm32f1xx_it.c 的 USART3_IRQHandler（USER 段，优先于 HAL 处理）。
       baudrate 参数保留签名兼容旧代码，实际以 CubeMX 配置为准。 */
    (void)baudrate;
    __HAL_UART_ENABLE_IT(ATK_MO301_GET_HUART(), UART_IT_IDLE);
    __HAL_UART_ENABLE_IT(ATK_MO301_GET_HUART(), UART_IT_RXNE);
}

/**
 * @brief       ATK-MO301 UART中断回调函数
 * @param       无
 * @retval      无
 */
/**
 * @brief       调试：快照打印当前接收缓冲（hex）
 * @param       tag: 打印前缀，标明调用场景
 * @note        只读不动缓冲（不清 finsh/len，不干扰后续解析）。
 *              关中断取快照避免 ISR 并发写导致长度与内容不一致。
 */
void atk_mo301_uart_rx_dump(const char *tag)
{
    uint16_t len;
    uint16_t i;
    
    __disable_irq();
    len = g_uart_rx_frame.sta.len;
    __enable_irq();
    
    printf("[MO301-RX] %s len=%u:", tag, (unsigned)len);
    if (len == 0U)
    {
        printf(" (empty -> 模块完全没回话)\r\n");
        return;
    }
    for (i = 0U; (i < len) && (i < 64U); i++)
    {
        printf(" %02X", g_uart_rx_frame.buf[i]);
    }
    printf("\r\n");
}

void atk_mo301_uart_irq_handler(void)
{
    uint8_t tmp;
    
    if (__HAL_UART_GET_FLAG(ATK_MO301_GET_HUART(), UART_FLAG_ORE) != RESET)    /* UART接收过载错误中断 */
    {
        __HAL_UART_CLEAR_OREFLAG(ATK_MO301_GET_HUART());                       /* 清除接收过载错误中断标志 */
        (void)ATK_MO301_GET_HUART()->Instance->SR;                               /* 先读SR寄存器，再读DR寄存器 */
        (void)ATK_MO301_GET_HUART()->Instance->DR;
    }
    
    if (__HAL_UART_GET_FLAG(ATK_MO301_GET_HUART(), UART_FLAG_RXNE) != RESET)   /* UART接收中断 */
    {
        tmp = ATK_MO301_GET_HUART()->Instance->DR;                               /* 直接读取DR寄存器获取数据 */
        
        if (g_uart_rx_frame.sta.len < (ATK_MO301_UART_RX_BUF_SIZE - 1)) /* 判断UART接收缓冲是否溢出
                                                                         * 留出一位给结束符'\0'
                                                                         */
        {
            g_uart_rx_frame.buf[g_uart_rx_frame.sta.len] = tmp;         /* 将接收到的数据写入缓冲 */
            g_uart_rx_frame.sta.len++;                                  /* 更新接收到的数据长度 */
        }
        else                                                            /* UART接收缓冲溢出 */
        {
            g_uart_rx_frame.sta.len = 0;                                /* 覆盖之前收到的数据 */
            g_uart_rx_frame.buf[g_uart_rx_frame.sta.len] = tmp;         /* 将接收到的数据写入缓冲 */
            g_uart_rx_frame.sta.len++;                                  /* 更新接收到的数据长度 */
        }
    }
    
    if (__HAL_UART_GET_FLAG(ATK_MO301_GET_HUART(), UART_FLAG_IDLE) != RESET)   /* UART总线空闲中断 */
    {
        g_uart_rx_frame.sta.finsh = 1;                                  /* 标记帧接收完成 */
        
        (void)ATK_MO301_GET_HUART()->Instance->SR;                               /* 先读SR寄存器 */
        (void)ATK_MO301_GET_HUART()->Instance->DR;                               /* 再读DR寄存器 */
    }
}
