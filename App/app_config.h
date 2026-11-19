#ifndef __APP_CONFIG_H
#define __APP_CONFIG_H

#include <stdint.h>
#include "FreeRTOS.h"
#include "task.h"
#include "queue.h"
#include "cmsis_os.h"

/* ---------------- 任务栈大小（单位：字节，CMSIS-RTOS V2 用的是字节） ---------------- */
#define APP_TASK_NET_STACK          (512 * 4)
/* DHT11 + BH1750 两个驱动加上 printf 格式化，256 字余量偏紧，
   给到 320 字（1280 字节）。heap 实测还有 1280 字节空闲，够用。 */
#define APP_TASK_SENSOR_STACK       (320 * 4)
#define APP_TASK_ACCESS_STACK       (384 * 4)
/* 显示任务要跑 snprintf 排版，同样从 256 字提到 320 字。 */
#define APP_TASK_UI_STACK           (320 * 4)

/* ---------------- 任务优先级（数值越大优先级越高） ---------------- */
#define APP_TASK_NET_PRIO           osPriorityNormal
#define APP_TASK_SENSOR_PRIO        osPriorityBelowNormal
#define APP_TASK_ACCESS_PRIO        osPriorityHigh
#define APP_TASK_UI_PRIO            osPriorityLow

/* ---------------- 任务周期（毫秒） ---------------- */
#define APP_SENSOR_PERIOD_MS        2000
#define APP_NET_PERIOD_MS           500
#define APP_ACCESS_PERIOD_MS        300   /* 指纹探测轮询周期：GETIMAGE 立即返回，300ms 足够跟手 */
#define APP_UI_PERIOD_MS            200

/* ---------------- 队列长度 ---------------- */
#define APP_SENSOR_QUEUE_LEN        1      /* 必须为 1，因为用了 xQueueOverwrite */
#define APP_CMD_QUEUE_LEN           4

/* ---------------- Wi-Fi 与 OneNET（改成你自己的信息） ---------------- */
/* 注意：ESP8266 只支持 2.4G 频段，5G 的 Wi-Fi 连不上。 */
#define APP_WIFI_SSID               "cfgo"
#define APP_WIFI_PASSWORD           "Zh030601"

/* OneNET 新版 IoT 平台：产品 ID、设备名、设备密钥 */
#define APP_ONENET_PRODUCT_ID       "V3WcSM0tYG"
#define APP_ONENET_DEVICE_NAME      "Smart_Home"
/* 下面这个 token 是在电脑上算好的，不是 MCU 算的。原因见 task_net.c 开头的说明。

   sign 末尾的 %2B 和 %3D 不能写成 + 和 = ！
   sign 本身是 base64，base64 会用到 + / = 三个字符，而 OneNET 服务器
   把 password 当作 URL 参数串来解析，会对每个值做一次 URL 解码。
   直接写 + 的话，服务器解码后得到的是空格，签名对不上 -> 认证失败 -> 断开链路。
   这就是上一版报 +MQTTDISCONN 的真因。 */
#define APP_ONENET_TOKEN            "version=2018-10-31&res=products%2FV3WcSM0tYG%2Fdevices%2FSmart_Home&et=2051222400&method=sha1&sign=tzjlozcAMjijQvPAlYe6U8%2BFG64%3D"

#define APP_ONENET_DEVICE_KEY       "TjNyMGI3aUNuWVhZVjhoNVlpN0hRUEZDYUdHbXpRdmM="

/* ---------------- OneNET 接入地址 ---------------- */
/* 新版 IoT 平台：明文 MQTT 走 1883，加密走 8883。
   先走 1883 明文 —— 明文不加密，数据在网上是裸的，只适合调试阶段。 */
#define APP_ONENET_HOST             "mqtts.heclouds.com"
#define APP_ONENET_PORT             1883

/* AT+MQTTUSERCFG 的 scheme 参数（取值见 ESP-AT 官方文档）：
     1 = MQTT over TCP（明文，配 1883 端口）
     2 = MQTT over TLS，不验证服务器证书（配 8883）
     3 = MQTT over TLS，验证服务器证书（配 8883，需要事先烧录 CA）
   注意：0 不是合法值，写成 0 模组会直接回 ERROR。 */
#define APP_ONENET_MQTT_SCHEME      1

/* ---------------- 物模型主题 ----------------
   主题是由"产品ID + 设备名"拼出来的，所以用宏拼接而不是写死整串，
   以后改产品ID只改上面一个地方，主题自动跟着变。 */
/* 上报主题：新版物模型是 thing/property/post。
   旧版物模型才是 thing/event/property/post —— 用旧主题发上去平台会返回
   code 1401 / 2405，属性不会落地，但连接本身一切正常，非常容易误判成
   "token 错"或"内存不够"。这一条是实测出来的，别再改回去。 */
#define APP_ONENET_TOPIC_POST       "$sys/" APP_ONENET_PRODUCT_ID "/" APP_ONENET_DEVICE_NAME "/thing/property/post"
#define APP_ONENET_TOPIC_SET        "$sys/" APP_ONENET_PRODUCT_ID "/" APP_ONENET_DEVICE_NAME "/thing/property/set"
#define APP_ONENET_TOPIC_SET_REPLY  "$sys/" APP_ONENET_PRODUCT_ID "/" APP_ONENET_DEVICE_NAME "/thing/property/set_reply"
/* 属性上报回执主题：平台对每条属性上报的应答（code=200 成功 / 失败带错误码）。
   订阅它，"串口显示上报成功、平台数据却没更新"这类问题的答案会直接
   打印在串口里 —— 不用再去设备日志里翻。 */
#define APP_ONENET_TOPIC_POST_REPLY "$sys/" APP_ONENET_PRODUCT_ID "/" APP_ONENET_DEVICE_NAME "/thing/property/post/reply"

/* ---------------- 共享数据 ---------------- */
typedef struct
{
    /* DHT11 的物理分辨率就是 1℃ / 1%RH。数据帧里有 buf[1] / buf[3] 两个
       "小数位"字节，但 DHT11 恒为 0x00（那是给 DHT22 留的位置）。
       所以这里用整数类型不是偷懒，而是如实反映传感器能力 —— 换成
       DHT22/AM2302 才会需要 0.1℃ 的表示法。 */
    /* 光照放在最前面，且用 uint32_t：BH1750 量程到 54612.5 lx，
       用 0.1 lx 为单位需要 546125 这个数，uint16 装不下（只能到 6553.5 lx）。

       存"放大 10 倍的整数"而不是 float：板子没有 FPU，为了一个小数点
       就要拖进整套软件浮点库。235 表示 23.5 lx，显示和上报时再拆位。

       为什么没有另一个整数 lx 字段：两份表示同一测量的数据迟早会不同步，
       而下游拆一次除法不值钱。 */
    uint32_t light_x10; /* 光照度，单位 0.1 lx（235 = 23.5 lx） */

    /* DHT11 的物理分辨率就是 1℃ / 1%RH。数据帧里有 buf[1] / buf[3] 两个
       "小数位"字节，但 DHT11 恒为 0x00（那是给 DHT22 留的位置）。
       所以这里用整数类型不是偷懒，而是如实反映传感器能力。

       四个小字段排在 uint32 之后，结构体总长 8 字节、对齐 4，没有 padding。
       task_ui 用 memcmp 判断数据是否变化，一旦出现 padding，那些从没被
       写过的字节会让它永远判为"变了"。加字段时务必保持这个布局。 */
    uint8_t  temp;      /* 温度，摄氏度（整数）      */
    uint8_t  humi;      /* 湿度，百分比（整数）      */
    uint8_t  dht_ok;    /* 1 = 上一次 DHT11 读取成功 */
    uint8_t  bh_ok;     /* 1 = 上一次 BH1750 读取成功 */
} app_sensor_data_t;

/* ---------------- 命令 ---------------- */
typedef enum
{
    APP_CMD_NONE = 0,
    APP_CMD_LED_ON,
    APP_CMD_LED_OFF,
    APP_CMD_BEEP,
    APP_CMD_ENROLL,
    APP_CMD_DELETE,     /* 云端指纹库删除（param = 对象编号） */
    APP_CMD_IDENTIFY,
    APP_CMD_REPORT_NOW
} app_cmd_id_t;

typedef struct
{
    app_cmd_id_t id;
    uint16_t     param;
} app_cmd_t;

#endif /* __APP_CONFIG_H */
