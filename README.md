# Smart_Home_V2 —— 基于 STM32 + FreeRTOS + OneNET 的智能家居与门禁一体化系统

以 STM32F103C8T6（20KB RAM / 64KB Flash，72MHz）为核心，跑 FreeRTOS 实时操作系统，
通过 ESP8266（AT 固件）接入中国移动 OneNET IoT 平台，实现 **环境监测、云端控制、
指纹门禁** 三大功能，并配套 **微信小程序** 作为移动端监控/控制界面。

> 本项目是学习型工程：驱动全部手写（BSP/Modules），注释按教学风格展开，
> 每个设计决策（为什么用覆盖写队列、为什么固定 id 会 2405、为什么 token 里的
> + 必须转义）都在代码里留了说明，适合 FreeRTOS / IoT 入门对照阅读。

---

## 1. 系统总览

```
                    ┌─────────────────────────────┐
                    │      微信小程序（手机端）      │
                    │  属性轮询展示 / LED开关 /      │
                    │  指纹录入·删除（输编号下发）    │
                    └──────────────┬──────────────┘
                                   │ OneNET OpenAPI (HTTPS)
                    ┌──────────────▼──────────────┐
                    │   OneNET 新版 IoT 平台       │
                    │   物模型：属性 上报/下发/回执  │
                    └──────────────┬──────────────┘
                                   │ MQTT (mqtts.heclouds.com:1883)
┌──────────────┐  AT 指令   ┌──────┴───────┐
│  ESP8266     │◄──────────►│  STM32F103   │
│  (AT v2.2.0) │  USART2    │  FreeRTOS    │
└──────────────┘            └──┬───┬───┬───┘
                               │   │   │
        ┌──────────────────────┘   │   └────────────────┐
        ▼                          ▼                    ▼
  DHT11 温湿度 (PA8)        ATK-MO301 指纹模块      SSD1306 OLED
  BH1750 光照 (I2C1:PB6/7)  (USART3:PB10/11)       (软件 I2C:PB8/9)
        │                          │
        ▼                          ▼
  环境数据上报                LED_FINGER(PA6) 开门指示
  LED0(PA5) 客厅灯            LED_WARNING(PA4) + BEEP(PA0) 失败告警
```

**核心能力清单**

| 功能 | 说明 |
|---|---|
| 环境监测 | DHT11 温湿度 + BH1750 光照（0.1 lx 精度），2s 周期采集，OLED 本地显示 |
| 云端上报 | 每 5 秒 OneJSON 上报 11 项物模型属性，订阅 post/reply 回执并打印平台裁决 |
| 云端控制 | `led` 属性下发控制 LED0；下发解析 + set_reply 回执闭环 |
| 指纹门禁 | 300ms 轮询探测，1:N 识别；成功 LED_FINGER 亮 2s，失败 LED_WARNING+BEEP 同节拍 2s |
| 云端指纹库管理 | 小程序输编号下发 `fp_cmd`(1=录入 2=删除) + `fp_target_user`，结果经 `fp_result` 上报闭环 |
| 断线自愈 | Wi-Fi/MQTT 断连检测 + 模组自动重连 + 重连后自动补订阅 + MQTTSTATUS 自愈 |
| 移动端 | 微信小程序：实时数据、LED 开关（加载圈确认流）、指纹库管理、大门状态模拟 |

---

## 2. 项目结构

```
Smart_Home_V2/
├── Core/                        # CubeMX 生成的工程核心
│   ├── Inc/                     #   main.h（引脚宏）、FreeRTOSConfig.h
│   └── Src/                     #   main.c、usart.c、stm32f1xx_it.c、freertos.c（printf 重定向）
├── App/                         # ★ 应用层：全部业务逻辑
│   ├── app_config.h             #   全局配置：任务栈/优先级/周期、Wi-Fi 与 OneNET 凭据、物模型主题
│   ├── freertos_app.c/.h        #   任务与队列的唯一创建点（FreeRTOS_App_Init）
│   ├── task_sensor.c            #   传感器任务：DHT11+BH1750 采集，xQueueOverwrite 发布
│   ├── task_net.c               #   网络任务：0/1/2 阶段状态机、上报、下发解析、URC 处理
│   ├── task_access.c            #   门禁任务：指纹识别/录入/删除/声光效果
│   └── task_ui.c                #   显示任务：OLED 四行排版，分区刷新
├── BSP/                         # ★ 板级驱动（手写）
│   ├── DHT11.c/.h               #   单总线温湿度
│   ├── BH1750.c/.h              #   硬件 I2C1 光照
│   ├── OLED.c/.h/OLED_Font.h    #   SSD1306 软件两线
│   └── esp8266.c/.h             #   ★ ESP-AT 驱动：环形缓冲 + URC 事件解析（自研）
├── Modules/                     # ★ 外设模块驱动（正点原子移植）
│   ├── atk_mo301.c/.h           #   MO301 协议层：帧打包/校验/命令封装
│   └── atk_mo301_uart.c/.h      #   MO301 传输层：RXNE/IDLE 寄存器级中断接收
├── Drivers/                     # ST HAL / CMSIS（CubeMX 管理，勿手改）
├── Middlewares/                 # FreeRTOS 内核（heap_4）
├── MDK-ARM/                     # Keil MDK5 工程（Smart_Home_V2.uvprojx）
└── Wechat/                      # ★ 微信小程序
    ├── app.js / app.json / app.wxss   # 全局配置与设计系统（主题色 #7aa845）
    ├── pages/login/              #   登录页（本地账号 admin/admin）
    ├── pages/index/              #   主页：环境总览/门禁监控/设备控制/门禁管理
    ├── pages/user/               #   我的页（账户设置）
    ├── utils/mqtt.js             #   OneNET API 均走 wx.request，此文件未用可忽略
    └── static/icon/              #   图标资源
```

三层职责边界：**App 只调 BSP/Modules 的接口**；**BSP/Modules 不碰 FreeRTOS API
（MO301 例外，用 osDelay 让出 CPU）**；**任务间不共享缓冲区，只走队列 + 对齐标量**。

---

## 3. 任务架构（FreeRTOS）

| 任务 | 优先级 | 栈 | 周期 | 职责 |
|---|---|---|---|---|
| task_access | High | 1536B | 300ms | 指纹探测/识别/云端库管理（长命令阻塞在这里不影响别人） |
| task_net | Normal | 2048B | 500ms | Wi-Fi/MQTT 状态机、5s 上报、下发解析、URC 分发 |
| task_sensor | BelowNormal | 1280B | 2s | DHT11+BH1750 采集，覆盖写队列 |
| task_ui | Low | 1280B | 200ms | OLED 显示（数据变整屏刷、秒变分区刷） |

**任务间通信（见 `freertos_app.c`，全部在 `FreeRTOS_App_Init` 创建）**

- `appSensorQueue`（长度 1，`xQueueOverwrite`）：传感器→网络/UI。"下游只要最新值"
  场景下，覆盖写保证不阻塞、不积压、不读到旧帧。
- `appCmdQueue`（长度 4，`xQueueSend`）：网络→门禁。云端指纹命令的解耦通道。
- 门禁共享状态 `g_fp_count / g_unlock_user / g_unlock_seq / g_fp_result / g_fp_target`：
  全部是对齐的 16/32 位标量，Cortex-M3 单指令读写，免锁共享（`freertos_app.h`）。

**关键配置**（`FreeRTOSConfig.h`）：heap 8KB（heap_4）、tick 1000Hz、抢占式调度、
`configMAX_SYSCALL_INTERRUPT_PRIORITY = 5`——**USART2=5、USART3=6 的中断优先级
必须 ≥5**，这是 URC 环形缓冲能和任务安全交接的前提。

---

## 4. 硬件连接（原理图要点）

主控 STM32F103C8T6 最小系统（SWD 下载：PA13/PA14；调试串口 USART1：PA9/PA10）。

| 外设 | 引脚 | 说明 |
|---|---|---|
| ESP8266 AT 固件 | USART2：PA2=TX→RX，PA3=RX→TX | 115200，NVIC 优先级 **5**（必须 ≥5） |
| ATK-MO301 指纹模块 | USART3：PB10=TX→模块 RX，PB11=RX→模块 TX | 57600，NVIC 优先级 6；**Vtouch 必须接**（悬空时协议通但永远采不到图），TouchInt 可悬空（仅低功耗唤醒用） |
| DHT11 | PA8（单总线，需 4.7~10K 上拉） | 整数分辨率，数据帧小数位恒 0 |
| BH1750 光照 | I2C1：PB6=SCL，PB7=SDA | 硬件 I2C，ADDR 引脚接低（地址 0x23） |
| SSD1306 OLED | 软件两线：PB8=SCL，PB9=SDA | 128×64 |
| LED0（客厅灯） | PA5 | **低电平亮** |
| LED_FINGER（开门模拟） | PA6 | 低电平亮，识别成功常亮 2s |
| LED_WARNING | PA4 | 低电平亮，识别失败闪烁 |
| BEEP | PA0 | 有源蜂鸣器，低电平响 |

⚠️ **供电**：指纹模块采集瞬间电流较大，与 ESP8266 共用 3.3V 时注意电源余量，
排查"模块采不到图/采集即复位"先查供电。

---

## 5. 物模型与数据流

OneNET **新版物模型**，产品 ID `V3WcSM0tYG`、设备名 `Smart_Home`（在
`app_config.h` 顶部改成你自己的）。

| 属性标识符 | 类型 | 方向 | 固件侧来源 |
|---|---|---|---|
| temp / humi | int32 | 上报 | DHT11 |
| light | double | 上报 | BH1750（light_x10 拆位拼小数） |
| led | bool | **可下发** | LED0 引脚读回（Net_LedIsOn） |
| door | bool | 上报 | 固件恒 false（未接门磁），小程序用 unlock_seq 变化模拟"开门" |
| fingerprint_count | int32 | 上报 | MO301 读库（录入/删除后刷新） |
| unlock_user / unlock_seq | int32 | 上报 | 最近解锁用户 / 累计次数 |
| fp_result | int32 | 上报 | 云端指纹命令结果 0=成功 1=失败 |
| fp_cmd | int32 | **可下发** | 1=录入 2=删除（命令型属性） |
| fp_target_user | int32 | **可下发** | 0~499 对象编号（与 MO301 库容量一致） |

**MQTT 主题**（`app_config.h` 宏拼接）：

- 上报 `$sys/.../thing/property/post` → 平台回执 `.../post/reply`（已订阅，串口打印裁决）
- 下发 `.../thing/property/set` → 设备回执 `.../set_reply`

**踩坑实录（README 重点保留，再犯时先查这里）**

- 主题必须用新版 `thing/property/post`：旧版 `thing/event/property/post` 平台回 1401
- 上报 id 不能固定 "1"：平台判重会拒（2405），用 tick 当 id
- **任一属性超范围 → 整包拒收**（实测 2213 "Int32 over range" 连坐全部属性）：
  哨兵值 0xFFFF 不能上报进有范围约束的属性
- token 里的 `+` 必须写成 `%2B`（`=` 写 `%3D`）：服务器会做一次 URL 解码，
  否则签名校验失败直接踢链路（+MQTTDISCONN 的真因）
- ESP8266 只支持 **2.4G** Wi-Fi；AT+MQTTUSERCFG 的 scheme=1 配 1883（0 不是合法值）
- 断线重连后**必须补订阅**：clean session 下重连会丢订阅，模组显示已连接
  但平台推不下发（1022 subscription not exist）

---

## 6. 快速上手

### 6.1 固件编译与烧录

1. **环境**：Keil MDK-ARM V5.32+（ARMCC V5 编译器），Pack：STM32F1xx DFP
2. **打开工程**：`MDK-ARM/Smart_Home_V2.uvprojx`（Target：`Smart_Home_V2`）
3. **改配置**：`App/app_config.h` 顶部 —— `APP_WIFI_SSID/PASSWORD`、
   `APP_ONENET_PRODUCT_ID/DEVICE_NAME/TOKEN`（token 生成见 OneNET 文档
   "设备 token 计算工具"，设备密钥 `APP_ONENET_DEVICE_KEY` 同步替换）
4. **接线**：按第 4 节表格（先只接调试串口和 ESP8266，跑通再加传感器/指纹）
5. **编译烧录**：F7 编译（当前 0 Error 0 Warning，Code≈31KB，RAM 余量见
   AppInit 打印），ST-Link/J-Link SWD 下载
6. **看日志**：USART1 @115200（PA9/PA10 接 USB-TTL），上电应看到
   ```
   AppInit: heap free before tasks = 7352 B
   [ACCESS] 模块握手成功，指纹库当前 N 枚
   [NET] MQTT 已连接 OneNET
   [NET] 已上报：温度 ... 湿度 ... 光照 ...
   ```

### 6.2 OneNET 平台侧

1. 新版 IoT 平台建产品（协议选 MQTT）→ 建设备 → 记下 产品ID/设备名/设备密钥
2. **物模型**按第 5 节表格建齐（标识符/类型严格一致），**保存后记得"发布"**——
   未发布的物模型版本上报会被拒
3. 设备日志页是排障利器：平台侧拒绝（301 校验/2213 超范围/1022 未订阅）
   都会在这里留下原始错误码

### 6.3 微信小程序

1. 微信开发者工具导入 `Wechat/` 目录（AppID 在 `project.config.json`，替换成自己的）
2. `pages/index/index.js` 顶部 `CONFIG`：`AUTH_INFO`（OneNET OpenAPI 的
   userid token）、`PRODUCT_ID`、`DEVICE_NAME` 改成自己的
3. 模拟器/真机预览：
   - 登录（admin/admin，本地校验）
   - 首页四区：环境总览 / 门禁监控 / 设备控制 / 门禁管理
   - LED 开关：拨动 → 加载圈 → 设备上报确认后开关稳定（12s 未确认提示离线）
   - 指纹录入：输编号（0~499）→ 点录入 → 设备上按压指纹两次 →
     "操作结果"卡片变绿 / "指纹录入数量"+1
   - 指纹识别：用录入的手指开锁 → 解锁用户/次数更新，LED_FINGER 亮 2s
4. 真机调试需在开发者工具里把 `iot-api.heclouds.com` 加入合法域名（开发阶段
   可勾选"不校验合法域名"）

---

## 7. 二次开发指引

- **加一个传感器**：BSP 写驱动 → `task_sensor.c` 里采样 → `app_sensor_data_t`
  加字段（注意保持 4 字节对齐布局，task_ui 靠 memcmp 判变）→ `Net_Report`
  JSON 加字段（类型严格按物模型）
- **加一个云端命令**：`app_config.h` 的 `app_cmd_id_t` 加枚举 →
  `task_net.c` `Net_HandleSet` 里解析下发 JSON → `task_access.c` 队列分支实现
- **换 Wi-Fi 模组**：BSP/esp8266.c 的 URC 事件层与业务层（task_net）是解耦的，
  换模组只需重写 BSP 层的发送/事件接口
- **MO301 换分步录入**：协议层已封装 `getenrollimage/genchar/regmb/stormb`
  分步命令，替代阻塞式 AUTOENROLL 的路线已就绪

## 8. 目录速查（排障先看）

| 现象 | 先看 |
|---|---|
| 串口乱码 | USART1 波特率是不是 115200 |
| Wi-Fi 连不上 | 2.4G？SSID/密码？AT 吐佣？ |
| MQTT 连上但属性不更新 | 平台设备日志错误码；物模型是否"发布"；范围约束 |
| 下发没反应 | 设备日志 1022=订阅丢失；set_reply 是否已回 |
| 指纹"永远无手指" | **Vtouch 接了没**；供电；[MO301-RX] dump |
| 指纹录不进 | [MO301-RX] AUTOENROLL-fail dump；模块断电重启 |

## 9. 许可与致谢

- FreeRTOS：MIT；ST HAL：ST 许可；正点原子 ATK-MO301/ESP8266 驱动参考了
  正点原子开源例程并按本项目需求重写
- 平台：中国移动 OneNET（新版 IoT 平台 + 物模型）
- 微信小程序：原生框架，无第三方 UI 库
