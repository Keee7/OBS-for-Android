---
layout: home

hero:
  name: "OBS for Android"
  text: "手机与平板上的专业导播台"
  tagline: "基于 OBS Studio 33 · 硬件编码 · 多源采集 · 第三方插件 · 手机与平板自适应界面"
  image:
    src: /obs-logo.png
    alt: OBS for Android Logo
  actions:
    - theme: brand
      text: 快速入门
      link: /quick-start/download-and-install
    - theme: alt
      text: 第一次直播
      link: /quick-start/first-stream
    - theme: alt
      text: 插件目录
      link: https://keee7.github.io/OBS-for-Android-Plugins/?lang=zh
    - theme: alt
      text: 更新日志
      link: /project/changelog

features:
  - icon: ⚡
    title: 硬件编码与 10-bit HDR
    details: 零拷贝 H.264 / HEVC（含 Main10）/ AV1 / VP9 硬编，支持多轨视频、动态码率（DBR）、Rec. 2100 PQ/HLG 合成与 10-bit/HDR 硬解。
    link: /advanced/hardware-encoding
    linkText: 了解硬件编码
  - icon: 📡
    title: 多协议推流与本地录制
    details: 支持 RTMP(S) / SRT / RIST / WHIP / HLS 推流，以及 Hybrid MP4/MOV、MKV 等全容器 SAF 直写、回放缓存与无损重封装。
    link: /streaming-and-recording/rtmp-and-srt
    linkText: 查看推流与录制
  - icon: 🎥
    title: 多源采集与媒体输入
    details: 支持屏幕与单应用采集（含系统内录与触摸光标）、内置相机（焦段/变焦/10-bit HDR）、USB UVC 采集卡、尼康 Z、浏览器源与播放列表。
    link: /scenes-and-sources/camera-and-screen
    linkText: 查看采集指南
  - icon: 🎛️
    title: 自适应布局与系统快捷控制
    details: 平板展开完整多停靠栏、手机切换横屏紧凑布局，支持分屏/小窗、通知栏操作、悬浮球、快捷设置磁贴与桌面快捷方式。
    link: /quick-start/interface-overview
    linkText: 查看界面导览
  - icon: 🧩
    title: 第三方插件与安全模式
    details: 支持导入 .obsplugin 原生与 Qt 界面插件，配套官方插件目录站与自动 ABI 验包，内置静态校验、版本回滚与启动崩溃自动恢复。
    link: /advanced/plugins
    linkText: 查看插件指南
  - icon: 🌈
    title: 外接投影、NDI® 与自动化
    details: 支持通过 HDMI / DP 输出全屏纯净投影画面，内置 NDI® 局域网收发、obs-websocket 远程控制、Lua 脚本与自动场景切换器。
    link: /advanced/ndi-and-recipes
    linkText: 查看高级用法
---
