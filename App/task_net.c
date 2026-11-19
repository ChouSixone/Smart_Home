/**
 * @file    task_net.c
 * @brief   网络任务，第 3 步：用 AT 指令连上 OneNET，并把属性上报上去。
 *
 * 整个流程有四个阶段，任何一个失败就退回到上一个阶段重来：
 *
 *   阶段 0  还没连 Wi-Fi      -> ATE0 / AT+CWMODE=1 / AT+CWJAP / AT+CIFSR
 *   阶段 1  Wi-Fi 通了，MQTT 没连 -> AT+MQTTUSERCFG / AT+MQTTCONN / AT+MQTTSUB
 *   阶段 2  MQTT 也通了        -> 每 5 秒上报一次属性
 *
 *   云端指纹库管理走同一条 set 通道：fp_cmd（1=录入 2=删除）+ fp_target_user
 *   由 Acc_FpParse 解析后转成 APP_CMD_ENROLL/APP_CMD_DELETE 发进 appCmdQueue，
 *   执行结果经 g_fp_result / g_fp_target（task_access 写）在下一轮上报闭环。
 *
 * 为什么上报不用 AT+MQTTPUB 而用 AT+MQTTPUBRAW：
 *   AT+MQTTPUB 要求把整个 JSON 塞进命令里，而 ESP-AT 规定一条 AT 命令
 *   不能超过 256 字节。我们 7 个属性的 JSON 有 200 多字节，加上
 *   "AT+MQTTPUBRAW=0,"<52 字符主题>",..." 这层壳就超了。
 *   AT+MQTTPUBRAW 只把长度告诉模组，JSON 在收到 '>' 提示符后以裸数据
 *   发送，不经过 AT 命令解析 —— 顺带绕开了"JSON 里的双引号要不要转义"
 *   这个官方文档没写清楚的问题。
 */

#include "freertos_app.h"

#include <stdio.h>
#include <string.h>

#include "esp8266.h"
#include "gpio.h"

/* 连热点最多等 20 秒。路由器做 DHCP、模组做认证都要时间，
   给少了会看到失败但其实连上了。 */
#define NET_JOIN_TIMEOUT_MS     20000U

/* 普通查询类命令，3 秒够。 */
#define NET_QUERY_TIMEOUT_MS    3000U

/* 连 MQTT 服务器要走 DNS + TCP + CONNECT 三次握手，比普通命令慢。
   如果网络把 1883 端口挡掉，模组会一直静默等内核重发 SYN，
   8 秒根本等不到任何回应 —— 必须给足 30 秒才看得到模组到底说了什么。 */
#define NET_MQTT_TIMEOUT_MS     30000U

/* TCP 端口连通性探测。国内 DNS 有时要 5 秒以上。 */
#define NET_TCP_TIMEOUT_MS      20000U

/* 检查 Wi-Fi 是否还连着：60 次 * 500 ms = 30 秒 */
#define NET_CHECK_ROUNDS        60U

/* 上报周期：10 次 * 500 ms = 5 秒（传感器任务 2 秒采一次，5 秒够新） */
#define NET_REPORT_ROUNDS       10U

/* 上报 JSON 的缓冲。7 个属性约 210 字节，256 有富余。 */
/* 上报 JSON 缓冲。接入指纹字段后最坏情况实测 317 字节
   （id 10 位、light 65535.9、unlock_seq 10 位、fp_result=-1、
   各编号 5 位），384 留足余量。改 JSON 字段后必须重算这条！ */
#define NET_PAYLOAD_SIZE        384U

/* 拼 AT 命令的缓冲。最长的 AT+MQTTUSERCFG 约 181 字符。 */
#define NET_CMD_SIZE            256U

/* 云端指纹命令值（与 OneNET 物模型 fp_cmd 的枚举约定一致） */
#define FP_CMD_ENROLL           1
#define FP_CMD_DELETE           2

/* ---------------- 尚未接真实数据的属性 ----------------
   door / led 不再用影子变量：直接从 GPIO 寄存器读回（见 Net_LedIsOn）。
   推挽输出模式下 IDR 读到的就是最后一次写入的电平，天然和硬件一致，
   不会出现"变量说关了、灯其实亮着"的失同步。
   fingerprint_count / unlock_user / fp_result 由门禁任务维护，
   见 freertos_app.h 里的共享状态说明。 */
extern uint16_t g_fp_count;
extern uint16_t g_unlock_user;
extern uint32_t g_unlock_seq;
extern int32_t  g_fp_result;
extern uint16_t g_fp_target;

/**
 * @brief  连 Wi-Fi。成功返回 1。
 */
static uint8_t Net_JoinWifi(void)
{
    char cmd[128];
    int  n;

    /* 回显开着时，模组会把收到的命令原样回显一遍。
       关掉（ATE0）之后，看响应内容就不会被自己的命令干扰。

       这里要重试：模组刚上电时还在跑自己的启动流程（打印一串
       "ready"、"WIFI CONNECTED" 之类），这段时间发 AT 是没人理会的。
       等它启动完，第二次就一定通 —— 所以重试三次而不是失败就放弃。 */
    {
        uint8_t try_cnt = 0U;

        while (ESP8266_Cmd("ATE0", "OK", NET_QUERY_TIMEOUT_MS) == 0U)
        {
            if (++try_cnt >= 3U)
            {
                printf("[NET] ATE0 三次无响应，可能是波特率不对或接线问题\r\n");
                return 0U;
            }
            printf("[NET] ATE0 无响应（模组可能还在启动），500 ms 后重试\r\n");
            osDelay(500);
        }
    }

    /* 1. Station 模式：模组作为客户端去连路由器 */
    if (ESP8266_Cmd("AT+CWMODE=1", "OK", NET_QUERY_TIMEOUT_MS) == 0U)
    {
        printf("[NET] AT+CWMODE=1 失败，返回：\r\n%s\r\n", ESP8266_LastResp());
        return 0U;
    }

    /* 2. 连热点。SSID 和密码必须带引号，这是 AT 命令的语法要求。 */
    n = snprintf(cmd, sizeof(cmd), "AT+CWJAP=\"%s\",\"%s\"",
                 APP_WIFI_SSID, APP_WIFI_PASSWORD);
    if (n <= 0 || n >= (int)sizeof(cmd))
    {
        printf("[NET] 拼接 AT+CWJAP 失败，SSID 或密码太长\r\n");
        return 0U;
    }

    printf("[NET] 正在连接 Wi-Fi：%s\r\n", APP_WIFI_SSID);

    /* 用 CmdCheck 同时盯 OK 和 FAIL：密码错时模组立刻回 +CWJAP:1 和 FAIL，
       没必要傻等满 20 秒。 */
    if (ESP8266_CmdCheck(cmd, "OK", "FAIL", NET_JOIN_TIMEOUT_MS) == 0U)
    {
        /* 失败时最常见的两种回应：
           +CWJAP:1  FAIL   -> 密码错 / 信号太弱 / 是 5G 网络
           ERROR            -> 命令语法或模组没准备好 */
        printf("[NET] 连 Wi-Fi 失败，返回：\r\n%s\r\n", ESP8266_LastResp());
        return 0U;
    }

    /* 3. 打印 IP，确认真的拿到了地址（不是只有认证通过） */
    if (ESP8266_Cmd("AT+CIFSR", "OK", NET_QUERY_TIMEOUT_MS) != 0U)
        printf("[NET] Wi-Fi 已连接，本机地址：\r\n%s\r\n", ESP8266_LastResp());

    return 1U;
}

/**
 * @brief  连 OneNET 的 MQTT 服务器并订阅下发主题。成功返回 1。
 *
 * 三条命令的来历（OneNET 新版 IoT 平台的约定）：
 *   client_id  = 设备名
 *   username   = 产品 ID
 *   password   = token（在电脑上算好写进 app_config.h 的那一长串）
 */
/**
 * @brief  订阅"云端下发控制"主题。失败只提醒不当致命错误（上报不依赖它）。
 *
 * 单独拆成函数是因为有两条路径要用：正常连接流程，和 case 1 入口的
 * MQTTSTATUS? 自愈路径——模组自动重连成功后订阅状态未知，需要补订一次。
 */
static void Net_MqttSubscribe(void)
{
    char cmd[NET_CMD_SIZE];
    int  n;

    /* 订阅 1：云端下发控制主题。没有它，平台所有下发都会报
       1022（subscription not exist，见 OneNET 日志状态码表），
       模组侧 MQTT 明明连着，设备却收不到任何东西。 */
    n = snprintf(cmd, sizeof(cmd), "AT+MQTTSUB=0,\"%s\",1", APP_ONENET_TOPIC_SET);
    if (n > 0 && n < (int)sizeof(cmd))
    {
        if (ESP8266_CmdCheck(cmd, "OK", "ERROR", NET_QUERY_TIMEOUT_MS) != 0U)
            printf("[NET] 已订阅云端下发主题\r\n");
        else
            printf("[NET] 订阅下发主题失败（上报不受影响），返回：\r\n%s\r\n",
                   ESP8266_LastResp());
    }

    /* 订阅 2：属性上报回执主题（官方建议）。平台对每条属性上报都在
       这个主题回一条 {"id":...,"code":200} 或带错误码的应答。
       有了它，"串口上报成功、平台数据没更新"的裁决直接进串口日志。 */
    n = snprintf(cmd, sizeof(cmd), "AT+MQTTSUB=0,\"%s\",1", APP_ONENET_TOPIC_POST_REPLY);
    if (n > 0 && n < (int)sizeof(cmd))
    {
        if (ESP8266_CmdCheck(cmd, "OK", "ERROR", NET_QUERY_TIMEOUT_MS) != 0U)
            printf("[NET] 已订阅上报回执主题\r\n");
        else
            printf("[NET] 订阅上报回执主题失败，返回：\r\n%s\r\n",
                   ESP8266_LastResp());
    }
}

static uint8_t Net_MqttConnect(void)
{
    char cmd[NET_CMD_SIZE];
    int  n;

    /* 1. 填连接参数。
       scheme 用 APP_ONENET_MQTT_SCHEME（1 = 明文 TCP，配 1883 端口）。
       后面两个 0 是证书编号，明文用不到，写 0。
       最后一个 "" 是 path，明文 TCP 用不到。 */
    n = snprintf(cmd, sizeof(cmd),
                 "AT+MQTTUSERCFG=0,%d,\"%s\",\"%s\",\"%s\",0,0,\"\"",
                 APP_ONENET_MQTT_SCHEME,
                 APP_ONENET_DEVICE_NAME,
                 APP_ONENET_PRODUCT_ID,
                 APP_ONENET_TOKEN);
    if (n <= 0 || n >= (int)sizeof(cmd))
    {
        printf("[NET] 拼接 AT+MQTTUSERCFG 失败，命令太长\r\n");
        return 0U;
    }

    if (ESP8266_CmdCheck(cmd, "OK", "ERROR", NET_QUERY_TIMEOUT_MS) == 0U)
    {
        printf("[NET] AT+MQTTUSERCFG 失败（常见原因：token 过期、scheme 写成 0），返回：\r\n%s\r\n",
               ESP8266_LastResp());
        return 0U;
    }

    /* 1.5 配置 MQTT 连接参数：keepalive 60 秒。
       不配这条时模组默认 0，会被强制改成 120 秒（见 ESP-AT 文档），
       真实断线后服务器要等 1.5 倍 keepalive（180 秒）才踢掉死链路，
       模组才发现该重连 —— 检测太慢。60 秒是上报周期 5 秒的 12 倍，
       不会误杀正常连接，又能在 90 秒内让服务器回收死链路。 */
    if (ESP8266_CmdCheck("AT+MQTTCONNCFG=0,60,0,\"\",\"\",0,0",
                         "OK", "ERROR", NET_QUERY_TIMEOUT_MS) == 0U)
    {
        printf("[NET] AT+MQTTCONNCFG 失败（keepalive 用默认 120 秒）\r\n");
    }

    /* 2. 连服务器。最后那个 1 = 掉线后模组自己重连，省得我们一直盯着。 */
    n = snprintf(cmd, sizeof(cmd), "AT+MQTTCONN=0,\"%s\",%d,1",
                 APP_ONENET_HOST, APP_ONENET_PORT);
    if (n <= 0 || n >= (int)sizeof(cmd))
    {
        printf("[NET] 拼接 AT+MQTTCONN 失败\r\n");
        return 0U;
    }

    printf("[NET] 正在连接 OneNET：%s:%d\r\n", APP_ONENET_HOST, APP_ONENET_PORT);

    /* 关键：AT+MQTTCONN 回 "OK" 只代表"命令被接受"，真正的连接结果是通过
       URC 异步通知的：
         +MQTTCONNECTED:0,1,"mqtts.heclouds.com",1883,"",1   连上了
         ERROR / +MQTTDISCONNECTED:0                          没连上
       所以这里不能等 "OK"，要等 +MQTTCONNECTED。 */
    ESP8266_ClearRx();
    ESP8266_Send(cmd);
    ESP8266_Send("\r\n");

    /* key2 用 +MQTTDISCONN 而不是 ERROR：token 错的时候服务器断开链路，
       模组只发这一条 URC。盯着它就能 1~2 秒内出结果，不用干等 30 秒。 */
    if (ESP8266_WaitAny("+MQTTCONNECTED", "+MQTTDISCONN", NET_MQTT_TIMEOUT_MS) != 1U)
    {
        const char *resp = ESP8266_LastResp();

        if (resp[0] == '\0')
        {
            /* 一个字节都没收到 —— 这说明模组在干等，不是参数被拒。 */
            printf("[NET] AT+MQTTCONN 静默超时（%u 秒内模组一个字都没回）\r\n",
                   (unsigned)(NET_MQTT_TIMEOUT_MS / 1000U));
            printf("[NET] 这通常意味着 %d 端口被网络挡住了（校园网/公司网最常见，只放 80/443）\r\n",
                   APP_ONENET_PORT);
        }
        else
        {
            printf("[NET] AT+MQTTCONN 失败，返回：\r\n%s\r\n", resp);

            if (strstr(resp, "+MQTTDISCONN") != NULL)
                printf("[NET] 服务器接上了但把链路断开 -> token 无效 / 产品被禁用\r\n");
            if (strstr(resp, "ERROR") != NULL)
                printf("[NET] 模组直接拒绝命令 -> 参数有误（常见：上一条 AT+MQTTUSERCFG 全部失败）\r\n");
        }
        (void)ESP8266_Cmd("AT+MQTTCLEAN=0", "OK", NET_QUERY_TIMEOUT_MS / 2U);
        return 0U;
    }

    /* 3. 订阅"云端下发控制"的主题（失败只提醒，上报不受影响）。 */
    Net_MqttSubscribe();

    /* 打开模组的错误码提示。之后任何 AT 命令失败，模组都会在 ERROR 前面
       多回一行 "ERR CODE:0x010B0000" 这样的信息，把"参数错 / 命令忙 /
       执行失败"这三种长得一模一样的 ERROR 区分开。定位问题全靠它。 */
    if (ESP8266_Cmd("AT+SYSLOG=1", "OK", NET_QUERY_TIMEOUT_MS) != 0U)
        printf("[NET] 已打开错误码提示（ERR CODE）\r\n");

    printf("[NET] MQTT 已连接 OneNET\r\n");
    return 1U;
}

/**
 * @brief  探测目标 TCP 端口到底通不通。通返回 1。
 *
 * 为什么需要这一步：MQTT 连不上时，"token 错"和"端口被墙"在串口上
 * 表现得一模一样 —— 都是模组闭嘴不说话。分不清原因就会瞎改参数。
 *
 * 用普通的 TCP 连接试同一个 host:port：
 *   CONNECT  -> 端口是通的，问题在 MQTT 认证（token）
 *   失败     -> 端口就不通，token 再对也没用（校园网/公司网常见）
 *
 * 探测前必须 AT+MQTTCLEAN=0：MQTT 一旦占着 socket，普通 TCP 就连不上了。
 */
static uint8_t Net_TcpProbe(void)
{
    char cmd[160];
    int  n;
    uint8_t r;

    /* 把可能卡在"半连接"状态的 MQTT 链路清掉。返回 ERROR 也没关系。 */
    (void)ESP8266_Cmd("AT+MQTTCLEAN=0", "OK", NET_QUERY_TIMEOUT_MS / 2U);

    /* 单连接模式才有 AT+CIPSTART="TCP","host",port 这种两参数写法。
       已经是 0 的时候模组会回 OK 或 ERROR，都不影响后面。 */
    (void)ESP8266_Cmd("AT+CIPMUX=0", "OK", NET_QUERY_TIMEOUT_MS / 2U);

    n = snprintf(cmd, sizeof(cmd), "AT+CIPSTART=\"TCP\",\"%s\",%d",
                 APP_ONENET_HOST, APP_ONENET_PORT);
    if (n <= 0 || n >= (int)sizeof(cmd))
        return 0U;

    printf("[NET] 探测端口：%s:%d ...\r\n", APP_ONENET_HOST, APP_ONENET_PORT);

    ESP8266_ClearRx();
    ESP8266_Send(cmd);
    ESP8266_Send("\r\n");

    /* 三种可能的回应：
         mqtts.heclouds.com,1883   +  CONNECT   -> 通
         ERROR / ALREADY CONNECTED               -> 算通（说明端口可达）
         超时                                    -> 不通 */
    r = ESP8266_WaitAny("CONNECT", "ERROR", NET_TCP_TIMEOUT_MS);

    if (r == 1U || strstr(ESP8266_LastResp(), "ALREADY CONNECTED") != NULL)
    {
        printf("[NET] 端口可达（TCP 连上了），说明问题在 MQTT 认证参数\r\n");
        (void)ESP8266_Cmd("AT+CIPCLOSE", "OK", NET_QUERY_TIMEOUT_MS / 2U);
        return 1U;
    }

    if (ESP8266_LastResp()[0] == '\0')
        printf("[NET] 端口探测也静默超时 -> 这个端口被网络挡住了\r\n");
    else
        printf("[NET] 端口探测失败，返回：\r\n%s\r\n", ESP8266_LastResp());

    (void)ESP8266_Cmd("AT+CIPCLOSE", "OK", NET_QUERY_TIMEOUT_MS / 2U);
    return 0U;
}

/* ---------------- 云端下发（第 4 步） ---------------- */

/* LED0 当前是否点亮。直接读输出寄存器：
   推挽输出下 IDR 的值就是最后一次写入的电平，读回即真实状态。
   不用影子变量的理由：影子变量和硬件是两份状态，每个写点都要
   记得同步，漏一处就出现"变量说关了、灯其实亮着"。 */
static uint8_t Net_LedIsOn(void)
{
    return (HAL_GPIO_ReadPin(LED0_GPIO_Port, LED0_Pin) == GPIO_PIN_SET) ? 1U : 0U;
}

/* 在 JSON 里找 "fp_cmd":<数字>（含可选的 fp_target_user）。
   小程序/在线调试的下发形如：
     {"id":"xx","params":{"fp_cmd":1,"fp_target_user":5}}
   fp_cmd 是按钮（1=录入 2=删除），fp_target_user 是对象编号，
   不带时按 0 处理（删除编号 0 / 录入到编号 0）。
   找到合法命令返回 1 并把 APP_CMD_ENROLL/APP_CMD_DELETE 压进
   appCmdQueue；找不到或值非法返回 0（不影响 led 字段的解析）。 */
static uint8_t Acc_FpParse(const char *json, uint16_t len)
{
    const char NEEDLE[] = "\"fp_cmd\":";
    char        buf[96];
    const char *hit;
    uint16_t    n;
    uint32_t    cmd = 0U;
    uint16_t    target = 0U;
    uint8_t     digits = 0U;
    app_cmd_t   cmd_msg;

    n = (len < (uint16_t)(sizeof(buf) - 1U)) ? len : (uint16_t)(sizeof(buf) - 1U);
    memcpy(buf, json, n);
    buf[n] = '\0';

    hit = strstr(buf, NEEDLE);
    if (hit == NULL) return 0U;
    hit += sizeof(NEEDLE) - 1U;

    while (*hit == ' ' || *hit == '\t') hit++;

    /* 命令值是十进制小整数（0~2），按字符读，非数字即停 */
    while (*hit >= '0' && *hit <= '9' && digits < 2U)
    {
        cmd = cmd * 10U + (uint32_t)(*hit - '0');
        digits++;
        hit++;
    }
    if (digits == 0U) return 0U;

    if (cmd != FP_CMD_ENROLL && cmd != FP_CMD_DELETE) return 0U;

    /* 对象编号可选：没有就按 0。同样只认 1~3 位十进制。 */
    {
        const char TKEY[] = "\"fp_target_user\":";
        const char *th = strstr(buf, TKEY);

        if (th != NULL)
        {
            th += sizeof(TKEY) - 1U;
            while (*th == ' ' || *th == '\t') th++;
            digits = 0U;   /* cmd 解析用掉了计数，这里必须清零重计，
                              否则 3 位数编号会被截成两位 */
            while (*th >= '0' && *th <= '9' && digits < 3U)
            {
                target = (uint16_t)(target * 10U + (uint16_t)(*th - '0'));
                digits++;
                th++;
            }
        }
    }

    if (target > 499U)   /* 模块指纹库上限 500 */
    {
        printf("[NET] fp_target_user=%u 超出模块范围（0~499），拒绝\r\n", (unsigned)target);
        return 0U;
    }

    cmd_msg.id     = (cmd == FP_CMD_ENROLL) ? APP_CMD_ENROLL : APP_CMD_DELETE;
    cmd_msg.param  = target;

    if (xQueueSend(appCmdQueue, &cmd_msg, 0) != pdPASS)
    {
        printf("[NET] appCmdQueue 已满，指纹库命令丢弃\r\n");
        return 0U;
    }

    printf("[NET] 指纹命令 %s target=%u\r\n",
           (cmd == FP_CMD_ENROLL) ? "录入" : "删除", (unsigned)target);
    return 1U;
}

/* 在 JSON 里找 "led":true / "led":false。
   OneNET 的 set payload 形如 {"id":"xx","version":"1.0","params":{"led":true}}。
   这里刻意不做完整 JSON 解析器：我们要的字段名固定、值只有 true/false 两种，
   strstr 找 "led": 前缀再取后一个字符就足够可靠，还省下几十行解析代码。
   @return 1=true  0=false  -1=字段不存在（保持原状） */
static int8_t Net_JsonLedField(const char *json, uint16_t len)
{
    const char NEEDLE[] = "\"led\":";
    char        buf[64];
    const char *hit;
    uint16_t    n;

    /* payload 最坏 60 字节左右，64 的栈缓冲够；保险起见还是按长度截断 */
    n = (len < (uint16_t)(sizeof(buf) - 1U)) ? len : (uint16_t)(sizeof(buf) - 1U);
    memcpy(buf, json, n);
    buf[n] = '\0';

    hit = strstr(buf, NEEDLE);
    if (hit == NULL) return -1;
    hit += sizeof(NEEDLE) - 1U;              /* 跳过 "led": */

    /* 跳过可能的空白 */
    while (*hit == ' ' || *hit == '\t')
    {
        hit++;
        if (*hit == '\0') return -1;
    }

    if (hit[0] == 't' && hit[1] == 'r') return 1;    /* true  */
    if (hit[0] == 'f' && hit[1] == 'a') return 0;    /* false */
    return -1;
}

/* 执行一条云端下发。成功处理返回 1（无论 LED 原本是什么状态）。 */
static uint8_t Net_HandleSet(const esp8266_event_t *evt)
{
    int8_t  led;
    uint8_t fp_hit;

    /* 只认我们自己的 set 主题。平台重发、别的设备串进来的都直接忽略。 */
    if (strstr(evt->topic, "thing/property/set") == NULL)
    {
        printf("[NET] 忽略非 set 主题的下发：%s\r\n", evt->topic);
        return 0U;
    }

    printf("[NET] 收到下发（%u 字节）：", (unsigned)evt->payload_len);
    {
        uint16_t i;
        for (i = 0U; i < evt->payload_len; i++)
        {
            uint8_t ch = evt->payload[i];
            printf("%c", (ch >= 0x20U && ch < 0x7FU) ? (char)ch : '.');
        }
        printf("\r\n");
    }

    led = Net_JsonLedField((const char *)evt->payload, evt->payload_len);
    if (led >= 0)
    {
        HAL_GPIO_WritePin(LED0_GPIO_Port, LED0_Pin,
                          (led == 1) ? GPIO_PIN_RESET : GPIO_PIN_SET);
        printf("[NET] LED0 -> %s\r\n", (led == 1) ? "OFF" : "ON");
    }

    fp_hit = Acc_FpParse((const char *)evt->payload, evt->payload_len);
    if (fp_hit != 0U)
    {
        /* 手指库命令已发进 appCmdQueue，门禁任务负责执行并更新 g_fp_result。 */
        printf("[NET] 指纹库命令已转发 task_access\r\n");
    }

    if (led < 0 && fp_hit == 0U)
    {
        printf("[NET] payload 里没有可识别的字段，忽略\r\n");
    }

    return 1U;
}

/* 给平台发 set_reply 回执。
   body 里的 id 必须和下发消息里的 id 一致，平台才能把回执对到那次下发上。
   从 payload 里抠 id 比想象的简单：它紧跟 "id":" 之后，到下一个引号结束。 */
static void Net_SendSetReply(const esp8266_event_t *evt)
{
    char     body[96];
    char     id[24];
    const char ID_KEY[] = "\"id\":\"";
    int      have_id = 0;
    char     buf[80];
    const char *hit;
    uint16_t m;
    int      k;

    /* payload 截到 79 字节再 strstr，避免超长消息把栈缓冲打穿 */
    m = (evt->payload_len < (uint16_t)(sizeof(buf) - 1U))
         ? evt->payload_len : (uint16_t)(sizeof(buf) - 1U);
    memcpy(buf, (const char *)evt->payload, m);
    buf[m] = '\0';

    id[0] = '\0';
    hit = strstr(buf, ID_KEY);
    if (hit != NULL)
    {
        hit += sizeof(ID_KEY) - 1U;
        for (k = 0; k < (int)(sizeof(id) - 1U) && hit[k] != '\0' && hit[k] != '"'; k++)
            id[k] = hit[k];
        id[k] = '\0';
        have_id = (id[0] != '\0');
    }

    if (have_id)
        (void)snprintf(body, sizeof(body),
                       "{\"id\":\"%s\",\"code\":200,\"msg\":\"success\"}", id);
    else
        (void)snprintf(body, sizeof(body),
                       "{\"id\":\"0\",\"code\":200,\"msg\":\"success\"}");

    /* 回执 body 里有双引号。ESP-AT 的 AT+MQTTPUB 要求把 body 里的引号
       转义成 \" 且长度参数按转义后的字节数报 —— 这层转义又容易和 C 字符串
       的转义搅在一起。所以这里和上报一样走 MQTTPUBRAW：先报长度再发裸数据，
       完全绕开转义问题。 */
    {
        char raw_cmd[160];
        (void)snprintf(raw_cmd, sizeof(raw_cmd), "AT+MQTTPUBRAW=0,\"%s\",%u,0,0",
                       APP_ONENET_TOPIC_SET_REPLY, (unsigned)strlen(body));
        ESP8266_SyncTail();
        ESP8266_Send(raw_cmd);
        ESP8266_Send("\r\n");
        if (ESP8266_WaitAny(">", "ERROR", NET_QUERY_TIMEOUT_MS) == 1U)
        {
            ESP8266_Send(body);
            if (ESP8266_WaitAny("+MQTTPUB:OK", "+MQTTPUB:FAIL", NET_QUERY_TIMEOUT_MS) == 1U)
                printf("[NET] set_reply 已回执（id=%s）\r\n", id);
            else
                printf("[NET] set_reply 发送失败：%s\r\n", ESP8266_LastResp());
        }
        else
        {
            printf("[NET] set_reply 未进入数据模式：%s\r\n", ESP8266_LastResp());
        }
    }
}

/* 打印平台对属性上报的裁决（post/reply 主题上的消息）。
   payload 形如 {"id":"1234","code":200,"msg":"succ"}：
   code=200 属性已入库；其它值看 msg 提示，常见原因：字段类型和
   物模型不符 / 属性标识符不存在 / 版本或 id 字段问题。
   之前只有模块层的 +MQTTPUB:OK（MQTT 投递成功），平台层的裁决
   看不见 —— "串口显示成功、数据没更新"这类问题从此有直接的串口答案。 */
static void Net_ShowPostReply(const esp8266_event_t *evt)
{
    char     buf[128];
    uint16_t n;

    n = (evt->payload_len < (uint16_t)(sizeof(buf) - 1U))
         ? evt->payload_len : (uint16_t)(sizeof(buf) - 1U);
    memcpy(buf, (const char *)evt->payload, n);
    buf[n] = '\0';

    printf("[NET] 平台回执：%s\r\n", buf);

    if (strstr(buf, "\"code\":200") != NULL)
        printf("[NET] 属性已入库\r\n");
    else
        printf("[NET] 平台拒绝上报（看上面 msg 提示原因）\r\n");
}

/**
 * @brief  把传感器数据打包成 OneJSON 并上报。成功返回 1。
 *
 * 属性类型必须和 OneNET 物模型里定义的一模一样，否则平台会丢弃：
 *   temp / humi 是 int32 -> 写整数。DHT11 的分辨率本来就是 1℃ / 1%RH，
 *                          帧里的两个小数字节恒为 0x00，写成 25.0 只是
 *                          把一个假的小数位伪装成精度。
 *   light      是 double -> 必须带小数点（如 24.0），写 24 会被拒
 *   fingerprint_count / unlock_user 是 int32 -> 写整数
 *   door / led 是 bool -> 只能是 true / false
 */
static uint8_t Net_Report(const app_sensor_data_t *d)
{
    char cmd[128];
    char payload[NET_PAYLOAD_SIZE];
    int  n, len;

    /* id 不能固定成 "1"：平台用 id 判重复，短时间连着发同一个 id
       可能被当成重复消息丢掉（platform 回 2405 "msg id invalid" 也
       是同一个字段的问题）。用 tick 当 id 天然递增且是纯数字。 */
    n = snprintf(payload, sizeof(payload),
                 "{\"id\":\"%lu\",\"version\":\"1.0\",\"params\":{"
                 "\"temp\":{\"value\":%u},"
                 "\"humi\":{\"value\":%u},"
                 "\"light\":{\"value\":%lu.%lu},"
                 "\"door\":{\"value\":%s},"
                 "\"led\":{\"value\":%s},"
                 "\"fingerprint_count\":{\"value\":%u},"
                 "\"unlock_user\":{\"value\":%u},"
                 "\"unlock_seq\":{\"value\":%lu},"
                 "\"fp_result\":{\"value\":%d}",
                 (unsigned long)osKernelGetTickCount(),
                 (unsigned)d->temp,
                 (unsigned)d->humi,
                 /* light 在物模型里是 double，必须带小数点：写 24 会被
                    平台判格式错整包丢弃。light_x10 是 0.1 lx 单位的整数，
                    拆成 "整数位.小数位" 两段拼出来，全程不碰浮点。
                    BH1750 量程上限 65535 lx，而物模型允许 0-65535，
                    所以不需要再截断。 */
                 (unsigned long)(d->light_x10 / 10UL),
                 (unsigned long)(d->light_x10 % 10UL),
                 /* door 还没接真实硬件，先固定 false；led 直接读引脚，
                    云端看到的状态永远和板上那颗灯一致。 */
                 "false",
                 (Net_LedIsOn() != 0U) ? "false" : "true",
                 (unsigned)g_fp_count,
                 (unsigned)g_unlock_user,
                 (unsigned long)g_unlock_seq,
                 (int)g_fp_result);

    if (n <= 0 || n >= (int)sizeof(payload))
    {
        printf("[NET] JSON 拼装失败，缓冲不够\r\n");
        return 0U;
    }

    /* fp_target_user 只在真的收到过云端命令时才携带。没有命令时
       g_fp_target 是哨兵 0xFFFF，而物模型把这个属性限制在 0~499，
       65535 超范围会被平台以 2213 "Int32 over range" 拒收 —— 注意是
       整包拒收：2026-11-19 的设备日志实锤，一个超范围属性把
       temp/humi/light 全部连坐，一个都不入库。OneJSON 允许 params
       只带要更新的属性，缺省字段在平台侧保持原值，正好符合
       "没收到过命令" 的语义。 */
    if (g_fp_target != 0xFFFFU)
    {
        int m = snprintf(payload + n, sizeof(payload) - (size_t)n,
                         ",\"fp_target_user\":{\"value\":%u}",
                         (unsigned)g_fp_target);
        if (m <= 0 || m >= (int)(sizeof(payload) - (size_t)n))
        {
            printf("[NET] JSON 拼装失败（fp_target_user 段），缓冲不够\r\n");
            return 0U;
        }
        n += m;
    }

    /* 收尾 "}}" 单独补上，让有没有 fp_target_user 两个分支共用同一条出口。 */
    {
        int m = snprintf(payload + n, sizeof(payload) - (size_t)n, "}}");
        if (m <= 0 || m >= (int)(sizeof(payload) - (size_t)n))
        {
            printf("[NET] JSON 拼装失败（收尾段），缓冲不够\r\n");
            return 0U;
        }
        n += m;
    }
    len = n;

    /* AT+MQTTPUBRAW=<LinkID>,<topic>,<长度>,<qos>,<retain>
       注意这里给的是 JSON 的字节数，不是字符数 —— 我们的 JSON 全是
       ASCII，一个字节一个字符，所以两者相等。 */
    n = snprintf(cmd, sizeof(cmd), "AT+MQTTPUBRAW=0,\"%s\",%d,0,0",
                 APP_ONENET_TOPIC_POST, len);
    if (n <= 0 || n >= (int)sizeof(cmd))
    {
        printf("[NET] 拼接 AT+MQTTPUBRAW 失败\r\n");
        return 0U;
    }

    /* strlen(payload) 必须等于上面告诉模组的 len，否则模组会一直等
       剩下的字节，把后面的 AT 命令当数据吞掉。正常情况下一定相等，
       这里只是把不一致当场抓出来，免得事后对着 ERROR 瞎猜。 */
    if ((int)strlen(payload) != len)
        printf("[NET] 警告：JSON 长度不一致 len=%d strlen=%u\r\n",
               len, (unsigned)strlen(payload));

    ESP8266_SyncTail();   /* 上报是新的一轮，旧响应明确不要 */
    ESP8266_Send(cmd);
    ESP8266_Send("\r\n");

    /* 模组准备好接收裸数据时会单独回一个 '>'。
       同时盯着 ERROR：万一命令被拒，马上就能报出来，不用等满 3 秒。 */
    if (ESP8266_WaitAny(">", "ERROR", NET_QUERY_TIMEOUT_MS) != 1U)
    {
        char err[NET_CMD_SIZE];
        strncpy(err, ESP8266_LastResp(), sizeof(err) - 1U);
        err[sizeof(err) - 1U] = '\0';

        printf("[NET] 没有等到 '>' 提示符，上报被拒：\r\n%s\r\n", err);

        /* 区分两种完全不同的原因：
             state=4 或 6 -> MQTT 链路是在的，错在命令本身（看 ERR CODE）
             其它值       -> 链路已经断了，不能怪命令 */
        if (ESP8266_Cmd("AT+MQTTCONN?", "OK", NET_QUERY_TIMEOUT_MS) != 0U)
            printf("[NET] 当前 MQTT 状态：%s\r\n", ESP8266_LastResp());

        if (strstr(err, "ERR CODE:") != NULL)
            printf("[NET] 0x010B0000=上一条命令还没处理完  0x01070000=参数非法\r\n");

        return 0U;
    }

    /* 发裸数据。这里不补 \r\n —— 模组按长度计数，多发两个字节会被当成
       下一条命令的开头，反而报错。 */
    /* 这里故意不 ClearRx：'>' 之后模组还会回 "OK\r\n"（表示命令本身被接受），
       这些字节还躺在缓冲里，交给下一步 WaitAny 一起消化即可。
       如果在这清缓冲，会把后续的 +MQTTPUB:OK 事件之前的上下文弄乱。 */
    ESP8266_Send(payload);

    if (ESP8266_WaitAny("+MQTTPUB:OK", "+MQTTPUB:FAIL", NET_QUERY_TIMEOUT_MS) != 1U)
    {
        printf("[NET] 上报失败：\r\n%s\r\n", ESP8266_LastResp());
        return 0U;
    }

    printf("[NET] 已上报：温度 %u 度，湿度 %u%%，光照 %lu.%lu lux\r\n",
           (unsigned)d->temp, (unsigned)d->humi,
           (unsigned long)(d->light_x10 / 10UL), (unsigned long)(d->light_x10 % 10UL));
    return 1U;
}

void Task_Net(void *argument)
{
    app_cmd_t        cmd;
    app_sensor_data_t d;
    uint8_t          stage      = 0U;  /* 0 = 没连 Wi-Fi，1 = 等连 MQTT，2 = 已连 MQTT */
    uint8_t          check_cnt  = 0U;  /* Wi-Fi 掉线检查计数 */
    uint8_t          report_cnt = 0U;  /* 上报计数 */
    uint8_t          fail_cnt   = 0U;  /* 连续上报失败次数 */
    uint8_t          probe_cnt  = 0U;  /* 端口探测已做几次 */

    (void)argument;

    ESP8266_Init();

    for (;;)
    {
        /* 其它任务发来的命令，本阶段还不处理 */
        while (xQueueReceive(appCmdQueue, &cmd, 0) == pdPASS)
        {
            (void)cmd;
        }

        /* 阶段 2 时每轮扫一次模组主动上报（URC）。
           放在 switch 外面、只在 stage==2 扫，是因为 Wi-Fi/MQTT 还没连上时
           缓冲里的字节都是连接过程的响应，不是下发消息。 */
        if (stage == 2U)
        {
            esp8266_event_t evt;
            uint8_t got;

            /* 一次 PollEvent 只取一条事件；缓冲里可能积了多条，
               全部处理完再进入正常周期流程。 */
            do
            {
                got = ESP8266_PollEvent(&evt);
                if (got != 0U)
                {
                    if (evt.kind == ESP_EVT_KIND_MQTT_RECV)
                    {
                        if (strstr(evt.topic, "thing/property/post/reply") != NULL)
                        {
                            /* 上报回执不是下发命令：只打印裁决，不走 set 流程 */
                            Net_ShowPostReply(&evt);
                        }
                        else if (Net_HandleSet(&evt) != 0U)
                        {
                            Net_SendSetReply(&evt);
                        }
                    }
                    else if (evt.kind == ESP_EVT_KIND_MQTT_AUTOCONN)
                    {
                        /* 模组自动重连成功（AT+MQTTCONN 最后参数=1 的效果）。
                           不处理它的话会出现死锁：模组侧已连上，任务侧却以为
                           没连上，反复发 AT+MQTTUSERCFG 而已连接状态下这条命令
                           只会回 ERROR，两边再也对不齐。

                           另一个隐藏坑：重连后的会话是新的，模块是否还保留
                           旧订阅取决于服务器（clean session=1 时大概率不保留）。
                           订阅丢了平台就会对所有下发报 1022（subscription not
                           exist，见 OneNET 日志状态码表），设备却毫无感觉。
                           所以重连后必须补订一次。 */
                        printf("[NET] 模组已自动重连 MQTT，补订下发主题\r\n");
                        Net_MqttSubscribe();
                        stage      = 2U;
                        check_cnt  = 0U;
                        fail_cnt   = 0U;
                        report_cnt = NET_REPORT_ROUNDS - 1U;
                    }
                    else if (evt.kind == ESP_EVT_KIND_MQTT_LOST)
                    {
                        printf("[NET] 收到 +MQTTDISCONNECTED，重新连 MQTT\r\n");
                        stage = 1U;
                    }
                }
            } while (got != 0U);
        }

        switch (stage)
        {
        case 0U:
            if (Net_JoinWifi() != 0U)
                stage = 1U;
            else
                printf("[NET] 联网失败，稍后重试\r\n");
            break;

        case 1U:
            /* 入口先问模组侧的真实 MQTT 状态。模组开着自动重连
              （AT+MQTTCONN 尾参数=1），断线后它可能已经自己连上了，
              而已连接状态下 AT+MQTTUSERCFG 只会回 ERROR —— 不先问就会
              陷入『模组连着、任务以为没连上』的死锁（在线日志里连续
              十几次 USERCFG 失败就是这么来的）。
              状态 4/5/6 都代表已连上：4=已连，5=已连未订阅，6=已连已订阅。
              5/6 时补一次订阅；这条自愈分支靠 +MQTTCONNECTED URC 兜底
              （case 2 已能识别），两条路都通。 */
            ESP8266_ClearRx();
            ESP8266_Send("AT+MQTTSTATUS?");
            ESP8266_Send("\r\n");
            if (ESP8266_WaitFor("OK", NET_QUERY_TIMEOUT_MS) != 0U &&
                strstr(ESP8266_LastResp(), "+MQTTSTATUS:") != NULL)
            {
                const char *st = strstr(ESP8266_LastResp(), "+MQTTSTATUS:");
                if (st[12] == '4' || st[12] == '5' || st[12] == '6')
                {
                    /* 4=已连（订阅状态未知）、5=已连未订阅、6=已连已订阅。
                       三种情况都补订一次：模块自动重连过的会话里订阅可能
                       已丢，缺订的表现就是平台下发全部报 1022。 */
                    Net_MqttSubscribe();
                    printf("[NET] 模组已在 MQTT 连接中（state=%c），直接进入运行阶段\r\n", st[12]);
                    stage      = 2U;
                    check_cnt  = 0U;
                    fail_cnt   = 0U;
                    report_cnt = NET_REPORT_ROUNDS - 1U;
                    break;
                }
            }

            if (Net_MqttConnect() != 0U)
            {
                stage      = 2U;
                check_cnt  = 0U;
                fail_cnt   = 0U;
                report_cnt = NET_REPORT_ROUNDS - 1U;  /* 下一轮立刻上报一次，好马上看到结果 */
            }
            else
            {
                /* 前两次失败时做一次端口探测，把"端口不通"和"token 错"
                   这两个长得一样的原因分开。之后不再重复，免得刷屏。 */
                if (probe_cnt < 2U)
                {
                    probe_cnt++;
                    (void)Net_TcpProbe();
                }
                printf("[NET] 连 OneNET 失败，稍后重试\r\n");
            }
            break;

        default:
            /* 每 30 秒问一次 Wi-Fi 状态。+CWSTATE:2,4 表示已连接并拿到 IP。
               MQTT 那边的掉线由模组自己重连（AT+MQTTCONN 最后一个参数是 1）。 */
            if (++check_cnt >= NET_CHECK_ROUNDS)
            {
                check_cnt = 0U;

                if (ESP8266_Cmd("AT+CWSTATE?", "OK", NET_QUERY_TIMEOUT_MS) != 0U)
                {
                    /* 已连接的响应是 +CWSTATE:2,"cfgo"（第二个字段是带引号的
                       SSID，见 ESP-AT 文档），所以匹配串只能到 "2," 为止。
                       之前写成 "2,4" 是把 state=4（断开）当成了第二个字段，
                       导致每 30 秒的检查必然误判 Wi-Fi 掉线。 */
                    if (strstr(ESP8266_LastResp(), "+CWSTATE:2,") == NULL)
                    {
                        printf("[NET] 检测到 Wi-Fi 掉线，从头重来\r\n");
                        printf("[NET] 实际收到：%s\r\n", ESP8266_LastResp());
                        stage = 0U;
                    }
                }
                else
                {
                    /* 查询超时/模组忙时不轻易断定掉线，等下一轮再看。 */
                    printf("[NET] AT+CWSTATE? 查询失败，本轮跳过检查\r\n");
                }
            }

            /* 每 5 秒上报一次。取队列最新值但不删除，传感器任务还要继续写。 */
            if (++report_cnt >= NET_REPORT_ROUNDS)
            {
                report_cnt = 0U;

                if (xQueuePeek(appSensorQueue, &d, 0) == pdPASS)
                {
                    if (d.dht_ok == 0U || d.bh_ok == 0U)
                        printf("[NET] 注意：本次有传感器读取失败（DHT=%u BH=%u）\r\n",
                               (unsigned)d.dht_ok, (unsigned)d.bh_ok);

                    /* 解锁事件发生过后，上报时把门禁状态一并打印便于观察 */
                    if (g_unlock_seq != 0U)
                        printf("[NET] 上报：fingerprint_count=%u unlock_user=%u (seq=%lu)\r\n",
                               (unsigned)g_fp_count, (unsigned)g_unlock_user,
                               (unsigned long)g_unlock_seq);

                    if (Net_Report(&d) != 0U)
                    {
                        fail_cnt = 0U;
                    }
                    else
                    {
                        /* state=3（已断开）说明模组还在自己重连的过程中，
                           这时立刻再发也是 ERROR。等 200 ms 给模组喘口气，
                           下一轮再试，避免把"正在重连"误判成"链路彻底坏了"。 */
                        osDelay(200U);
                        if (Net_Report(&d) != 0U)
                        {
                            fail_cnt = 0U;
                        }
                        else if (++fail_cnt >= 3U)
                    {
                        /* 连续三次发不出去，很可能 MQTT 链路已经断了。
                           模组自己的重连不一定能救回来，从头走一遍最稳。 */
                            printf("[NET] 连续 3 次上报失败，重新连 MQTT\r\n");
                            fail_cnt = 0U;
                            stage    = 1U;
                        }
                    }
                }
                else
                {
                    printf("[NET] 感知队列还没有数据，传感器任务可能没跑起来\r\n");
                }
            }
            break;
        }

        osDelay(APP_NET_PERIOD_MS);
    }
}
