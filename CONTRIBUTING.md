# Contributing / 参与贡献

[English](#english) | [简体中文](#简体中文)

---

<a name="english"></a>
## English

Contributions via Issues and Pull Requests are welcome in both English and Chinese.

### Reporting Issues

Bug reports, feature requests, and device compatibility feedback are all welcome—no strict template is required. Just describe what happened in plain words:

1. **What happened**: What you tried to do and what went wrong (screenshots or screen recordings help a lot).
2. **Device & version**: Phone/tablet model, Android version, and APK version (e.g., `v0.3.1`, visible in **About**).
3. **Logs (optional)**: If convenient, export a log via **`☰` → Help → Log Files** inside OBS. **Please remove stream keys, tokens, or private paths before posting.**

> Don't worry if you're unsure about technical details like chipset or codec names—sharing what you observed is plenty to get started.

### Code & Contribution Guidelines

* **Base Branch**: Please base pull requests on `main` and keep changes modular and focused.
* **Licensing**: All new code must comply with **GPL-2.0-or-later**. Preserve upstream copyright notices and licenses. Do not introduce dependencies incompatible with GPLv2+.
* Build and verify an APK when changing code or packaging. [Build guide](BUILDING.md)
* **Clean Commits**: Do not commit generated build artifacts (APKs, `.so` binaries, intermediate build caches) or private keystores.

---

<a name="简体中文"></a>
## 简体中文

欢迎通过 Issue 或 Pull Request 为 OBS for Android 做出贡献。我们接受中文或英文交流。

### 问题反馈 (Reporting Issues)

欢迎反馈 Bug、提出功能建议或分享设备兼容性情况，不需要严格套用复杂模板，用自己的话把问题说清楚即可：

1. **遇到了什么问题**：大致操作步骤与异常现象（有截图或录屏更好）。
2. **设备与版本**：手机/平板型号、Android 系统版本、使用的安装包版本（如 `v0.3.1`，可在「关于」查看）。
3. **日志（可选）**：如果方便，可在应用内通过 **`☰` → 帮助 → 日志文件** 导出日志。**上传前请记得删掉推流码（Stream Key）、账号 Token 等隐私信息。**

> 不清楚芯片型号、编码器名称等技术细节也没关系，先发出来我们一起排查即可。

### 贡献规范 (Code & PR Guidelines)

* **基线与分支**：所有 Pull Request 建议基于 `main` 分支提出，保持提交专注且原子化。
* **开源合规与许可**：新增代码必须遵循 **GPL-2.0-or-later** 许可证，保留原项目与第三方组件的版权声明。不得引入与 GPLv2 不兼容的第三方依赖。
* 修改代码或打包流程后，请构建 APK 并通过成品校验。[构建指南](BUILDING.md)
* **干净提交**：请勿将编译产物（APK、中间依赖库 `.so`、构建缓存）或私人签名证书提交至 Git 仓库。
