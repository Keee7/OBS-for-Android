# 更新日志

以下记录整理自本仓库主要发布节点与工程提交历史（完整提交记录见 [GitHub Commits](https://github.com/Keee7/OBS-for-Android/commits/main) 与 [Releases](https://github.com/Keee7/OBS-for-Android/releases)）。

## v0.5.0（当前版本）

* **第三方原生插件生态与独立 Plugin SDK**：正式支持安装 `.obsplugin` 第三方插件（含 `pure-c` 核心插件与 `qt-ui` 界面插件），新增插件管理器应用内 **浏览**（在线插件目录）与 **更新** 页面、HTTPS 强制 SHA-256 校验下载、本地导入与文件直开、版本回滚、保留禁用状态、启动崩溃自动恢复（LKG 回滚与安全模式降级），并在手机紧凑模式下自动收纳插件停靠面板至右侧标签页；GitHub Release 同步随包提供 `OBS-Android-plugin-sdk-arm64-v8a.tar.gz`。
* **内置相机 10-bit HDR 采集与 SDR 亮度适配**：Camera2 采集新增 Android 13+ 10-bit HDR 管线，并支持在 HDR 画布下对 SDR 画面进行亮度适配。
* **Android 快捷设置磁贴与桌面快捷方式**：新增下拉控制中心快捷设置磁贴（录制、推流、保存回放、悬浮控制）以及桌面长按图标快捷方式（开始录制、开始推流、以安全模式启动）。
* **UVC 全格式零拷贝与独立 VSync 节拍呈现**：将全格式 UVC 采集统一至单 `AHardwareBuffer` 零拷贝管线，并将预览呈现解耦至 `AChoreographer` 独立 VSync 线程，新增动态刷新率自适应追踪与外接显示/媒体渲染合批优化，同步修复高帧率及多滤镜场景下的闪退、黑屏、退出卡死与色彩格式兼容问题。
* **Qt 6.12.1 升级、触控交互与 21 语言本地化**：底层界面框架升级至 Qt 6.12.1（兼容 6.12.x 插件 ABI）；标签栏支持单指滑动与长按拖拽排序，修复转屏弹窗尺寸/焦点丢失、返回键关闭非模态窗口、手机端插件对话框裁切及文件选择器浏览内置/插件资源受限问题；补全全部内置插件、NDI 设置、插件目录及系统快捷项的 21 种语言本地化，并新增第三方插件使用指南。

## v0.4.1

* **消除录制/推流 30 秒周期性卡顿**：在 Android 平台禁用 `libobs` 遗留的 Linux 桌面 `xdg-screensaver` 防休眠子进程（由 `ObsForegroundService` 与 `FLAG_KEEP_SCREEN_ON` 原生负责防休眠），彻底消除录制/直播期间每 30 秒触发的 46–68 ms 帧间隔尖峰。
* **UVC 采集与 GLES 渲染性能大幅优化**：新增 `libobs` 引用计数零拷贝异步帧交接与 UVC 共享帧池（消除每帧整帧内存拷贝，1080p60 YUYV 采集提交耗时降至 ~0.07 ms）、Packed 4:2:2（`YUYV`/`UYVY`/`YVYU`）原始字节直传 GPU、3 槽 PBO 轮换上传、ARM64 NEON BGRA 通道换序、`texelFetch` 精确整数亮度采样、按协商吞吐量动态分配 USB 接收队列（2–16 MiB）以及 0.5 ms 选帧迟滞保护；1080p60 YUYV 渲染帧均值从 8.5 ms 降至约 3.4 ms。
* **HDR / SDR 编码与 CQ 体积修复**：要求 10-bit YUV 编码 Surface 使用标准 Android P010 视觉格式（`0x36`），修复小米玄戒（XRING）/ Mali 等私有格式（`0x104`）设备上 HLG 录制失败与 PQ 绿屏竖条纹问题（自动安全回退 ByteBuffer P010，高通 Adreno 保持零拷贝）；修复从 HDR 切回 8-bit SDR 后沿用 HEVC Main10 导致输出失败的问题；将 CQ 质量档位映射对齐上游桌面端 OBS（`Small=50% / HQ=70%`），修复 HQ 模式下触发 QP=0 无损导致录像体积暴涨的问题。
* **预览恢复、多视图与渲染线程去阻塞**：修复息屏恢复或升级后预览画面偶发无法启动的问题，并同步修复多视图（Multiview）浮窗被主界面停靠区遮挡的 Z 序问题；延迟 FreeType2 全量系统字体扫描，消除首次选中源时阻塞图形线程 ~176 ms 的卡顿。

## v0.4.0

* **GPU 零拷贝渲染与高帧率编码管线重构**：新增无锁 EGLSync fence 交接、OES→2D 融合渲染、零拷贝 RGB 画布环与空闲帧跳过、同编码器 mix 画布共享、后台预览暂停、高帧率预览节拍调度与过期重复帧丢弃，并优化多视图（Multiview）主画布复用与面板缓存，显著降低高负载渲染错帧与 CPU 占用。
* **10-bit / HDR 编解码全链路完善**：MediaCodec 硬件编码新增 HDR/SDR Surface 直出 HEVC Main10，补齐 `x265` 8-bit/10-bit 入口校验与 HDR10 PQ 静态元数据，保持 RTMP/FLV `colorInfo` 读取兼容；媒体源与播放列表源新增 10-bit / HDR（Limited Range）MediaCodec Surface 零拷贝硬解（Full Range 等不兼容流自动回退 ByteBuffer），并修复 `GS_CS_SRGB_16F` 异步视频帧缓冲 sRGB 转换与 HLG 封装元数据。
* **多轨视频推流（Multitrack Video）与动态码率**：MediaCodec 编码器全面支持多轨视频编码与动态码率（DBR），通过 Vulkan 补齐 GPU `vendor_id`/`device_id` 上报，新增可选的桌面硬件兼容模式；简单输出新增录制码控模式协商与当前模式回显，自动配置向导改为探测真实 MediaCodec 能力并安全回退，过载丢帧后自动将关键帧重新对齐至公共时间线。
* **媒体播放列表与 UVC Surface 硬解**：抽离共享 MediaCodec Surface 解码辅助模块，为媒体播放列表源复用 Surface 零拷贝硬解，并为 UVC 外接采集卡新增 H.264 / HEVC Surface 硬解支持（当前标记为实验性）。
* **触控交互、浮窗与 UI 响应优化**：新增预览区双指缩放/平移、可重排列表拖拽保选与触控滚动、文本框中文上下文菜单，修复滚动条长按误触、`TouchCancel` 误点击、`AbsoluteSlider` 拖拽中断与浮窗 Z 序焦点抢占；重构设置页延迟加载与对话框实例复用，大幅缩短打开与重开耗时，优化弹窗自适应贴合与主题保存性能。
* **AAudio 音频与生命周期加固**：简化 AAudio 属性页并加固设备路由、旧版设备身份迁移与瞬态重路由快速恢复；修复 Camera2 快速切场景会话泄漏、启动时自动清理历史版本残留的 `bundled-plugins` 目录（避免升级累计占用存储），同步完善 21 种语言本地化与构建目录隔离检查。

## v0.3.1

* **通知栏快捷操作与全局悬浮快捷控制**：新增前台服务通知栏快捷操作按钮与 `SYSTEM_ALERT_WINDOW` 悬浮球/展开胶囊（支持直播、录制、暂停/继续、保存回放、快速进入设置与主界面），录屏时默认保留悬浮窗（自动降透明贴边，可在设置中勾选“录屏时自动隐藏悬浮窗”）；加固后台保活看门狗与后台无模态弹窗告警。
* **屏幕采集原生 `AImageReader` GPU 重构与内录加固**：屏幕采集重构为原生读取 `AHardwareBuffer` 并在持续失败时自动回退 CPU，简化属性页并明确投影 Surface 释放责任；修复采集面变更/旋转时中断系统内录的问题、卸载前排空系统内录回调，并修复授权失败或代理页面异常关闭时卡住重试的状态机漏洞。
* **Android 浏览器源重构与功能对齐**：重构浏览器源为插件直连 JNI 并统一 RGBA 取帧；对齐官方浏览器源默认网址与 CSS，新增场景生命周期控制、自定义取帧率及 OBS 浏览器源六档页面权限。
* **Camera2、NDI 与插件共享 JNI 架构**：抽离 `android-common/plugin-jni.hpp` 供插件复用；Camera2 统一至 Java 宿主并简化默认 1080p/30fps 配置与回退时的档位保留，NDI 与屏幕采集插件改为直连对应 Java 宿主；修复 `android-ndi` 启动失败引用释放竞态与相机/屏幕采集线程安全问题。
* **WHIP 推流与界面安全区加固**：为 Android WHIP 推流新增 RTP 发包平滑与关键帧头注入，加固停止竞态、异常 SDP 解析与时间戳溢出防护；主窗口启用 `ExpandedClientAreaHint` 并排除系统手势区，修复超大对话框嵌套布局包裹与 `obs-websocket` 对话框贴合问题。
* **渲染、稳定性与 Qt 6.12 Android QPA 修复**：补齐 GLES 3D 纹理着色器（`sampler3D`/`obs_load_3d`）与 PNG LUT 的 BGRA 通道交换，修复 `obs_reset_video` 图形泄漏、PBO 解除映射、失效 `EGLSurface` 回退及 `content://` SAF 重封装；修复额外/自定义 Dock 拖拽崩溃、投影仪触控长按菜单、外接投影 JNI 回调竞态、安全模式重启（`--safe-mode`）以及 Qt 6.12 软键盘/拖拽回调与 `eglSurface()` 的 `AndroidDeadlockProtector` 撞锁闪退。
* **CI 与本地构建脚本增强**：发版工作流前置校验签名 Secrets 并支持手动发版 `release_tag`，打包脚本补齐 `--native-dir` 权威产物核验，并同步本地 Windows/WSL 构建脚本参数。

## v0.3.0

* **升级至 OBS Studio 33.0.3**：同步上游 `33.0.3` 稳定基线。
* **Android 进程内全格式封装、重封装与多协议推流**：实现进程内 FFmpeg 封装器（`android-inproc-mux`），支持 `SRT`、`RIST`、`WHIP`（WebRTC，原生 `obs-webrtc`）与 `HLS` 直播推流，恢复 `MKV` / `FLV` / `MP4` / `MOV` / `MPEG-TS` / 自定义 FFmpeg 录制、回放缓存以及适配 Android SAF 的**录像重封装（Remux）**。
* **内置 Camera2 GPU 零拷贝与 60+ fps 高速采集**：新增 **GPU 零拷贝直通**（支持不兼容场景自动回退 CPU）与 Java 高速会话桥接（画布 ≥ 60 fps 时自动匹配高速档位）；新增光学焦段标签（超广角/广角/中焦/长焦）、无中断**实时变焦倍率**调节、自动分辨率/帧率实时回显与事件驱动动态重协商。
* **obs-websocket、Lua 脚本与 FDK-AAC**：内置 **obs-websocket** 远程控制、**LuaJIT / `obslua`** 脚本引擎与 Android **自动场景切换器**，新增 **FDK-AAC** 音频编码器并补齐明文 HTTP 清单配置与 APK `DT_NEEDED` 依赖校验。
* **外接 HDMI/DP 投影输出**：支持通过 Android `Presentation` 将全屏投影直接输出至外接 HDMI/DP 显示器并记忆显示器身份，同时支持窗口投影与悬浮统计窗口在主界面激活时保持置顶并自由拖拽。
* **媒体播放列表源**：新增 **媒体播放列表（Media Playlist）** 来源，支持 SAF 目录自动展开、随机播放、三种可见性播放策略与默认 MediaCodec 硬件解码。
* **UVC H.264 / HEVC 硬解与 MJPEG 平面 YUV 优化**：为 UVC 采集插件新增 Android MediaCodec H.264/HEVC 硬件解码器，将 MJPEG 解码优化为直出平面 YUV（兼顾 BGRA 回退）并纳入色度判断避免深蓝画面误判黑帧。
* **屏幕采集与界面交互增强**：屏幕采集新增实时协商帧率显示与「显示触摸光标」（支持 ADB/Shizuku 授予 `WRITE_SECURE_SETTINGS` 后自动开关及一键跳转开发者选项）；降低空闲轮询功耗、加固采集恢复，支持可编辑列表触控滚动、独立悬浮统计窗口、对话框首显自适应贴合、浏览器音频 JNI 直推与采样率保留，并默认开箱选中硬件视频编码器。

## v0.2.11

* **屏幕采集增强**：新增自定义 VirtualDisplay 分辨率、动态铺满缩放与自定义帧率（预设按降序排列）；重构录屏音频为 JNI 直推并加固旋转尺寸与边界处理。
* **冷启动、主题与停靠窗口优化**：优化冷启动速度，修复启动闪屏与偶发黑屏；Android 启动页及状态栏/导航栏随 OBS 主题同步，修复切换主题后控制栏汉堡图标颜色不更新的问题；支持手机与平板自由拖动合并任意数量停靠窗口为标签页，并修复切后台/划掉应用后停靠窗口与主界面开关未保存的问题。
* **触控与浏览器优化**：Android 浏览器源新增双指缩放手势；放大预览变换手柄与转场按钮的触控热区。
* **NDI、音频与文件 URI 加固**：修复 NDI `NsdManager` 额外 IP 发现问题，加固 NDI 解析、AAudio 回调与前台服务同步，并修复 `content://` 路径百分号编码丢失问题。
* **MediaCodec 硬件编码器 CQ 探测**：按当前输出分辨率与编码器配置探测实际硬件组件是否支持 `BITRATE_MODE_CQ` 及有效质量范围，不支持时在设置页置灰提示并在启动时给出明确报错，同时补齐 `getComplexityRange()` / `getQualityRange()` 判空。
* **构建与打包维护**：抽离共享的 Android APK 打包脚本，优化 Windows 本地 NDK/ccache 构建布局，并加固签名与校验脚本。

## v0.2.10

* **MediaCodec 硬件编码兼容与诊断**：为能力声明存在偏差的硬件编码器新增实际 `configure()` 探测回退，补齐编码器能力日志，并区分码控、质量、分辨率/帧率、码率等具体报错原因。
* **MediaCodec 硬解与渲染修复**：修复 Android EGLImage 导入、fence 同步与纹理/FBO 销毁残留；为媒体源新增 MediaCodec Surface 零拷贝开关（支持切换非 Surface 硬解）与分阶段诊断日志。
* **NDI®|HX 硬解与运行库加固**：新增 NDI®|HX MediaCodec 硬件解码，修复额外 IP 的输入法问题，并将 NDI 运行库加载限制在应用私有目录。
* **浏览器、录屏与默认推流**：浏览器交互新增返回/刷新按钮与触控手势；修复横屏录屏尺寸与授权异常处理；默认推流服务改为“自定义”。
* **工作室模式上下布局**：在工作室模式转场栏 `⋮` 菜单新增「开启纵向布局」切换（与通用设置同步），平板/大屏横屏时可切换为类似手机的上下堆叠布局以增大 16:9 画面占比，并修复切回左右布局时的 Qt 焦点崩溃。
* **架构与构建维护**：模块化拆分 Android 前端与 Java 宿主类，统一 JNI 上下文与清单版本号来源，CI 工具链升级至 JDK 21。

## v0.2.9

* **UVC 低延迟平滑缓冲**：新增按时间预算控制的异步缓冲与自动追帧，并升级批量帧时间戳平滑，提升采集稳定性并加快卡顿恢复。
* **UVC 级联控制与 USB 安全弹出**：将 UVC 参数拆分为格式 → 分辨率 → 帧率级联选择，统一 `libuvc` 与原生后端锁帧行为，自动选设备时过滤非视频 USB 外设；为 UVC 与尼康源新增安全弹出 / 重连功能，并修复重复弹 USB 授权的问题。
* **浏览器桌面模式**：浏览器源新增桌面模式（支持 Client Hints 与桌面视口）及适应宽度选项。
* **NDI® 与常规维护**：NDI® 设置改为直连官方 NDI v6 Android SDK 压缩包，修复重复发现 NDI 源，加固 USB / 存储宿主桥并完善插件装载文档与 SPDX 声明。

## v0.2.8

* **UVC 双后端与大载荷 Bulk 兼容**：新增“内置原生引擎（默认）/ `libuvc` 兼容引擎”即时切换；内置引擎支持大载荷 Bulk 重组与 ZLP 帧边界，补齐 `UYVY` 格式、`P010` 能力过滤与重连后 USB 授权路径刷新，并加固 `libuvc` 停流回收与黑屏回退。
* **原生 NDI® 局域网收发（BYOR）**：新增 NDI® 输入源（自动发现与手动 IP）与主画面 NDI® 输出，支持应用内安全导入官方 `libndi.so`。
* **屏幕常亮与 UVC 选项优化**：新增运行期间保持屏幕常亮开关，优化 UVC YUV 档位锁定与最低延迟提示说明。

## v0.2.7

* **UVC 采集增强**：新增 UVC Isochronous（等时）传输采集支持，并强化 Bulk 传输与 USB 断开清理时的稳定性。
* **SRT 媒体播放修复**：优化媒体源拉取 SRT 流时的 MediaCodec Surface 硬解与 GPU 同步稳定性。
* **编码与色彩范围完善**：支持按色彩空间与码率模式探测 `Limited / Full` 色彩范围，硬件不支持 Full Range 或 HDR Main10 时自动回退至 ByteBuffer YUV 或软件编码器，并增加界面与状态栏提示。
* **UI 渲染性能优化**：引入 Android RHI BackingStore 局部脏区合并上传，优化 `VolumeMeter`、`MediaControls` 与 `AbsoluteSlider` 局部重绘，降低空闲与高音量混音场景下的 CPU 占用。
* **关于与视觉更新**：改进关于对话框信息展示与 `AUTHORS` 内置打包，更新 README 双语排版与 WebP 界面预览图。

## v0.2.6

* **应用内更新检查**：新增 GitHub Releases 启动自动检查与手动「检查更新」弹窗入口。
* **UVC 音频自动匹配加固**：按 USB 路径与设备 `VID:PID` 严格校验匹配自带 UAC 声卡，将音频重试移出视频线程防止卡顿。
* **媒体源增强**：支持 MediaCodec Surface 零拷贝解码并优化 P010 HDR 路径、异步滤镜与结束留帧逻辑；日志中自动对推流 URL 与 FFmpeg 选项脱敏。
* **RTMP 清理修复**：修复 RTMP 断开连接时的清理与缓冲控制包处理。

## v0.2.5

* **Qt 6.12.0 LTS 升级**：全面升级至 Qt 6.12.0，提升移动端设置页加载速度与下拉列表滚动稳定性。
* **MediaProjection / HDR / SAF 集成**：完善 Android 14+ 单应用窗口尺寸自适应与 Alpha 透明合成、10-bit HDR（Rec. 2100 PQ/HLG + P010/I010）、SAF 文档选择器导入/导出配置文件与场景集合。
* **SRT 媒体源支持**：在 Android 依赖链引入 MbedTLS、SRT、librist 与 libxml2，支持网络流硬解播放。
* **手机紧凑布局与工作室模式**：优化小屏「工作室模式」切换稳定性，并在紧凑工具栏中保留媒体播控按钮。
