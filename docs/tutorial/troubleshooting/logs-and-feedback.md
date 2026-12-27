# 日志收集与问题反馈

遇到无法解决的闪退、黑屏或编码异常时，可以通过应用内日志与 `adb logcat` 快速定位问题，也可以用来排查可选插件模块。

## 1. 在应用内查看与导出日志

在主界面控制区点击 `☰` → **帮助(H) → 日志文件**：
* **查看当前日志**：直接浏览本次启动后的详细输出（包含插件加载、采集协商与报错栈）。
* **导出当前日志 / 导出上一次日志**：如果刚发生过闪退重启，重启后选择「导出上一次日志」就能保存闪退前的完整记录。

> [!CAUTION]
> 向 GitHub Issues 或社区群分享日志前，请务必检查并删除其中的**推流码（Stream Key）、个人账号 Token、内网 IP 与隐私路径**。

## 2. 使用 ADB Logcat 排查硬编与底层事件

连接电脑后，可以按 Tag 过滤关键日志：

```sh
# 查 MediaCodec 硬件编码状态
adb logcat -v threadtime -d -s 'OBS-MediaCodec:*'

# 查屏幕采集、USB UVC、浏览器、相机、NDI、插件安装、保活与界面状态
adb logcat -v threadtime -d -s 'OBS-screen:*' 'OBS-usb:*' 'OBS-browser:*' 'ObsCamera:*' 'OBS-ndi:*' 'OBS-PluginInstaller:*' 'OBS-keepalive:*' 'OBS-floating:*' 'OBS-storage:*' 'OBS-display:*'
```

## 3. 通过插件管理器与安全模式排查模块冲突

打开 `☰` → **工具(T) → 插件管理器**，既可以管理已导入的第三方 `.obsplugin` 插件（支持开关、回滚至上一版本与卸载），也可以独立启停 5 个 Android 原生可选采集模块：

![插件管理器中的 Android 原生可选模块](../images/fig17-plugin-manager.webp)

* `android-audio`（AAudio 音频输入）
* `android-camera`（内置摄像头 Camera2）
* `android-capture`（USB UVC 采集卡）
* `android-screen`（屏幕采集 MediaProjection）
* `nikon-source`（Nikon Z 系列相机直连）

* **定位单个模块冲突**：关闭疑似冲突的模块开关、点 **保存** 并重启 OBS 验证。
* **启动即闪退时的快速恢复**：长按桌面 OBS Studio 图标选择 **安全模式**（或在应用内点击 `☰` → **帮助(H) → 以安全模式重启**），即可在暂停第三方插件、脚本与 WebSocket 的状态下打开 OBS 排查（详见 [插件安装与管理](../advanced/plugins.md)）。

## 4. 提交问题时建议附带的信息

请附上**机型、Android 版本、APK 版本号、复现步骤与现象**，并**强烈建议附带脱敏后的 OBS 日志**（详见 [参与贡献](https://github.com/Keee7/OBS-for-Android/blob/main/CONTRIBUTING.md#%E7%AE%80%E4%BD%93%E4%B8%AD%E6%96%87)）。
