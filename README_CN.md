<div align="center">

  <p align="center">
    <a href="https://obsproject.com" target="_blank" rel="noopener noreferrer">
      <img src="assets/obs-logo.png" width="60" height="60" alt="OBS Studio Logo" style="vertical-align: middle;" />
    </a>
    &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;
    <a href="https://www.android.com" target="_blank" rel="noopener noreferrer">
      <img src="assets/android-logo.svg" width="60" height="60" alt="Android Logo" style="vertical-align: middle;" />
    </a>
  </p>

  <h1>OBS for Android</h1>

  <p>
    <b>Android 平台直播推流与本地录制工具</b><br />
    <sub>基于 OBS Studio 33 · 硬件编码 · 多源采集 · 第三方插件 · 手机与平板自适应界面</sub>
  </p>

  <p>
    <a href="https://github.com/Keee7/OBS-for-Android/releases"><img src="https://img.shields.io/github/v/release/Keee7/OBS-for-Android?style=flat-square&color=2563EB&label=Release" alt="Release" /></a>
    <a href="https://github.com/Keee7/OBS-for-Android/actions/workflows/build-apk.yml"><img src="https://img.shields.io/github/actions/workflow/status/Keee7/OBS-for-Android/build-apk.yml?branch=main&style=flat-square&label=Build" alt="Build Status" /></a>
    <img src="https://img.shields.io/badge/Platform-Android%2010%2B-3DDC84?style=flat-square&logo=android&logoColor=white" alt="Platform" />
    <img src="https://img.shields.io/badge/Arch-arm64--v8a-4F46E5?style=flat-square" alt="Architecture" />
    <img src="https://img.shields.io/badge/OBS%20Studio-v33-302E31?style=flat-square&logo=obsstudio&logoColor=white" alt="OBS Baseline" />
    <a href="LICENSE"><img src="https://img.shields.io/badge/License-GPL--2.0--or--later-10B981?style=flat-square" alt="License" /></a>
  </p>

  <p>
    <a href="README.md"><b>English</b></a> &nbsp;•&nbsp;
    <a href="README_CN.md"><b>简体中文</b></a> &nbsp;•&nbsp;
    <a href="https://github.com/Keee7/OBS-for-Android/releases"><b>下载安装包</b></a> &nbsp;•&nbsp;
    <a href="https://keee7.github.io/OBS-for-Android/"><b>使用教程</b></a> &nbsp;•&nbsp;
    <a href="https://keee7.github.io/OBS-for-Android-Plugins/?lang=zh"><b>插件目录</b></a>
  </p>

</div>

---

社区维护的 [OBS Studio](https://github.com/obsproject/obs-studio)（`v33`）Android 移植版本，基于 [cunminF/OBS_for_Android](https://github.com/cunminF/OBS_for_Android) 构建。为 Android 手机与平板带来完整的场景合成、多源采集、本地录制与直播推流体验。

## 核心特色功能

### 推流、录制与画质

| 功能 | 亮点 |
| --- | --- |
| **硬件编码加速** | 开箱即用零拷贝 H.264、HEVC（含 Main10）、AV1、VP9 硬件编码，支持多轨视频推流与动态码率（DBR），不支持时自动回退软件编码（`x264`、`x265`、`AV1`）。 |
| **多协议推流** | 支持 `RTMP(S)`、`SRT`、`RIST`、`WHIP`（WebRTC）与 `HLS` 直播推流。 |
| **灵活本地录制** | 支持 `Hybrid MP4/MOV`、`MKV`、`MP4`、`FLV`、`MPEG-TS`，可直接保存至 `Movies/OBS` 等公共目录，内置回放缓存与录像重封装。 |
| **10-bit HDR** | 在支持的设备上可进行 Rec. 2100 PQ / HLG 合成、10-bit HDR 录制/推流以及 10-bit/HDR Surface 零拷贝硬解。 |

### 采集、音频与媒体

| 功能 | 亮点 |
| --- | --- |
| **屏幕与单应用采集** | 支持全屏或单应用录制（Android 14+）、系统内录音频、自定义帧率与触摸光标显示。 |
| **相机与 USB 采集卡** | 支持内置摄像头（焦段切换、实时变焦与 Android 13+ 10-bit HDR）、USB UVC 摄像头/采集卡（含伴音）以及尼康 Z 系列实时取景。 |
| **浏览器源** | 支持网页挂件与本地 HTML，默认透明背景，支持触控交互与 OBS 混音器音频控制。 |
| **媒体与网络拉流** | 支持本地音视频、文件夹播放列表以及 `HTTP`、`HLS`、`DASH`、`RTSP`、`RTMP`、`SRT`、`RIST` 等网络流。 |
| **NDI® 局域网收发** | 支持通过局域网收发 NDI® 视频流（应用内导入官方 Android `libndi.so` 即可启用）。 |
| **低延迟音频输入** | 适配机身麦克风、有线耳机与 USB 声卡/采集卡音频输入。 |

### Android 体验与自动化

| 功能 | 亮点 |
| --- | --- |
| **手机 / 平板自适应界面** | 平板自动展开完整多栏工作区，手机自动切换横屏紧凑布局，支持分屏与自由小窗。 |
| **快捷与系统级控制** | 支持通知栏快捷操作、全局悬浮球、Android 下拉快捷设置磁贴与桌面图标快捷方式（快捷录制、快捷直播与安全模式）。 |
| **第三方插件扩展** | 支持导入 `.obsplugin` 原生及 Qt 界面插件，内置静态安全校验、版本回滚、启动崩溃自动恢复与安全模式，配套 [插件目录站](https://keee7.github.io/OBS-for-Android-Plugins/?lang=zh)。 |
| **外接显示器投影** | 支持通过 HDMI / DP 向外接显示器或电视输出全屏纯净投影画面。 |
| **远程控制与脚本** | 内置 **obs-websocket** 远程控制、**Lua** 脚本（`工具 → 脚本`）与**自动场景切换器**。 |

## 界面预览

<div align="center">

<p><b>平板模式</b> — 完整多停靠栏工作区</p>

<img src="assets/screenshot-tablet.webp" alt="OBS for Android 平板横屏工作区预览" width="92%" />

<br /><br />

<p><b>手机横屏</b> — 自适应紧凑布局</p>

<img src="assets/screenshot-phone.webp" alt="OBS for Android 手机横屏紧凑界面预览" width="92%" />

</div>

## 运行环境

* **设备要求**：Android 10 及以上（`arm64-v8a` 64 位设备）。
* **补充说明**：浏览器源依赖 Android 系统 WebView；可用的硬件编码格式与 10-bit HDR 支持取决于具体机型。

## 快速上手

1. **安装应用**：前往 [Releases](https://github.com/Keee7/OBS-for-Android/releases) 下载最新 APK 并直接安装（如需自行编译，请参阅 [BUILDING_CN.md](BUILDING_CN.md)）。
2. **添加来源**：点击“来源”面板中的 **+**，按需添加 **屏幕采集**、**内置摄像头**、**USB 摄像头**、**浏览器** 或 **媒体源**。
3. **开始录制或推流**：硬件编码默认已启用。在 **设置** 中选择录像保存目录（如 `Movies/OBS`）或填写推流地址与推流码，点击 **开始录制** 或 **开始直播** 即可。

> 初次上手？查看 [使用教程](https://keee7.github.io/OBS-for-Android/) 获取从安装到进阶的完整图文指南。

## 文档与开源许可

* **使用教程**：[中文教程](https://keee7.github.io/OBS-for-Android/)（[English Guide](https://keee7.github.io/OBS-for-Android/en/)）— 安装配置、来源添加、推流录制与常见问题排查
* **插件目录**：[在线插件目录站](https://keee7.github.io/OBS-for-Android-Plugins/?lang=zh)（[索引仓库](https://github.com/Keee7/OBS-for-Android-Plugins)）— 浏览与下载通过 ABI 校验的 `.obsplugin` 插件、查看移植进度与提交新插件
* **构建指南**：[BUILDING_CN.md](BUILDING_CN.md)（[English](BUILDING.md)）— 从源码编译 APK 说明
* **架构实现**：[IMPLEMENTATION_ANDROID.md](IMPLEMENTATION_ANDROID.md) — 底层技术设计与 Android 适配细节
* **参与贡献**：[CONTRIBUTING.md](CONTRIBUTING.md) — 问题反馈与 PR 规范
* **开源声明**：[NOTICE.md](NOTICE.md) — 第三方依赖许可证与商标声明

本项目遵循 **GPL-2.0-or-later** 许可证（[LICENSE](LICENSE)），为社区维护的独立移植版本，与 OBS Project 无关。
