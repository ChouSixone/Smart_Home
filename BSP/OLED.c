/**
 ******************************************************************************
 * @file    OLED.c
 * @brief   SSD1306 128x64 OLED 驱动（软件 I2C，PB8=SCL PB9=SDA）
 *
 * 为什么是软件 I2C：
 *   SSD1306 只支持写、没有读，时序简单，用两个 GPIO 模拟就够了，
 *   把硬件 I2C1 留给光照传感器。代价是刷屏慢（约 20ms 全屏）。
 *
 * 显存模型：
 *   SSD1306 的 GDDRAM 按"页"组织：8 页 x 128 列，每页 8 像素高，
 *   一个字节的 bit0~bit7 就是从页顶往下的 8 个像素。
 *   所以本地镜像写成 uint8_t s_buffer[8][128]，跟芯片里的排布一模一样，
 *   刷新时按页整段搬过去即可，不需要任何重排。
 *
 * 并发说明：
 *   这套驱动是可重入的没有加锁，本工程约定只在 task_ui 一个任务里调用。
 *   如果以后多个任务都要画屏，必须在外层加互斥量。
 ******************************************************************************
 */

#include "OLED.h"
#include "OLED_Font.h"   /* 字模表只在本文件可见 */
#include "main.h"
#include "cmsis_os2.h"

#define OLED_W_SCL(x)   HAL_GPIO_WritePin(OLED_SCL_GPIO_Port, OLED_SCL_Pin, (GPIO_PinState)(x))
#define OLED_W_SDA(x)   HAL_GPIO_WritePin(OLED_SDA_GPIO_Port, OLED_SDA_Pin, (GPIO_PinState)(x))

/* SSD1306 的 I2C 从机地址固定 0x78（7 位地址 0x3C 左移一位） */
#define OLED_I2C_ADDR   0x78U
#define OLED_CTRL_CMD   0x00U   /* 控制字节：后面跟的是命令 */
#define OLED_CTRL_DATA  0x40U   /* 控制字节：后面跟的是显存数据 */

#define OLED_FONT_FIRST 0x20U   /* 字库第一个字符：空格 */
#define OLED_FONT_LAST  0x7EU   /* 字库最后一个字符：波浪号 */
#define OLED_FONT_COUNT 95U     /* 0x7E - 0x20 + 1 */

/* 8 页 x 128 列 = 1024 字节，是整个驱动唯一的大块 RAM 开销 */
static uint8_t s_buffer[OLED_PAGES][OLED_WIDTH];

/* ---------------- 软件 I2C 底层 ---------------- */

static void OLED_I2cInit(void)
{
    GPIO_InitTypeDef GPIO_InitStruct = {0};

    __HAL_RCC_GPIOB_CLK_ENABLE();

    /* 开漏输出：总线靠外部/内部上拉拉高，两个设备同时拉低也不会短路。
       这和 I2C 规范要求的一致，推挽输出会烧引脚。 */
    GPIO_InitStruct.Pin   = OLED_SCL_Pin | OLED_SDA_Pin;
    GPIO_InitStruct.Mode  = GPIO_MODE_OUTPUT_OD;
    GPIO_InitStruct.Pull  = GPIO_PULLUP;
    GPIO_InitStruct.Speed = GPIO_SPEED_FREQ_HIGH;
    HAL_GPIO_Init(GPIOB, &GPIO_InitStruct);

    OLED_W_SCL(1);
    OLED_W_SDA(1);
}

static void OLED_I2cStart(void)
{
    OLED_W_SDA(1);
    OLED_W_SCL(1);
    OLED_W_SDA(0);      /* SCL 高电平期间 SDA 由高变低 = 起始条件 */
    OLED_W_SCL(0);
}

static void OLED_I2cStop(void)
{
    OLED_W_SDA(0);
    OLED_W_SCL(1);
    OLED_W_SDA(1);      /* SCL 高电平期间 SDA 由低变高 = 停止条件 */
}

/* 发送一个字节。第 9 个时钟是应答位，这里只产生时钟不检查 —— 
   SSD1306 只写不读，就算没应答也拿不到错误信息，检查没有意义。 */
static void OLED_I2cSendByte(uint8_t byte)
{
    uint8_t i;

    for (i = 0U; i < 8U; i++)
    {
        OLED_W_SDA((byte & (0x80U >> i)) ? 1 : 0);
        OLED_W_SCL(1);
        OLED_W_SCL(0);
    }
    OLED_W_SCL(1);      /* 应答时钟 */
    OLED_W_SCL(0);
}

static void OLED_WriteCmd(uint8_t cmd)
{
    OLED_I2cStart();
    OLED_I2cSendByte(OLED_I2C_ADDR);
    OLED_I2cSendByte(OLED_CTRL_CMD);
    OLED_I2cSendByte(cmd);
    OLED_I2cStop();
}

/* 一次连续写一串显存数据。SSD1306 会自动把列地址加 1，
   所以整页 128 字节只需要一次起始/停止，比逐字节发送快一个数量级。 */
static void OLED_WriteDataBlock(const uint8_t *data, uint8_t len)
{
    uint8_t i;

    OLED_I2cStart();
    OLED_I2cSendByte(OLED_I2C_ADDR);
    OLED_I2cSendByte(OLED_CTRL_DATA);
    for (i = 0U; i < len; i++)
    {
        OLED_I2cSendByte(data[i]);
    }
    OLED_I2cStop();
}

static void OLED_SetCursor(uint8_t page, uint8_t column)
{
    OLED_WriteCmd((uint8_t)(0xB0U | page));                  /* 定位到第 page 页 */
    OLED_WriteCmd((uint8_t)(0x10U | ((column & 0xF0U) >> 4))); /* 列地址高 4 位 */
    OLED_WriteCmd((uint8_t)(0x00U | (column & 0x0FU)));       /* 列地址低 4 位 */
}

/* ---------------- 对外接口 ---------------- */

void OLED_RefreshArea(uint8_t x, uint8_t y, uint8_t width, uint8_t height)
{
    uint8_t page_start;
    uint8_t page_end;
    uint8_t page;

    if (x >= OLED_WIDTH || y >= OLED_HEIGHT) return;
    if (width == 0U || height == 0U) return;
    if ((uint16_t)x + width > OLED_WIDTH)  width  = (uint8_t)(OLED_WIDTH - x);
    if ((uint16_t)y + height > OLED_HEIGHT) height = (uint8_t)(OLED_HEIGHT - y);

    page_start = (uint8_t)(y / 8U);
    page_end   = (uint8_t)((y + height - 1U) / 8U);

    for (page = page_start; page <= page_end; page++)
    {
        OLED_SetCursor(page, x);
        OLED_WriteDataBlock(&s_buffer[page][x], width);
    }
}

void OLED_Update(void)
{
    OLED_RefreshArea(0U, 0U, OLED_WIDTH, OLED_HEIGHT);
}

void OLED_ClearBuffer(void)
{
    uint8_t page;
    uint8_t col;

    for (page = 0U; page < OLED_PAGES; page++)
    {
        for (col = 0U; col < OLED_WIDTH; col++)
        {
            s_buffer[page][col] = 0x00U;
        }
    }
}

/* 取一个字符的 16 字节点阵。越界字符统一显示成 '?'：
   字库只覆盖 0x20~0x7E，传中文或换行符会读到数组外面去。 */
static const uint8_t *OLED_Glyph(char ch)
{
    uint8_t idx;

    if ((uint8_t)ch < OLED_FONT_FIRST || (uint8_t)ch > OLED_FONT_LAST)
    {
        ch = '?';
    }
    idx = (uint8_t)((uint8_t)ch - OLED_FONT_FIRST);
    if (idx >= OLED_FONT_COUNT) idx = (uint8_t)('?' - OLED_FONT_FIRST);

    return OLED_F8x16[idx];
}

void OLED_ShowChar(uint8_t line, uint8_t column, char ch)
{
    const uint8_t *glyph;
    uint8_t page;
    uint8_t col;
    uint8_t i;

    if (line < 1U || line > 4U || column < 1U || column > 16U) return;

    glyph = OLED_Glyph(ch);
    page  = (uint8_t)((line - 1U) * 2U);          /* 一个 16 像素高的字符占两页 */
    col   = (uint8_t)((column - 1U) * 8U);

    for (i = 0U; i < 8U; i++)
    {
        s_buffer[page][col + i]      = glyph[i];        /* 上半字模 */
        s_buffer[page + 1U][col + i] = glyph[i + 8U];   /* 下半字模 */
    }
}

void OLED_ShowString(uint8_t line, uint8_t column, const char *str)
{
    uint8_t i;

    if (str == NULL) return;

    for (i = 0U; str[i] != '\0'; i++)
    {
        /* 一行最多 16 个字符，超出直接截断，不做自动换行 */
        if ((uint16_t)column + i > 16U) break;
        OLED_ShowChar(line, (uint8_t)(column + i), str[i]);
    }
}

/* 10 的 n 次方。只在本文件内部用，n 最多 9（32 位无符号数最多 10 位）。 */
static uint32_t OLED_Pow10(uint8_t n)
{
    uint32_t result = 1U;

    while (n--)
    {
        result *= 10U;
    }
    return result;
}

void OLED_ShowNum(uint8_t line, uint8_t column, uint32_t number, uint8_t len)
{
    uint8_t i;
    uint8_t digit;

    if (len == 0U || len > 10U) return;

    for (i = 0U; i < len; i++)
    {
        if ((uint16_t)column + i > 16U) break;
        /* 高位先出：第 0 位是 10^(len-1) */
        digit = (uint8_t)((number / OLED_Pow10((uint8_t)(len - i - 1U))) % 10U);
        OLED_ShowChar(line, (uint8_t)(column + i), (char)('0' + digit));
    }
}

void OLED_ShowSignedNum(uint8_t line, uint8_t column, int32_t number, uint8_t len)
{
    uint32_t magnitude;

    if (len == 0U) return;

    /* 先画符号位，数字部分少一位。
       注意 -2147483648 取反会溢出，所以先转成无符号再取绝对值。 */
    if (number < 0)
    {
        OLED_ShowChar(line, column, '-');
        magnitude = (uint32_t)(-(int64_t)number);
    }
    else
    {
        OLED_ShowChar(line, column, '+');
        magnitude = (uint32_t)number;
    }

    if (len > 1U)
    {
        OLED_ShowNum(line, (uint8_t)(column + 1U), magnitude, (uint8_t)(len - 1U));
    }
}

void OLED_Init(void)
{
    /* 上电后 SSD1306 内部稳压与电荷泵需要时间稳定。旧版用两层 1000 次
       空循环、纯烧 CPU，这里换成 osDelay：既等够了时间，又把 CPU 让给
       其它任务（此时 task_net 正在连 Wi-Fi）。 */
    osDelay(100U);

    OLED_I2cInit();

    OLED_WriteCmd(0xAEU);   /* 关显示 */
    OLED_WriteCmd(0xD5U);   /* 时钟分频 */
    OLED_WriteCmd(0x80U);
    OLED_WriteCmd(0xA8U);   /* 多路复用率 = 64 行 */
    OLED_WriteCmd(0x3FU);
    OLED_WriteCmd(0xD3U);   /* 显示偏移 = 0 */
    OLED_WriteCmd(0x00U);
    OLED_WriteCmd(0x40U);   /* 起始行 = 0 */
    OLED_WriteCmd(0xA1U);   /* 列地址从左到右递增（左右镜像） */
    OLED_WriteCmd(0xC8U);   /* 行地址从上到下递增（上下镜像） */
    OLED_WriteCmd(0xDAU);   /* COM 引脚配置 */
    OLED_WriteCmd(0x12U);
    OLED_WriteCmd(0x81U);   /* 对比度 */
    OLED_WriteCmd(0xCFU);
    OLED_WriteCmd(0xD9U);   /* 预充电周期 */
    OLED_WriteCmd(0xF1U);
    OLED_WriteCmd(0xDBU);   /* VCOMH 电压 */
    OLED_WriteCmd(0x30U);
    OLED_WriteCmd(0xA4U);   /* 显示跟随显存内容 */
    OLED_WriteCmd(0xA6U);   /* 正常显示（不反色） */
    OLED_WriteCmd(0x8DU);   /* 开电荷泵，128x64 屏必须开，否则不亮 */
    OLED_WriteCmd(0x14U);
    OLED_WriteCmd(0xAFU);   /* 开显示 */

    OLED_ClearBuffer();
    OLED_Update();
}
