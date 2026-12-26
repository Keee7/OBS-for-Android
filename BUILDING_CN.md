# 构建 OBS for Android

[English](BUILDING.md) | **简体中文**

---

本文档说明如何在 GitHub Actions CI、Ubuntu / WSL2 以及原生 Windows 环境下编译并打包 OBS for Android。

* **目标架构**：`arm64-v8a`
* **Android API**：最低 Android 10（API `29`），目标 SDK `35`，编译 SDK `36`
* **默认包名**：`com.obsproject.studio`

> **推荐路线**：首次在 Ubuntu / WSL2 本地从零构建，建议直接使用 **`scripts/ci-build-android.sh`**（会自动拉取并编译所有原生依赖、`libdatachannel` 和 `obs-websocket`）；日常增量开发则使用 **`scripts/build-frontend-apk-wsl.sh`** 或 **`scripts/build-frontend-apk-windows.ps1`**。

## 构建方式概览

| 构建途径 | 宿主环境 | 输出产物 | 适用场景 |
| --- | --- | --- | --- |
| **GitHub Actions** | 托管 `ubuntu-24.04` | 工作流产物 `obs-android-apk-<sha>` | 自动化 CI 与版本发布 |
| **CI 一键构建脚本** | Ubuntu 24.04 / WSL2 | `build-fe-arm64-v8a-ci/`（见 `.final-apk-path`） | 首次本地完整构建 |
| **WSL / Linux 增量构建** | 已备好依赖前缀的 Ubuntu / WSL2 | `releases/OBS-Android-arm64-v8a-wsl-*.apk` | 日常本地开发与调试 |
| **Windows 原生构建** | Windows 10/11 + PowerShell（依赖构建需 MSYS2） | `releases/OBS-Android-arm64-obs-*.apk` | 原生 Windows 交叉编译 |

## 工具链要求

默认工具链版本统一维护在 [scripts/toolchain-versions.env](scripts/toolchain-versions.env)，第三方原生依赖版本维护在 [deps-android/versions.sh](deps-android/versions.sh)。

* **Android SDK**：Platform `android-36`、Build-Tools `36.0.0`、Platform-Tools（`adb`）
* **Android NDK**：`r30`（`30.0.16248370`）
* **Qt**：`6.12.0`（`android_arm64_v8a` + 对应宿主 Qt，含 `androiddeployqt`）
* **Java**：JDK `21`
* **Gradle**：`9.5.1`
* **构建工具**：CMake `3.31.6`（最低 `3.28+`）、Ninja、**SWIG**（Lua 脚本编译必需）、Python 3、可选 `ccache`
* **仅 Windows 编译原生依赖时需要**：MSYS2（配合 `scripts/build-deps-windows.sh` 使用）

---

## 1. Ubuntu / WSL2 — CI 一键构建脚本（推荐首次构建）

### 第一步：安装宿主包与工具链

先将 [Android SDK 命令行工具](https://developer.android.com/tools/sdkmanager) 解压至 `$HOME/Android/Sdk/cmdline-tools/latest`，并将 [Gradle 9.5.1](https://gradle.org/releases/) 解压至 `$HOME/toolchain`（如路径不同请相应调整）。

```sh
sudo apt-get update
sudo apt-get install -y 7zip ninja-build meson build-essential curl unzip zip ca-certificates \
  patch pkg-config dpkg-dev autoconf automake libtool swig ccache python3-venv openjdk-21-jdk \
  libgl1-mesa-dev libegl1-mesa-dev libxkbcommon-dev

python3 -m venv "$HOME/.venvs/obs-android"
source "$HOME/.venvs/obs-android/bin/activate"
export JAVA_HOME=/usr/lib/jvm/java-21-openjdk-amd64
export ANDROID_SDK_ROOT="$HOME/Android/Sdk"
export QT_ROOT="$HOME/Qt"
export PATH="$HOME/toolchain/gradle-9.5.1/bin:$PATH"

python -m pip install 'cmake==3.31.6' aqtinstall
SDKMANAGER="$ANDROID_SDK_ROOT/cmdline-tools/latest/bin/sdkmanager"
"$SDKMANAGER" --sdk_root="$ANDROID_SDK_ROOT" --licenses
"$SDKMANAGER" --sdk_root="$ANDROID_SDK_ROOT" \
  "platform-tools" "platforms;android-36" "build-tools;36.0.0" "ndk;30.0.16248370"
aqt install-qt all_os android 6.12.0 android_arm64_v8a -O "$QT_ROOT"
aqt install-qt linux desktop 6.12.0 linux_gcc_64 -O "$QT_ROOT"
```

### 第二步：执行构建

在仓库根目录执行：

```sh
bash scripts/ci-build-android.sh
cat build-fe-arm64-v8a-ci/.final-apk-path
```

* 仅验证 CMake 配置时可运行 `bash scripts/ci-build-android.sh configure`。
* 未设置 `SIGN_KEYSTORE` 时默认产出**未签名** APK。如需直接生成可安装的开发签名包，可传入仓库公开开发密钥：
  ```sh
  SIGN_KEYSTORE=scripts/signing/debug.keystore \
  SIGN_KEY_ALIAS=androiddebugkey \
  SIGN_STORE_PASS=android \
  SIGN_KEY_PASS=android \
    bash scripts/ci-build-android.sh
  ```

---

## 2. WSL / Linux — 本地增量构建

工具链与依赖前缀就绪后，可使用 [scripts/build-frontend-apk-wsl.sh](scripts/build-frontend-apk-wsl.sh) 进行日常快速编译与打包。

### 所需的外部源码目录

与 `ci-build-android.sh` 不同，本地 WSL 和 Windows 脚本需要提前准备好 `libdatachannel`（`v0.24.2` 含子模块，用于 WHIP）以及 `obs-websocket` + `obs-websocket-deps`：

* 默认查找目录：`../build-tools/sources/`（包含 `libdatachannel*`、`obs-websocket`、`obs-websocket-deps`）
* 或通过环境变量指定：
  * `OBS_ANDROID_LIBDATACHANNEL_SOURCE`
  * `OBS_ANDROID_WEBSOCKET_SOURCE`
  * `OBS_ANDROID_WEBSOCKET_DEPS_DIR`

*（提示：运行过一次 `scripts/ci-build-android.sh` 后，这些源码会自动克隆并打好补丁保存在 `../obs-dl/`，可直接通过上述环境变量复用。）*

### 构建命令

```sh
export ANDROID_SDK_ROOT="$HOME/Android/Sdk"
export NDK_ROOT="$ANDROID_SDK_ROOT/ndk/30.0.16248370"
export QT_DIR="$HOME/Qt/6.12.0"
export QT_HOST_PATH="$QT_DIR/gcc_64"
export JAVA_HOME=/usr/lib/jvm/java-21-openjdk-amd64
export GRADLE_BIN="$HOME/toolchain/gradle-9.5.1/bin"

# 首次构建（或依赖版本更新时）：
bash deps-android/fetch.sh
NDK="$NDK_ROOT" bash deps-android/build.sh arm64-v8a

# 编译、打包并签名输出至 releases/：
bash scripts/build-frontend-apk-wsl.sh
```

### 常用参数

| 参数 / 环境变量 | 说明 |
| --- | --- |
| `configure` | 仅执行 CMake 配置检查 |
| `build` / `all` | 配置、编译、打包、签名并校验 APK（默认） |
| `--skip-verify`（`SKIP_VERIFY=1`） | 跳过 Gradle `lintVitalRelease` 与打包后 APK 校验 |
| `-j N` / `--jobs N`（`JOBS=N`） | 并行编译线程数（默认 `nproc`） |
| `--no-ccache`（`USE_CCACHE=0`） | 禁用 `ccache`（检测到 `PATH` 中有 `ccache` 时默认开启，`CCACHE_DIR` 默认 `$HOME/.ccache`） |

---

## 3. Windows 原生构建

### 第一步：准备工具链与依赖目录

[scripts/build-frontend-apk-windows.ps1](scripts/build-frontend-apk-windows.ps1) 通过 `-ToolsRoot` 指定工具目录（默认为仓库同级目录 `../build-tools`），并优先读取已设置的 `ANDROID_SDK_ROOT`、`ANDROID_NDK_ROOT` 和 `JAVA_HOME`：

```text
build-tools/
  android-sdk/                     # 包含 platforms/android-36、build-tools/36.0.0 与可选 ndk/30.0.16248370/
  ndk/android-ndk-r30/             # 未安装 android-sdk/ndk/30.0.16248370 时的回退目录
  Qt/6.12.0/android_arm64_v8a/     # Qt Android ARM64
  Qt/6.12.0/msvc2022_64/           # 宿主 Qt（含 bin/androiddeployqt.exe）
  jdk-21/                          # JDK 21（或 jdk-21.x；兼容回退到 jdk-17*）
  gradle/gradle-9.5.1/             # Gradle
  cmake/cmake-3.31.6-windows-x86_64/
  ninja/                           # ninja.exe
  ccache/ccache.exe                # 可选编译缓存（也可从 PATH 自动探测）
  android-deps-ffmpeg8/arm64-v8a/  # 预编译 ARM64 原生头文件与库（含 nlohmann_json 3.11+）
  sources/
    libdatachannel*/               # libdatachannel v0.24.2（含子模块，用于 WHIP）
    obs-websocket/                 # obs-websocket 源码（含 Android ConnectInfo 补丁）
    obs-websocket-deps/            # json、asio、websocketpp、qrcodegencpp
```

同时确保 `PATH` 中包含 `swig`（Lua 脚本编译必需）。如需在 Windows 下通过 MSYS2 构建或更新原生依赖，请使用 [scripts/build-deps-windows.sh](scripts/build-deps-windows.sh)。

### 第二步：编译与打包

在 PowerShell 中执行（本地测试请传入 `-DebugSigning`）：

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/build-frontend-apk-windows.ps1 `
  -Action all -ToolsRoot D:/build-tools -DebugSigning
```

### 常用参数

| 参数 | 说明 |
| --- | --- |
| `-Action <模式>` | `configure`（工具链与 CMake 检查）、`build`（仅编译原生 C/C++）、`package`（增量编译 + Gradle 打包 + 16 KB 对齐 + 签名）、`all`（完整流程，默认） |
| `-ToolsRoot <路径>` | Windows 工具链根目录 |
| `-DebugSigning` | 使用仓库公开开发密钥签名（未配置正式签名时必需） |
| `-SigningConfigFile <路径>` | 指定正式发布签名配置文件（也支持环境变量 `OBS_ANDROID_SIGNING_CONFIG`） |
| `-SkipVerify` | 跳过 `lintVitalRelease` 与成品校验（`apksigner`、`zipalign`、`verify-android-apk.py`），加快本地迭代 |
| `-Jobs <N>` | 并行编译线程数（默认逻辑 CPU 核心数） |
| `-NativeDeps <路径>` | 自定义 ARM64 原生依赖前缀目录 |
| `-AntutuPackage` | 将应用包名伪装为 `com.antutu.ABenchMark` 以触发设备最佳性能调度（Java/JNI 命名空间仍为 `com.obsproject.studio`） |
| `-QtVersion`、`-GradleVersion`、`-CompileSdkVersion` | 覆盖 [scripts/toolchain-versions.env](scripts/toolchain-versions.env) 中的默认版本 |

当 `PATH` 或 `<ToolsRoot>/ccache/ccache.exe` 存在时会自动启用 `ccache`（`CCACHE_DIR` 默认 `<ToolsRoot>/ccache-cache`）。最终 APK 输出至 `releases/` 目录。

---

## 4. 签名与发布配置

* **开发 / PR 构建**：使用仓库公开开发密钥（`scripts/signing/debug.keystore`）。`build-frontend-apk-wsl.sh` 默认使用该密钥；Windows 脚本传入 `-DebugSigning` 即可。
* **正式发布签名（Windows）**：
  1. 设置环境变量 `OBS_ANDROID_SIGNING_CONFIG`，或传入 `-SigningConfigFile <路径>`。
  2. 配置文件支持 JSON 或键值对格式，需包含 `ANDROID_KEYSTORE_BASE64`、`ANDROID_KEY_ALIAS`、`ANDROID_KEYSTORE_PASSWORD`、`ANDROID_KEY_PASSWORD`。
  3. 密钥口令仅通过进程环境变量传递给 `apksigner`，不会写入日志或提交至仓库。
* **正式发布签名（`ci-build-android.sh`）**：可使用 [scripts/generate-release-key.sh](scripts/generate-release-key.sh) 生成密钥，并通过 `SIGN_KEYSTORE`、`SIGN_KEY_ALIAS`、`SIGN_STORE_PASS`、`SIGN_KEY_PASS` 传入。
* **GitHub Actions CI**：Fork 仓库可直接手动运行 **Build Android APK**（`signing_mode=auto` 在未配 Secrets 时自动回退到 `scripts/signing/debug.keystore`）。如需发正式 Release（`v*` tag 或勾选 `create_release`），将 [scripts/generate-release-key.sh](scripts/generate-release-key.sh) 输出的 4 项写入仓库 **Settings → Secrets and variables → Actions**（`ANDROID_KEYSTORE_BASE64`、`ANDROID_KEY_ALIAS`、`ANDROID_KEYSTORE_PASSWORD`、`ANDROID_KEY_PASSWORD`）。

---

<details>
<summary><b>旧依赖前缀增量升级说明（可选）</b></summary>

使用 `deps-android/build.sh` 从零构建的新前缀已包含全部组件。仅在复用较旧的预编译依赖前缀时需要按需补编：

* **缺少 `nlohmann_json`**：在依赖前缀中安装 `nlohmann_json`（`3.11+`）CMake 包。
* **补齐 AV1 软件解码（`libaom`）**：
  ```sh
  NDK="$NDK_ROOT" bash deps-android/build.sh arm64-v8a aom ffmpeg --clean
  ```
* **补齐 HTTPS / SRT / RIST / DASH 拉流**（需宿主安装 `meson`）：
  ```sh
  bash deps-android/fetch.sh
  NDK="$NDK_ROOT" bash deps-android/build.sh arm64-v8a ffmpeg
  ```
* **补齐 10-bit `x265` 与高位深 `libaom`**：
  ```sh
  NDK="$NDK_ROOT" bash deps-android/build.sh arm64-v8a x265 aom ffmpeg
  ```
* **Windows 旧前缀**：使用 [scripts/build-deps-windows.sh](scripts/build-deps-windows.sh) 重编 `aom` 与 `ffmpeg`，并在 `SOURCES_ROOT` 下准备好 [deps-android/versions.sh](deps-android/versions.sh) 中列出的 `mbedtls`、`srt`、`cJSON`、`librist`、`libxml2` 源码包。

* **Android Main10 软件编码所需的多位深 `x265`**：FFmpeg 的 Android `libx265` 封装需要同时导出 8-bit 与 10-bit API 入口的 `x265` 静态库。CMake configure 会检查所选 `libx265.a` 的符号，缺少任一入口（例如仅含 8-bit 的旧预编译前缀）会直接失败。Windows 上可用 [scripts/build-deps-windows.sh](scripts/build-deps-windows.sh) 的 `x265` 目标生成 8+10-bit 多库合一归档。为避免修改其他工作区共享的前缀，可先复制一份完整依赖前缀到当前 checkout 隔离的持久目录，再用 `OUTPUT_PREFIX` 指向该副本运行该目标（`WORK_ROOT` 与 `LLVM_BIN` 需为无空格路径），例如：

  ```sh
  WORK_ROOT=/path/without/spaces/work \
  SYSROOT=/path/to/ndk/toolchains/llvm/prebuilt/windows-x86_64/sysroot \
  LLVM_BIN=/path/to/ndk/toolchains/llvm/prebuilt/windows-x86_64/bin \
  SOURCES_ROOT=/path/to/build-tools/sources \
  OUTPUT_PREFIX=/path/to/isolated-prefix/arm64-v8a \
  bash scripts/build-deps-windows.sh x265
  ```

  用 `-NativeDeps <isolated-prefix>/arm64-v8a` 或环境变量 `OBS_ANDROID_NATIVE_DEPS` 选择依赖目录，命令行参数优先。若两者均未设置，Windows 脚本先检查 `android-deps-ffmpeg8/arm64-v8a`。如果默认目录缺少多位深 x265，脚本只会尝试 `ToolsRoot` 下当前工作区对应的 `android-deps-<工作区名>-multilib/arm64-v8a`。工作区名取仓库目录名，并去掉开头的 `OBS_for_Android-`。例如，`OBS_for_Android-review` 对应 `android-deps-review-multilib/arm64-v8a`。切换依赖目录时，建议使用新的构建目录，避免复用旧的 FFmpeg 缓存路径。

</details>

### HDR RTMP `colorInfo` 兼容选项（Android）

Android 默认发送 `colorInfo`。如果接收端无法解析该包，可在当前配置的 `basic.ini` 的 `[Output]` 段设置 `HdrRtmpColorInfoCompat=true`。此选项只对单轨 HEVC PQ 输出省略该包。启用前请确认编码器在码流中提供所需的色彩信息和 HDR10 元数据。SDR、HLG、多轨流和桌面平台保持原有行为。
