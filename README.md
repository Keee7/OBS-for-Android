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
    <b>Live Streaming &amp; Recording Studio for Android</b><br />
    <sub>Based on OBS Studio 33 · Hardware Encoding · Multi-Source Capture · Third-Party Plugins · Phone &amp; Tablet UI</sub>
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
    <a href="https://github.com/Keee7/OBS-for-Android/releases"><b>Download APK</b></a> &nbsp;•&nbsp;
    <a href="https://keee7.github.io/OBS-for-Android/en/"><b>User Guide</b></a> &nbsp;•&nbsp;
    <a href="https://keee7.github.io/OBS-for-Android-Plugins/?lang=en"><b>Plugin Directory</b></a>
  </p>

</div>

---

An independent community Android port of [OBS Studio](https://github.com/obsproject/obs-studio) (`v33`), built upon [cunminF/OBS_for_Android](https://github.com/cunminF/OBS_for_Android). It brings full scene compositing, multi-source capture, local recording, and live streaming to Android phones and tablets.

## Core Features

### Streaming, Recording & Video

| Feature | Highlights |
| --- | --- |
| **Hardware Encoding** | Smooth zero-copy hardware H.264, HEVC (including Main10), AV1, and VP9 encoding with Multitrack Video &amp; dynamic bitrate (DBR), plus software fallbacks (`x264`, `x265`, `AV1`). |
| **Multi-Protocol Streaming** | Stream over `RTMP(S)`, `SRT`, `RIST`, `WHIP` (WebRTC), and `HLS`. |
| **Flexible Recording** | Record to `Hybrid MP4/MOV`, `MKV`, `MP4`, `FLV`, and `MPEG-TS` directly into shared folders (e.g. `Movies/OBS`), with Replay Buffer and built-in Remux. |
| **10-bit HDR** | Rec. 2100 PQ / HLG compositing, 10-bit HDR recording/streaming, and 10-bit/HDR Surface hardware decoding on supported devices. |

### Capture, Audio & Media

| Feature | Highlights |
| --- | --- |
| **Screen &amp; App Capture** | Capture the full screen or a single app (Android 14+) along with internal system audio, custom FPS, and optional touch cursor display. |
| **Cameras &amp; USB Capture** | Built-in cameras (lens switching, live zoom, and Android 13+ 10-bit HDR), USB UVC webcams &amp; capture cards (with matched USB audio), and Nikon Z-series live view. |
| **Browser Source** | Add live web pages, overlays, or local HTML with transparent backgrounds, touch interaction, and OBS mixer audio control. |
| **Media &amp; Network Feeds** | Play local video/audio files, folder playlists, or live network streams (`HTTP`, `HLS`, `DASH`, `RTSP`, `RTMP`, `SRT`, `RIST`). |
| **NDI® LAN I/O** | Send and receive NDI® streams over local Wi-Fi/Ethernet (import official Android `libndi.so` in-app). |
| **Audio Input** | Low-latency capture from built-in microphones, wired headsets, and USB audio interfaces. |

### Android Experience & Automation

| Feature | Highlights |
| --- | --- |
| **Adaptive Phone &amp; Tablet UI** | Automatically switches between a full multi-dock workspace on tablets and a compact landscape layout on phones, with split-screen and floating window support. |
| **Quick &amp; System Controls** | Control streaming, recording, and replay saves via notification actions, a floating bubble, Android Quick Settings tiles, or launcher shortcuts (including Safe Mode). |
| **Third-Party Plugins** | Install `.obsplugin` native and Qt UI plugins with pre-install static validation, version rollback, automatic crash recovery, Safe Mode, and the [Plugin Directory](https://keee7.github.io/OBS-for-Android-Plugins/?lang=en). |
| **External Display Output** | Send a clean full-screen projector view to external HDMI/DP monitors or TVs. |
| **Remote &amp; Scripting** | Built-in **obs-websocket** for remote control, **Lua** scripting (`Tools → Scripts`), and **Auto Scene Switcher**. |

## Interface Preview

<div align="center">

<p><b>Tablet</b> — Full multi-dock workspace</p>

<img src="assets/screenshot-tablet.webp" alt="OBS for Android Tablet Landscape Workspace" width="92%" />

<br /><br />

<p><b>Phone</b> — Adaptive compact landscape layout</p>

<img src="assets/screenshot-phone.webp" alt="OBS for Android Phone Compact Landscape Layout" width="92%" />

</div>

## Requirements

* **Device**: Android 10 or newer (`arm64-v8a` 64-bit).
* **Notes**: Android System WebView is required for Browser Source. Available hardware codecs and 10-bit HDR depend on your device.

## Quick Start

1. **Install**: Download the latest APK from [Releases](https://github.com/Keee7/OBS-for-Android/releases) and install it on your device (or build from source via [BUILDING.md](BUILDING.md)).
2. **Add Sources**: Tap **+** in the Sources dock to add **Screen Capture**, **Built-in Camera**, **USB Camera**, **Browser**, or **Media Source**.
3. **Stream or Record**: Hardware encoding is enabled by default. Choose a save folder (e.g. `Movies/OBS`) or enter your stream server URL &amp; key in **Settings**, then hit **Start Recording** or **Start Streaming**.

> New to OBS on Android? Check the [User Guide](https://keee7.github.io/OBS-for-Android/en/) for a step-by-step walkthrough.

## Documentation & License

* **User Guide**: [English Guide](https://keee7.github.io/OBS-for-Android/en/) ([中文教程](https://keee7.github.io/OBS-for-Android/)) — Setup, sources, streaming, recording, and troubleshooting
* **Plugin Directory**: [Online Plugin Directory](https://keee7.github.io/OBS-for-Android-Plugins/?lang=en) ([Registry Repo](https://github.com/Keee7/OBS-for-Android-Plugins)) — Browse ABI-verified `.obsplugin` packages, track porting status, and submit plugins
* **Build Guide**: [BUILDING.md](BUILDING.md) — Building the APK from source
* **Architecture**: [IMPLEMENTATION_ANDROID.md](IMPLEMENTATION_ANDROID.md) — Technical design and Android implementation details
* **Contributing**: [CONTRIBUTING.md](CONTRIBUTING.md) — Bug reports and pull requests
* **Notices**: [NOTICE.md](NOTICE.md) — Third-party licenses and trademarks

Licensed under **GPL-2.0-or-later** ([LICENSE](LICENSE)). This is an independent community port and is not affiliated with the OBS Project.
