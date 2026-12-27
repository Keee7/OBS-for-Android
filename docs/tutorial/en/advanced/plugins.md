# Plugins & Safe Mode

OBS for Android supports installing third-party native plugins via **`.obsplugin`** packages (custom sources, filters, transitions, outputs, or tools with custom UI docks). Use the official [Plugin Directory](https://keee7.github.io/OBS-for-Android-Plugins/?lang=en) to browse ABI-verified releases by host version, while the app provides pre-install static validation, version rollback, and automatic crash recovery.

## 1. Four Ways to Extend OBS on Android

Before installing anything, pick the extension type that fits your use case:

| Extension Type | Where to Manage | Best For |
| --- | --- | --- |
| **Third-Party Plugins (`.obsplugin`)** | `☰` → **Tools (T) → Plugin Manager** | Community or custom native Android plugins (filters, sources, custom docks, etc.) |
| **Built-in Optional Modules** | `☰` → **Tools (T) → Plugin Manager** | Toggling the 5 bundled Android native capture modules for troubleshooting |
| **NDI® Runtime (`libndi.so`)** | `☰` → **Tools (T) → NDI® Settings…** | Local-network video/audio I/O via the official NDI SDK (see [NDI® Guide](./ndi-and-recipes.md)) |
| **Lua Scripts (`.lua`)** | `☰` → **Tools (T) → Scripts** | Lightweight automation (timers, clocks, triggers) loaded directly without compiling |

> [!IMPORTANT]
> Desktop OBS plugins (Windows `.dll`, macOS `.plugin`, Linux `.so`) **cannot** be installed on Android. Third-party plugins must be built for Android `arm64-v8a` with the **OBS for Android Plugin SDK** and packaged as `.obsplugin` (or `.zip`).

## 2. Finding, Installing & Upgrading Third-Party Plugins

### Method 1: Install & Update Directly from the In-App Directory (Recommended)

OBS includes a built-in client for the official [Plugin Directory](https://keee7.github.io/OBS-for-Android-Plugins/?lang=en), letting you browse, install, and update plugins without leaving the app:

1. Open `☰` → **Tools (T) → Plugin Manager**.
2. Switch to the **Browse** tab to load the latest registry index, automatically checking ABI and Qt compatibility against your installed OBS build (including `obs-multi-rtmp`, `move-transition`, `source-record`, and `obs-shaderfilter`).
3. Tap **Details** to view descriptions, verification status (device-verified or statically passed), and changelogs, or tap **Install** directly. Downloads require HTTPS and enforce mandatory SHA-256 digest matching against the registry before opening the install confirmation dialog.

![In-App Plugin Directory in Plugin Manager](../../images/fig18-plugin-discover.webp)

4. To keep installed plugins up to date, open the **Updates** tab and tap **Check for Updates** to upgrade to new versions or rebuilds in one tap (if offline, OBS gracefully falls back to the last cached directory snapshot; tap **Web Directory** anytime to open the full website and porting tracker in your browser).

![In-App Plugin Updates in Plugin Manager](../../images/fig19-plugin-updates.webp)

### Method 2: Import a Local Package in Plugin Manager

If you downloaded a `.obsplugin` (or `.zip`) package manually from GitHub Releases or a developer:

1. Open `☰` → **Tools (T) → Plugin Manager**.
2. In the **Third-Party Plugins** section at the top of the **Installed** tab, tap **Import Plugin**.
3. Pick a `.obsplugin` (or `.zip`) package in the Android file picker.

### Method 3: Open a `.obsplugin` File Directly

Tap a `.obsplugin` file in your file manager, browser downloads, or messaging app and choose **OBS Studio**. This works both from a cold launch and while OBS is already running.

### Pre-Install Validation & Confirmation

Before any plugin code is ever loaded, OBS extracts the archive safely and statically verifies `arm64-v8a` architecture, 16 KB page alignment, ABI / Qt compatibility, allowed shared library dependencies, and size limits (archive ≤ 64 MB, uncompressed ≤ 128 MB).

Once validated, a confirmation dialog displays:
* **Plugin name & version** (upgrades show `Old Version → New Version`)
* **Author, source URL, and package SHA-256 digest** (a red warning appears if an upgrade's plugin ID differs from the installed one)

Tap **Install** (or **Upgrade**) and restart OBS to activate the plugin.

> [!CAUTION]
> Third-party plugins run inside the OBS process with the same permissions as the app. Only install `.obsplugin` packages from trusted authors or official release pages, and verify the source and SHA-256 digest before confirming.

## 3. Managing Installed Plugins

Open `☰` → **Tools (T) → Plugin Manager** to manage both third-party plugins and built-in optional modules:

![Plugin Manager Installed Tab with Third-Party Plugins and Built-in Modules](../../images/fig17-plugin-manager.webp)

* **Enable / Disable**: Toggle the switch next to any plugin in the **Installed** list, tap **Save**, and restart OBS.
* **Roll Back an Upgrade**: Upgrading a plugin automatically keeps the previous working compatible version. If a new version misbehaves, tap **Roll Back to x.y.z**, save, and restart OBS.
* **Uninstall**: Tap the trash icon (**Uninstall**) next to a third-party plugin, confirm, and restart OBS.
* **Built-in Optional Modules**: The list also includes the 5 optional Android capture modules (`android-audio`, `android-camera`, `android-capture`, `android-screen`, and `nikon-source`). Disable an individual module if you need to isolate a hardware capture issue.

### Plugin Tiers & Upgrade Compatibility

OBS for Android supports two third-party plugin tiers:

* **Pure-C Core Plugins (`pure-c`)**: Sources, filters, transitions, outputs, and services that do not link against Qt. These offer the broadest compatibility across OBS updates.
* **Qt UI Plugins (`qt-ui`)**: Plugins that also add custom docks, Tools menu items, or configuration dialogs.
  * In **Phone Compact Mode**, plugin-added docks are automatically grouped as tabs in the right panel so the canvas stays unobstructed.
  * If an OBS update changes the Qt minor series, incompatible `qt-ui` plugins are cleanly paused with a warning badge—**without crashing OBS or deleting your plugin settings**—until you import an updated build.

## 4. Automatic Crash Recovery & Safe Mode

If a faulty plugin causes OBS to crash on startup, you do not need to reinstall the app—built-in startup protection keeps OBS recoverable:

### Automatic Recovery

* **Crash during plugin load**: On the next launch, OBS automatically rolls that plugin back to its last working version (or disables it if no prior version exists) and displays a **Plugin Startup Recovery** notice.
* **Crash during startup / scene init**: OBS restores the last known good plugin configuration automatically.
* **Repeated startup failures**: After consecutive crashes, OBS automatically starts in **Safe Mode** and pauses all third-party plugins.

### Entering & Exiting Safe Mode Manually

Safe Mode temporarily disables all third-party plugins, Lua scripts, and WebSocket so you can troubleshoot cleanly:

* **From inside OBS**: Open `☰` → **Help (H) → Restart in Safe Mode**.
* **From the Android home screen (when OBS won't open)**: **Long-press the OBS Studio app icon → Safe Mode**.
* **Exit Safe Mode**: After disabling or uninstalling the problematic plugin, choose **Restart in Normal Mode** under `☰` → **Help (H)**, or close and launch OBS normally.

## 5. Common Validation Errors

| Error Message | Cause | Solution |
| --- | --- | --- |
| **No `arm64-v8a` `.so` found / Unsupported CPU architecture** | The package is not built for 64-bit Android (e.g., a desktop plugin archive). | Download a `.obsplugin` package built specifically for Android `arm64-v8a`. |
| **Missing `.note.obs.android.abi` / Not 16 KB page-aligned** | The plugin was not built with the OBS for Android Plugin SDK or lacks 16 KB alignment. | Ask the plugin author to rebuild using the latest Android Plugin SDK. |
| **ABI mismatch / Qt version mismatch** | The plugin targets a different OBS ABI or Qt minor series than your installed APK. | Update OBS or install a plugin build matching your current OBS version. |
| **Extra private `.so` / Disallowed dependency or Qt private API** | The package bundles extra shared libraries or calls non-allowlisted / private symbols. | The author needs to statically link third-party libraries and use public APIs only. |
| **Archive exceeds size or entry limit** | Package exceeds 64 MB compressed (or 128 MB / 1,024 entries uncompressed). | Verify you picked the right file, or ask the author to trim bundled assets. |

## 6. For Plugin Developers & Directory Submissions

To build, port, or publish a plugin for OBS for Android, see the repository tools and directory registry:

* **Sample Plugin**: [`examples/android-sample-tint-filter`](https://github.com/Keee7/OBS-for-Android/tree/main/examples/android-sample-tint-filter) (includes GLES `.effect` shader and `data/manifest.json` template)
* **ABI & Symbol Contract**: [`scripts/android-plugin-abi.json`](https://github.com/Keee7/OBS-for-Android/blob/main/scripts/android-plugin-abi.json)
* **SDK Exporter & Packager**: [`scripts/export-android-plugin-sdk.py`](https://github.com/Keee7/OBS-for-Android/blob/main/scripts/export-android-plugin-sdk.py) and [`scripts/pack-obsplugin.py`](https://github.com/Keee7/OBS-for-Android/blob/main/scripts/pack-obsplugin.py)
* **Submit to the Plugin Directory**: Open a Pull Request on [`Keee7/OBS-for-Android-Plugins`](https://github.com/Keee7/OBS-for-Android-Plugins) (see [CONTRIBUTING.md](https://github.com/Keee7/OBS-for-Android-Plugins/blob/main/CONTRIBUTING.md)). CI automatically verifies package structure, ABI contract, and host symbol compatibility before publishing; you can also file a port request via repository Issues.
