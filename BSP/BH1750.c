/**
 ******************************************************************************
 * @file    BH1750.c
 * @brief   BH1750 数字光照传感器驱动（硬件 I2C1）
 ******************************************************************************
 */

#include "BH1750.h"
#include "i2c.h"
#include "cmsis_os2.h"

/* 写一个操作码（0x1x 连续测量 / 0x0x 电源控制 等单字节指令） */
static bh1750_status_t BH1750_WriteOpcode(uint8_t opcode)
{
    HAL_StatusTypeDef st;

    st = HAL_I2C_Master_Transmit(&BH1750_PORT, BH1750_ADDR_WRITE,
                                 &opcode, 1U, BH1750_I2C_TIMEOUT_MS);
    return (st == HAL_OK) ? BH1750_OK : BH1750_ERR_I2C;
}

bh1750_status_t BH1750_Init(void)
{
    bh1750_status_t status;

    status = BH1750_WriteOpcode(BH1750_POW_ON);
    if (status != BH1750_OK) return status;

    /* 切连续高精度测量。之后每次读寄存器拿到的都是最近一次转换结果，
       不需要每次读之前再发指令，也不需要在两次测量之间等。 */
    status = BH1750_WriteOpcode(BH1750_CONT_HI_RSLT_1);
    if (status != BH1750_OK) return status;

    /* 上电 + 切换模式后第一份数据要 120ms 才有效。
       这段时间一定要让出 CPU，不能空转等着。 */
    osDelay(BH1750_FIRST_CONV_MS);

    return BH1750_OK;
}

bh1750_status_t BH1750_ReadRaw(uint16_t *raw)
{
    uint8_t buf[2];
    HAL_StatusTypeDef st;

    if (raw == NULL) return BH1750_ERR_PARAM;

    /* 这里只传 8 位写地址，HAL 会在内部把最低位置 1 变读方向。
       旧代码手工写 BH1750_ADDRESS + 1，虽然结果一样，但一旦地址宏被改成
       0xB8 就会变成 0xB9（错），交给 HAL 处理不会出这种错。 */
    st = HAL_I2C_Master_Receive(&BH1750_PORT, BH1750_ADDR_WRITE,
                                buf, 2U, BH1750_I2C_TIMEOUT_MS);
    if (st != HAL_OK) return BH1750_ERR_I2C;

    *raw = (uint16_t)(((uint16_t)buf[0] << 8) | (uint16_t)buf[1]);
    return BH1750_OK;
}

/* 核心换算。芯片手册给的公式是 LUX = raw / 1.2。
   这里要的是"0.1 lx 单位的整数"，所以
     lux_x10 = raw / 1.2 * 10 = raw * 10 / 1.2 = raw * 100 / 12
   分子 +6 是四舍五入（除以 12 时，余数 >= 6 就进位）。

   这三个数字都不是随手写的，弄错就是十倍或十倍的十倍：
     raw * 10 / 12  得到的是 lx 整数（不是 0.1 lx）
     raw * 100 / 12 得到才是 0.1 lx        <- 正确
   校验：raw=120 应该是 100.0 lx，即 lux_x10=1000。
         (120*100+6)/12 = 1000，对。

   不用浮点的原因：本工程没开 FPU，任何 float/double 运算都会把
   __aeabi_fmul 那一整套软件浮点库拉进来，为一个小数点不值得。

   溢出核算：raw 最大 65535，65535*100 = 6553500，uint32 装得下；
   结果最大 546125（即 54612.5 lx），也远在 uint32 内。 */
static uint32_t BH1750_RawToLuxX10(uint16_t raw)
{
    return ((uint32_t)raw * 100U + 6U) / 12U;
}

bh1750_status_t BH1750_ReadLuxX10(uint32_t *lux_x10)
{
    uint16_t raw;
    bh1750_status_t status;

    if (lux_x10 == NULL) return BH1750_ERR_PARAM;

    status = BH1750_ReadRaw(&raw);
    if (status != BH1750_OK) return status;

    *lux_x10 = BH1750_RawToLuxX10(raw);
    return BH1750_OK;
}

const char *BH1750_ErrStr(bh1750_status_t status)
{
    switch (status)
    {
    case BH1750_OK:        return "ok";
    case BH1750_ERR_I2C:   return "i2c no ack";
    case BH1750_ERR_PARAM: return "null pointer";
    default:               return "unknown";
    }
}
