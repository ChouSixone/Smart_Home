/**
 * @file    esp8266.c
 * @brief   ESP8266 AT 客户端，挂在 USART2（PA2 = TX，PA3 = RX）。
 *
 * 数据怎么从模组走到任务里，这张图就是全部秘密：
 *
 *   ESP8266 TX --> PA3 --> USART2 --> 收到一字节触发 RXNE 中断
 *                                        |
 *                                        v
 *                              HAL_UART_RxCpltCallback
 *                                        |
 *                              搬 1 个字节进 s_rx[] 环形缓冲（中断写）
 *                                        |
 *                        任务的 ESP8266_WaitFor 循环往外读（任务写）
 *
 * 中断里只做最笨的活：搬一个字节、退出。所有判断（匹配关键字、算超时）
 * 都放在任务里做，因为 115200 波特率下每 87 微秒就来一个字节，
 * 在中断里做字符串比较或 printf 会把系统拖垮。
 */

#include "esp8266.h"

#include <string.h>

#include "FreeRTOS.h"
#include "task.h"
#include "cmsis_os.h"
#include "usart.h"

/* ---------------- 可调参数 ---------------- */

/* 接收环形缓冲的大小。115200 波特率约 11.5 KB/s，
   512 字节能顶住大约 40 ms 的任务卡顿。 */
#define ESP_RX_SIZE         512U

/* ESP8266_LastResp() 最多保留这么多字符，出错时用来 printf 看现场。 */
#define ESP_LAST_SIZE       256U

/* 发送超时。注意这是"整次发送"的总时间，不是每个字节的时间：
   115200 下 1 个字节约 87 微秒，上报物模型的 JSON 有 200 多字节，
   合计约 18 ms 。写 20 ms 会卡在边缘上偶然少发，所以留到 100 ms。 */
#define ESP_TX_TIMEOUT_MS   100U

/* ---------------- 内部状态 ---------------- */

static uint8_t s_rx[ESP_RX_SIZE];

/* s_head 只由中断写，s_tail 只由任务写。
   一生产者一消费者，而且索引是 16 位对齐变量，读写都是单条指令，
   不会读到"半个值"，所以不需要任何锁。 */
static volatile uint16_t s_head;
static volatile uint16_t s_tail;

/* HAL 每次只往这里放一个字节，放完就调用回调。 */
static uint8_t s_byte;

/* 上一次等待期间收到的原始文本。 */
static char     s_last[ESP_LAST_SIZE];
static uint16_t s_last_len;

/* ---------------- 对外接口 ---------------- */

/**
 * @brief  初始化驱动：清空缓冲状态，挂起第一个单字节中断接收。
 *
 * 之后的字节流就靠 HAL_UART_RxCpltCallback 自己续挂，这里只负责点火。
 * 由 task_net 在任务循环开始前调用一次。
 */
void ESP8266_Init(void)
{
    s_head     = 0U;
    s_tail     = 0U;
    s_last_len = 0U;
    s_last[0]  = '\0';

    (void)HAL_UART_Receive_IT(&huart2, &s_byte, 1U);
}

/**
 * @brief  清空“最近响应”日志缓冲（s_last），不动环形缓冲。
 *
 * 为什么不清环形缓冲：等待是流水线上的环节，上一步刚收到的字节
 * 可能正是下一步要等的。老写法在这里把 s_tail 追到 s_head，直接
 * 吃掉了 AT+MQTTPUBRAW 三步流程里 '>' 提示符，状态机当场错乱。
 * 现在只清日志缓冲：发新命令前，旧响应文本就不至于被当成新响应。
 */
void ESP8266_ClearRx(void)
{
    /* 注意：这里不再把 s_tail 追到 s_head 去扔掉缓冲里已有的字节。
       老写法会把"上一步刚收到、还没来得及看"的响应直接丢掉 ——
       对 AT+MQTTPUBRAW 这种"发命令 -> 等 > -> 发数据"的三步流程，
       第二步的 ClearRx 会把第一步收到的 '>' 或者 +MQTTPUB 事件吃掉，
       状态机就乱了。日志缓冲照清，环形缓冲留给 WaitAny 自己消化。 */
    s_last_len = 0U;
    s_last[0]  = '\0';
}

/**
 * @brief  明确丢弃环形缓冲里的全部旧字节（s_tail 追平 s_head）。
 *
 * 和 ClearRx() 的分工：ClearRx 只清日志缓冲、不敢动数据缓冲；
 * 本函数才是真的丢数据。用在“旧响应明确不要”的场景——比如上报
 * 前一轮的 MQTTPUB:FAIL 残尾，留在缓冲里只会污染下一轮的关键字匹配。
 */
void ESP8266_SyncTail(void)
{
    /* 明确要丢弃缓冲里所有旧字节时才调用：比如马上要发新命令、
       之前那轮的响应已经不关心了。 */
    s_tail     = s_head;
    s_last_len = 0U;
    s_last[0]  = '\0';
}

/**
 * @brief  阻塞发送一段字节（结尾 \r\n 由调用方自己拼）。
 *
 * HAL_UART_Transmit 逐字节等 TXE、最后等 TC；等 TC 这一步保证了
 * 连续两次 Send 不会粘帧——前一段的停止位没走完，后一段绝不启动。
 */
void ESP8266_Send(const char *text)
{
    if (text == NULL)
        return;

    /* HAL_UART_Transmit 会逐字节等 TXE（发送寄存器空），最后再等 TC
       （整帧发完）。等 TC 这一步很关键：如果提前返回，下一次发送可能
       插在上一帧的停止位里，模组收到的就是错帧。 */
    (void)HAL_UART_Transmit(&huart2, (uint8_t *)text,
                            (uint16_t)strlen(text), ESP_TX_TIMEOUT_MS);
}

/**
 * @brief  在 timeout 内等一个关键字出现，等到返回 1、超时返回 0。
 *
 * 内部就是单关键字的 WaitAny，关键字匹配规则见 WaitAny 顶部注释。
 */
uint8_t ESP8266_WaitFor(const char *key, uint32_t timeout_ms)
{
    return ESP8266_WaitAny(key, NULL, timeout_ms);
}

/**
 * @brief  同时盯两个关键字，谁先完整出现返回谁（1=key1，2=key2），全没等到返回 0。
 *
 * 消费模型：从环形缓冲里逐字节取出（s_tail 前移），每个字节同时喂给
 * 两个匹配器，并顺手记进 s_last 供出错时 LastResp() 看现场。
 *
 * 匹配算法是逐字符的：当前字符等于 key 的下一个字符就前进，否则
 * 失配回退——注意回退到 1 而不是 0：等 "OK" 时收到 "OOK"，第二个
 * O 应该重新算作起点，不然就会漏掉紧跟其后的真 OK。
 *
 * 等待期间每轮 osDelay(2) 让出 CPU：等待是任务级的协作行为，
 * 不是把系统挂起来死等。
 */
uint8_t ESP8266_WaitAny(const char *key1, const char *key2, uint32_t timeout_ms)
{
    uint16_t len1 = 0U, len2 = 0U;
    uint16_t m1 = 0U, m2 = 0U;
    uint32_t start;
    uint8_t  result = 0U;

    if (key1 != NULL) len1 = (uint16_t)strlen(key1);
    if (key2 != NULL) len2 = (uint16_t)strlen(key2);
    if (len1 == 0U && len2 == 0U)
        return 1U;

    start      = (uint32_t)osKernelGetTickCount();   /* 滴答 1000 Hz，1 tick = 1 ms */
    s_last_len = 0U;

    while (result == 0U)
    {
        /* 把中断已经收到的字节全部取出来，一个字节同时喂给两个匹配器。 */
        while (s_tail != s_head)
        {
            char ch = (char)s_rx[s_tail];

            s_tail = (uint16_t)((s_tail + 1U) % ESP_RX_SIZE);

            if (s_last_len < (uint16_t)(sizeof(s_last) - 1U))
                s_last[s_last_len++] = ch;

            /* 逐字符比对。失配时只回退到 1 而不是 0：
               比如 key 是 "OK" 而收到 "OOK"，第二个 O 应该重新算作起点。 */
            if (len1 != 0U)
            {
                if (ch == key1[m1])
                {
                    m1++;
                    if (m1 == len1) { result = 1U; break; }
                }
                else
                {
                    m1 = (ch == key1[0]) ? 1U : 0U;
                }
            }

            if (len2 != 0U)
            {
                if (ch == key2[m2])
                {
                    m2++;
                    if (m2 == len2) { result = 2U; break; }
                }
                else
                {
                    m2 = (ch == key2[0]) ? 1U : 0U;
                }
            }
        }

        if (result != 0U)
            break;

        if ((uint32_t)(osKernelGetTickCount() - start) >= timeout_ms)
            break;

        /* 必须让出 CPU。少了这一行，等待期间其它任务全跑不动，
           就回到了旧工程"超循环卡死"的老路上。 */
        osDelay(2);
    }

    s_last[s_last_len] = '\0';
    return result;
}

/**
 * @brief  发一条 AT 命令并等一个关键字（通常是 OK）。
 *
 * 自动补 \r\n。发送前 ClearRx 清日志缓冲：不清的话，上条命令响应里的
 * OK 留在 s_last 里，这条命令一旦响应慢，误判就从这里来。
 */
uint8_t ESP8266_Cmd(const char *cmd, const char *expected, uint32_t timeout_ms)
{
    if (cmd == NULL)
        return 0U;

    /* 先清掉上一条命令的残留，否则旧响应里的 "OK" 会让这次误判成功。 */
    ESP8266_ClearRx();

    /* 命令和回车分两次发，不做任何拼接 —— 不占一行缓冲，也不用算长度。
       两次发送之间 Send 已经等到 TC，不会和上一段粘成一个错帧。 */
    ESP8266_Send(cmd);
    ESP8266_Send("\r\n");

    return ESP8266_WaitFor(expected, timeout_ms);
}

/**
 * @brief  发一条 AT 命令，同时等成功和失败两个关键字，失败立刻报出来。
 *
 * 比 Cmd 多盯一个 err_key：命令被拒时模组往往 100 ms 内就回 ERROR，
 * 傻等 OK 的超时是把失败放大十倍。err_key 传 NULL 时退化为 Cmd。
 */
uint8_t ESP8266_CmdCheck(const char *cmd, const char *ok_key,
                         const char *err_key, uint32_t timeout_ms)
{
    uint8_t r;

    if (cmd == NULL)
        return 0U;

    if (err_key == NULL)
        return ESP8266_Cmd(cmd, ok_key, timeout_ms);

    ESP8266_ClearRx();
    ESP8266_Send(cmd);
    ESP8266_Send("\r\n");

    r = ESP8266_WaitAny(ok_key, err_key, timeout_ms);
    return (r == 1U) ? 1U : 0U;
}

/**
 * @brief  取上一次等待期间收到的原始文本（已补 '\0'）。
 *
 * 只在 WaitAny 返回之后、下一次等待之前读它才有意义——它只是
 * 最近一次等待的“行车记录仪”，不是持续更新的收件箱。
 */
const char *ESP8266_LastResp(void)
{
    return s_last;
}

/* ---------------- URC（模组主动上报）解析 ----------------

   经模组 RX 线进来的字节流有三种来源，驱动对它们分而治之：
     命令响应   OK / ERROR / '>' / +MQTTPUB:OK 等 —— 我们发命令的反馈，
                由 WaitAny 的关键字匹配当场消费，不进 PollEvent；
     Broker 推送 +MQTTSUBRECV:0,"主题",长度,消息体 —— 云端下发，
                PollEvent 按 URC 摘取，装进 esp8266_event_t 交给任务；
     模组状态   +MQTTCONNECTED / +MQTTDISCONNECTED —— 自动重连的结果，
                同样由 PollEvent 认领。

   按官方 v2.2 ESP8266 AT 文档，MQTTSUBRECV 的格式是：
     +MQTTSUBRECV:<LinkID>,"<topic>",<data_length>,<data>
   data 紧跟在长度后面的逗号之后，中间没有 \r\n 分隔。
   消息体是 JSON，里面什么字符都可能出现，所以绝不能在字节流里
   按 "\r\n" 找消息体的结尾 —— 唯一可靠的边界就是长度数字。

   解析策略：PollEvent 里先在缓冲里"看"出完整头部（不消费），
   确认消息体也齐了，才一次性消费整条。半截事件留在缓冲里不动，
   剩下的字节下次接着看。 */

/**
 * @brief  预览未读区里第 offset 个字节（0 = 第一个未读字节），只看不取。
 *
 * 这是“先看后取”策略的基石：解析器可以反复回看任何位置，
 * 确认整条事件完整无缺之后，才由消费动作统一推进 s_tail。
 *
 * @return 1 = 读到了，*out 有效；0 = 缓冲空或 offset 越过未读区。
 */
static uint8_t ESP8266_PeekByte(uint16_t offset, uint8_t *out)
{
    uint16_t avail;
    uint16_t idx;

    if (s_tail == s_head) return 0U;                     /* 缓冲空 */

    avail = (uint16_t)((s_head - s_tail + ESP_RX_SIZE) % ESP_RX_SIZE);
    if (offset >= avail) return 0U;

    /* 第 offset 个未读字节就在 (s_tail + offset) 对环长取模的位置。
       注意这里直接算出目标下标即可 —— 不要再写循环往前走 offset 步，
       那等于把偏移加了两遍（这个 bug 刚好在复查时被抓住）。 */
    idx = (uint16_t)((s_tail + offset) % ESP_RX_SIZE);
    *out = s_rx[idx];
    return 1U;
}

/**
 * @brief  在未读区里找 needle 子串（从 start 偏移开始扫），命中返回相对偏移。
 *
 * 找不到返回 -1。底层全是 PeekByte：不消费任何字节，所以可以
 * 每个轮询周期对同一片数据重复搜索——半截 URC 就是这样等到长全的。
 */
static int16_t ESP8266_FindInRx(uint16_t start, const char *needle)
{
    uint16_t avail = (uint16_t)((s_head - s_tail + ESP_RX_SIZE) % ESP_RX_SIZE);
    uint16_t nlen  = (uint16_t)strlen(needle);
    uint16_t off;
    uint16_t k;
    uint8_t  ch;

    if (nlen == 0U || avail < nlen) return -1;

    for (off = start; off + nlen <= avail; off++)
    {
        for (k = 0U; k < nlen; k++)
        {
            if (ESP8266_PeekByte((uint16_t)(off + k), &ch) == 0U) return -1;
            if (ch != (uint8_t)needle[k]) break;
        }
        if (k == nlen) return (int16_t)off;
    }
    return -1;
}

/**
 * @brief  从接收缓冲里摘出一条完整的模组主动上报（URC），非阻塞。
 *
 * 这就是“消息监控”的实现。缓冲里混着三种字节（见上方 URC 段注释），
 * 本函数按优先级依次认领：
 *   0. 两条链路状态 URC（+MQTTDISCONNECTED / +MQTTCONNECTED）——
 *      整行（标记 + \r\n）都可见才消费，半截留在缓冲里等下一轮；
 *   1. +MQTTSUBRECV 下发消息 —— 解析出 topic / payload 后整条消费。
 *
 * 消费铁律（全函数通用的安全设计）：
 *   - 任何时刻都只“预览”（PeekByte 不推进 s_tail），
 *     确认整条事件全部到齐后才把 s_tail 一次推过去；
 *   - 半截事件一个字节都不动，下轮接着看；
 *   - 消息体的边界只认头部长度字段，绝不按 \r\n 猜结尾。
 *
 * @param evt 输出参数；没有完整事件时 kind 填 NONE，返回 0。
 * @return 1 = 取到一条事件，0 = 缓冲里暂无完整事件。
 */
uint8_t ESP8266_PollEvent(esp8266_event_t *evt)
{
    const char MARK[] = "+MQTTSUBRECV:";
    int16_t  pos;
    uint16_t p;          /* 工作游标（相对 s_tail 的偏移） */
    uint16_t hdr_end;    /* 头部结束位置（消息体第一个字节的偏移） */
    uint32_t msg_len = 0U;
    uint16_t digits;
    uint8_t  ch;
    uint16_t avail;

    if (evt == NULL) return 0U;
    evt->kind = ESP_EVT_KIND_NONE;

    /* 0. 先认两条 MQTT 链路状态 URC（长度已整行可见才消费，半截不动）：
          +MQTTDISCONNECTED  链路断了
          +MQTTCONNECTED     模组自动重连成功（AT+MQTTCONN 尾参数=1）
       之前这两条 URC 无人认领，只能等报告失败兜底，重连动辄几分钟；
       认出来后任务侧能立刻对齐模组侧的真实状态。 */
    pos = ESP8266_FindInRx(0U, "+MQTTDISCONNECTED");
    if (pos >= 0)
    {
        avail = (uint16_t)((s_head - s_tail + ESP_RX_SIZE) % ESP_RX_SIZE);
        if ((uint16_t)(pos + 17U + 2U) <= avail)   /* 标记 + \r\n 都到了才消费 */
        {
            s_tail = (uint16_t)((s_tail + (uint16_t)pos + 17U + 2U) % ESP_RX_SIZE);
            evt->kind = ESP_EVT_KIND_MQTT_LOST;
            return 1U;
        }
        return 0U;                                 /* 只有半截，等下一轮 */
    }
    pos = ESP8266_FindInRx(0U, "+MQTTCONNECTED");
    if (pos >= 0)
    {
        avail = (uint16_t)((s_head - s_tail + ESP_RX_SIZE) % ESP_RX_SIZE);
        if ((uint16_t)(pos + 14U + 2U) <= avail)   /* 标记 + \r\n 都到了才消费 */
        {
            s_tail = (uint16_t)((s_tail + (uint16_t)pos + 14U + 2U) % ESP_RX_SIZE);
            evt->kind = ESP_EVT_KIND_MQTT_AUTOCONN;
            return 1U;
        }
        return 0U;
    }

    /* 1. 找 URC 标记。没找到不代表没有：可能只到了半截，
          所以这里不消费任何字节，直接返回。 */
    pos = ESP8266_FindInRx(0U, MARK);
    if (pos < 0) return 0U;

    /* 2. 标记之前的杂散字节（一般是残余的 OK/\r\n）直接消费掉。 */
    s_tail = (uint16_t)((s_tail + (uint16_t)pos) % ESP_RX_SIZE);
    p = (uint16_t)strlen(MARK);

    /* 3. LinkID（一位数字 + 逗号） */
    if (ESP8266_PeekByte(p, &ch) == 0U) return 0U;
    evt->link_id = (uint8_t)(ch - '0');
    p += 2U;    /* 跳过 "0," */

    /* 4. 主题：以双引号包裹 */
    if (ESP8266_PeekByte(p, &ch) == 0U || ch != '"') return 0U;
    p++;
    {
        uint16_t t = 0U;
        for (;;)
        {
            if (ESP8266_PeekByte(p, &ch) == 0U) return 0U;   /* 主题还没到齐 */
            if (ch == '"') { p++; break; }
            if (t < (uint16_t)(ESP_EVT_TOPIC_MAX - 1U))
                evt->topic[t++] = (char)ch;
            p++;
        }
        evt->topic[t] = '\0';
    }

    /* 5. 消息长度：逗号之后的十进制数字 */
    if (ESP8266_PeekByte(p, &ch) == 0U || ch != ',') return 0U;
    p++;
    digits = 0U;
    msg_len = 0U;
    for (;;)
    {
        if (ESP8266_PeekByte(p, &ch) == 0U) return 0U;
        if (ch >= '0' && ch <= '9')
        {
            msg_len = msg_len * 10U + (uint32_t)(ch - '0');
            if (++digits > 6U) return 0U;   /* >999999 明显异常，防溢出 */
            p++;
        }
        else break;
    }
    if (digits == 0U) return 0U;
    p++;    /* 跳过长度后的逗号（官方格式 ...,<data_length>,<data>） */

    /* 6. 从这里开始就是 message_len 字节的原始消息体 */
    hdr_end = p;

    avail = (uint16_t)((s_head - s_tail + ESP_RX_SIZE) % ESP_RX_SIZE);
    if (avail < (uint16_t)(hdr_end + msg_len))
        return 0U;                       /* 消息体还没到齐，下次再来 */

    /* 7. 整条事件齐了：复制消息体，然后一次性消费掉全部字节。 */
    if (msg_len > ESP_EVT_PAYLOAD_MAX)
        msg_len = ESP_EVT_PAYLOAD_MAX;   /* 截断：缓冲就这么大，没有更好的办法 */
    for (p = 0U; p < msg_len; p++)
    {
        (void)ESP8266_PeekByte((uint16_t)(hdr_end + p), &ch);
        evt->payload[p] = ch;
    }
    evt->payload_len    = (uint16_t)msg_len;
    evt->kind           = ESP_EVT_KIND_MQTT_RECV;

    s_tail = (uint16_t)((s_tail + hdr_end + (uint16_t)msg_len) % ESP_RX_SIZE);

    /* 消息体之后一般还有 "\r\n" 残尾，不用专门消费：
       下次 FindInRx 找 MARK 时会把它们作为"杂散字节"跳过。 */
    return 1U;
}

/* ---------------- 中断里跑的代码 ---------------- */

/**
 * @brief  RXNE 中断回调：每收到一个字节进一次，搬进环形缓冲后重新挂接收。
 *
 * 中断里的三条铁律，这个函数就是按它们写的：
 *   1. 只做最笨的活——搬一个字节、退出。所有解析都留给任务；
 *   2. 不调用任何 FreeRTOS API（FromISR 的也不行），任务侧完全靠
 *      轮询 s_head/s_tail 发现新数据，中断与任务零耦合；
 *   3. 满了丢新字节而不是覆盖旧数据——丢一条消息只是少一次下发，
 *      撕坏环形结构会让解析器读出跨段的垃圾。
 *
 * 最后的 HAL_UART_Receive_IT 是续命：HAL 收满指定数量就停，
 * 不自动续挂——忘了这行，现象是“只收到第一个字节，之后永远没动静”。
 */
void HAL_UART_RxCpltCallback(UART_HandleTypeDef *huart)
{
    if (huart->Instance != USART2)
        return;

    {
        uint16_t next = (uint16_t)((s_head + 1U) % ESP_RX_SIZE);

        if (next != s_tail)          /* 缓冲满则丢弃新字节 */
        {
            s_rx[s_head] = s_byte;
            s_head       = next;
        }
    }

    (void)HAL_UART_Receive_IT(&huart2, &s_byte, 1U);
}

/**
 * @brief  UART 错误回调：溢出 / 帧错 / 噪声。HAL 遇到这些会把接收停掉。
 *
 * 这里唯一该做的事就是把接收重新挂起来——错误恢复不丢队列结构，
 * 接收流断了整条数据通道就死了。注意这只续接收，发送不受影响。
 */
void HAL_UART_ErrorCallback(UART_HandleTypeDef *huart)
{
    if (huart->Instance == USART2)
        (void)HAL_UART_Receive_IT(&huart2, &s_byte, 1U);
}
