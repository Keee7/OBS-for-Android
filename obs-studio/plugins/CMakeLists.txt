cmake_minimum_required(VERSION 3.28...3.30)

if(NOT TARGET libobs)
  message(FATAL_ERROR "OBS Core modules require 'libobs' target.")
endif()

option(ENABLE_CORE_MODULES "Enable building OBS Core Modules" ON)
set_property(GLOBAL PROPERTY ENABLE_PLUGINS ${ENABLE_CORE_MODULES})

# FIXME: Remove with OBS 34.0.0
if(DEFINED ENABLE_PLUGINS)
  message(DEPRECATION "The ENABLE_PLUGINS cache variable is deprecated, use 'ENABLE_CORE_MODULES' instead")
  set(ENABLE_CORE_MODULES ${ENABLE_PLUGINS})
endif()

if(NOT ENABLE_CORE_MODULES)
  set_property(GLOBAL APPEND PROPERTY OBS_FEATURES_DISABLED "Core Modules")
  set_obs_core_modules()
  return()
endif()

set_property(GLOBAL APPEND PROPERTY OBS_FEATURES_ENABLED "Core Modules")

if(OS_ANDROID)
  # Android 插件白名单：下方多个 add_obs_plugin() 未设置 PLATFORMS 限制，
  # 在 Android 上在此处显式维护启用列表后提前 return：
  #   image-source     —— 图像与纯色源（color source）
  #   obs-x264         —— x264 软件编码器
  #   obs-encode-sink  —— 视频专用编码输出（obs_encoder_start() 未从 libobs 导出）
  #   android-audio    —— AAudio 音频采集源（内置麦克风/外接音频设备）
  #   android-capture  —— 基于 libusb 的 UVC 摄像头采集源
  #   android-camera   —— 内置摄像头采集源（Camera2 NDK 原生取流；CAMERA 权限通过 libobs
  #                       总线由前端 OBSAndroidPermissions.cpp 处理）。仅链接 OBS::libobs 与
  #                       NDK 系统桩库 camera2ndk，APK 内无需额外打包 .so，且所有 OBS 符号与
  #                       ACameraManager_*/ACameraMetadata_* 均在链接期静态解析；模块名同步
  #                       注册于 android-plugin-modules.h。
  #   android-screen   —— 屏幕采集源（MediaProjection）。仅链接 OBS::libobs 与 NDK 系统桩库
  #                       mediandk（提供 AImageReader_* / AImage_*），不链接 libandroid：
  #                       ANativeWindow_toSurface 由前端 OBSAndroidPermissions.cpp 调用，插件仅
  #                       通过总线传递不透明窗口指针。SAFE_MODULES 由全局属性 OBS_MODULES_ENABLED
  #                       自动汇聚（frontend/CMakeLists.txt:125-127），并由 obs_add_safe_module /
  #                       obs_add_core_module 读取（frontend/widgets/OBSBasic.cpp:225-259）。
  #   obs-transitions  —— InitDefaultTransitions 所需的转场源（fade/slide/swipe/luma_wipe/stinger）。
  #                       仅链接 OBS::libobs；其 data/*.effect 需随 APK 资源释放至私有目录
  #                       （obs_module_file 基于 module->data_path 查找），配套配置见
  #                       frontend/cmake/os-android.cmake 的 obsplugindata 与
  #                       OBSBasic.cpp 的 AddExtraModulePaths。
  #   obs-filters      —— 视频/音频滤镜集（色彩校正、缩放、裁剪、增益、压缩器等）。
  #                       链接 OBS::libobs，以及 deps-android/prebuilt/<abi>/lib 中的
  #                       libspeexdsp.a 与 librnnoise.a（通过 cmake/speexdsp.cmake 与
  #                       cmake/rnnoise.cmake 查找）。
  #   text-freetype2   —— Freetype2 文本源。find_package(Freetype) 由 deps-android 的
  #                       include/freetype2 + libfreetype.a 满足，Android 上不使用 Fontconfig。
  #                       由于上游 find-font* 的 PLATFORM_ID 条件未覆盖 Android，新增
  #                       find-font-android.c 提供 get_font_path/load_os_font_list/free_os_font_list
  #                       （扫描系统字体目录并提供兜底字体家族）。libfreetype.a 除 libc 外无额外依赖。
  add_subdirectory(image-source)
  add_subdirectory(obs-x264)
  add_subdirectory(obs-encode-sink)
  add_subdirectory(android-common)
  add_subdirectory(android-audio)
  add_subdirectory(android-capture)
  add_subdirectory(android-camera)
  add_subdirectory(android-screen)
  add_subdirectory(android-mediacodec)
  add_subdirectory(android-browser)
  #   nikon-source     —— Nikon Webcam 采集源（自实现 PTP/MTP 客户端经 libusb 拉取
  #                       Live View JPEG，turbojpeg 解码为 BGRA 推送异步帧）。静态链接
  #                       libusb-1.0.a + libturbojpeg.a，不链接 libandroid，APK 内无需额外 .so。
  add_subdirectory(nikon-source)
  add_subdirectory(android-ndi)
  add_subdirectory(obs-transitions)
  add_subdirectory(obs-filters)
  add_subdirectory(text-freetype2)
  add_subdirectory(frontend-tools)
  #   rtmp-services    —— 注册 rtmp_common / rtmp_custom 服务类型。在 Android 上开启
  #                       ENABLE_SERVICE_UPDATES=ON 并链接 OBS::file-updater（libcurl/mbedTLS +
  #                       curl-helper.h 自动挂载系统 CA 证书目录），同时保留随包 data/services.json
  #                       作为离线与首次启动兜底。
  add_subdirectory(rtmp-services)
  #   obs-outputs      —— 核心输出集，注册 rtmp_output / null_output / flv_output / mp4_output /
  #                       mov_output（plugins/obs-outputs/obs-outputs.c:58-62）：
  #                       ① 提供 RTMP 协议支持，使 rtmp-services 的服务列表协议校验得以通过；
  #                       ② 录制使用进程内原生容器 muxer（mp4/flv/mov），不依赖 obs-ffmpeg-mux
  #                          子进程（Android 上不支持 fork+exec 启动伴生进程）。
  #                       依赖 MbedTLS 3 + ZLIB + jansson（由 deps-android/prebuilt/<abi> 提供）
  #                       及共享 OBJECT 目标 happy-eyeballs / opts-parser / bpm。rtmp-windows.c
  #                       由 `#ifdef _WIN32` 保护，Android 上编译为空翻译单元。
  add_subdirectory(obs-outputs)
  #   obs-ffmpeg       —— FFmpeg 系的源、输出与编码器。无条件注册 aac_encoder_info（ffmpeg_aac），
  #                       为推流/录制及设置对话框提供必需的音频编码器，同时提供 ffmpeg_source 等源与输出。
  #                       CMake 与源码说明（见 plugins/obs-ffmpeg/CMakeLists.txt）：
  #                       ① 开启 ENABLE_NEW_MPEGTS_OUTPUT=ON，由 libsrt.a / librist.a 提供进程内
  #                          SRT / RIST 推流，并通过 android-srt-lifecycle.c 管理 SRT 生命周期。
  #                       ② 跳过 ffmpeg-mux 子目录（Android 不支持启动伴生可执行文件）。
  #                       ③ 链接 log/android/mediandk 并附加 -Wl,--exclude-libs,ALL，避免静态 FFmpeg
  #                          汇编中的内部符号触发 R_AARCH64_ADR_PREL_PG_HI21 重定位错误。
  #                       ④ obs-ffmpeg.c 的 VAAPI 宏条件排除 __ANDROID__。
  #                       注：ffmpeg_muxer 依赖 obs-ffmpeg-mux 子进程，在 Android 上不可用；
  #                       录制统一使用 obs-outputs 的原生容器封装。
  add_subdirectory(obs-ffmpeg)
  add_subdirectory(obs-libfdk)

  set(OBS_ANDROID_LIBDATACHANNEL_SOURCE "$ENV{OBS_ANDROID_LIBDATACHANNEL_SOURCE}" CACHE PATH
    "Android WHIP dependency: libdatachannel checkout with its submodules")
  if(OBS_ANDROID_LIBDATACHANNEL_SOURCE)
    add_subdirectory(obs-webrtc)
  endif()

  option(ENABLE_WEBSOCKET "Enable building OBS with websocket plugin" ON)
  set(OBS_ANDROID_WEBSOCKET_SOURCE "$ENV{OBS_ANDROID_WEBSOCKET_SOURCE}" CACHE PATH
    "Android obs-websocket plugin source checkout")
  set(OBS_ANDROID_WEBSOCKET_DEPS_DIR "$ENV{OBS_ANDROID_WEBSOCKET_DEPS_DIR}" CACHE PATH
    "Android obs-websocket dependencies root (json, asio, websocketpp, qrcodegencpp)")
  if(NOT OBS_ANDROID_WEBSOCKET_SOURCE AND NOT "$ENV{OBS_ANDROID_WEBSOCKET_SOURCE}" STREQUAL "")
    set(OBS_ANDROID_WEBSOCKET_SOURCE "$ENV{OBS_ANDROID_WEBSOCKET_SOURCE}" CACHE PATH
      "Android obs-websocket plugin source checkout" FORCE)
  endif()
  if(NOT OBS_ANDROID_WEBSOCKET_DEPS_DIR AND NOT "$ENV{OBS_ANDROID_WEBSOCKET_DEPS_DIR}" STREQUAL "")
    set(OBS_ANDROID_WEBSOCKET_DEPS_DIR "$ENV{OBS_ANDROID_WEBSOCKET_DEPS_DIR}" CACHE PATH
      "Android obs-websocket dependencies root (json, asio, websocketpp, qrcodegencpp)" FORCE)
  endif()
  if(ENABLE_WEBSOCKET)
    if(NOT OBS_ANDROID_WEBSOCKET_SOURCE OR NOT EXISTS "${OBS_ANDROID_WEBSOCKET_SOURCE}/CMakeLists.txt")
      message(FATAL_ERROR
        "ENABLE_WEBSOCKET=ON on Android requires OBS_ANDROID_WEBSOCKET_SOURCE pointing to a valid "
        "obs-websocket checkout (missing: '${OBS_ANDROID_WEBSOCKET_SOURCE}/CMakeLists.txt'). "
        "Pass -DENABLE_WEBSOCKET=OFF to disable.")
    endif()
    if(OBS_ANDROID_WEBSOCKET_DEPS_DIR)
      set(_ws_cmake_dir "${CMAKE_CURRENT_BINARY_DIR}/obs-websocket-cmake")
      file(MAKE_DIRECTORY "${_ws_cmake_dir}")
      set(Asio_INCLUDE_DIR "${OBS_ANDROID_WEBSOCKET_DEPS_DIR}/asio/asio/include" CACHE PATH "" FORCE)
      set(Websocketpp_INCLUDE_DIR "${OBS_ANDROID_WEBSOCKET_DEPS_DIR}/websocketpp" CACHE PATH "" FORCE)
      if(NOT TARGET nlohmann_json::nlohmann_json
         AND EXISTS "${OBS_ANDROID_WEBSOCKET_DEPS_DIR}/json/single_include/nlohmann/json.hpp")
        add_library(obs_android_nlohmann_json INTERFACE)
        target_include_directories(obs_android_nlohmann_json INTERFACE
          "${OBS_ANDROID_WEBSOCKET_DEPS_DIR}/json/single_include")
        add_library(nlohmann_json::nlohmann_json ALIAS obs_android_nlohmann_json)
        file(WRITE "${_ws_cmake_dir}/nlohmann_jsonConfig.cmake" "set(nlohmann_json_FOUND TRUE)\n")
        file(WRITE "${_ws_cmake_dir}/nlohmann_jsonConfigVersion.cmake"
          "set(PACKAGE_VERSION \"3.11.3\")\nset(PACKAGE_VERSION_COMPATIBLE TRUE)\n")
        set(nlohmann_json_DIR "${_ws_cmake_dir}" CACHE PATH "" FORCE)
      endif()
      if(NOT TARGET qrcodegencpp::qrcodegencpp
         AND EXISTS "${OBS_ANDROID_WEBSOCKET_DEPS_DIR}/qrcodegencpp/cpp/qrcodegen.cpp")
        add_library(obs_android_qrcodegencpp STATIC
          "${OBS_ANDROID_WEBSOCKET_DEPS_DIR}/qrcodegencpp/cpp/qrcodegen.cpp")
        set_target_properties(obs_android_qrcodegencpp PROPERTIES POSITION_INDEPENDENT_CODE ON)
        target_include_directories(obs_android_qrcodegencpp PUBLIC
          "${OBS_ANDROID_WEBSOCKET_DEPS_DIR}/qrcodegencpp/cpp")
        add_library(qrcodegencpp::qrcodegencpp ALIAS obs_android_qrcodegencpp)
        file(WRITE "${_ws_cmake_dir}/qrcodegencppConfig.cmake" "set(qrcodegencpp_FOUND TRUE)\n")
        set(qrcodegencpp_DIR "${_ws_cmake_dir}" CACHE PATH "" FORCE)
      endif()
    endif()
    add_subdirectory("${OBS_ANDROID_WEBSOCKET_SOURCE}" obs-websocket)
  endif()

  # 可选采集插件不进 core 清单：core 模块会被 PluginManager 跳过（不进插件管理器）、
  # 且不受用户 disabled 配置影响；而 android-* / nikon 这些是可选项，应该让用户看到并
  # 能禁用。剔出后由 PluginModuleLoader_Android.cpp 以 PLUGIN 装载 → 出现在管理器里。
  # 必须在 add_subdirectory() 之后做：target_install_resources() 是在那期间按"是否在
  # OBS_MODULES_ENABLED 里"决定插件数据放 share/obs/obs-plugins/<模块> 的。
  get_property(_android_noncore_modules GLOBAL PROPERTY OBS_MODULES_ENABLED)
  # 完整清单另存一份：frontend/cmake/os-android.cmake 要用它收集**插件数据**资源
  # （可选插件虽不进 core，但它们的 data/ 仍必须打进 APK）。
  set_property(GLOBAL PROPERTY OBS_ANDROID_ALL_MODULES ${_android_noncore_modules})
  list(REMOVE_ITEM _android_noncore_modules android-audio android-camera android-capture android-screen nikon-source obslua)
  set_property(GLOBAL PROPERTY OBS_MODULES_ENABLED ${_android_noncore_modules})
  # OBS 33.0 起 obs-core-modules.c 由 set_obs_core_modules() 用 configure_file 生成到 libobs 的
  # binary 目录，而 libobs/cmake/obs-core-modules.cmake:4 的 target_sources 引用的是相对名
  # obs-core-modules.c —— 不生成就在 Generate 阶段报 "Cannot find source file: obs-core-modules.c"。
  # 上游在文件末尾（:259）调用它，本分支提前 return 会跳过，因此这里补一次。
  set_obs_core_modules()
  return()
endif()

macro(check_obs_browser)
  if((OS_WINDOWS AND CMAKE_VS_PLATFORM_NAME MATCHES "(ARM64|x64)") OR OS_MACOS OR OS_LINUX)
    if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/obs-browser/CMakeLists.txt")
      message(FATAL_ERROR "Required submodule 'obs-browser' not available.")
    else()
      add_core_module(obs-browser)
    endif()
  else()
    add_custom_target(obs-browser)
    target_disable(obs-browser)
  endif()
endmacro()

macro(check_obs_websocket)
  if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/obs-websocket/CMakeLists.txt")
    message(FATAL_ERROR "Required submodule 'obs-websocket' not available.")
  else()
    add_core_module(obs-websocket)
  endif()
endmacro()

# Add plugins in alphabetical order to retain order in IDE projects
add_core_module(
    aja
    PLATFORMS WINDOWS MACOS LINUX
    WITH_MESSAGE
)
add_core_module(aja-output-ui PLATFORMS WINDOWS MACOS LINUX WITH_MESSAGE)
add_core_module(coreaudio-encoder PLATFORMS WINDOWS MACOS)
add_core_module(
    decklink
    PLATFORMS WINDOWS MACOS LINUX
    WITH_MESSAGE
)
add_core_module(
    decklink-captions
    PLATFORMS WINDOWS MACOS LINUX
    WITH_MESSAGE
)
add_core_module(
    decklink-output-ui
    PLATFORMS WINDOWS MACOS LINUX
    WITH_MESSAGE
)
add_core_module(
    frontend-tools
    PLATFORMS WINDOWS MACOS LINUX
    WITH_MESSAGE
)
add_core_module(image-source)
add_core_module(linux-alsa PLATFORMS LINUX FREEBSD OPENBSD)
add_core_module(linux-capture PLATFORMS LINUX FREEBSD OPENBSD)
add_core_module(linux-jack PLATFORMS LINUX FREEBSD OPENBSD)
add_core_module(linux-pipewire PLATFORMS LINUX FREEBSD OPENBSD)
add_core_module(linux-pulseaudio PLATFORMS LINUX FREEBSD OPENBSD)
add_core_module(linux-v4l2 PLATFORMS LINUX FREEBSD OPENBSD)
add_core_module(mac-avcapture PLATFORMS MACOS)
add_core_module(mac-capture PLATFORMS MACOS)
add_core_module(mac-syphon PLATFORMS MACOS)
add_core_module(mac-videotoolbox PLATFORMS MACOS)
add_core_module(mac-virtualcam PLATFORMS MACOS)
add_core_module(nv-filters PLATFORMS WINDOWS)

check_obs_browser()

add_core_module(obs-ffmpeg)
add_core_module(obs-filters)
add_core_module(obs-libfdk)
add_core_module(obs-nvenc PLATFORMS WINDOWS LINUX)
add_core_module(obs-outputs)
add_core_module(
    obs-qsv11
    PLATFORMS WINDOWS LINUX
    ARCHITECTURES x64 x86_64
)
add_core_module(obs-text PLATFORMS WINDOWS)
add_core_module(obs-transitions)
add_core_module(
    obs-vst
    PLATFORMS WINDOWS MACOS LINUX
    WITH_MESSAGE
)
add_core_module(obs-webrtc)

check_obs_websocket()

add_core_module(obs-x264)
add_core_module(oss-audio PLATFORMS FREEBSD OPENBSD)
add_core_module(rtmp-services)
add_core_module(sndio PLATFORMS LINUX FREEBSD OPENBSD)
add_core_module(text-freetype2)
add_core_module(vlc-video WITH_MESSAGE)
add_core_module(win-capture PLATFORMS WINDOWS)
add_core_module(win-dshow PLATFORMS WINDOWS)
add_core_module(win-wasapi PLATFORMS WINDOWS)

set_obs_core_modules()
