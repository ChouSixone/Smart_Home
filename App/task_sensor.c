/**
 ******************************************************************************
 * @file    task_sensor.c
 * @brief   传感器采集任务（DHT11 温湿度 + BH1750 光照）
 *
 * 职责：周期性把两个传感器的当前值打包成一个 app_sensor_data_t，
 *       用 xQueueOverwrite 覆盖写进 appSensorQueue。
 *
 * 为什么用覆盖写：下游（task_net 上报、task_ui 显示）只关心"现在是多少"，
 * 不关心中间过程。队列长度 1 + xQueueOverwrite 的组合保证永远拿到最新值，
 * 且生产端永不阻塞 —— 传感器比云端快得多，阻塞式队列只会把旧数据堆起来。
 *
 * 错误处理策略：
 *   读失败不清零，保留上一次的有效值，同时把 ok 标志置 0。
 *   这样屏幕不会因为一次校验失败就闪成 0，云端也能看出"这是旧数据"。
 ******************************************************************************
 */

#include "freertos_app.h"

#include "DHT11.h"
#include "BH1750.h"

#include <stdio.h>

void Task_Sensor(void *argument)
{
    app_sensor_data_t data = {0};
    dht11_status_t    dht_status;
    bh1750_status_t   bh_status;
    dht11_status_t    dht_last  = DHT11_OK;   /* 上一次的结果，用来只在状态变化时打印 */
    bh1750_status_t   bh_last   = BH1750_OK;
    uint8_t           first     = 1U;

    (void)argument;

    /* 两个传感器各初始化一次。
       DHT11_Init 内部要等 1s 上电稳定期，BH1750_Init 内部要等 180ms
       首次转换，两次都是 osDelay，不占 CPU。 */
    dht_status = DHT11_Init();
    if (dht_status != DHT11_OK)
    {
        printf("[SENSOR] DHT11 init failed: %s\r\n", DHT11_ErrStr(dht_status));
    }

    bh_status = BH1750_Init();
    if (bh_status != BH1750_OK)
    {
        printf("[SENSOR] BH1750 init failed: %s\r\n", BH1750_ErrStr(bh_status));
    }

    for (;;)
    {
        /* ---- DHT11：整体阻塞约 20ms（起始信号）+ 5ms（40 bit 传输） ---- */
        dht_status = DHT11_Read(&data.temp, &data.humi);
        data.dht_ok = (dht_status == DHT11_OK) ? 1U : 0U;

        /* 只在状态发生变化的那一次打印，否则校验失败时会每 2 秒刷一行日志，
           把真正有用的信息冲掉。 */
        if (dht_status != dht_last)
        {
            if (dht_status == DHT11_OK)
            {
                printf("[SENSOR] DHT11 recovered\r\n");
            }
            else
            {
                /* 把原始 5 字节一起打出来。只报 "checksum" 等于什么都没说：
                     5A 00 1A 00 74  -> 正常帧，偶尔错了校验位（干扰）
                     FF FF FF FF FF  -> 位全读成 1：没接 / 没上拉 / 时序太快
                     random          -> 帧错位，起始信号没对准
                   一眼就能分清该查硬件还是查时序。 */
                const uint8_t *f = DHT11_LastFrame();
                printf("[SENSOR] DHT11 read failed: %s, raw=%02X %02X %02X %02X %02X\r\n",
                       DHT11_ErrStr(dht_status),
                       (unsigned)f[0], (unsigned)f[1], (unsigned)f[2],
                       (unsigned)f[3], (unsigned)f[4]);
            }
            dht_last = dht_status;
        }

        /* ---- BH1750：一次 I2C 读 2 字节，正常 2~3ms ---- */
        /* 只读一次 I2C。注意不要再顺手调一次 BH1750_ReadLux 想要整数 lux ——
           那是第二次硬件事务，两次之间传感器早已变化，算出来的两个数
           根本不代表同一时刻。整数 lx 由下游从 light_x10 自己除出来。 */
        bh_status = BH1750_ReadLuxX10(&data.light_x10);
        data.bh_ok = (bh_status == BH1750_OK) ? 1U : 0U;

        if (bh_status != bh_last)
        {
            if (bh_status == BH1750_OK) printf("[SENSOR] BH1750 recovered\r\n");
            else printf("[SENSOR] BH1750 read failed: %s\r\n", BH1750_ErrStr(bh_status));
            bh_last = bh_status;
        }

        if (first != 0U)
        {
            printf("[SENSOR] first sample: T=%u C, H=%u %%, L=%lu.%lu lux\r\n",
                   (unsigned)data.temp, (unsigned)data.humi,
                   (unsigned long)(data.light_x10 / 10UL), (unsigned long)(data.light_x10 % 10UL));
            first = 0U;
        }

        /* 队列长度 1，覆盖写永远成功，不需要判断返回值 */
        (void)xQueueOverwrite(appSensorQueue, &data);

        osDelay(APP_SENSOR_PERIOD_MS);
    }
}
