cmake_minimum_required(VERSION 3.28...3.30)

option(ENABLE_FFMPEG_LOGGING "Enables obs-ffmpeg logging" OFF)

option(ENABLE_NEW_MPEGTS_OUTPUT "Use native SRT/RIST mpegts output" ON)

if(OS_LINUX OR OS_WINDOWS)
  option(ENABLE_FFMPEG_NVENC "Enable legacy FFmpeg NVENC encoder" OFF)
endif()

include(cmake/dependencies.cmake)

add_library(obs-ffmpeg MODULE)
add_library(OBS::ffmpeg ALIAS obs-ffmpeg)

# Android uses native SRT/RIST muxing and Hybrid MP4/MOV recording in process.
if(NOT OS_ANDROID)
  add_subdirectory(ffmpeg-mux)
endif()

target_sources(
  obs-ffmpeg
  PRIVATE
    $<$<OR:$<BOOL:${ENABLE_FFMPEG_LOGGING}>,$<BOOL:${OS_ANDROID}>>:obs-ffmpeg-logging.c>
    $<$<BOOL:${ENABLE_FFMPEG_NVENC}>:obs-ffmpeg-nvenc.c>
    $<$<BOOL:${ENABLE_NEW_MPEGTS_OUTPUT}>:obs-ffmpeg-mpegts.c>
    $<$<BOOL:${ENABLE_NEW_MPEGTS_OUTPUT}>:obs-ffmpeg-rist.h>
    $<$<BOOL:${ENABLE_NEW_MPEGTS_OUTPUT}>:obs-ffmpeg-srt.h>
    $<$<BOOL:${ENABLE_NEW_MPEGTS_OUTPUT}>:obs-ffmpeg-url.h>
    $<$<PLATFORM_ID:Linux,FreeBSD,OpenBSD>:obs-ffmpeg-vaapi.c>
    $<$<PLATFORM_ID:Linux,FreeBSD,OpenBSD>:vaapi-utils.c>
    $<$<PLATFORM_ID:Linux,FreeBSD,OpenBSD>:vaapi-utils.h>
    $<$<BOOL:${OS_ANDROID}>:android-inproc-mux.c>
    $<$<BOOL:${OS_ANDROID}>:android-inproc-mux.h>
    obs-ffmpeg-audio-encoders.c
    obs-ffmpeg-av1.c
    obs-ffmpeg-x265.c
    obs-ffmpeg-compat.h
    obs-ffmpeg-formats.h
    obs-ffmpeg-openh264.c
    obs-ffmpeg-hls-mux.c
    obs-ffmpeg-mux.c
    obs-ffmpeg-mux.h
    obs-ffmpeg-output.c
    obs-ffmpeg-output.h
    obs-ffmpeg-playlist-logic.h
    obs-ffmpeg-playlist-source.c
    obs-ffmpeg-source.c
    obs-ffmpeg-video-encoders.c
    ffmpeg-submit-frame.h
    obs-ffmpeg.c
)

target_compile_options(obs-ffmpeg PRIVATE $<$<COMPILE_LANG_AND_ID:C,AppleClang,Clang>:-Wno-shorten-64-to-32>)
target_compile_definitions(
  obs-ffmpeg
  PRIVATE
    $<$<OR:$<BOOL:${ENABLE_FFMPEG_LOGGING}>,$<BOOL:${OS_ANDROID}>>:ENABLE_FFMPEG_LOGGING>
    $<$<BOOL:${ENABLE_FFMPEG_NVENC}>:ENABLE_FFMPEG_NVENC>
    $<$<BOOL:${ENABLE_NEW_MPEGTS_OUTPUT}>:NEW_MPEGTS_OUTPUT>
)

target_link_libraries(
  obs-ffmpeg
  PRIVATE
    OBS::libobs
    OBS::media-playback
    OBS::opts-parser
    FFmpeg::avcodec
    FFmpeg::avfilter
    FFmpeg::avformat
    FFmpeg::avdevice
    FFmpeg::avutil
    FFmpeg::swscale
    FFmpeg::swresample
    $<$<PLATFORM_ID:Windows>:OBS::w32-pthreads>
    $<$<PLATFORM_ID:Windows>:ws2_32>
    $<$<PLATFORM_ID:Linux,FreeBSD,OpenBSD>:Libva::va>
    $<$<PLATFORM_ID:Linux,FreeBSD,OpenBSD>:Libva::drm>
    $<$<PLATFORM_ID:Linux,FreeBSD,OpenBSD>:Libpci::pci>
    $<$<PLATFORM_ID:Linux,FreeBSD,OpenBSD>:Libdrm::Libdrm>
    $<$<BOOL:${ENABLE_NEW_MPEGTS_OUTPUT}>:Librist::Librist>
    $<$<BOOL:${ENABLE_NEW_MPEGTS_OUTPUT}>:Libsrt::Libsrt>
)

if(OS_WINDOWS)
  if(CMAKE_VS_PLATFORM_NAME STREQUAL x64)
    target_sources(obs-ffmpeg PRIVATE texture-amf-opts.hpp texture-amf.cpp)
    target_link_libraries(obs-ffmpeg PRIVATE AMF::AMF)
  endif()

  configure_file(cmake/windows/obs-module.rc.in obs-ffmpeg.rc)
  target_sources(obs-ffmpeg PRIVATE obs-ffmpeg.rc)
endif()

set_target_properties_obs(obs-ffmpeg PROPERTIES FOLDER plugins/obs-ffmpeg PREFIX "")

if(OS_ANDROID)
  target_sources(
    obs-ffmpeg
    PRIVATE
      android-gpu-surface.c
      android-gpu-surface.h
      android-srt-lifecycle.c
      ../android-common/android-surface-health.h
      ../obs-outputs/mp4-mux.c
      ../obs-outputs/rtmp-av1.c
      $<$<BOOL:${ENABLE_HEVC}>:../obs-outputs/rtmp-hevc.c>
  )

  # 本插件静态链接 FFmpeg，需与 libobs 及前端保持一致的 Android 链接处理：
  # ① 链接 `log android mediandk` —— libavcodec 启用 `--enable-mediacodec`，引用
  #    AMediaCodec_*/AMediaFormat_*（libmediandk.so，要求 minSdk 29）、ANativeWindow_*
  #    （libandroid.so）及日志符号（liblog）。与 libobs/cmake/os-android.cmake 和
  #    frontend/cmake/os-android.cmake 保持一致。
  # ② `-Wl,--exclude-libs,ALL` —— 静态 FFmpeg 汇编使用 adrp+add 引用内部 ff_* 数据表；
  #    若这些符号进入 .dynsym，lld 会报 `relocation R_AARCH64_ADR_PREL_PG_HI21 cannot be used against symbol`。
  # ③ 链接 `ZLIB::ZLIB` 与 `camera2ndk` —— NDK 默认启用 `-Wl,--no-undefined`，需在链接期
  #    解析静态 FFmpeg/libavdevice 的所有未定义符号：
  #      · `inflate/inflateReset/deflate/deflateBound/uncompress`：静态 FFmpeg 的 muxer/demuxer
  #        （如 matroska 的 zlib 压缩块）依赖 zlib，经由 `ZLIB::ZLIB` 解析至 NDK sysroot 的 libz.so。
  #      · `ACameraManager_* / ACaptureSession* / ACameraDevice_* / ACameraMetadata_*`：
  #        libavdevice.a（经 shared/media-playback 传递引入）包含 Android Camera2 输入设备，
  #        相关符号由 NDK 的 libcamera2ndk.so（API 24+）提供。
  find_package(ZLIB REQUIRED)
  target_link_libraries(obs-ffmpeg PRIVATE log android mediandk ZLIB::ZLIB camera2ndk)
  target_link_options(obs-ffmpeg PRIVATE -Wl,--exclude-libs,ALL -Wl,--wrap=srt_startup -Wl,--wrap=srt_cleanup)
endif()
