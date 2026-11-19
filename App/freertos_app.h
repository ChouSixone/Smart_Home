#ifndef __FREERTOS_APP_H
#define __FREERTOS_APP_H

#include "app_config.h"

/* Queues owned by the app layer (created in FreeRTOS_App_Init) */
extern QueueHandle_t appSensorQueue;
extern QueueHandle_t appCmdQueue;

/* ---------------- 门禁共享状态（task_access 写，task_net 读） ----------------
   全部是对齐的 16/32 位标量，Cortex-M3 上读写为单指令，任务间直接
   共享不加锁；g_unlock_seq 单调递增，上报侧靠它的变化识别新解锁事件。 */
extern uint16_t g_fp_count;      /* 指纹库有效模板数 */
extern uint16_t g_unlock_user;   /* 最近一次解锁的用户编号 */
extern uint32_t g_unlock_seq;    /* 解锁事件序号 */
extern int32_t  g_fp_result;     /* 最近一次库操作结果（0=成功 1=失败） */
extern uint16_t g_fp_target;     /* 最近一次云端命令的对象编号 */

/* Single entry point: called once from MX_FREERTOS_Init (before the scheduler) */
void FreeRTOS_App_Init(void);

/* Task bodies */
void Task_Sensor(void *argument);
void Task_Net(void *argument);
void Task_Access(void *argument);
void Task_UI(void *argument);

#endif /* __FREERTOS_APP_H */
