/**
 ****************************************************************************************************
 * @file        atk_mo301.c
 * @author      正点原子团队(ALIENTEK)
 * @version     V1.0
 * @date        2022-06-21
 * @brief       ATK-MO301模块驱动代码
 * @license     Copyright (c) 2020-2032, 广州市星翼电子科技有限公司
 ****************************************************************************************************
 * @attention
 *
 * 实验平台:正点原子 MiniSTM32 V4开发板
 * 在线视频:www.yuanzige.com
 * 技术论坛:www.openedv.com
 * 公司网址:www.alientek.com
 * 购买地址:openedv.taobao.com
 *
 ****************************************************************************************************
 */

#include "atk_mo301.h"
#include "atk_mo301_uart.h"
#include "main.h"

/* 等待模块应答时用 osDelay 让出 CPU。HAL_Delay 是读滴答计数的忙等：
   本驱动跑在 High 优先级任务里，录入一次指纹最长 30 秒，
   忙等会把 net / sensor / ui 全部饿死（DHT11 那次 5ms 关调度
   的教训是同一条原理的放大版）。 */
#include "cmsis_os.h"
#include <stdio.h>

/* 数据包相关定义 */
#define ATK_MO301_PACK_HEAD             0xEF01      /* 帧头 */
#define ATK_MO301_PACK_ADDR             0xFFFFFFFF  /* 模块地址 */
#define ATK_MO301_PACK_ID_CMD           0x01        /* 包标识-命令包 */
#define ATK_MO301_PACK_ID_ACK           0x07        /* 包标识-响应包 */
#define ATK_MO301_PACK_HEAD_LEN         2           /* 帧头长度 */
#define ATK_MO301_PACK_ADDR_LEN         4           /* 模块地址长度 */
#define ATK_MO301_PACK_ID_LEN           1           /* 包标识长度 */
#define ATK_MO301_PACK_LENGTH_LEN       2           /* 长度字节数 */
#define ATK_MO301_PACK_CODE_LEN         1           /* 命令/确认码长度 */
#define ATK_MO301_PACK_ARG_LEN          32          /* 参数长度，最大32字节 */
#define ATK_MO301_PACK_CHECKSUM_LEN     2           /* 校验和字节数 */

/* 命令指令码定义 */
#define ATK_MO301_CMD_AUTOENROLL        0x31        /* 自动注册指令 */
#define ATK_MO301_CMD_AUTOIDENTIFY      0x32        /* 自动指纹验证 */
#define ATK_MO301_CMD_DELETECHAR        0x0C        /* 删除模板 */
#define ATK_MO301_CMD_EMPTY             0x0D        /* 清空指纹库 */
#define ATK_MO301_CMD_CANCEL            0x30        /* 取消指令 */
#define ATK_MO301_CMD_SLEEP             0x33        /* 睡眠指令 */
#define ATK_MO301_CMD_VALIDTEMPLETENUM  0x1D        /* 查询有效模板数量 */
#define ATK_MO301_CMD_READINDEXTABLE    0x1F        /* 读索引表 */
#define ATK_MO301_CMD_GETIMAGE          0x01        /* 获取图像 */
#define ATK_MO301_CMD_GETENROLLIMAGE    0x29        /* 注册时获取图像 */
#define ATK_MO301_CMD_GENCHAR           0x02        /* 生成特征 */
#define ATK_MO301_CMD_REGMB             0x05        /* 合并模板 */
#define ATK_MO301_CMD_STORMB            0x06        /* 存储模板 */
#define ATK_MO301_CMD_SEARCHMB          0x04        /* 搜索模板 */
#define ATK_MO301_CMD_GETCHIPECHO       0x35        /* 芯片应答 */
#define ATK_MO301_CMD_UPIMAGE           0x0A        /* 上传图像 */
#define ATK_MO301_CMD_READSYSPARA       0x0F        /* 读取系统参数 */
#define ATK_MO301_CMD_FINGERCHARUP      0x07        /* 特征上传 */
#define ATK_MO301_CMD_FINGERCHARDOWN    0x08        /* 特征下载 */
#define ATK_MO301_CMD_FINGERMOUDLESET   0x0E        /* 模块设置 */

/* 响应确认码定义 */
#define ATK_MO301_CONF_OK               0x00        /* 命令执行成功返回OK */

/* 数据包结构定义 */
typedef __packed struct
{
    uint8_t head[ATK_MO301_PACK_HEAD_LEN];          /* 帧头，固定为0xEF01 */
    uint8_t addr[ATK_MO301_PACK_ADDR_LEN];          /* 模块地址，默认为0xFFFFFFFF */
    uint8_t id[ATK_MO301_PACK_ID_LEN];              /* 包标识：0x01命令包，0x07响应包 */
    uint8_t len[ATK_MO301_PACK_LENGTH_LEN];         /* 数据长度：code + arg + checksum */
    uint8_t code[ATK_MO301_PACK_CODE_LEN];          /* 命令/确认码：命令包为命令码，响应包为确认码 */
    __packed struct
    {
        uint8_t arg[ATK_MO301_PACK_ARG_LEN];        /* 参数 */
        uint16_t len;                               /* 参数实际长度 */
} arg;
    uint8_t checksum[ATK_MO301_PACK_CHECKSUM_LEN];  /* 校验和：id + len + code + arg */
} atk_mo301_pack_t;

/**
 * @brief       计算数据包校验和
 * @param       pack: 数据包
 * @retval      数据包校验和
 */
static uint16_t atk_mo301_get_checksum(atk_mo301_pack_t *pack)
{
    uint16_t checksum = 0;
    uint16_t index;
    
    for (index=0; index<ATK_MO301_PACK_ID_LEN; index++) 
    {
        checksum += pack->id[index];
    }
    for (index=0; index<ATK_MO301_PACK_LENGTH_LEN; index++) 
    {
        checksum += pack->len[index];
    }
    for (index=0; index<ATK_MO301_PACK_CODE_LEN; index++) 
    {
        checksum += pack->code[index];
    }
    for (index=0; index<pack->arg.len; index++) 
    {
        checksum += pack->arg.arg[index];
    }
    
    return checksum;
}

/**
 * @brief       发送命令包并等待响应包
 * @param       cmd    : 命令码
 *              arg    : 参数
 *              arg_len: 参数长度
 *              conf   : 响应包确认码
 *              ack    : 响应包数据
 *              ack_len: 响应包数据长度
 *              timeout: 等待响应包超时时间
 * @retval      ATK_MO301_EOK     : 命令执行成功
 *              ATK_MO301_ERROR   : 响应包错误
 *              ATK_MO301_ETIMEOUT: 等待响应包超时
 *              ATK_MO301_EINVAL  : 参数无效
 */
static uint8_t atk_mo301_send_cmd_pack(uint8_t cmd, uint8_t *arg, uint16_t arg_len, uint8_t *conf, uint8_t *ack, uint16_t *ack_len, uint32_t timeout)
{
    static atk_mo301_pack_t send = {0};
    static atk_mo301_pack_t recv = {0};
    uint16_t arg_index;
    uint16_t checksum;
    uint8_t *buf;
    uint16_t buf_len;
    uint16_t buf_index;
    
    if (arg_len > ATK_MO301_PACK_ARG_LEN)
    {
        return ATK_MO301_EINVAL;
    }
    
    if ((arg_len > 0) && (arg == NULL))
    {
        return ATK_MO301_EINVAL;
    }
    
    /* 帧头 */
    send.head[0] = (uint8_t)(ATK_MO301_PACK_HEAD >> 8) & 0xFF;
    send.head[1] = (uint8_t)ATK_MO301_PACK_HEAD & 0xFF;
    /* 模块地址 */
    send.addr[0] = (uint8_t)(ATK_MO301_PACK_ADDR >> 24) & 0xFF;
    send.addr[1] = (uint8_t)(ATK_MO301_PACK_ADDR >> 16) & 0xFF;
    send.addr[2] = (uint8_t)(ATK_MO301_PACK_ADDR >> 8) & 0xFF;
    send.addr[3] = (uint8_t)ATK_MO301_PACK_ADDR & 0xFF;
    /* 帧标识 */
    send.id[0] = ATK_MO301_PACK_ID_CMD;
    /* 长度 */
    send.len[0] = (uint8_t)((ATK_MO301_PACK_CODE_LEN + arg_len + ATK_MO301_PACK_CHECKSUM_LEN) >> 8) & 0xFF;
    send.len[1] = (uint8_t)(ATK_MO301_PACK_CODE_LEN + arg_len + ATK_MO301_PACK_CHECKSUM_LEN) & 0xFF;
    /* 指令 */
    send.code[0] = cmd;
    /* 参数 */
    send.arg.len = arg_len;
    if (send.arg.len != 0)
    {
        for (arg_index=0; arg_index<send.arg.len; arg_index++)
        {
            send.arg.arg[arg_index] = arg[arg_index];
        }
    }
    /* 校验和 */
    checksum = atk_mo301_get_checksum(&send);
    send.checksum[0] = (uint8_t)(checksum >> 8) & 0xFF;
    send.checksum[1] = (uint8_t)checksum & 0xFF;
    
    /* 数据包数据 */
    atk_mo301_uart_rx_restart();
    atk_mo301_uart_send(send.head, ATK_MO301_PACK_HEAD_LEN);
    atk_mo301_uart_send(send.addr, ATK_MO301_PACK_ADDR_LEN);
    atk_mo301_uart_send(send.id, ATK_MO301_PACK_ID_LEN);
    atk_mo301_uart_send(send.len, ATK_MO301_PACK_LENGTH_LEN);
    atk_mo301_uart_send(send.code, ATK_MO301_PACK_CODE_LEN);
    atk_mo301_uart_send(send.arg.arg, send.arg.len);
    atk_mo301_uart_send(send.checksum, ATK_MO301_PACK_CHECKSUM_LEN);
    
    /* 等待响应 */
    while (timeout > 0)
    {
        buf = atk_mo301_uart_rx_get_frame();
        buf_len = atk_mo301_uart_rx_get_frame_len();
        if (buf != NULL)
        {
            /* 找到帧头 */
            for (buf_index=0; buf_index<buf_len-1; buf_index++)
            {
                if ((buf[buf_index] == ((uint8_t)(ATK_MO301_PACK_HEAD >> 8) & 0xFF)) && (buf[buf_index + 1] == ((uint8_t)ATK_MO301_PACK_HEAD & 0xFF)))
                {
                    break;
                }
            }
            
            /* 未找到帧头 */
            if (buf_index < buf_len - 1)
            {
                /* 帧头 */
                recv.head[0] = buf[buf_index + 0];
                recv.head[1] = buf[buf_index + 1];
                buf_index += ATK_MO301_PACK_HEAD_LEN;
                /* 模块地址 */
                recv.addr[0] = buf[buf_index + 0];
                recv.addr[1] = buf[buf_index + 1];
                recv.addr[2] = buf[buf_index + 2];
                recv.addr[3] = buf[buf_index + 3];
                buf_index += ATK_MO301_PACK_ADDR_LEN;
                /* 帧标识 */
                recv.id[0] = buf[buf_index + 0];
                buf_index += ATK_MO301_PACK_ID_LEN;
                /* 长度 */
                recv.len[0] = buf[buf_index + 0];
                recv.len[1] = buf[buf_index + 1];
                buf_index += ATK_MO301_PACK_LENGTH_LEN;
                /* 确认帧 */
                recv.code[0] = buf[buf_index + 0];
                buf_index += ATK_MO301_PACK_CODE_LEN;
                /* 参数 */
                recv.arg.len = ((uint16_t)(recv.len[0] << 8) | recv.len[1]) - ATK_MO301_PACK_CODE_LEN - ATK_MO301_PACK_CHECKSUM_LEN;
                for (arg_index=0; arg_index<recv.arg.len; arg_index++)
                {
                    recv.arg.arg[arg_index] = buf[buf_index + arg_index];
                }
                buf_index += recv.arg.len;
                /* 校验和 */
                recv.checksum[0] = buf[buf_index + 0];
                recv.checksum[1] = buf[buf_index + 1];
                
                /* 正确校验和 */
                checksum = atk_mo301_get_checksum(&recv);
                if (checksum != ((uint16_t)(recv.checksum[0] << 8) | recv.checksum[1]))
                {
                    return ATK_MO301_ERROR;
                }
                
                /* 确认帧 */
                if (conf != NULL)
                {
                    *conf = recv.code[0];
                }
                
                /* 参数 */
                if (ack != NULL)
                {
                    for (arg_index=0; arg_index<recv.arg.len; arg_index++)
                    {
                        ack[arg_index] = recv.arg.arg[arg_index];
                    }
                }
                
                /* 读索引表 */
                if (ack_len != NULL)
                {
                    *ack_len = recv.arg.len;
                }
                
                return ATK_MO301_EOK;
            }
            
            atk_mo301_uart_rx_restart();
        }
        timeout--;
        osDelay(1);
    }
    
    return ATK_MO301_ETIMEOUT;
}

/**
 * @brief       ATK-MO301模块初始化
 * @param       baudrate: ATK-MO301模块UART接口通讯波特率
 * @retval      ATK_MO301_EOK  : ATK-MO301模块初始化成功
 *              ATK_MO301_ERROR: ATK-MO301模块初始化失败
 */
uint8_t atk_mo301_init(uint32_t baudrate)
{
    uint8_t ret;
    
    atk_mo301_uart_init(baudrate);  /* 使能 RXNE/IDLE 中断（外设本体由 CubeMX 初始化） */
    atk_mo301_cancel();             /* 取消命令 */
    ret = atk_mo301_shake();        /* 握手测试 */
    if (ret != ATK_MO301_EOK)
    {
        return ATK_MO301_ERROR;
    }
    
    return ATK_MO301_EOK;
}

/**
 * @brief       ATK-MO301模块握手
 * @note        用于检测ATK-MO301模块是否正常连接
 * @param       无
 * @retval      ATK_MO301_EOK  : ATK-MO301模块握手成功
 *              ATK_MO301_ERROR: ATK-MO301模块握手失败
 */
uint8_t atk_mo301_shake(void)
{
    uint8_t ret;
    uint8_t conf;
    
    ret = atk_mo301_send_cmd_pack(ATK_MO301_CMD_GETCHIPECHO, NULL, 0, &conf, NULL, NULL, ATK_MO301_GET_ACK_TIMEOUT);
    if (ret != ATK_MO301_EOK)
    {
        return ATK_MO301_ERROR;
    }
    
    if (conf != ATK_MO301_CONF_OK)
    {
        return ATK_MO301_ERROR;
    }
    
    return ATK_MO301_EOK;
}

/**
 * @brief       ATK-MO301模块睡眠
 * @note        发送此命令后模块进入睡眠模式，在TouchInt引脚接低电平时
 *              检测到有效指纹时，模块自动唤醒，TouchInt引脚变高电平
 * @param       无
 * @retval      ATK_MO301_EOK  : ATK-MO301模块睡眠成功
 *              ATK_MO301_ERROR: ATK-MO301模块睡眠失败
 */
uint8_t atk_mo301_sleep(void)
{
    uint8_t ret;
    uint8_t conf;
    
    ret = atk_mo301_send_cmd_pack(ATK_MO301_CMD_SLEEP, NULL, 0, &conf, NULL, NULL, ATK_MO301_GET_ACK_TIMEOUT);
    if (ret != ATK_MO301_EOK)
    {
        return ATK_MO301_ERROR;
    }
    
    if (conf != ATK_MO301_CONF_OK)
    {
        return ATK_MO301_ERROR;
    }
    
    return ATK_MO301_EOK;
}

/**
 * @brief       ATK-MO301模块取消命令
 * @param       无
 * @retval      ATK_MO301_EOK  : ATK-MO301模块取消命令成功
 *              ATK_MO301_ERROR: ATK-MO301模块取消命令失败
 */
uint8_t atk_mo301_cancel(void)
{
    uint8_t ret;
    uint8_t conf;
    
    ret = atk_mo301_send_cmd_pack(ATK_MO301_CMD_CANCEL, NULL, 0, &conf, NULL, NULL, ATK_MO301_GET_ACK_TIMEOUT);
    if (ret != ATK_MO301_EOK)
    {
        return ATK_MO301_ERROR;
    }
    
    if (conf != ATK_MO301_CONF_OK)
    {
        return ATK_MO301_ERROR;
    }
    
    return ATK_MO301_EOK;
}

/**
 * @brief       ATK-MO301模块自动录入指纹
 * @note        一键式注册指纹，自动完成采集指纹、生成特征模板、存储模板
 * @param       id     : 待注册指纹ID，范围0~499
 *              times  : 指纹采集次数，范围1~4
 *              timeout: 等待指纹录入超时时间，单位毫秒
 * @retval      ATK_MO301_EOK   : ATK-MO301模块自动录入指纹成功
 *              ATK_MO301_ERROR : ATK-MO301模块自动录入指纹失败
 *              ATK_MO301_EINVAL: 参数无效
 */
uint8_t atk_mo301_autoenroll(uint16_t id, uint8_t times, uint32_t timeout)
{
    uint8_t ret;
    uint8_t conf;
    __packed struct
    {
        uint8_t finger_id[2];
        uint8_t enroll_times[1];
        uint8_t config_arg[2];  /* bit15~bit6保留
                                 * bit5采集第一枚指纹图像后是否需要手指离开：0不需要手指离开，1需要手指离开
                                 * bit4检测新指纹模板是否已存在：0不检测，1检测
                                 * bit3新指纹模板是否为不良指纹模板：0不是不良，1是不良
                                 * bit2录入过程是否需要LED指示：0不需要，1需要
                                 * bit1采集图像预处理：0不预处理，1预处理
                                 * bit0录入成功LED指示：0不指示，1采集图像成功LED闪烁
                                 */
    } cmd_arg = {0};
    __packed struct
    {
        uint8_t arg[2];
    } ack_arg = {0};
    
    if (id > 499)
    {
        return ATK_MO301_EINVAL;
    }
    
    if ((times < 1) || (times > 4))
    {
        return ATK_MO301_EINVAL;
    }
    
    cmd_arg.finger_id[0] = (uint8_t)(id >> 8) & 0xFF;
    cmd_arg.finger_id[1] = (uint8_t)id & 0xFF;
    cmd_arg.enroll_times[0] = times;
    cmd_arg.config_arg[0] = 0;
    cmd_arg.config_arg[1] = 0x0E;   /* 需要手指离开、检测新指纹模板是否存在、不是不良指纹模板、需要指示状态、预处理图像、开启LED指示 */
    
    ret = atk_mo301_send_cmd_pack(ATK_MO301_CMD_AUTOENROLL, (uint8_t *)&cmd_arg, sizeof(cmd_arg), &conf, (uint8_t *)&ack_arg, NULL, timeout);
    if (ret != ATK_MO301_EOK)
    {
        /* 超时/失败时把 RX 缓冲快照出来：缓冲有字节 = 模块回了话但被解析层
           丢弃（帧头撕裂/校验和不过/过程包），缓冲空 = 模块根本没收到或
           没执行命令。一次 dump 就能把"链路问题"与"模块行为"切开。 */
        atk_mo301_uart_rx_dump("AUTOENROLL-fail");
        atk_mo301_cancel();
        return ATK_MO301_ERROR;
    }
    
    if (conf != ATK_MO301_CONF_OK)
    {
        return ATK_MO301_ERROR;
    }
    
    return ATK_MO301_EOK;
}

/**
 * @brief       ATK-MO301模块自动指纹验证
 * @param       id     : 待验证的指纹ID，范围0~499，若为0xFFFF则执行1:N验证
 *              timeout: 等待指纹验证的超时时间，单位毫秒
 *              ack_id : 验证成功的指纹ID
 *              score  : 验证成功的分数
 * @retval      ATK_MO301_EOK   : ATK-MO301模块自动指纹验证成功
 *              ATK_MO301_ERROR : ATK-MO301模块自动指纹验证失败
 *              ATK_MO301_EINVAL: 参数无效
 */
uint8_t atk_mo301_autoidentify(uint16_t id, uint32_t timeout, uint16_t *ack_id, uint16_t *score)
{
    uint8_t ret;
    uint8_t conf;
    __packed struct
    {
        uint8_t security_level[1];
        uint8_t finger_id[2];
        uint8_t config_arg[2];  /* bit15~bit3保留
                                 * bit2验证过程是否需要LED指示状态：0不需要，1需要
                                 * bit1采集图像预处理：0不预处理，1预处理
                                 * bit0录入成功LED指示：0不指示，1采集图像成功LED闪烁
                                 */
    } cmd_arg = {0};
    __packed struct
    {
        uint8_t arg[1];
        uint8_t finger_id[2];
        uint8_t score[2];
    } ack_arg = {0};
    
    cmd_arg.security_level[0] = 0;
    cmd_arg.finger_id[0] = (uint8_t)(id >> 8) & 0xFF;
    cmd_arg.finger_id[1] = (uint8_t)id & 0xFF;
    cmd_arg.config_arg[0] = 0;
    cmd_arg.config_arg[1] = 0x06;   /* 需要指示状态、预处理图像、开启LED指示 */
    
    ret = atk_mo301_send_cmd_pack(ATK_MO301_CMD_AUTOIDENTIFY, (uint8_t *)&cmd_arg, sizeof(cmd_arg), &conf, (uint8_t *)&ack_arg, NULL, timeout);
    if (ret != ATK_MO301_EOK)
    {
        /* 超时和错误必须分开上报：ETIMEOUT（模块没回话）与"模块明确拒绝"
           是两种完全不同的问题。旧代码把超时吞成 ERROR，上层日志永远显示
           "指纹不匹配"，掩盖了真实的通信状况。cancel 仍要发：打断模块的
           过程包输出，让链路回到干净状态。 */
        atk_mo301_uart_rx_dump("AUTOIDENTIFY-fail");
        atk_mo301_cancel();
        return (ret == ATK_MO301_ETIMEOUT) ? ATK_MO301_ETIMEOUT : ATK_MO301_ERROR;
    }
    
    /* 识别失败诊断：把模块的原始确认码与参数区前 5 字节亮出来。
       AUTOIDENTIFY 的应答分过程包与最终包，0x05 的确切语义官方手册
       在线查不到 —— 与其猜，不如把第一手回包打出来：把这段 hex 贴回
       来即可定位是参数被拒、过程包抢占还是结果格式不符。 */
    if ((conf != ATK_MO301_CONF_OK) || (ack_arg.arg[0] != 0x05))
    {
        printf("[MO301] 识别应答异常 conf=0x%02X arg[0..4]=%02X %02X %02X %02X %02X\r\n",
               conf,
               ack_arg.arg[0], ack_arg.arg[1], ack_arg.arg[2],
               ack_arg.arg[3], ack_arg.arg[4]);
        return ATK_MO301_ERROR;
    }
    
    if (ack_id != NULL)
    {
        *ack_id = (uint16_t)(ack_arg.finger_id[0] << 8) | ack_arg.finger_id[1];
    }
    
    if (score != NULL)
    {
        *score = (uint16_t)(ack_arg.score[0] << 8) | ack_arg.score[1];
    }
    
    return ATK_MO301_EOK;
}

/**
 * @brief       ATK-MO301模块删除指纹模板
 * @param       id : 起始删除模板ID，范围0~499
 *              cnt: 删除模板数量，范围1~500
 * @retval      ATK_MO301_EOK   : ATK-MO301模块删除指纹模板成功
 *              ATK_MO301_ERROR : ATK-MO301模块删除指纹模板失败
 *              ATK_MO301_EINVAL: 参数无效
 */
uint8_t atk_mo301_deletechar(uint16_t id, uint16_t cnt)
{
    uint8_t ret;
    uint8_t conf;
    __packed struct
    {
        uint8_t page_id[2];
        uint8_t count[2];
    } cmd_arg = {0};
    
    if ((id > 499) || ((cnt < 1) || (cnt > 500)))
    {
        return ATK_MO301_EINVAL;
    }
    
    cmd_arg.page_id[0] = (uint8_t)(id >> 8) & 0xFF;
    cmd_arg.page_id[1] = (uint8_t)id & 0xFF;
    cmd_arg.count[0] = (uint8_t)(cnt >> 8) & 0xFF;
    cmd_arg.count[1] = (uint8_t)cnt & 0xFF;
    
    ret = atk_mo301_send_cmd_pack(ATK_MO301_CMD_DELETECHAR, (uint8_t *)&cmd_arg, sizeof(cmd_arg), &conf, NULL, NULL, ATK_MO301_GET_ACK_TIMEOUT);
    if (ret != ATK_MO301_EOK)
    {
        return ATK_MO301_ERROR;
    }
    
    if (conf != ATK_MO301_CONF_OK)
    {
        return ATK_MO301_ERROR;
    }
    
    return ATK_MO301_EOK;
}

/**
 * @brief       ATK-MO301模块清空指纹库
 * @param       无
 * @retval      ATK_MO301_EOK  : ATK-MO301模块清空指纹库成功
 *              ATK_MO301_ERROR: ATK-MO301模块清空指纹库失败
 */
uint8_t atk_mo301_empty(void)
{
    uint8_t ret;
    uint8_t conf;
    
    ret = atk_mo301_send_cmd_pack(ATK_MO301_CMD_EMPTY, NULL, 0, &conf, NULL, NULL, ATK_MO301_GET_ACK_TIMEOUT);
    if (ret != ATK_MO301_EOK)
    {
        return ATK_MO301_ERROR;
    }
    
    if (conf != ATK_MO301_CONF_OK)
    {
        return ATK_MO301_ERROR;
    }
    
    return ATK_MO301_EOK;
}

/**
 * @brief       获取ATK-MO301模块指纹库有效模板数量
 * @param       valid_num: 有效模板数量
 * @retval      ATK_MO301_EOK   : 获取有效模板数量成功
 *              ATK_MO301_ERROR : 获取有效模板数量失败
 *              ATK_MO301_EINVAL: 参数无效
 */
uint8_t atk_mo301_get_validnum(uint16_t *valid_num)
{
    uint8_t ret;
    uint8_t conf;
    __packed struct
    {
        uint8_t validn[2];
    } ack_arg = {0};
    
    if (valid_num == NULL)
    {
        return ATK_MO301_EINVAL;
    }
    
    ret = atk_mo301_send_cmd_pack(ATK_MO301_CMD_VALIDTEMPLETENUM, NULL, 0, &conf, (uint8_t *)&ack_arg, NULL, ATK_MO301_GET_ACK_TIMEOUT);
    if (ret != ATK_MO301_EOK)
    {
        return ATK_MO301_ERROR;
    }
    
    if (conf != ATK_MO301_CONF_OK)
    {
        return ATK_MO301_ERROR;
    }
    
    *valid_num = (uint16_t)(ack_arg.validn[0] << 8) | (ack_arg.validn[1]);
    
    return ATK_MO301_EOK;
}

/**
 * @brief       ATK-MO301模块获取指纹图像
 * @param       无
 * @retval      ATK_MO301_EOK  : ATK-MO301模块获取指纹图像成功
 *              ATK_MO301_ERROR: ATK-MO301模块获取指纹图像失败
 */
uint8_t atk_mo301_getimage(void)
{
    uint8_t ret;
    uint8_t conf;
    
    ret = atk_mo301_send_cmd_pack(ATK_MO301_CMD_GETIMAGE, NULL, 0, &conf, NULL, NULL, ATK_MO301_GET_ACK_TIMEOUT);
    if (ret != ATK_MO301_EOK)
    {
        return ATK_MO301_ERROR;
    }
    
    if (conf != ATK_MO301_CONF_OK)
    {
        return ATK_MO301_ERROR;
    }
    
    return ATK_MO301_EOK;
}

/**
 * @brief       ATK-MO301模块注册时获取指纹图像
 * @param       无
 * @retval      ATK_MO301_EOK  : ATK-MO301模块注册时获取指纹图像成功
 *              ATK_MO301_ERROR: ATK-MO301模块注册时获取指纹图像失败
 */
uint8_t atk_mo301_getenrollimage(void)
{
    uint8_t ret;
    uint8_t conf;
    
    ret = atk_mo301_send_cmd_pack(ATK_MO301_CMD_GETENROLLIMAGE, NULL, 0, &conf, NULL, NULL, ATK_MO301_GET_ACK_TIMEOUT);
    if (ret != ATK_MO301_EOK)
    {
        return ATK_MO301_ERROR;
    }
    
    if (conf != ATK_MO301_CONF_OK)
    {
        return ATK_MO301_ERROR;
    }
    
    return ATK_MO301_EOK;
}

/**
 * @brief       ATK-MO301模块生成特征
 * @note        将采集到的原始图像生成指纹特征存入特征缓冲区
 * @param       id: 缓冲区ID，范围1~4
 * @retval      ATK_MO301_EOK   : ATK-MO301模块生成特征成功
 *              ATK_MO301_ERROR : ATK-MO301模块生成特征失败
 *              ATK_MO301_EINVAL: 参数无效
 */
uint8_t atk_mo301_genchar(uint8_t id)
{
    uint8_t ret;
    uint8_t conf;
    __packed struct
    {
        uint8_t buffer_id[1];
    } cmd_arg = {0};
    
    if ((id < 1) || (id > 4))
    {
        return ATK_MO301_EINVAL;
    }
    
    cmd_arg.buffer_id[0] = id;
    
    ret = atk_mo301_send_cmd_pack(ATK_MO301_CMD_GENCHAR, (uint8_t *)&cmd_arg, sizeof(cmd_arg), &conf, NULL, NULL, ATK_MO301_GET_ACK_TIMEOUT);
    if (ret != ATK_MO301_EOK)
    {
        return ATK_MO301_ERROR;
    }
    
    if (conf != ATK_MO301_CONF_OK)
    {
        return ATK_MO301_ERROR;
    }
    
    return ATK_MO301_EOK;
}

/**
 * @brief       ATK-MO301模块合并模板
 * @note        将生成的两个特征模板合并成一个模板，存入特征缓冲区中
 * @param       无
 * @retval      ATK_MO301_EOK  : ATK-MO301模块合并模板成功
 *              ATK_MO301_ERROR: ATK-MO301模块合并模板失败
 */
uint8_t atk_mo301_regmb(void)
{
    uint8_t ret;
    uint8_t conf;
    
    ret = atk_mo301_send_cmd_pack(ATK_MO301_CMD_REGMB, NULL, 0, &conf, NULL, NULL, ATK_MO301_GET_ACK_TIMEOUT);
    if (ret != ATK_MO301_EOK)
    {
        return ATK_MO301_ERROR;
    }
    
    if (conf != ATK_MO301_CONF_OK)
    {
        return ATK_MO301_ERROR;
    }
    
    return ATK_MO301_EOK;
}

/**
 * @brief       ATK-MO301模块存储模板
 * @note        将特征缓冲区中的模板文件保存到指定PageID的Flash中
 * @param       buf_id : 指定特征缓冲区，范围1~4，默认为1
 *              page_id: 指定PageID，范围0~499
 * @retval      ATK_MO301_EOK   : ATK-MO301模块存储模板成功
 *              ATK_MO301_ERROR : ATK-MO301模块存储模板失败
 *              ATK_MO301_EINVAL: 参数无效
 */
uint8_t atk_mo301_stormb(uint8_t buf_id, uint16_t page_id)
{
    uint8_t ret;
    uint8_t conf;
    __packed struct
    {
        uint8_t buffer_id[1];
        uint8_t page_id[2];
    } cmd_arg = {0};
    
    if (((buf_id < 1) || (buf_id > 4)) || (page_id > 499))
    {
        return ATK_MO301_EINVAL;
    }
    
    cmd_arg.buffer_id[0] = buf_id;
    cmd_arg.page_id[0] = (uint8_t)(page_id >> 8) & 0xFF;
    cmd_arg.page_id[1] = (uint8_t)page_id & 0xFF;
    
    ret = atk_mo301_send_cmd_pack(ATK_MO301_CMD_STORMB, (uint8_t *)&cmd_arg, sizeof(cmd_arg), &conf, NULL, NULL, ATK_MO301_GET_ACK_TIMEOUT);
    if (ret != ATK_MO301_EOK)
    {
        return ATK_MO301_ERROR;
    }
    
    if (conf != ATK_MO301_CONF_OK)
    {
        return ATK_MO301_ERROR;
    }
    
    return ATK_MO301_EOK;
}

/**
 * @brief       ATK-MO301模块搜索模板
 * @note        在指纹库中搜索特征缓冲区中的特征模板
 * @param       buf_id    : 指定特征缓冲区，范围1~4，默认为1
 *              start_page: 指纹库搜索起始页码
 *              page_num  : 搜索指纹库页数
 *              ack_id    : 验证成功的指纹ID
 *              score     : 验证成功的分数
 * @retval      ATK_MO301_EOK   : ATK-MO301模块搜索模板成功
 *              ATK_MO301_ERROR : ATK-MO301模块搜索模板失败
 *              ATK_MO301_EINVAL: 参数无效
 */
uint8_t atk_mo301_searchmb(uint8_t buf_id, uint16_t start_page, uint16_t page_num, uint16_t *ack_id, uint16_t *score)
{
    uint8_t ret;
    uint8_t conf;
    __packed struct
    {
        uint8_t buffer_id[1];
        uint8_t start_page[2];
        uint8_t page_num[2];
    } cmd_arg = {0};
    __packed struct
    {
        uint8_t page_num[2];
        uint8_t score[2];
    } ack_arg = {0};
    
    cmd_arg.buffer_id[0] = buf_id;
    cmd_arg.start_page[0] = (uint8_t)(start_page >> 8) & 0xFF;
    cmd_arg.start_page[1] = (uint8_t)start_page & 0xFF;
    cmd_arg.page_num[0] = (uint8_t)(page_num >> 8) & 0xFF;
    cmd_arg.page_num[1] = (uint8_t)page_num & 0xFF;
    
    ret = atk_mo301_send_cmd_pack(ATK_MO301_CMD_SEARCHMB, (uint8_t *)&cmd_arg, sizeof(cmd_arg), &conf, (uint8_t *)&ack_arg, NULL, ATK_MO301_GET_ACK_TIMEOUT);
    if (ret != ATK_MO301_EOK)
    {
        return ATK_MO301_ERROR;
    }
    
    if (conf != ATK_MO301_CONF_OK)
    {
        return ATK_MO301_ERROR;
    }
    
    if (ack_id != NULL)
    {
        *ack_id = (uint16_t)(ack_arg.page_num[0] << 8) | ack_arg.page_num[1];
    }
    
    if (score != NULL)
    {
        *score = (uint16_t)(ack_arg.score[0] << 8) | ack_arg.score[1];
    }
    
    return ATK_MO301_EOK;
}
