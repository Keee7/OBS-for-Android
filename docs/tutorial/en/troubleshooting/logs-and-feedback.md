# Logs & Bug Reporting

When diagnosing crashes, black screens, or encoder failures, collect OBS's built-in logs and `adb logcat` captures, or isolate native plugins with **Plugin Manager**.

## 1. View & Export Logs Inside OBS

Open `☰` → **Help (H) → Log Files**:
* **View Current Log**: Inspect plugin loads, MediaCodec negotiations, and error traces from the current session.
* **Export Current Log / Export Last Log**: After an unexpected crash, relaunch OBS and export the **Last Log** to capture what happened right before the crash.

> [!CAUTION]
> Always inspect and remove **Stream Keys, account tokens, private LAN IPs, and personal paths** before posting logs on GitHub Issues or community chats.

## 2. Filter Subsystem Events with `adb logcat`

With USB debugging connected to a computer:

```sh
# Inspect MediaCodec hardware encoder events
adb logcat -v threadtime -d -s 'OBS-MediaCodec:*'

# Inspect screen capture, USB UVC, browser, camera, NDI, plugin installer, keep-alive, and display RHI
adb logcat -v threadtime -d -s 'OBS-screen:*' 'OBS-usb:*' 'OBS-browser:*' 'ObsCamera:*' 'OBS-ndi:*' 'OBS-PluginInstaller:*' 'OBS-keepalive:*' 'OBS-floating:*' 'OBS-storage:*' 'OBS-display:*'
```

## 3. Isolate Modules via Plugin Manager & Safe Mode

Open `☰` → **Tools (T) → Plugin Manager** to manage imported third-party `.obsplugin` packages (toggle, roll back, or uninstall) as well as Android's 5 optional native capture modules:

![Android Optional Modules in Plugin Manager](../../images/fig17-plugin-manager.webp)

* `android-audio` (AAudio Audio Input)
* `android-camera` (Built-in Camera Camera2)
* `android-capture` (USB UVC Capture)
* `android-screen` (Screen Capture MediaProjection)
* `nikon-source` (Nikon Z Series Direct USB)

* **Isolate a specific module**: Disable the suspected module, tap **Save**, and restart OBS to verify.
* **Recover from startup crashes**: Long-press the OBS Studio app icon on your home screen and choose **Safe Mode** (or open `☰` → **Help (H) → Restart in Safe Mode**) to launch with third-party plugins, scripts, and WebSocket paused (see [Plugins & Safe Mode](../advanced/plugins.md)).

## 4. What to Include When Reporting an Issue

Include your **device model, Android version, APK version, reproduction steps, and observed behavior**, and **strongly consider attaching a sanitized OBS log** (see [Contributing](https://github.com/Keee7/OBS-for-Android/blob/main/CONTRIBUTING.md#english)).
