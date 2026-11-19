/**
 ******************************************************************************
 * @file    OLED.h
 * @brief   SSD1306 128x64 OLED 驱动（软件 I2C，PB8=SCL PB9=SDA）
 *
 * 用法分两步：
 *   1) 先用 OLED_ShowXxx 把内容画进显存（这一步只改 RAM，不碰 I2C）
 *   2) 再调一次 OLED_Update（全屏）或 OLED_RefreshArea（局部）真正发给屏幕
 * 这样一屏内容只产生一次 I2C 传输，而不是每个字符传一次。
 *
 * 坐标约定（和旧版一致）：
 *   line   1~4   （屏高 64 像素 / 字高 16 像素）
 *   column 1~16  （屏宽 128 像素 / 字宽 8 像素）
 ******************************************************************************
 */

#ifndef __OLED_H
#define __OLED_H

#include "stm32f1xx_hal.h"
#include <stdint.h>

/* 这里刻意不 include OLED_Font.h：那张字模表在头文件里是"定义"而不是
   "声明"，谁包含它谁就复制一份 41KB 的数据。以前只有 OLED.c 用它所以
   没人发现，task_ui.c 一旦包含 OLED.h 就会出现
   L6200E: Symbol OLED_F8x16 multiply defined。字模只在 OLED.c 内部使用。 */

#define OLED_WIDTH      128U
#define OLED_HEIGHT     64U
#define OLED_PAGES      8U      /* 64 像素 / 每页 8 像素 */

void OLED_Init(void);

/* 只清显存，不发 I2C。要屏幕也变黑请接 OLED_Update。 */
void OLED_ClearBuffer(void);

/* 把整块显存发给屏幕 */
void OLED_Update(void);

/* 把显存的矩形区域发给屏幕。x/y 是像素坐标，不是页号。
   height 跨页时内部按页循环发送。 */
void OLED_RefreshArea(uint8_t x, uint8_t y, uint8_t width, uint8_t height);

/* 以下四个只改显存，不发 I2C */
void OLED_ShowChar(uint8_t line, uint8_t column, char ch);
void OLED_ShowString(uint8_t line, uint8_t column, const char *str);
void OLED_ShowNum(uint8_t line, uint8_t column, uint32_t number, uint8_t len);
void OLED_ShowSignedNum(uint8_t line, uint8_t column, int32_t number, uint8_t len);

#endif /* __OLED_H */
