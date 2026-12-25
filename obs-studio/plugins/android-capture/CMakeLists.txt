cmake_minimum_required(VERSION 3.28...3.30)

add_library(android-capture MODULE)
add_library(OBS::android-capture ALIAS android-capture)

set(_libuvc_sources
  third_party/libuvc/src/device.c
  third_party/libuvc/src/diag.c
  third_party/libuvc/src/init.c
  third_party/libuvc/src/misc.c
  third_party/libuvc/src/stream.c
)
set_source_files_properties(${_libuvc_sources} PROPERTIES
  COMPILE_OPTIONS "-Wno-unused-parameter;-Wno-sign-compare;-Wno-unused-variable;-Wno-deprecated-declarations;-Wno-shorten-64-to-32"
)

target_sources(android-capture PRIVATE uvc-input.c uvc-bulk-pump.c uvc-iso-pump.c uvc-backend-libuvc.c uvc-codec-dec.c uvc-surface.c ${_libuvc_sources})
target_include_directories(android-capture PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/third_party/libuvc/include")
target_link_libraries(android-capture PRIVATE OBS::libobs $<$<PLATFORM_ID:Android>:log>)

if(OS_ANDROID)
  # android-capture 的 USB 栈来自 deps-android/prebuilt/<ABI>（交叉编译的静态库）：
  #   libusb-1.0.a   -> Android 无 root 模式：NO_DEVICE_DISCOVERY + libusb_wrap_sys_device()
  #                     封装 Java 传入的 fd
  #   libturbojpeg.a -> MJPEG 载荷 -> BGRA 解码
  # libuvc 0.0.7 的 uvc_init(NULL) 内部默认初始化 libusb 上下文时会创建
  # NETLINK_KOBJECT_UEVENT socket，会被 Android SELinux 拒绝，且不允许传入自建上下文
  # （own_usb_ctx=0 不会启动事件线程）。因此 UVC 描述符解析、probe-commit 与 payload 重组
  # 在 uvc-input.c 中采用自实现路径。静态链接进插件，无需作为独立 .so 打包进 APK。
  #
  # 不使用预构建依赖自带的 config/.pc 文件：其中包含构建机绝对路径，跨环境不可移植。
  #
  # CMAKE_PREFIX_PATH 不能按单一路径处理：Android 工具链会向其中追加主机工具目录，
  # 直接拼接会产生无效路径。因此遍历列表，取第一个包含目标静态库的前缀作为依赖根目录。
  set(_android_deps "")
  foreach(_p IN LISTS CMAKE_PREFIX_PATH)
    if(EXISTS "${_p}/lib/libusb-1.0.a" AND EXISTS "${_p}/lib/libturbojpeg.a")
      set(_android_deps "${_p}")
      break()
    endif()
  endforeach()

  if(NOT _android_deps)
    message(
      FATAL_ERROR
        "android-capture: CMAKE_PREFIX_PATH（=${CMAKE_PREFIX_PATH}）里没有任何一项含 lib/libusb-1.0.a + "
        "lib/libturbojpeg.a。请先跑 deps-android，再用 -DCMAKE_PREFIX_PATH=<deps-android/prebuilt/<ABI>> configure。")
  endif()
  message(STATUS "android-capture: USB deps 前缀 = ${_android_deps}")

  find_library(ANDROID_LIBUSB_LIBRARY NAMES usb-1.0 libusb-1.0 PATHS "${_android_deps}/lib" NO_DEFAULT_PATH REQUIRED)
  find_library(ANDROID_TURBOJPEG_LIBRARY NAMES turbojpeg libturbojpeg PATHS "${_android_deps}/lib" NO_DEFAULT_PATH
               REQUIRED)
  find_path(ANDROID_USB_INCLUDE_DIR NAMES libusb-1.0/libusb.h turbojpeg.h PATHS "${_android_deps}/include"
            NO_DEFAULT_PATH REQUIRED)

  target_include_directories(android-capture PRIVATE "${ANDROID_USB_INCLUDE_DIR}")
  # 链接 TurboJPEG、libusb、AAudio 与 NDK mediandk（H.264/HEVC 硬解）
  target_link_libraries(android-capture PRIVATE "${ANDROID_TURBOJPEG_LIBRARY}" "${ANDROID_LIBUSB_LIBRARY}" android aaudio mediandk)
endif()

set_target_properties_obs(android-capture PROPERTIES FOLDER plugins/android-capture PREFIX "")
