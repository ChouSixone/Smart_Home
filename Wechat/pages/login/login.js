// login.js
Page({
  data: {
    username: '',
    password: ''
  },

  onUsernameInput(e) {
    this.setData({
      username: e.detail.value
    });
  },

  onPasswordInput(e) {
    this.setData({
      password: e.detail.value
    });
  },

  onLogin() {
    const { username, password } = this.data;

    if (!username || !password) {
      wx.showToast({
        title: '请输入账号和密码',
        icon: 'none',
        duration: 2000
      });
      return;
    }

    // 从本地存储获取用户信息
    const userInfo = wx.getStorageSync('userInfo');
    const loginUsername = userInfo ? userInfo.username : 'admin';
    const loginPassword = userInfo ? userInfo.password : 'admin';

    if (username === loginUsername && password === loginPassword) {
      // 登录成功，跳转到主页面
      wx.showToast({
        title: '登录成功',
        icon: 'success',
        duration: 1500
      });
      setTimeout(() => {
        wx.switchTab({
          url: '/pages/index/index'
        });
      }, 1500);
    } else {
      // 登录失败，显示错误提示
      wx.showToast({
        title: '账号或密码错误',
        icon: 'none',
        duration: 2000
      });
    }
  }
});