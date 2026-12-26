# Building OBS for Android

**English** | [简体中文](BUILDING_CN.md)

---

This guide covers building OBS for Android via GitHub Actions CI, on Ubuntu / WSL2, and on native Windows.

* **Target Architecture**: `arm64-v8a`
* **Android API**: Min SDK `29` (Android 10), Target SDK `35`, Compile SDK `36`
* **Default Package ID**: `com.obsproject.studio`

> **Recommended route**: For a first-time local build on Ubuntu / WSL2, use **`scripts/ci-build-android.sh`** — it automatically fetches and builds all native dependencies, `libdatachannel` (WHIP), and `obs-websocket`. For day-to-day incremental builds, use **`scripts/build-frontend-apk-wsl.sh`** or **`scripts/build-frontend-apk-windows.ps1`**.

## Build Routes

| Route | Host Environment | Output Artifact | Best For |
| --- | --- | --- | --- |
| **GitHub Actions** | Hosted `ubuntu-24.04` | `obs-android-apk-<sha>` workflow artifact | Automated CI & releases |
| **CI Build Script** | Ubuntu 24.04 / WSL2 | `build-fe-arm64-v8a-ci/` (see `.final-apk-path`) | First-time local end-to-end build |
| **WSL / Linux Incremental** | Ubuntu / WSL2 with prebuilt deps | `releases/OBS-Android-arm64-v8a-wsl-*.apk` | Day-to-day local iteration |
| **Native Windows** | Windows 10/11 + PowerShell (+ MSYS2 for deps) | `releases/OBS-Android-arm64-obs-*.apk` | Native Windows cross-compilation |

## Toolchain Requirements

Shared default versions are tracked in [scripts/toolchain-versions.env](scripts/toolchain-versions.env); third-party native dependency versions are tracked in [deps-android/versions.sh](deps-android/versions.sh).

* **Android SDK**: Platform `android-36`, Build-Tools `36.0.0`, Platform-Tools (`adb`)
* **Android NDK**: `r30` (`30.0.16248370`)
* **Qt**: `6.12.0` (`android_arm64_v8a` + matching host Qt with `androiddeployqt`)
* **Java**: JDK `21`
* **Gradle**: `9.5.1`
* **Build Tools**: CMake `3.31.6` (minimum `3.28+`), Ninja, **SWIG** (required for Lua scripting), Python 3, optional `ccache`
* **Windows Native Deps Only**: MSYS2 (for building native dependencies with `scripts/build-deps-windows.sh`)

---

## 1. Ubuntu / WSL2 — One-Stop CI Build Script (Recommended)

### Step 1: Install Host Packages & Toolchain

First install the [Android SDK command-line tools](https://developer.android.com/tools/sdkmanager) into `$HOME/Android/Sdk/cmdline-tools/latest` and unpack [Gradle 9.5.1](https://gradle.org/releases/) into `$HOME/toolchain` (adjust paths below if installed elsewhere).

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

### Step 2: Run the Build

From the repository root, run:

```sh
bash scripts/ci-build-android.sh
cat build-fe-arm64-v8a-ci/.final-apk-path
```

* Run `bash scripts/ci-build-android.sh configure` to validate CMake configuration only.
* By default, without `SIGN_KEYSTORE`, this script outputs an **unsigned** APK. To produce an installable debug-signed APK right away, pass the repository's public development keystore:
  ```sh
  SIGN_KEYSTORE=scripts/signing/debug.keystore \
  SIGN_KEY_ALIAS=androiddebugkey \
  SIGN_STORE_PASS=android \
  SIGN_KEY_PASS=android \
    bash scripts/ci-build-android.sh
  ```

---

## 2. WSL / Linux — Incremental Local Build

Once the toolchain and native dependencies are in place, use [scripts/build-frontend-apk-wsl.sh](scripts/build-frontend-apk-wsl.sh) for fast day-to-day rebuilds.

### External Sources Required

Unlike `ci-build-android.sh`, the local WSL and Windows scripts expect `libdatachannel` (`v0.24.2`, with submodules, for WHIP) and `obs-websocket` + `obs-websocket-deps` to already exist locally:

* Default lookup directory: `../build-tools/sources/` (`libdatachannel*`, `obs-websocket`, `obs-websocket-deps`)
* Or override via environment variables:
  * `OBS_ANDROID_LIBDATACHANNEL_SOURCE`
  * `OBS_ANDROID_WEBSOCKET_SOURCE`
  * `OBS_ANDROID_WEBSOCKET_DEPS_DIR`

*(Tip: running `scripts/ci-build-android.sh` once automatically clones and patches these into `../obs-dl/`, which you can reuse via those environment variables.)*

### Build Commands

```sh
export ANDROID_SDK_ROOT="$HOME/Android/Sdk"
export NDK_ROOT="$ANDROID_SDK_ROOT/ndk/30.0.16248370"
export QT_DIR="$HOME/Qt/6.12.0"
export QT_HOST_PATH="$QT_DIR/gcc_64"
export JAVA_HOME=/usr/lib/jvm/java-21-openjdk-amd64
export GRADLE_BIN="$HOME/toolchain/gradle-9.5.1/bin"

# First time only (or when deps change):
bash deps-android/fetch.sh
NDK="$NDK_ROOT" bash deps-android/build.sh arm64-v8a

# Build, package, and sign APK into releases/:
bash scripts/build-frontend-apk-wsl.sh
```

### Script Options

| Option / Env Var | Description |
| --- | --- |
| `configure` | Run CMake configure only |
| `build` / `all` | Configure, build, package, sign, and verify APK (default) |
| `--skip-verify` (`SKIP_VERIFY=1`) | Skip Gradle `lintVitalRelease` and post-build APK verification |
| `-j N` / `--jobs N` (`JOBS=N`) | Parallel Ninja build jobs (defaults to `nproc`) |
| `--no-ccache` (`USE_CCACHE=0`) | Disable `ccache` (auto-enabled when `ccache` is on `PATH`; `CCACHE_DIR` defaults to `$HOME/.ccache`) |

---

## 3. Native Windows Build

### Step 1: Tool & Dependency Layout

[scripts/build-frontend-apk-windows.ps1](scripts/build-frontend-apk-windows.ps1) accepts `-ToolsRoot` (defaults to `../build-tools` adjacent to the repository) and respects `ANDROID_SDK_ROOT`, `ANDROID_NDK_ROOT`, and `JAVA_HOME` when already set:

```text
build-tools/
  android-sdk/                     # platforms/android-36, build-tools/36.0.0, optional ndk/30.0.16248370/
  ndk/android-ndk-r30/             # Fallback NDK r30 if android-sdk/ndk/30.0.16248370 is absent
  Qt/6.12.0/android_arm64_v8a/     # Qt Android ARM64
  Qt/6.12.0/msvc2022_64/           # Host Qt (with bin/androiddeployqt.exe)
  jdk-21/                          # JDK 21 (or jdk-21.x; falls back to jdk-17*)
  gradle/gradle-9.5.1/             # Gradle
  cmake/cmake-3.31.6-windows-x86_64/
  ninja/                           # ninja.exe
  ccache/ccache.exe                # Optional compiler cache (or on PATH)
  android-deps-ffmpeg8/arm64-v8a/  # Precompiled ARM64 native headers & libraries (incl. nlohmann_json 3.11+)
  sources/
    libdatachannel*/               # libdatachannel v0.24.2 with submodules (for WHIP)
    obs-websocket/                 # obs-websocket source (with Android ConnectInfo patch)
    obs-websocket-deps/            # json, asio, websocketpp, qrcodegencpp
```

Ensure `swig` is also available on `PATH` for Lua scripting. To build or refresh Windows native dependencies under MSYS2, use [scripts/build-deps-windows.sh](scripts/build-deps-windows.sh).

### Step 2: Compile & Package

Run in PowerShell (pass `-DebugSigning` for local test builds):

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/build-frontend-apk-windows.ps1 `
  -Action all -ToolsRoot D:/build-tools -DebugSigning
```

### Script Options

| Parameter | Description |
| --- | --- |
| `-Action <mode>` | `configure` (toolchain & CMake check), `build` (native C/C++ only), `package` (incremental build + Gradle packaging + 16 KB alignment + signing), `all` (full pipeline, default) |
| `-ToolsRoot <path>` | Root directory of the Windows toolchain layout |
| `-DebugSigning` | Sign with the repository's public development key (required unless a release signing config is provided) |
| `-SigningConfigFile <path>` | Path to release signing config (also reads `OBS_ANDROID_SIGNING_CONFIG`) |
| `-SkipVerify` | Skip `lintVitalRelease` and post-build checks (`apksigner`, `zipalign`, `verify-android-apk.py`) for faster local iteration |
| `-Jobs <N>` | Parallel compilation jobs (defaults to logical CPU count) |
| `-NativeDeps <path>` | Override the precompiled ARM64 dependency prefix |
| `-AntutuPackage` | Disguise the application ID as `com.antutu.ABenchMark` to trigger peak device performance scheduling (Java/JNI namespace remains `com.obsproject.studio`) |
| `-QtVersion`, `-GradleVersion`, `-CompileSdkVersion` | Override default versions from [scripts/toolchain-versions.env](scripts/toolchain-versions.env) |

`ccache` is enabled automatically when found on `PATH` or at `<ToolsRoot>/ccache/ccache.exe` (`CCACHE_DIR` defaults to `<ToolsRoot>/ccache-cache`). Output APKs are written to `releases/`.

---

## 4. Signing & Release Packaging

* **Development / PR builds**: Use the repository's public development key (`scripts/signing/debug.keystore`). `build-frontend-apk-wsl.sh` uses it automatically; on Windows pass `-DebugSigning`.
* **Release builds (Windows)**:
  1. Set `OBS_ANDROID_SIGNING_CONFIG` or pass `-SigningConfigFile <path>`.
  2. Provide a JSON or key-value file containing `ANDROID_KEYSTORE_BASE64`, `ANDROID_KEY_ALIAS`, `ANDROID_KEYSTORE_PASSWORD`, and `ANDROID_KEY_PASSWORD`.
  3. Passwords are passed to `apksigner` via process environment variables and are never logged or committed.
* **Release builds (`ci-build-android.sh`)**: Generate a keystore with [scripts/generate-release-key.sh](scripts/generate-release-key.sh) and export `SIGN_KEYSTORE`, `SIGN_KEY_ALIAS`, `SIGN_STORE_PASS`, and `SIGN_KEY_PASS`.
* **GitHub Actions CI**: Forks can run **Build Android APK** directly (`signing_mode=auto` falls back to `scripts/signing/debug.keystore`). For signed releases (`v*` tags or `create_release=true`), add the 4 secrets printed by [scripts/generate-release-key.sh](scripts/generate-release-key.sh) (`ANDROID_KEYSTORE_BASE64`, `ANDROID_KEY_ALIAS`, `ANDROID_KEYSTORE_PASSWORD`, `ANDROID_KEY_PASSWORD`) in repository **Settings → Secrets and variables → Actions**.

---

<details>
<summary><b>Updating Legacy Dependency Prefixes (Optional)</b></summary>

Fresh builds via `deps-android/build.sh` already include all required packages. If you are reusing an older prebuilt dependency prefix:

* **Missing `nlohmann_json`**: Install `nlohmann_json` (`3.11+`) CMake package into the prefix.
* **Add AV1 software decoder (`libaom`)**:
  ```sh
  NDK="$NDK_ROOT" bash deps-android/build.sh arm64-v8a aom ffmpeg --clean
  ```
* **Add HTTPS / SRT / RIST / DASH network playback** (requires `meson` on the host):
  ```sh
  bash deps-android/fetch.sh
  NDK="$NDK_ROOT" bash deps-android/build.sh arm64-v8a ffmpeg
  ```
* **Add 10-bit `x265` and high-bit-depth `libaom`**:
  ```sh
  NDK="$NDK_ROOT" bash deps-android/build.sh arm64-v8a x265 aom ffmpeg
  ```
* **Windows legacy prefix**: Rebuild `aom` and `ffmpeg` via [scripts/build-deps-windows.sh](scripts/build-deps-windows.sh) with `mbedtls`, `srt`, `cJSON`, `librist`, and `libxml2` archives from [deps-android/versions.sh](deps-android/versions.sh) under `SOURCES_ROOT`.

* **Multilib `x265` requirement for Android Main10 software encoding**: FFmpeg's Android `libx265` wrapper needs an `x265` archive that exports both 8-bit and 10-bit API entry points. CMake configure inspects the selected `libx265.a` symbols and fails if either entry point is missing (for example an 8-bit-only prebuilt prefix). On Windows, [scripts/build-deps-windows.sh](scripts/build-deps-windows.sh) with the `x265` target produces the 8+10-bit multilib archive. To avoid touching prefixes shared by other checkouts, copy a complete dependency prefix to a checkout-isolated persistent directory and run that target with `OUTPUT_PREFIX` pointing at the copy (set `WORK_ROOT` and `LLVM_BIN` to space-free paths), for example:

  ```sh
  WORK_ROOT=/path/without/spaces/work \
  SYSROOT=/path/to/ndk/toolchains/llvm/prebuilt/windows-x86_64/sysroot \
  LLVM_BIN=/path/to/ndk/toolchains/llvm/prebuilt/windows-x86_64/bin \
  SOURCES_ROOT=/path/to/build-tools/sources \
  OUTPUT_PREFIX=/path/to/isolated-prefix/arm64-v8a \
  bash scripts/build-deps-windows.sh x265
  ```

  Select the prefix with `-NativeDeps <isolated-prefix>/arm64-v8a` or set `OBS_ANDROID_NATIVE_DEPS`. The command-line argument takes precedence. Without either override, Windows tries `android-deps-ffmpeg8/arm64-v8a` first. If that prefix lacks multilib x265, the script checks only `android-deps-<checkout>-multilib/arm64-v8a` under `ToolsRoot`. The checkout name comes from the repository directory with any leading `OBS_for_Android-` removed. For example, `OBS_for_Android-review` uses `android-deps-review-multilib/arm64-v8a`. Use a fresh build directory when switching prefixes to avoid reusing cached FFmpeg paths.

</details>

### HDR RTMP `colorInfo` Compatibility (Android)

Android sends `colorInfo` by default. If a receiver cannot parse this packet, set `HdrRtmpColorInfoCompat=true` under `[Output]` in the active profile’s `basic.ini`. This skips the packet for single-track HEVC PQ output only. Verify that the encoder supplies the required color information and HDR10 metadata in the bitstream before enabling this option. SDR, HLG, multitrack streams and desktop builds retain their normal behavior.
