// ========== 第一部分：常量与工具函数 (逻辑独立，便于管理) ==========
const CONFIG = {
  AUTH_INFO: "version=2022-05-01&res=userid%2F506474&et=1901846141&method=md5&sign=SHZitRx3DrZlnf2ioeAbBQ%3D%3D", //鉴权信息（前面生成的token)
  PRODUCT_ID: "V3WcSM0tYG", //产品id
  DEVICE_NAME: "Smart_Home", //设备名称
  API_BASE_URL: "https://iot-api.heclouds.com", //API基础地址
  DATA_REFRESH_INTERVAL: 5000,  //数据获取周期（建议和单片机上报数据周期一致）
  STATUS_QUERY_LIMIT: 1,  //获取多少条设备信息（建议1条）
  STATUS_QUERY_RANGE_MS: 7 * 24 * 60 * 60 * 1000, // 一周的毫秒数
  FP_ID_MAX: 499, // 指纹编号上限：与固件 MO301 模块容量（0~499）和物模型 fp_target_user 范围一致
  LED_CONFIRM_TIMEOUT_MS: 12000, // LED 等待设备确认的超时：上报周期 5s，给 2 个周期多一点
};

// 指纹云端命令码：与 STM32 固件 task_net.c 的 Acc_FpParse 约定一一对应，不能改
const FP_CMD = {
  ENROLL: 1, // 录入指纹
  DELETE: 2  // 删除指纹
};

/**
 * 值类型转换器
 * 将OneNET API返回的字符串值，根据本地定义的type转换为正确的JavaScript类型。
 * 注意：type 必须和 OneNET 物模型里定义的类型一致：
 *   light 在物模型里是 double，这里必须用 float 才能保留 0.1Lx 小数位，
 *   用 int32 会把 24.5 变成 24。
 */
const valueConverter = (rawValue, type) => {
  switch (type) {
    case 'bool':
      return rawValue === 'true' || rawValue === true;
    case 'int32':
      return parseInt(rawValue, 10) || 0;
    case 'float':
      return parseFloat(rawValue) || 0.0;
    default:
      return rawValue;
  }
};

/**
 * 生成设备状态查询的时间范围
 */
const getStatusQueryTimestamps = () => {
  const now = Date.now();
  return {
    start_time: now - CONFIG.STATUS_QUERY_RANGE_MS,
    end_time: now
  };
};

// ========== 第二部分：Page 定义 (专注于页面逻辑) ==========
Page({
  data: {
    // 设备属性定义与值存储
    // identifier 必须与 STM32 固件（task_net.c 上报 JSON / Net_HandleSet 下发解析）
    // 和 OneNET 物模型三方完全一致，任何一个对不上就是下发无效或读不到数据：
    //   temp / humi             int32  只读  DHT11 温湿度
    //   light                   double 只读  BH1750 光照（0.1Lx 精度）
    //   led                     bool   可写  客厅灯开关（固件 PA5 低电平亮）
    //   door                    bool   只读  门磁状态（固件暂未接传感器，恒 false）
    //   fingerprint_count       int32  只读  已录入指纹数量
    //   unlock_user             int32  只读  最近一次解锁的用户编号
    //   unlock_seq              int32  只读  累计解锁次数（每次成功 +1）
    //   fp_result               int32  只读  最近一次云端指纹命令结果 0=成功 1=失败
    //   fp_cmd                  int32  可写  最近一次云端命令 1=录入 2=删除（回读确认用）
    //   fp_target_user          int32  可写  最近一次云端命令的对象编号（回读确认用）
    deviceData: [
      { identifier: "temp",              value: 0,    type: "int32" },  //当前温度
      { identifier: "humi",              value: 0,    type: "int32" },  //当前湿度
      { identifier: "light",             value: 0,    type: "float" },  //当前光照强度
      { identifier: "led",               value: false, type: "bool" },  //客厅灯
      { identifier: "door",              value: false, type: "bool" },  //大门状态
      { identifier: "fingerprint_count", value: 0,    type: "int32" },  //已录入指纹数量
      { identifier: "unlock_user",       value: 0,    type: "int32" },  //解锁用户编号
      { identifier: "unlock_seq",        value: 0,    type: "int32" },  //累计解锁次数
      { identifier: "fp_result",         value: -1,   type: "int32" },  //最近指纹命令结果
      { identifier: "fp_cmd",            value: 0,    type: "int32" },  //最近指纹命令码
      { identifier: "fp_target_user",    value: -1,   type: "int32" },  //最近命令对象编号
    ],
    // 视图层绑定映射
    deviceValueMap: {},
    // 设备状态历史
    deviceStatusLog: [],
    // 指纹命令执行结果展示。
    // 固件 g_fp_result 初始值就是 0（=成功），设备侧分不清"从没执行过"和"执行成功"，
    // 所以结果解读放在小程序侧：只有本地下发过命令（fpPending）之后收到的
    // fp_result 才算数，开机时固件上报的初始 0 不会误显示成"上次命令成功"。
    fpStatus: '',      // 展示文本，空串表示没有可展示的结果
    fpStatusOk: false, // true=成功(绿) false=失败(红)
    // LED 等待设备确认：true 期间开关隐藏、显示加载圈、禁止重复操作
    ledPending: false,
    // 大门状态（本地推断）：系统没接门磁，固件 door 属性恒为 false；
    // LED_FINGER（识别成功亮 2 秒）就是"门开过"的物理信号——解锁次数
    // 每次 +1 都对应一次开门。轮询发现 unlock_seq 变化即视为门刚开启，
    // 2.5 秒后回落"已关闭"（略大于固件的 2 秒常亮，保证覆盖整个窗口）。
    doorOpen: false,
    doorSeq: 0, // 上次轮询记录的 unlock_seq，用于检测变化
    // 门禁面板状态
    fpTargetInput: '', // 编号输入框内容
    fpCmdText: '',     // 最近命令描述（来自平台回读的 fp_cmd）
    fpTargetLast: -1,  // 最近命令对象编号
  },

  dataRefreshTimer: null,

  onLoad(options) {
    this.fetchAllDeviceInfo();
    this.startDataRefreshTimer();     // 页面加载时，开始轮询
  },

  onUnload() {
    this.clearDataRefreshTimer();   // 页面卸载时，清理定时器
  },

  /**
   * 启动数据刷新定时器
   */
  startDataRefreshTimer() {
    // 先清除可能已存在的定时器，避免重复
    this.clearDataRefreshTimer();
    // 启动新的定时器
    this.dataRefreshTimer = setInterval(() => {
      this.fetchAllDeviceInfo();
    }, CONFIG.DATA_REFRESH_INTERVAL);
  },

  /**
   * 清除数据刷新定时器
   */
  clearDataRefreshTimer() {
    if (this.dataRefreshTimer) {
      clearInterval(this.dataRefreshTimer);
      this.dataRefreshTimer = null;
    }
  },

  /**
   * 获取所有设备信息（属性 + 状态）
   */
  fetchAllDeviceInfo() {
    this.fetchDeviceProperties();
    this.fetchDeviceStatus();
  },

  /**
   * 获取设备最新属性
   */
  async fetchDeviceProperties() {
    const url = `${CONFIG.API_BASE_URL}/thingmodel/query-device-property?product_id=${CONFIG.PRODUCT_ID}&device_name=${CONFIG.DEVICE_NAME}`;

    try {
      const res = await this.wxRequest({ url, method: 'GET' });

      if (res.data.code === 0 && res.data.data) {
        this.updateLocalDeviceData(res.data.data);
      }
      // 轮询场景下失败不打扰用户（会连刷 Toast），只在控制台记录
      else {
        console.warn('属性查询返回异常：', res.data.msg);
      }
    } catch (error) {
      console.error("设备属性请求失败：", error);
    }
  },

  /**
   * 根据服务器响应，更新本地 data
   */
  updateLocalDeviceData(remoteDataArray) {
    const deviceDataUpdates = {};
    const valueMapUpdates = {};

    remoteDataArray.forEach(remoteItem => {
      const localIndex = this.data.deviceData.findIndex(localItem => localItem.identifier === remoteItem.identifier);

      if (localIndex !== -1) {
        const targetType = this.data.deviceData[localIndex].type;
        const processedValue = valueConverter(remoteItem.value, targetType);

        deviceDataUpdates[`deviceData[${localIndex}].value`] = processedValue;
        valueMapUpdates[`deviceValueMap.${remoteItem.identifier}`] = processedValue;
      } else {
        console.warn(`收到未定义的设备属性：${remoteItem.identifier}，已忽略。`);
      }
    });

    if (Object.keys(deviceDataUpdates).length > 0) this.setData(deviceDataUpdates);
    if (Object.keys(valueMapUpdates).length > 0) this.setData(valueMapUpdates);

    // 大门状态推断：unlock_seq 变化 = 发生了一次指纹开锁 = LED_FINGER 亮起 = 门开过。
    // 显示"开启"2.5 秒后自动回落（与板上灯 2 秒常亮同步）。
    const seqVal = valueMapUpdates['deviceValueMap.unlock_seq'];
    if (seqVal !== undefined && seqVal !== this.data.doorSeq) {
      const isFirstRead = this.data.doorSeq === 0; // 首次轮询只记基线，不当成开门
      this.setData({ doorSeq: seqVal });
      if (!isFirstRead) {
        this.setData({ doorOpen: true });
        if (this.doorTimer) clearTimeout(this.doorTimer);
        this.doorTimer = setTimeout(() => {
          this.setData({ doorOpen: false });
        }, 2500); // 略大于固件 2 秒常亮，保证覆盖整个开门窗口
      }
    }

    // LED 确认流：等待期间轮询到 led 达到目标值 -> 确认成功，清 pending
    const ledVal = valueMapUpdates['deviceValueMap.led'];
    if (this.data.ledPending && this.ledTarget !== undefined && ledVal === this.ledTarget) {
      this.ledTarget = undefined;
      if (this.ledConfirmTimer) { clearTimeout(this.ledConfirmTimer); this.ledConfirmTimer = null; }
      this.setData({ ledPending: false });
      this.showToast('设置成功', 'success');
    }

    // 平台回读的最近命令 -> 门禁面板"最近命令"展示
    if (valueMapUpdates['deviceValueMap.fp_cmd'] !== undefined) {
      const cmd = valueMapUpdates['deviceValueMap.fp_cmd'];
      const target = valueMapUpdates['deviceValueMap.fp_target_user'];
      if (cmd === FP_CMD.ENROLL || cmd === FP_CMD.DELETE) {
        this.setData({
          fpCmdText: cmd === FP_CMD.ENROLL ? '指纹录入' : '指纹删除',
          fpTargetLast: target !== undefined ? target : -1
        });
      }
    }

    // 本地有待确认的指纹命令，且这轮收到了 fp_result -> 解读并展示
    const fpResult = valueMapUpdates['deviceValueMap.fp_result'];
    if (this.fpPending !== undefined && fpResult !== undefined) {
      this.handleFpResult(fpResult);
    }
  },

  /**
   * 解读指纹命令执行结果（只在本地下发过命令后才调用）
   * @param {number} fpResult - 固件上报的 fp_result：0=成功 1=失败
   */
  handleFpResult(fpResult) {
    if (fpResult === 0) {
      this.setData({ fpStatus: '执行成功', fpStatusOk: true });
    } else if (fpResult === 1) {
      this.setData({ fpStatus: '执行失败', fpStatusOk: false });
    }
    // 结果只提示一次，之后的新命令会重新走 pending 流程
    this.fpPending = undefined;
  },

  /**
   * 获取设备在线状态
   */
  async fetchDeviceStatus() {
    const { start_time, end_time } = getStatusQueryTimestamps();
    const url = `${CONFIG.API_BASE_URL}/device/status-history?product_id=${CONFIG.PRODUCT_ID}&device_name=${CONFIG.DEVICE_NAME}&start_time=${start_time}&end_time=${end_time}&limit=${CONFIG.STATUS_QUERY_LIMIT}`;

    try {
      const res = await this.wxRequest({ url, method: 'GET' });
      this.setData({ deviceStatusLog: res.data });
    } catch (error) {
      console.error("设备状态请求失败：", error);
    }
  },

  /**
   * 通用属性设置（客厅灯开关用）
   *
   * 为什么不做"乐观更新"（点完立刻改本地值）：
   *   下发成功只代表平台受理了命令，设备真正执行并上报还要经过
   *   固件收到 set -> 执行 -> 下一轮上报 这个链路。乐观更新后 5 秒
   *   轮询拿到的仍是设备侧旧值，界面就会"回弹"，直到新值上报才稳住。
   *
   * 正确做法（本函数实现的确认流）：
   *   1. 下发受理成功 -> ledPending=true：开关隐藏、显示加载圈、禁止操作
   *   2. 轮询确认：updateLocalDeviceData 里发现 led 与目标值一致 -> 清 pending
   *   3. 超时兜底：LED_CONFIRM_TIMEOUT_MS 内一直没等到 -> 清 pending + 提示失败，
   *      界面回到当前真实状态（设备侧旧值），用户可重试
   */
  async onenet_set_device_property(event) {
    // 等待确认期间整个控件被加载圈替代（wx:if），这里只防意外重入
    if (this.data.ledPending) return;

    const param_name = event.currentTarget.dataset.param;
    const new_value = event.detail.value;

    const requestData = {
      product_id: CONFIG.PRODUCT_ID,
      device_name: CONFIG.DEVICE_NAME,
      params: { [param_name]: new_value }
    };

    try {
      const res = await this.wxRequest({
        url: `${CONFIG.API_BASE_URL}/thingmodel/set-device-property`,
        method: 'POST',
        data: requestData
      });

      if (res.data && res.data.code === 0) {
        // 受理成功：进入等待确认状态（开关隐藏，加载圈转起来）
        this.ledTarget = new_value;
        this.setData({ ledPending: true });
        this.ledConfirmTimer = setTimeout(() => {
          // 超时：设备没确认（离线/掉线/执行失败），回到真实状态
          this.setData({ ledPending: false });
          this.showToast('设备未响应，请检查设备在线状态', 'none');
        }, CONFIG.LED_CONFIRM_TIMEOUT_MS);
      } else {
        // 平台直接拒绝：开关留在原位（switch 受 checked 绑定，change 已被忽略）
        wx.showToast({ title: res.data.msg || '设置失败', icon: 'none', duration: 2000 });
      }
    } catch (error) {
      console.error('属性设置请求失败：', error);
      wx.showToast({ title: '网络错误，设置失败', icon: 'none', duration: 2000 });
    }
  },

  // ========== 门禁管理（云端命令下发） ==========
  // 固件侧约定：一次 set 必须同时携带 fp_cmd（1=录入 2=删除）和
  // fp_target_user（0~499），task_net.c 的 Acc_FpParse 在同一条 JSON 里
  // 解析这两个字段。命令是异步执行的：设备收到后由 task_access 去驱动
  // 指纹模块，执行结果写进 fp_result，在下一轮上报里能看到。

  /** 编号输入框 */
  onFpTargetInput(e) {
    this.setData({ fpTargetInput: e.detail.value });
  },

  /**
   * 校验输入框里的编号并下发命令（录入/删除共用）
   * @param {number} cmd - FP_CMD.ENROLL 或 FP_CMD.DELETE
   */
  fpCommandWithInput(cmd) {
    const idStr = (this.data.fpTargetInput || '').trim();
    const actionName = cmd === FP_CMD.ENROLL ? '录入' : '删除';

    // 必须是纯数字且在 0~499：固件收到超范围编号会拒绝执行
    if (!/^\d+$/.test(idStr)) {
      this.showToast('请先输入编号（整数）', 'none');
      return;
    }
    const id = parseInt(idStr, 10);
    if (id > CONFIG.FP_ID_MAX) {
      this.showToast(`编号不能超过 ${CONFIG.FP_ID_MAX}`, 'none');
      return;
    }

    wx.showModal({
      title: `确认指纹${actionName}`,
      content: `对编号 #${id} 执行${actionName}？`,
      success: (res) => {
        if (res.confirm) this.sendFpCommand(cmd, id);
      }
    });
  },

  /** 指纹录入按钮 */
  onFpEnroll() {
    this.fpCommandWithInput(FP_CMD.ENROLL);
  },

  /** 指纹删除按钮 */
  onFpDelete() {
    this.fpCommandWithInput(FP_CMD.DELETE);
  },

  /**
   * 向 OneNET 下发指纹命令（fp_cmd + fp_target_user 一次带齐）
   * @param {number} cmd - 命令码 1=录入 2=删除
   * @param {number} id  - 指纹编号 0~499
   */
  async sendFpCommand(cmd, id) {
    const actionName = cmd === FP_CMD.ENROLL ? '录入' : '删除';

    wx.showLoading({ title: '下发中...', mask: true });

    try {
      const res = await this.wxRequest({
        url: `${CONFIG.API_BASE_URL}/thingmodel/set-device-property`,
        method: 'POST',
        data: {
          product_id: CONFIG.PRODUCT_ID,
          device_name: CONFIG.DEVICE_NAME,
          params: { fp_cmd: cmd, fp_target_user: id }
        }
      });

      wx.hideLoading();
      if (res.data && res.data.code === 0) {
        // 命令受理成功 ≠ 执行完成：录入要等用户按指纹（30 秒超时），
        // 结果通过 fp_result 在几秒后的轮询里体现。记录 pending 后，
        // 轮询到 fp_result 才会解读展示（见 handleFpResult）。
        this.fpPending = cmd;
        this.setData({ fpTargetInput: '' });
        wx.showModal({
          title: '命令已下发',
          content: cmd === FP_CMD.ENROLL
            ? `正在录入 #${id}，请到设备上按压指纹（30 秒内按两次）。`
            : `正在删除 #${id}。`,
          showCancel: false,
          confirmText: '知道了'
        });
      } else {
        wx.showToast({ title: res.data.msg || '下发失败', icon: 'none', duration: 2000 });
      }
    } catch (error) {
      console.error('指纹命令下发失败：', error);
      wx.hideLoading();
      wx.showToast({ title: '网络错误，下发失败', icon: 'none', duration: 2000 });
    }
  },

  /**
   * 设置成功后，立即更新本地数据
   */
  updatePropertyImmediately(identifier, newValue) {
    const localIndex = this.data.deviceData.findIndex(item => item.identifier === identifier);
    if (localIndex !== -1) {
      this.setData({
        [`deviceData[${localIndex}].value`]: newValue,
        [`deviceValueMap.${identifier}`]: newValue
      });
    }
  },

  // ========== 第三部分：基础工具方法 (提升复用性) ==========
  /**
   * 封装的 wx.request 方法，返回 Promise
   */
  wxRequest(options) {
    return new Promise((resolve, reject) => {
      wx.request({
        ...options,
        header: {
          'Authorization': CONFIG.AUTH_INFO,
          'content-type': 'application/json',
          ...options.header, // 允许覆盖默认header
        },
        success: (res) => resolve(res),
        fail: (err) => reject(err)
      });
    });
  },

  /**
   * 显示Toast提示的快捷方法
   */
  showToast(title, icon = 'none', mask = false) {
    wx.showToast({ title, icon, duration: icon === 'success' ? 1500 : 2000, mask });
  },
});
