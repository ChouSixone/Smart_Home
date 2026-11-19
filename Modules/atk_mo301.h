/**
 ****************************************************************************************************
 * @file        atk_mo301.h
 * @author      正点原子团队(ALIENTEK)
 * @version     V1.0
 * @date        2022-06-21
 * @brief       ATK-MO301模块驱动代码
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

#ifndef __ATK_MO301_H
#define __ATK_MO301_H

#include "main.h"

/* 获取响应数据包超时时间设置(毫秒) */
#define ATK_MO301_GET_ACK_TIMEOUT   500

/* ATK-MO301模块指纹库容量 */
#define ATK_MO301_MAX_PAGE          (500 - 1)

/* 特征缓冲区ID定义 */
#define ATK_MO301_CHARBUF_1         1
#define ATK_MO301_CHARBUF_2         2
#define ATK_MO301_CHARBUF_3         3
#define ATK_MO301_CHARBUF_4         4

/* 返回值定义 */
#define ATK_MO301_EOK               0   /* 无错误 */
#define ATK_MO301_ERROR             1   /* 普通错误 */
#define ATK_MO301_EINVAL            2   /* 参数无效 */
#define ATK_MO301_ETIMEOUT          3   /* 超时错误 */

/* 函数声明 */
uint8_t atk_mo301_init(uint32_t baudrate);                                                                              /* ATK-MO301模块握手 */
uint8_t atk_mo301_shake(void);                                                                                          /* ATK-MO301模块握手 */
uint8_t atk_mo301_sleep(void);                                                                                          /* ATK-MO301模块睡眠 */
uint8_t atk_mo301_cancel(void);                                                                                         /* ATK-MO301模块取消命令 */
uint8_t atk_mo301_autoenroll(uint16_t id, uint8_t times, uint32_t timeout);                                             /* ATK-MO301模块自动录入指纹 */
uint8_t atk_mo301_autoidentify(uint16_t id, uint32_t timeout, uint16_t *ack_id, uint16_t *score);                       /* ATK-MO301模块自动指纹验证 */
uint8_t atk_mo301_deletechar(uint16_t id, uint16_t cnt);                                                                /* ATK-MO301模块删除指纹模板 */
uint8_t atk_mo301_empty(void);                                                                                          /* ATK-MO301模块清空指纹库 */
uint8_t atk_mo301_get_validnum(uint16_t *valid_num);                                                                    /* 获取ATK-MO301模块指纹库有效模板数量 */
uint8_t atk_mo301_get_last_conf(void);                                                                                  /* 读取最近一次应答的原始确认码 */
uint8_t atk_mo301_getimage(void);                                                                                       /* ATK-MO301模块获取指纹图像 */
uint8_t atk_mo301_getenrollimage(void);                                                                                 /* ATK-MO301模块注册时获取指纹图像 */
uint8_t atk_mo301_genchar(uint8_t id);                                                                                  /* ATK-MO301模块生成特征 */
uint8_t atk_mo301_regmb(void);                                                                                          /* ATK-MO301模块合并模板 */
uint8_t atk_mo301_stormb(uint8_t buf_id, uint16_t page_id);                                                             /* ATK-MO301模块存储模板 */
uint8_t atk_mo301_searchmb(uint8_t buf_id, uint16_t start_page, uint16_t page_num, uint16_t *ack_id, uint16_t *score);  /* ATK-MO301模块搜索模板 */

#endif
