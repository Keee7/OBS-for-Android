# Contributing

Contributions of code, documentation, and device compatibility reports are welcome in either English or Chinese!

## 1. Filing Issues

Bug reports, feature ideas, and device compatibility notes are all welcome—no heavy template required:

1. **What happened**: What you were trying to do and what went wrong (screenshots or screen recordings are very helpful).
2. **Device & version**: Phone/tablet model, Android version, and APK version (e.g., `v0.3.1`, shown in **About**).
3. **Logs (optional)**: Export a log inside OBS via **`☰` → Help (H) → Log Files** if convenient; **remember to strip stream keys, account tokens, or private paths before uploading**.

> [!TIP]
> You don't need to know chipset internals, codec names, or `adb logcat`—just describe what you ran into and we can follow up if more detail is needed.

## 2. Pull Requests

* **Target Branch**: Open pull requests against `main`, keeping changes focused and modular.
* **License Compliance**: All code contributions must be licensed under **GPL-2.0-or-later** with upstream headers intact and no GPLv2-incompatible dependencies.
* **Build Verification**: Test APK builds following [BUILDING.md](https://github.com/Keee7/OBS-for-Android/blob/main/BUILDING.md).
* **Keep the Repo Clean**: Never commit build outputs (`.apk`, intermediate `.so` binaries, build caches) or signing keystores (`.jks` / `.keystore`).

See [CONTRIBUTING.md](https://github.com/Keee7/OBS-for-Android/blob/main/CONTRIBUTING.md) in the repository root for complete guidelines.
