// pages/user/user.js
Page({
  /**
   * 页面的初始数据
   */
  data: {
    currentUser: {
      username: 'admin',
      password: 'admin'
    },
    newUsername: '',
    newPassword: '',
    confirmPassword: ''
  },

  /**
   * 生命周期函数--监听页面加载
   */
  onLoad(options) {
    // 从本地存储获取用户信息
    const userInfo = wx.getStorageSync('userInfo');
    if (userInfo) {
      this.setData({
        currentUser: userInfo
      });
    }
  },

  /**
   * 生命周期函数--监听页面显示
   */
  onShow() {
    // 从本地存储获取用户信息
    const userInfo = wx.getStorageSync('userInfo');
    if (userInfo) {
      this.setData({
        currentUser: userInfo
      });
    }
  },

  // 输入新用户名
  onNewUsernameInput(e) {
    this.setData({
      newUsername: e.detail.value
    });
  },

  // 输入新密码
  onNewPasswordInput(e) {
    this.setData({
      newPassword: e.detail.value
    });
  },

  // 输入确认密码
  onConfirmPasswordInput(e) {
    this.setData({
      confirmPassword: e.detail.value
    });
  },

  // 更新账户信息
  onUpdatePassword() {
    const { newUsername, newPassword, confirmPassword } = this.data;

    // 验证输入
    if (!newUsername && !newPassword) {
      wx.showToast({
        title: '请输入新用户名或密码',
        icon: 'none',
        duration: 2000
      });
      return;
    }

    if (newPassword && newPassword !== confirmPassword) {
      wx.showToast({
        title: '两次输入的密码不一致',
        icon: 'none',
        duration: 2000
      });
      return;
    }

    // 更新用户信息
    const updatedUser = {
      ...this.data.currentUser,
      username: newUsername || this.data.currentUser.username,
      password: newPassword || this.data.currentUser.password
    };

    // 保存到本地存储
    wx.setStorageSync('userInfo', updatedUser);

    // 更新页面数据
    this.setData({
      currentUser: updatedUser,
      newUsername: '',
      newPassword: '',
      confirmPassword: ''
    });

    // 显示成功提示
    wx.showToast({
      title: '更新成功',
      icon: 'success',
      duration: 1500
    });
  },

  // 退出登录
  onLogout() {
    // 清除本地存储的用户信息
    wx.removeStorageSync('userInfo');

    // 跳转到登录页面
    wx.redirectTo({
      url: '/pages/login/login'
    });
  }
})