# Changelog

Highlights compiled from major repository releases and commit milestones (full history on [GitHub Commits](https://github.com/Keee7/OBS-for-Android/commits/main) and [Releases](https://github.com/Keee7/OBS-for-Android/releases)).

## v0.5.1 (Current Release)

* **Qt 6.12.1 Window Lifecycle, Insets & Runtime DPI Hardening**: Fixed re-entrancy races in Qt 6.12.1 Android QPA window visibility, surface callbacks, and clipboard teardown, cleaned up leaked child `QtWindow` views/listeners, preserved edge-to-edge `Expanded` mode when floating windows appear, shared a single `WindowInsetsAnimation.Callback` across IME and safe-area listeners, and added GUI-thread runtime display density (DPI/DPR) synchronization to eliminate post-density-switch shrinking, corruption, and stale safe-area margins.
* **Multiview Submenus, Back-Key Deadlock & Landscape Dock Fixes**: Fixed nested submenu touch targeting, focus restoration, and step-by-step Back dismissal, queued Back-key dispatch to prevent Qt 6.12.1 modal confirmation dialog deadlocks in Settings/Properties, fixed Android projector safe-area edge-to-edge fullscreen and sizing, prevented 180-degree reverse-landscape dock width collapse, and eliminated invisible buried-menu ghost clicks across phone/tablet layout switches.
* **Build & Example Cleanup**: Removed the redundant sample tint filter plugin example and updated CI packaging scripts and plugin docs accordingly.

## v0.5.0

* **Third-Party Native Plugin Ecosystem & Standalone Plugin SDK**: Added full `.obsplugin` third-party plugin support for both `pure-c` core and `qt-ui` interface plugins, featuring in-app **Browse** (online directory) and **Updates** tabs with mandatory SHA-256 HTTPS verification, local import and direct file open, version rollback, preserved disabled states, automatic startup crash recovery (LKG rollback and Safe Mode fallback), and automatic right-panel tabification for plugin docks on phones; GitHub Releases now ship `OBS-Android-plugin-sdk-arm64-v8a.tar.gz`.
* **Built-in Camera 10-bit HDR Capture & HDR Canvas SDR Scaling**: Added Android 13+ 10-bit HDR capture for Camera2 alongside SDR brightness scaling on HDR canvases.
* **Android Quick Settings Tiles & Launcher App Shortcuts**: Added Quick Settings tiles (Record, Stream, Save Replay, Floating Controls) and home-screen icon shortcuts (Start Recording, Start Streaming, Safe Mode).
* **Unified AHardwareBuffer UVC Zero-Copy & Adaptive VSync Pacing**: Unified all UVC formats onto a single `AHardwareBuffer` zero-copy pipeline, decoupled preview presentation onto a dedicated `AChoreographer` VSync thread with adaptive refresh-rate tracking, and optimized external display and media rendering—fixing high-FPS crashes, black screens, exit hangs, and multi-frame filter / color-format edge cases.
* **Qt 6.12.1 Upgrade, Touch UX & 21-Language Localization**: Upgraded the UI stack to Qt 6.12.1 (keeping 6.12.x plugin ABI compatibility), added single-finger swipe scrolling and long-press drag reordering on tab bars, fixed rotation dialog sizing/focus loss, Back-key dismissal for non-modal dialogs, clipped phone plugin dialogs, and asset browsing in file pickers, and completed 21-language localization across built-in plugins, NDI settings, the plugin directory, and Android system controls alongside a new third-party plugin guide.

## v0.4.1

* **Eliminated 30-Second Periodic Recording/Streaming Stutter**: Disabled the inherited Linux desktop `xdg-screensaver` sleep-inhibitor subprocess on Android (where `ObsForegroundService` and `FLAG_KEEP_SCREEN_ON` already handle keep-awake natively), eliminating the 46–68 ms frame-interval spikes every 30 seconds during recording, streaming, and projectors.
* **Major UVC Capture & GLES Rendering Performance Upgrade**: Added reference-counted zero-copy async frame handoff in `libobs` with a shared UVC frame pool (cutting 1080p60 YUYV submit latency to ~0.07 ms), raw-byte GPU upload for packed 4:2:2 (`YUYV`/`UYVY`/`YVYU`), 3-slot PBO ring uploads, ARM64 NEON BGRA R/B channel swap, exact integer `texelFetch` luma sampling, throughput-based dynamic USB receive queue sizing (2–16 MiB), and 0.5 ms async frame catch-up hysteresis—reducing 1080p60 YUYV average render time from 8.5 ms to ~3.4 ms.
* **HDR / SDR Encoding & CQ File-Size Fixes**: Required the standard Android P010 visual ID (`0x36`) for 10-bit YUV encoder surfaces, fixing HLG failures and PQ green-striped corruption on Xiaomi XRING / Mali devices exposing private `0x104` configs (cleanly falling back to ByteBuffer P010 while preserving zero-copy on Qualcomm Adreno); added automatic HEVC Main10 → 8-bit HEVC fallback when switching to 8-bit SDR formats; aligned MediaCodec CQ quality tiers with upstream desktop OBS (`Small=50% / HQ=70%`) to prevent QP=0 near-lossless file bloat in HQ mode.
* **Preview Recovery, Multiview Z-Order & Render-Thread Unblocking**: Fixed preview failing to resume after screen-off or app upgrades and fixed floating Multiview z-order falling behind main docks; deferred full FreeType2 system font scanning off the render thread to eliminate the ~176 ms first-selection stall.

## v0.4.0

* **Zero-Copy GPU Rendering & High-FPS Encode Pipeline**: Introduced lockless EGLSync fence handoff, fused OES-to-2D rendering, zero-copy RGB canvas rings with idle skip, canvas texture sharing across encoders in a mix, background preview pause, high-FPS preview pacing, and backlogged repeat shedding, alongside Multiview main-canvas reuse and panel caching for substantially lower render lag and CPU load.
* **End-to-End 10-bit & HDR Encoding/Decoding**: Added HEVC Main10 encoding from HDR and SDR surfaces in MediaCodec, enforced dual 8-bit/10-bit `x265` entry points with HDR10 PQ static metadata, and preserved FLV reader compatibility for RTMP HDR `colorInfo`; extended MediaCodec Surface zero-copy decoding to 10-bit and HDR (Limited Range) streams in Media Source and Media Playlist (with automatic ByteBuffer fallback for Full Range), and fixed `GS_CS_SRGB_16F` framebuffer sRGB conversion and HLG mux metadata.
* **Multitrack Video & Dynamic Bitrate**: Added MediaCodec Multitrack Video and dynamic bitrate (DBR) support, Vulkan-backed GPU `vendor_id`/`device_id` reporting, and an opt-in desktop hardware compatibility mode; added negotiated MediaCodec recording rate-control display in Simple Output, real MediaCodec probing in Auto-Configuration Wizard, and common-timeline keyframe realignment after overload shedding.
* **Media Playlist & UVC Surface Hardware Decode**: Extracted shared MediaCodec Surface decode helpers to bring zero-copy Surface decoding to Media Playlist, and added H.264 / HEVC Surface hardware decoding for UVC capture devices (currently marked experimental).
* **Touch UX, Floating Windows & Settings Performance**: Added preview pinch-to-zoom/pan, selection-preserving drag-and-drop and touch scrolling in item views, localized text-edit context menus, and fixes for scrollbar long-press, `TouchCancel` accidental clicks, `AbsoluteSlider` interrupts, and floating-window z-order/focus contention; introduced lazy-loaded Settings pages and dialog reuse for much faster opens, plus dialog auto-fit and theme-save optimizations.
* **AAudio Routing & Lifecycle Hardening**: Simplified AAudio properties, added legacy device-identity migration and fast recovery from transient reroutes, fixed Camera2 session leaks on rapid scene switches, added automatic startup pruning of stale `bundled-plugins` directories from earlier versions, synced 21 locales, and hardened build-directory isolation.

## v0.3.1

* **Notification Quick Actions & Floating Quick Controls**: Added foreground-service notification quick actions and a `SYSTEM_ALERT_WINDOW` floating bubble/control pill (Stream, Record, Pause/Resume, Save Replay, Settings, Open Main UI); floating controls stay visible by default during screen capture in a low-profile edge-tucked style (with an optional auto-hide toggle in Settings), alongside background keepalive watchdog hardening and non-modal background alert notifications.
* **Screen Capture Native `AImageReader` GPU Refactor & Audio Hardening**: Refactored Android screen capture to acquire `AHardwareBuffer` natively with automatic CPU fallback on sustained failures, simplified properties, and clarified Surface ownership; preserved system audio capture across capture surface/orientation rebuilds, drained audio callbacks before unload, and fixed consent state lockups on failed token acquisition or proxy activity teardown.
* **Android Browser Source Overhaul**: Switched the browser plugin to direct JNI with unified RGBA frame acquisition, aligned default URL/CSS with desktop OBS Browser Source, and added scene lifecycle hooks, custom FPS control, and all six OBS browser page permission levels.
* **Unified Plugin JNI, Camera2 & NDI Hardening**: Introduced shared `android-common/plugin-jni.hpp`, unified Camera2 hosting in Java (defaulting to 1080p/30fps while preserving selected modes during fallback), connected Screen and NDI plugins directly to their Java hosts, and fixed an NDI start-failure UAF plus camera/screen cross-thread state synchronization.
* **WHIP Pacing, Stability & Android UI Insets**: Added Android WHIP RTP pacing and keyframe header injection, hardened teardown concurrency, malformed SDP handling, and RTP duration clamping; enabled `ExpandedClientAreaHint` while excluding system gesture zones and hardened nested-layout dialog wrapping for `obs-websocket` and oversized dialogs.
* **Rendering, Stability & Qt 6.12 Android QPA Fixes**: Added GLES 3D texture shader support (`sampler3D`/`obs_load_3d`) and BGRA R/B channel swap for PNG LUT volume textures; fixed `obs_reset_video` graphics leak, PBO unmap error paths, invalid `EGLSurface` fallback, and `content://` SAF remuxing; fixed extra/custom dock drag crashes, projector touch context menu, external display JNI callback lifetime races, Android Safe Mode restart (`--safe-mode`), and Qt 6.12 `AndroidDeadlockProtector` `qFatal` crashes between IME/drag callbacks and `eglSurface()`.
* **CI & Build Script Parity**: Added fail-fast release secret validation and `release_tag` support for manual releases, enabled `--native-dir` verification in `package-android-apk.py`, and aligned Windows/WSL build scripts with CI.

## v0.3.0

* **OBS Studio 33.0.3 Upgrade**: Updated the upstream OBS Studio baseline to `33.0.3`.
* **In-Process FFmpeg Mux, Remux & Multi-Protocol Streaming**: Implemented `android-inproc-mux` inside the Android sandbox, unlocking outbound `SRT`, `RIST`, `WHIP` (WebRTC via native `obs-webrtc`), and `HLS` streaming, full recording containers (`MKV`, `FLV`, `MP4`, `MOV`, `MPEG-TS`, Custom FFmpeg), Replay Buffer, and SAF-aware **Remux Recordings**.
* **Camera2 GPU Zero-Copy & 60+ fps High-Speed Capture**: Added **GPU Zero-Copy Passthrough** (with automatic CPU fallback) and a Java high-speed session bridge for 60+ fps canvases; added optical lens labels (Ultra-Wide / Wide / Standard / Telephoto), live **Zoom Ratio** control without interrupting video, resolved Auto resolution/FPS readout, and event-driven dynamic FPS renegotiation matching canvas rate.
* **obs-websocket, Lua Scripting & FDK-AAC**: Bundled **obs-websocket** for remote control, **LuaJIT / `obslua`** scripting (`Tools → Scripts`), Android **Automatic Scene Switcher**, and the **FDK-AAC** audio encoder, along with cleartext HTTP manifest support and APK `DT_NEEDED` verification.
* **External HDMI/DP Presentation Projector**: Added full-screen external HDMI/DP display projection via Android `Presentation` with saved display identity, plus draggable windowed projectors and floating Stats that stay above the main window when active.
* **Media Playlist Source**: Added **Media Playlist** with Android SAF folder expansion, shuffle, visibility playback behaviors, and default MediaCodec hardware decoding.
* **UVC H.264 / HEVC Hardware Decode & Planar YUV MJPEG**: Added a dedicated Android MediaCodec H.264/HEVC decoder for compressed UVC streams, optimized MJPEG decoding directly to planar YUV (with BGRA fallback), included chroma in MJPEG black-frame detection, and fixed `libuvc` compatibility issues.
* **Screen Capture & UI/UX Refinements**: Added live negotiated FPS readout and **Show touch cursor** (system Show taps with ADB/Shizuku `WRITE_SECURE_SETTINGS` auto-control and Developer Options shortcut), reduced idle polling and hardened capture recovery, added touch-scrollable editable lists, standalone **Floating Stats**, pre-show dialog fitting, JNI-pushed browser audio preserving Web Audio sample rates, and default hardware video encoder selection out of the box.

## v0.2.11

* **Screen Capture Upgrades**: Added custom VirtualDisplay resolution, dynamic fill scaling, and custom FPS options (with descending presets); refactored screen audio to push directly via JNI and hardened rotation sizing and bounds.
* **Cold Start, Theme Sync & Dock Upgrades**: Sped up cold start, fixed startup surface flicker and occasional cold-start black screen, synced Android splash screen and system bars with the active OBS theme, fixed the Controls hamburger icon color after switching themes, added free drag-to-tabify merging for any number of docks on both phones and tablets, and persisted dock layouts, active scenes, and UI toggles when backgrounding/swiping away the app.
* **Touch & Browser Improvements**: Added two-finger pinch-to-zoom to the Android browser source and enlarged touch targets for preview handles and transition buttons.
* **NDI, Audio & URI Stability**: Fixed NDI `NsdManager` extra-IP discovery, hardened NDI parsing, AAudio callbacks, and foreground service sync, and preserved percent-encoded `content://` URIs across file pickers.
* **MediaCodec CQ Capability Detection**: Probed active hardware encoder components for `BITRATE_MODE_CQ` and a valid quality range at the configured output resolution, disabling CQ in Settings with a clear tooltip and error message when unsupported, and added null guards for `getComplexityRange()` / `getQualityRange()`.
* **Build & Packaging Maintenance**: Extracted a shared Android APK packaging script, optimized Windows local NDK/ccache builds, and hardened signing and verification scripts.

## v0.2.10

* **MediaCodec Hardware Encoder Compatibility**: Added relaxed hardware fallback probing via real `configure()` for devices with quirky capability declarations, detailed capability logs, and clearer per-cause error messages.
* **MediaCodec Surface Decoding Fixes**: Fixed EGLImage import, acquire-fence handling, and GL texture/FBO cleanup on Android; added a MediaCodec Surface zero-copy toggle and staged diagnostic logs for media sources.
* **NDI®|HX Hardware Decoding & Safety**: Added MediaCodec hardware decoding for NDI®|HX, fixed IME input for extra IPs, and restricted NDI runtime loading to app-private storage.
* **Browser, Screen Capture & Streaming Defaults**: Added Back/Refresh buttons and touch gestures to browser Interact, fixed landscape screen-capture sizing and consent error handling, and defaulted streaming service to Custom.
* **Studio Mode Stacked Layout**: Added an "Enable portrait/vertical layout" toggle to the Studio Mode transition `⋮` menu (synced with General Settings) so tablets can switch to a compact top/bottom layout for larger 16:9 previews, and fixed a Qt focus crash when switching back to side-by-side.
* **Code & CI Maintenance**: Modularized Android frontend and Java host classes, unified JNI context and manifest versioning, and updated CI toolchains to JDK 21.

## v0.2.9

* **UVC Low-Latency Smoothing**: Added time-budgeted buffering with automatic backlog recovery and upgraded batch timestamp smoothing, significantly improving capture smoothness and stall recovery.
* **UVC Controls & Safe USB Eject**: Split UVC settings into cascading Format → Resolution → Frame Rate selectors, aligned `libuvc` frame-rate locking with the native engine, filtered non-video USB devices on auto-select, and added Safe Eject / Reconnect for UVC and Nikon USB sources while fixing repeated USB permission prompts.
* **Browser Desktop Mode**: Added Desktop Mode (with Client Hints and desktop-scale viewport) and Fit Width options to the Android browser source.
* **NDI® & Maintenance**: Linked NDI® Settings directly to the official NDI v6 Android SDK archive, deduplicated discovered NDI sources, hardened USB/storage bridges, and cleaned up Android plugin docs and SPDX headers.

## v0.2.8

* **UVC Dual-Backend & Large-Payload Bulk Support**: Added selectable Built-in Native (default) and Android-hardened `libuvc 0.0.9` backends with instant mode refresh; added large-payload Bulk reassembly with ZLP handling, `UYVY` support, `P010` capability filtering, refreshed USB permission paths after replug, and hardened `libuvc` teardown and fallback.
* **Native NDI® LAN I/O (BYOR)**: Added NDI® Input Source (mDNS + manual IP discovery) and Main Program NDI® Output with an in-app official `libndi.so` importer.
* **Keep Screen On & UVC YUV Polish**: Added a keep-screen-on toggle for long sessions and refined UVC YUV lock / lowest-latency option hints.

## v0.2.7

* **UVC Isochronous Capture**: Added UVC isochronous transfer support alongside hardened Bulk transfers and safer USB disconnect cleanup.
* **SRT Playback Stability**: Improved MediaCodec Surface decoding and GPU synchronization when pulling SRT streams in Media Source.
* **Color Range & Encoder Fallbacks**: Added `Limited / Full` probing per color space and bitrate mode, with graceful fallback to ByteBuffer YUV or software encoding (plus UI and status-bar notices) when Full Range or HDR Main10 isn't supported in hardware.
* **UI Rendering Efficiency**: Added Android RHI `BackingStore` partial dirty-region uploads and snapshot-based partial repaints for `VolumeMeter`, `MediaControls`, and `AbsoluteSlider`, lowering idle and active-mixer CPU overhead.
* **About Dialog & Visuals**: Updated About dialog info and `AUTHORS` packaging, refreshed bilingual READMEs, and added annotated WebP UI documentation previews.

## v0.2.6

* **In-App Update Checker**: Added automatic startup and manual GitHub Releases update checks.
* **Hardened UVC Audio Auto-Match**: Matched companion UAC audio endpoints strictly by USB path topology and `VID:PID`, moving audio retry work off the video capture thread.
* **Media Source Upgrades**: Enabled zero-copy MediaCodec Surface decode, improved P010 HDR, async filters, and end-frame retention, and redacted stream URLs / FFmpeg options from logs.
* **RTMP Disconnect Cleanup**: Fixed RTMP disconnect cleanup and buffered control packet handling.

## v0.2.5

* **Qt 6.12.0 LTS Upgrade**: Upgraded the Android UI stack to Qt 6.12.0 for faster settings dialogs and smoother combo-box scrolling.
* **MediaProjection / HDR / SAF Polish**: Added Android 14+ single-app capture resize handling and alpha compositing, 10-bit HDR (`Rec. 2100 PQ/HLG` + `P010`/`I010`), and SAF export/import for profiles and scene collections.
* **SRT Media Ingest**: Bundled MbedTLS, SRT, librist, and libxml2 into the Android dependency chain.
* **Phone Compact & Studio Mode**: Stabilized top/bottom Studio Mode on phones while keeping media playback controls accessible in the compact toolbar.
