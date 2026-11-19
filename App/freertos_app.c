/**
 * @file    freertos_app.c
 * @brief   Single place where every app task and queue is created.
 */

#include "freertos_app.h"
#include <stdio.h>
#include "FreeRTOS.h"
#include "task.h"

QueueHandle_t appSensorQueue = NULL;
QueueHandle_t appCmdQueue    = NULL;

static const osThreadAttr_t sensorAttr =
{
    .name       = "task_sensor",
    .stack_size = APP_TASK_SENSOR_STACK,
    .priority   = APP_TASK_SENSOR_PRIO,
};

static const osThreadAttr_t netAttr =
{
    .name       = "task_net",
    .stack_size = APP_TASK_NET_STACK,
    .priority   = APP_TASK_NET_PRIO,
};

static const osThreadAttr_t accessAttr =
{
    .name       = "task_access",
    .stack_size = APP_TASK_ACCESS_STACK,
    .priority   = APP_TASK_ACCESS_PRIO,
};

static const osThreadAttr_t uiAttr =
{
    .name       = "task_ui",
    .stack_size = APP_TASK_UI_STACK,
    .priority   = APP_TASK_UI_PRIO,
};

/**
 * @brief  Create all queues, then all tasks. Must be called before osKernelStart.
 */
void FreeRTOS_App_Init(void)
{
    appSensorQueue = xQueueCreate(APP_SENSOR_QUEUE_LEN, sizeof(app_sensor_data_t));
    appCmdQueue    = xQueueCreate(APP_CMD_QUEUE_LEN,    sizeof(app_cmd_t));

    if ((appSensorQueue == NULL) || (appCmdQueue == NULL))
    {
        printf("AppInit: queue create FAILED\r\n");
        return;
    }

    printf("AppInit: heap free before tasks = %u B\r\n",
           (unsigned)xPortGetFreeHeapSize());

    if (osThreadNew(Task_Sensor, NULL, &sensorAttr) == NULL)
    {
        printf("AppInit: task_sensor FAILED\r\n");
    }
    if (osThreadNew(Task_Net, NULL, &netAttr) == NULL)
    {
        printf("AppInit: task_net FAILED\r\n");
    }
    if (osThreadNew(Task_Access, NULL, &accessAttr) == NULL)
    {
        printf("AppInit: task_access FAILED\r\n");
    }
    if (osThreadNew(Task_UI, NULL, &uiAttr) == NULL)
    {
        printf("AppInit: task_ui FAILED\r\n");
    }

    printf("AppInit: heap free after tasks  = %u B\r\n",
           (unsigned)xPortGetFreeHeapSize());
    printf("AppInit: done (4 tasks)\r\n");
}
