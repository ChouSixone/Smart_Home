/**
 ******************************************************************************
 * @file    task_ui.c
 * @brief   显示任务（SSD1306 128x64，软件 I2C）
 *
 * 职责：从 appSensorQueue 取最新一帧数据（xQueuePeek 不取走，取走会让
 *       task_net 拿不到），排版成 4 行文字画进显存，再刷到屏幕上。
 *
 * 刷屏策略（两种刷新方式各用一次，这是本文件最值得看的地方）：
 *   数据变化 -> OLED_Update()        整屏刷，1024 字节一次连续传输，
 *                                    不会出现上两行新值、下两行旧值的撕裂
 *   秒数变化 -> OLED_RefreshArea()   只刷第 4 行那 16 像素高的一条，
 *                                    数据没变时不做无谓的全屏搬运
 ******************************************************************************
 */

#include "freertos_app.h"

#include "OLED.h"

#include <stdio.h>
#include <string.h>

/* 第 4 行的像素纵向起点：(行号 - 1) * 16 = 48，高度 16 像素 */
#define UI_UPTIME_LINE_Y    48U

void Task_UI(void *argument)
{
    app_sensor_data_t data;
    app_sensor_data_t shown;
    char     line[24];
    uint32_t uptime_s;
    uint32_t shown_uptime;
    uint8_t  need_full_redraw = 1U;

    (void)argument;

    memset(&data, 0, sizeof(data));
    memset(&shown, 0xFF, sizeof(shown));   /* 不可能出现的初值，保证第一帧一定整屏刷 */
    shown_uptime = 0xFFFFFFFFU;

    OLED_Init();

    for (;;)
    {
        if (xQueuePeek(appSensorQueue, &data, 0) == pdPASS)
        {
            /* 结构体里全是 1/2/4 字节整型、连续排布无 padding，
               所以 memcmp 不会因对齐填充产生假差异。 */
            if (memcmp(&data, &shown, sizeof(data)) != 0)
            {
                need_full_redraw = 1U;
                shown = data;
            }
        }

        uptime_s = osKernelGetTickCount() / 1000U;

        if (need_full_redraw != 0U)
        {
            need_full_redraw = 0U;

            /* 第 1 行：温度湿度。DHT11 只有整数分辨率，本来就没有小数。 */
            (void)snprintf(line, sizeof(line), "T:%2uC  H:%2u%%",
                           (unsigned)data.temp, (unsigned)data.humi);
            OLED_ShowString(1U, 1U, line);

            /* 第 2 行：光照。带上 0.1 lx 那一位 —— BH1750 的原始值本来就
               精确到这个量级，取整成 1 lx 会把暗光下的变化整个抹掉。
               占 5 个字符宽度（含小数点），例如 "L: 23.5 lux"。 */
            (void)snprintf(line, sizeof(line), "L:%4lu.%lu lux",
                           (unsigned long)(data.light_x10 / 10UL),
                           (unsigned long)(data.light_x10 % 10UL));
            OLED_ShowString(2U, 1U, line);

            /* 第 3 行：两个传感器的健康状态。ERR 时上面显示的是上一次的有效值，
               不是 0 —— 这是 task_sensor 刻意的设计，避免读数闪成 0 误导人。 */
            (void)snprintf(line, sizeof(line), "DHT:%-3s BH:%-3s",
                           (data.dht_ok != 0U) ? "OK" : "ERR",
                           (data.bh_ok  != 0U) ? "OK" : "ERR");
            OLED_ShowString(3U, 1U, line);

            shown_uptime = uptime_s;
            (void)snprintf(line, sizeof(line), "UP:%lu s", (unsigned long)uptime_s);
            OLED_ShowString(4U, 1U, line);

            OLED_Update();
        }
        else if (uptime_s != shown_uptime)
        {
            /* 只有秒数变了：重画第 4 行的显存，然后只把这 16 像素高的一条
               发给屏幕。数据区一个字节都不动。 */
            shown_uptime = uptime_s;
            (void)snprintf(line, sizeof(line), "UP:%lu s", (unsigned long)uptime_s);
            OLED_ShowString(4U, 1U, line);
            OLED_RefreshArea(0U, UI_UPTIME_LINE_Y, OLED_WIDTH, 16U);
        }

        osDelay(APP_UI_PERIOD_MS);
    }
}
