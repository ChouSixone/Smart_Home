/**
 * @file    task_access.c
 * @brief   门禁任务：ATK-MO301 指纹模块（USART3）+ 云端指纹库管理。
 *
 * 职责与物模型属性的对应关系：
 *   识别        手指放上 -> 1:N 验证 -> 成功：LED_FINGER 常亮 2s 并记录
 *               unlock_user / unlock_seq 供上报；失败：LED_WARNING 闪烁、
 *               BEEP 鸣叫，两者同节拍共 2s。
 *   指纹库管理  接收云端 fp_cmd（1=录入 2=删除）+ fp_target_user 下发
 *               （task_net 从 set 消息解析后发进 appCmdQueue），执行结果
 *               写 fp_result，由 task_net 上报闭环。
 *   库存计数    fingerprint_count 录入/删除后即时刷新。
 *
 * 为什么识别前先探测（GETIMAGE）再验证（AUTOIDENTIFY）：
 *   没有手指时 AUTOIDENTIFY 会一直等到超时，而"超时无手指"和"验证不匹配"
 *   从返回值上分不开 —— 空闲轮询就会每轮都触发失败报警。先发一条立即执行的
 *   GETIMAGE：模块采到手指图像才回 OK，无手指回非 0 确认码。两步走，
 *   把"没人"和"匹配失败"干净地分开，无手指绝不产生声光。
 */

#include "freertos_app.h"
#include "atk_mo301.h"
#include "main.h"
#include <stdio.h>

/* ---------------- 本地配置 ---------------- */
#define ACC_SUCCESS_ON_MS       2000U   /* 成功：LED_FINGER 常亮时长 */
#define ACC_FAIL_TOTAL_MS       2000U   /* 失败：声光效果总时长 */
#define ACC_FAIL_HALF_MS        500U    /* 失败：亮/灭半周期（LED 与 BEEP 同节拍） */
#define ACC_ENROLL_TIMEOUT_MS   30000U  /* 录入等待手指的超时 */
#define ACC_IDENTIFY_TIMEOUT_MS 3000U   /* 验证超时（探测到手指之后） */

/* 云端命令值（与 OneNET 物模型 fp_cmd 的枚举约定一致） */
#define FP_CMD_ENROLL           1
#define FP_CMD_DELETE           2

/* fp_result 取值（与物模型一致）。
   初始值 0 在没有任何操作之前没有意义：小程序端应以 fp_cmd 下发后
   fp_result 是否变化为准读取结果，而不是把上电时的 0 当成"成功"。 */
#define FP_RESULT_OK            0
#define FP_RESULT_FAIL          1

/* ---------------- 共享状态（freertos_app.h 里 extern，task_net 上报用） ----------------
   这些都是对齐的 16/32 位变量，Cortex-M3 上读写是单指令，任务间
   直接共享不需要锁。g_unlock_seq 单调递增：上报侧靠"seq 变了"
   识别新解锁事件，短时间内连续解锁也不会漏。 */
uint16_t g_fp_count    = 0U;      /* 指纹库有效模板数 */
uint16_t g_unlock_user = 0U;      /* 最近一次解锁的用户编号 */
uint32_t g_unlock_seq  = 0U;      /* 解锁事件序号（每次成功 +1） */
int32_t  g_fp_result   = FP_RESULT_OK;  /* 最近一次库操作结果 */
uint16_t g_fp_target   = 0xFFFFU; /* 最近一次云端命令的对象编号（0xFFFF=无） */

static uint8_t s_module_ok = 0U;  /* 1 = 模块握手成功 */

/* ---------------- 声光宏（低电平触发：ON=RESET，OFF=SET） ---------------- */
#define LED_FINGER_ON()   HAL_GPIO_WritePin(LED_FINGER_GPIO_Port,  LED_FINGER_Pin,  GPIO_PIN_RESET)
#define LED_FINGER_OFF()  HAL_GPIO_WritePin(LED_FINGER_GPIO_Port,  LED_FINGER_Pin,  GPIO_PIN_SET)
#define LED_WARN_ON()     HAL_GPIO_WritePin(LED_WARNING_GPIO_Port, LED_WARNING_Pin, GPIO_PIN_RESET)
#define LED_WARN_OFF()    HAL_GPIO_WritePin(LED_WARNING_GPIO_Port, LED_WARNING_Pin, GPIO_PIN_SET)
#define BEEP_ON()         HAL_GPIO_WritePin(BEEP_GPIO_Port,        BEEP_Pin,        GPIO_PIN_RESET)
#define BEEP_OFF()         HAL_GPIO_WritePin(BEEP_GPIO_Port,       BEEP_Pin,        GPIO_PIN_SET)

/** 刷新指纹库有效模板数（录入/删除后调用）。失败时保留旧值。 */
static void Acc_RefreshCount(void)
{
    uint16_t n = 0U;

    if (atk_mo301_get_validnum(&n) == ATK_MO301_EOK)
        g_fp_count = n;
}

/** 解锁成功效果：LED_FINGER 常亮 2 秒。 */
static void Acc_SuccessEffect(void)
{
    LED_FINGER_ON();
    osDelay(ACC_SUCCESS_ON_MS);
    LED_FINGER_OFF();
}

/** 识别失败效果：LED_WARNING 闪烁 + BEEP 鸣叫，同开同关，共 2 秒。 */
static void Acc_FailEffect(void)
{
    uint32_t t;

    for (t = 0U; t < ACC_FAIL_TOTAL_MS; t += (ACC_FAIL_HALF_MS * 2U))
    {
        LED_WARN_ON();
        BEEP_ON();
        osDelay(ACC_FAIL_HALF_MS);
        LED_WARN_OFF();
        BEEP_OFF();
        osDelay(ACC_FAIL_HALF_MS);
    }
}

/** 识别一轮：探测手指 -> 验证 -> 声光效果 + 记录上报数据。 */
static void Acc_IdentifyOnce(void)
{
    static uint16_t s_probe_fail_cnt = 0U;   /* 连续探测无手指的轮数 */
    uint16_t id    = 0xFFFFU;
    uint16_t score = 0U;

    /* 第一步：探测。无手指时 GETIMAGE 立即回非 0 确认码，本轮静默结束。
       但完全静默是排障盲区：模块通信死了和"没手指"在这条路上无法区分
       ——两者串口都一个字不打印。连续 50 轮（300ms * 50 = 15 秒）无手指
       打一行探活日志，证明 RXNE/IDLE 中断和应答解析都活着；真按上手指
       时计数立即清零，探活日志自动消失。 */
    {
        uint8_t probe = atk_mo301_getimage();   /* 只发一次命令，返回码留着判别 */

        if (probe != ATK_MO301_EOK)
        {
            /* 两种失败必须分开看：
               ETIMEOUT = 模块连应答都没有 -> USART3 通信死了（但握手又成功过，
                          多半是模块死机或供电不稳，断电重启模块试试）；
               ERROR    = 模块明确回答"没采到手指" -> 链路和模块都健康，正常待机。 */
            if (probe == ATK_MO301_ETIMEOUT)
            {
                if (++s_probe_fail_cnt >= 10U)
                {
                    printf("[ACCESS] 探测连续无应答（3 秒）-> USART3 通信异常，查模块供电/重启\r\n");
                    s_probe_fail_cnt = 0U;
                }
            }
            else
            {
                if (++s_probe_fail_cnt >= 50U)
                {
                    printf("[ACCESS] 探测正常（15 秒无手指，USART3 链路存活）\r\n");
                    s_probe_fail_cnt = 0U;
                }
            }
            return;
        }
    }
    s_probe_fail_cnt = 0U;

    /* 第二步：验证。能走到这里说明手指确实在传感器上。 */
    {
        uint8_t ret = atk_mo301_autoidentify(0xFFFFU, ACC_IDENTIFY_TIMEOUT_MS, &id, &score);

        if (ret == ATK_MO301_EOK)
        {
            g_unlock_user = id;
            g_unlock_seq++;
            printf("[ACCESS] 识别成功 user=%u score=%u (seq=%lu) -> 待上报\r\n",
                   (unsigned)id, (unsigned)score, (unsigned long)g_unlock_seq);
            Acc_SuccessEffect();
        }
        else if (ret == ATK_MO301_ETIMEOUT)
        {
            /* 模块连应答都没回：通信层问题，不是指纹不匹配。
               驱动层已把超时从 ERROR 中分离出来（此前超时被吞成
               ERROR，这里永远不会走到）。 */
            printf("[ACCESS] 验证超时（模块无响应，查 USART3 通信）\r\n");
            Acc_FailEffect();
        }
        else
        {
            printf("[ACCESS] 识别失败（指纹不匹配）\r\n");
            Acc_FailEffect();
        }
    }
}

/** 云端录入：一键注册（模块自动完成采集+生成+存储）。成功返回 1。 */
static uint8_t Acc_Enroll(uint16_t id)
{
    printf("[ACCESS] 云端录入：ID=%u，请按压指纹（30 秒内，按两次）\r\n", (unsigned)id);

    if (atk_mo301_autoenroll(id, 2U, ACC_ENROLL_TIMEOUT_MS) != ATK_MO301_EOK)
    {
        printf("[ACCESS] 录入失败（超时 / 指纹质量差 / 编号已存在）\r\n");
        return 0U;
    }

    printf("[ACCESS] 录入成功\r\n");
    Acc_RefreshCount();
    return 1U;
}

/** 云端删除指定编号。成功返回 1。 */
static uint8_t Acc_Delete(uint16_t id)
{
    printf("[ACCESS] 云端删除：ID=%u\r\n", (unsigned)id);

    if (atk_mo301_deletechar(id, 1U) != ATK_MO301_EOK)
    {
        printf("[ACCESS] 删除失败\r\n");
        return 0U;
    }

    printf("[ACCESS] 删除成功\r\n");
    Acc_RefreshCount();
    return 1U;
}

void Task_Access(void *argument)
{
    app_cmd_t cmd;
    uint8_t   try_cnt;

    (void)argument;

    /* 上电先把声光关干净（CubeMX 的初始电平以配置为准，这里显式再关一遍） */
    LED_FINGER_OFF();
    LED_WARN_OFF();
    BEEP_OFF();

    printf("[ACCESS] 初始化 MO301（USART3 57600）...\r\n");
    atk_mo301_init(57600U);

    for (try_cnt = 0U; try_cnt < 3U; try_cnt++)
    {
        if (atk_mo301_shake() == ATK_MO301_EOK)
        {
            s_module_ok = 1U;
            break;
        }
        osDelay(500U);
    }

    if (s_module_ok != 0U)
    {
        Acc_RefreshCount();
        printf("[ACCESS] 模块握手成功，指纹库当前 %u 枚\r\n", (unsigned)g_fp_count);
    }
    else
    {
        printf("[ACCESS] 模块握手失败（检查接线/供电），仍会响应云端命令\r\n");
    }

    for (;;)
    {
        /* 云端命令优先：队列非阻塞取空。 */
        while (xQueueReceive(appCmdQueue, &cmd, 0) == pdPASS)
        {
            switch (cmd.id)
            {
            case APP_CMD_ENROLL:
                g_fp_target = cmd.param;
                g_fp_result = (s_module_ok != 0U && Acc_Enroll(cmd.param) != 0U)
                              ? FP_RESULT_OK : FP_RESULT_FAIL;
                break;

            case APP_CMD_DELETE:
                g_fp_target = cmd.param;
                g_fp_result = (s_module_ok != 0U && Acc_Delete(cmd.param) != 0U)
                              ? FP_RESULT_OK : FP_RESULT_FAIL;
                break;

            case APP_CMD_IDENTIFY:      /* 云端手动触发一次识别（联调用） */
                if (s_module_ok != 0U)
                    Acc_IdentifyOnce();
                break;

            default:                    /* LED/BEEP 等命令本任务不处理 */
                break;
            }
        }

        /* 识别轮询：模块在线才探测。无手指时探测立即返回，开销极小；
           长时间无手指时每 15 秒打一行探活日志（见 Acc_IdentifyOnce）。 */
        if (s_module_ok != 0U)
            Acc_IdentifyOnce();

        osDelay(APP_ACCESS_PERIOD_MS);
    }
}
