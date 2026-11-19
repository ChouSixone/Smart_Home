/**
 ******************************************************************************
 * @file    DHT11.c
 * @brief   DHT11 温湿度传感器驱动（单总线，DQ = PA8）
 *
 * 时序要点（DHT11 数据手册）：
 *   主机拉低 DQ 至少 18ms 作为起始信号 -> 释放总线 20~40us
 *   -> DHT11 拉低 80us 应答 -> DHT11 拉高 80us
 *   -> 40 bit 数据，每 bit = 50us 低电平 + 高电平（26~28us 表示 0，70us 表示 1）
 *   -> 校验和 = 前 4 字节之和的低 8 位
 *
 * 计时策略（本轮修正）：
 *   旧版微秒延时写成 "主频/4 次空循环"，实际时长完全取决于编译优化等级：
 *   实测 40us 的采样点可能落到 20us 甚至更早，于是每个 bit 的高电平都被采到，
 *   40 位全读成 1、5 个字节全 0xFF，校验和 0xFC != 0xFF 必然失败
 *   —— 这就是串口一直打印 "checksum" 的来源，而不是接线问题。
 *
 *   新版改用 Cortex-M3 的 DWT 周期计数器（CYCCNT，每 1/72MHz 加 1）做真实计时，
 *   不依赖编译器优化等级。判 0/1 也不再"固定延时后采样"，而是直接测量高电平宽度：
 *     bit=0 高电平 26~28us，bit=1 高电平 70us，以 48us 为分界。
 *   测宽度的好处是对中断打断鲁棒：SysTick 打进来只会让测量值偏长约 10us，
 *   26+10=36us 仍小于 48us，不会被误判成 1。
 *
 *   毫秒级延时（起始信号拉低 20ms）仍用 osDelay，把 CPU 让给其它任务。
 *
 * 并发保护（本轮新增，这是本次读失败的另一半原因）：
 *   起始信号释放后只有 20~40us，DHT11 就开始应答，整帧 40 bit 约 5ms。
 *   这 5ms 里如果发生任务切换，本任务的时序就被整体推迟了几十毫秒，
 *   帧彻底错位 —— 表现为"checksum"或"edge timeout"。
 *   task_sensor 是 osPriorityBelowNormal，而 task_net 是 osPriorityNormal，
 *   task_net 每 500ms 醒来跑 ESP8266 的 AT 命令（内部有几十毫秒的忙等循环），
 *   一旦正好落在这 5ms 里，必然把一帧数据毁掉。
 *
 *   解决办法用 vTaskSuspendAll() 而不是 taskENTER_CRITICAL()：
 *     前者只禁止任务切换，中断照常；后者连中断一起关掉。
 *   必须选前者的原因是本工程 USART 用 1 字节硬件 FIFO 收 AT 数据，
 *   关中断 5ms 会丢掉 57 个字节（115200 波特），把 ESP8266 的响应截断；
 *   而 SysTick 中断本身只有几十个周期（约 1us），对 26us/70us 的判定毫无影响。
 ******************************************************************************
 */

#include "DHT11.h"

#include "FreeRTOS.h"
#include "task.h"
#include "cmsis_os2.h"

/* 最近一次读到的原始 5 字节，失败时也保留（未读到的位置填 0xEE）。
   存在的意义是把"checksum"这一个词拆开：如果 5 个字节全是 0xFF，说明位全被
   读成了 1（时序太快或没接）；如果是看似随机的值，说明帧错位了；
   如果只有校验字节错，说明数据本身基本正确。上层打印它就能一次定位。 */
static uint8_t s_frame[5];

/* 单个电平的最长等待时间（微秒）。DHT11 最长电平是 80us 应答，
   给到 100us 已经足够宽容；超过就说明没接、没供电或时序被打断。 */
#define DHT11_EDGE_TIMEOUT_US   100U

/* 判 0/1 的高电平宽度分界。
   bit=0 的高电平是 26~28us，bit=1 是 70us，几何中点约 49us。
   这里取 55us 而不是 49us，是为了给 SysTick 让路：本项目 tick=1ms，
   一帧 40 bit 约 5ms，必然被 SysTick 打断几次；中断只在"高电平还没结束"
   时把测量值拉长（不会缩短），所以 0 位最坏情况约 28+20=48us，仍在 55 以下；
   而 1 位最短也有 70us，远在 55 以上。取 49us 的话 48 与 49 只差 1us，太险。 */
#define DHT11_BIT_THRESHOLD_US  55U

/* 微秒 -> DWT 周期数。72MHz 下 1us = 72 个周期。 */
#define DHT11_US_TO_CYCLES(us)  ((uint32_t)(us) * (HAL_RCC_GetHCLKFreq() / 1000000U))

/* 打开 DWT 周期计数器。只做一次，之后 DWT->CYCCNT 每过一个主频周期加 1。 */
static void DHT11_TimingInit(void)
{
    static uint8_t inited = 0U;

    if (inited != 0U) return;

    CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;   /* 先给 DWT 供时钟 */
    DWT->CYCCNT = 0U;
    DWT->CTRL  |= DWT_CTRL_CYCCNTENA_Msk;             /* 再启动计数 */
    inited = 1U;
}

/* 微秒级忙等。微秒级只能用忙等：osDelay 最小粒度是 1 个 tick（本项目 1ms），
   比被测信号还宽。 */
static void DHT11_DelayUs(uint32_t us)
{
    uint32_t start;
    uint32_t ticks;

    DHT11_TimingInit();

    start = DWT->CYCCNT;
    ticks = DHT11_US_TO_CYCLES(us);
    while ((DWT->CYCCNT - start) < ticks)
    {
        ;
    }
}

/* 从 start 时刻起算，是否已经等了超过 us 微秒。
   用无符号减法，CYCCNT 回绕（约 59 秒）也不影响。 */
static uint8_t DHT11_Timeout(uint32_t start, uint32_t us)
{
    return ((DWT->CYCCNT - start) > DHT11_US_TO_CYCLES(us)) ? 1U : 0U;
}

/* DQ 切输出推挽（主机主动驱动总线） */
static void DHT11_IoOutput(void)
{
    GPIO_InitTypeDef GPIO_InitStruct = {0};

    GPIO_InitStruct.Pin   = DHT11_Pin;
    GPIO_InitStruct.Mode  = GPIO_MODE_OUTPUT_PP;
    GPIO_InitStruct.Pull  = GPIO_PULLUP;
    GPIO_InitStruct.Speed = GPIO_SPEED_FREQ_HIGH;
    HAL_GPIO_Init(DHT11_GPIO_Port, &GPIO_InitStruct);
}

/* DQ 切输入，并打开内部上拉。
   为什么要上拉：DHT11 输出级是开漏的，只能主动拉低，高电平靠上拉电阻。
   模块板上通常带 4.7k~10k，但裸传感器和部分廉价模块没有 —— 此时引脚浮空，
   读到的永远是 1，40 位全成 1、5 个字节全 0xFF，校验和必然失败。
   开内部上拉（STM32F1 约 30~50k）的副作用可以忽略：DHT11 拉低时吸收电流
   远超 0.1mA，26us 的低电平压得下去；上升沿被拉慢到几微秒，对 70us 的
   测量窗口毫无影响。换句话说，有外部上拉时它只是并联一个更弱的上拉，
   没有外部上拉时它就是救命的那个。 */
static void DHT11_IoInput(void)
{
    GPIO_InitTypeDef GPIO_InitStruct = {0};

    GPIO_InitStruct.Pin   = DHT11_Pin;
    GPIO_InitStruct.Mode  = GPIO_MODE_INPUT;
    GPIO_InitStruct.Pull  = GPIO_PULLUP;
    GPIO_InitStruct.Speed = GPIO_SPEED_FREQ_HIGH;
    HAL_GPIO_Init(DHT11_GPIO_Port, &GPIO_InitStruct);
}

/* 起始信号：拉低至少 18ms（此处 20ms），然后释放总线 30us 等应答。 */
static void DHT11_Reset(void)
{
    DHT11_IoOutput();
    DHT11_LOW();
    osDelay(20U);
    DHT11_HIGH();
    DHT11_DelayUs(30U);
}

/* 等待 DHT11 的 80us + 80us 应答。
   三种失败分开报：完全没有下拉 = 传感器不存在；下拉或释放卡住 = 时序被打断。
   超时判断用 DWT 的真实时间，不是循环次数 —— 循环次数和微秒没有固定换算关系。 */
static dht11_status_t DHT11_WaitResponse(void)
{
    uint32_t start;

    DHT11_IoInput();

    /* 等 DHT11 把总线拉低。注意要先给一小段缓冲：释放总线后到 DHT11 拉低
       之间有 20~40us 的正常高电平，这里直接等下拉即可，因为 30us 的释放延时
       已经在 DHT11_Reset 里等过了。 */
    start = DWT->CYCCNT;
    while (DHT11_DQ_READ() == GPIO_PIN_SET)
    {
        if (DHT11_Timeout(start, DHT11_EDGE_TIMEOUT_US) != 0U) return DHT11_ERR_NO_RESPONSE;
    }

    start = DWT->CYCCNT;
    while (DHT11_DQ_READ() == GPIO_PIN_RESET)        /* 等 80us 低电平结束 */
    {
        if (DHT11_Timeout(start, DHT11_EDGE_TIMEOUT_US) != 0U) return DHT11_ERR_TIMEOUT;
    }

    start = DWT->CYCCNT;
    while (DHT11_DQ_READ() == GPIO_PIN_SET)          /* 等 80us 高电平结束 */
    {
        if (DHT11_Timeout(start, DHT11_EDGE_TIMEOUT_US) != 0U) return DHT11_ERR_TIMEOUT;
    }

    return DHT11_OK;
}

/* 读一个 bit。返回值 0 / 1，-1 表示等待边沿超时。
   做法是直接测量高电平持续了多久，而不是"延时 40us 再采样"：
     高电平 26~28us -> bit 0
     高电平 70us    -> bit 1
   测宽度的容错比定点采样好：万一被中断打断，测量值只会偏长（进中断的那一刻
   高电平还没结束，回来时还是高），26us 偏长 20us 也只有 46us，仍在分界以下；
   而定点采样被同一次中断推迟 20us，就会把 0 读成 1。 */
static int32_t DHT11_ReadBit(void)
{
    uint32_t start;

    /* 等 50us 低电平结束（这一段本身不带信息） */
    start = DWT->CYCCNT;
    while (DHT11_DQ_READ() == GPIO_PIN_RESET)
    {
        if (DHT11_Timeout(start, DHT11_EDGE_TIMEOUT_US) != 0U) return -1;
    }

    /* 量高电平宽度 */
    start = DWT->CYCCNT;
    while (DHT11_DQ_READ() == GPIO_PIN_SET)
    {
        if (DHT11_Timeout(start, DHT11_EDGE_TIMEOUT_US) != 0U) return -1;
    }

    return ((DWT->CYCCNT - start) > DHT11_US_TO_CYCLES(DHT11_BIT_THRESHOLD_US)) ? 1 : 0;
}

/* 读一个字节（高位先出）。返回 0~255，-1 表示中途超时。 */
static int32_t DHT11_ReadByte(void)
{
    uint8_t i;
    uint8_t dat = 0U;
    int32_t bit;

    for (i = 0U; i < 8U; i++)
    {
        bit = DHT11_ReadBit();
        if (bit < 0) return -1;
        dat = (uint8_t)((dat << 1) | (uint8_t)bit);
    }
    return (int32_t)dat;
}

dht11_status_t DHT11_Init(void)
{
    /* DHT11 上电后需要 1s 稳定期，期间不能发任何起始信号，
       所以这里先等 1s 再探测。
       注意 Init 只是"通电自检"：即使第一次读失败也照样返回失败码让调用方打印，
       但驱动本身仍可继续用 —— DHT11 无状态，下一次 Read 就是干净的一次完整时序。 */
    DHT11_TimingInit();

    DHT11_IoOutput();
    DHT11_HIGH();
    osDelay(1000U);

    return DHT11_Read(NULL, NULL);
}

dht11_status_t DHT11_Read(uint8_t *temp, uint8_t *humi)
{
    uint8_t buf[5];
    uint8_t i;
    uint16_t sum;
    dht11_status_t status;
    int32_t byte;

    /* 必须自己保证 DWT 已启动：CYCCNT 没跑的话所有超时判断都恒为"还没超时"，
       循环会永远转下去。放在这里而不是只放在 Init 里，是为了让 Read 可以单独调用。 */
    DHT11_TimingInit();

    for (i = 0U; i < 5U; i++) s_frame[i] = 0xEEU;

    DHT11_Reset();

    /* 从这里到 40 bit 读完约 5.2ms，全程不允许任务切换，
       否则一帧会被推迟几十毫秒而彻底错位。
       注意：vTaskSuspendAll 期间绝不能调用 osDelay 或任何会阻塞的 API，
       所以起始信号那 20ms 的 osDelay 必须放在保护窗口外面。 */
    (void)vTaskSuspendAll();

    status = DHT11_WaitResponse();
    if (status != DHT11_OK)
    {
        (void)xTaskResumeAll();
        return status;
    }

    for (i = 0U; i < 5U; i++)
    {
        byte = DHT11_ReadByte();
        if (byte < 0)
        {
            (void)xTaskResumeAll();
            return DHT11_ERR_TIMEOUT;
        }
        buf[i] = (uint8_t)byte;
        s_frame[i] = (uint8_t)byte;
    }

    (void)xTaskResumeAll();

    sum = (uint16_t)buf[0] + buf[1] + buf[2] + buf[3];
    if ((uint8_t)(sum & 0xFFU) != buf[4]) return DHT11_ERR_CHECKSUM;

    /* 校验通过才写输出：校验失败时调用方拿到的仍是它自己原来的值，
       不会被半截数据污染。 */
    if (humi != NULL) *humi = buf[0];
    if (temp != NULL) *temp = buf[2];

    return DHT11_OK;
}

/* 取最近一次读到的原始 5 字节（顺序：湿度整数、湿度小数、温度整数、温度小数、校验和）。
   失败时同样有效，未读到的位置是 0xEE。 */
const uint8_t *DHT11_LastFrame(void)
{
    return s_frame;
}

const char *DHT11_ErrStr(dht11_status_t status)
{
    switch (status)
    {
    case DHT11_OK:              return "ok";
    case DHT11_ERR_NO_RESPONSE: return "no response";
    case DHT11_ERR_TIMEOUT:     return "edge timeout";
    case DHT11_ERR_CHECKSUM:    return "checksum";
    default:                    return "unknown";
    }
}
