/**
 ******************************************************************************
 * @file    BH1750.h
 * @brief   BH1750 数字光照传感器驱动（硬件 I2C1，PB6=SCL PB7=SDA）
 *
 * 换算公式：LUX = 原始值 / 1.2（原始值是 16 位，高字节在前）
 *
 * 地址说明：
 *   BH1750 的 7 位地址由 ADDR 引脚决定 —— 接地 0x23，接 VCC 0x5C。
 *   HAL 库要求传 8 位地址（7 位地址左移一位），所以这里写 0x46 / 0xB8。
 *   读方向由 HAL_I2C_Master_Receive 自己把最低位置 1，调用方不要再手工 +1。
 ******************************************************************************
 */

#ifndef __BH1750_H
#define __BH1750_H

#include "main.h"
#include <stdint.h>

/* 本工程光照模块接在硬件 I2C1 上 */
#define BH1750_PORT                 hi2c1

/* ADDR 引脚接地时的 8 位写地址。若模块 ADDR 接了 VCC，改成 0xB8。 */
#define BH1750_ADDR_WRITE           0x46U

/* 工作模式操作码 */
#define BH1750_POW_OFF              0x00U   /* 断电 */
#define BH1750_POW_ON               0x01U   /* 上电 */
#define BH1750_POW_RST              0x07U   /* 复位数据寄存器（不会清掉工作模式） */
#define BH1750_CONT_HI_RSLT_1       0x10U   /* 连续测量，1lx 精度，周期约 120ms */
#define BH1750_CONT_HI_RSLT_2       0x11U   /* 连续测量，0.5lx 精度，周期约 120ms */
#define BH1750_CONT_LOW_RSLT        0x13U   /* 连续测量，4lx 精度，周期约 16ms */
#define BH1750_ONE_HI_RSLT_1        0x20U   /* 单次测量，1lx 精度，测完自动断电 */
#define BH1750_ONE_HI_RSLT_2        0x21U   /* 单次测量，0.5lx 精度，测完自动断电 */
#define BH1750_ONE_LOW_RSLT         0x23U   /* 单次测量，4lx 精度，测完自动断电 */

/* I2C 超时。100kHz 下单字节约 0.9ms，一次 2 字节读要 2~3ms；
   原来写 1ms 必然误报超时，这里给 50ms 留足余量。 */
#define BH1750_I2C_TIMEOUT_MS       50U

/* 连续测量首次转换需要 120ms，上电后必须等够才能读到有效值 */
#define BH1750_FIRST_CONV_MS        180U

/* 返回值。0 == 成功。 */
typedef enum
{
    BH1750_OK        = 0,   /* 成功 */
    BH1750_ERR_I2C   = 1,   /* I2C 无应答：没接、供电、地址错、上拉电阻缺失 */
    BH1750_ERR_PARAM = 2    /* 传入了空指针 */
} bh1750_status_t;

bh1750_status_t BH1750_Init(void);
bh1750_status_t BH1750_ReadRaw(uint16_t *raw);

/* 光照度，单位 lx（整数，已四舍五入） */

/* 光照度，单位 0.1 lx（即返回值 235 表示 23.5 lx）。
   BH1750 原始值是 16 位，lux = raw / 1.2 天生带小数；
   直接取整会把暗光下的变化整个抹掉（0~9 lx 全显示成 0~9 几个数）。
   上限 6553.5 lx，够覆盖物模型的 0~1500 范围。 */
bh1750_status_t BH1750_ReadLuxX10(uint32_t *lux_x10);

const char     *BH1750_ErrStr(bh1750_status_t status);

#endif /* __BH1750_H */
