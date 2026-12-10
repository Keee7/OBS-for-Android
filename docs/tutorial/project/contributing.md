# 参与贡献

欢迎通过 Issue 或 Pull Request 为 **OBS for Android** 贡献代码、文档或兼容设备测试报告（支持中文或英文交流）。

## 1. 提交问题反馈（Issues）

遇到 Bug、有功能建议或想反馈设备兼容情况，都可以直接发 Issue（不必套用复杂模板，把问题说清楚即可）：

1. **遇到了什么问题**：大致操作步骤与现象（方便的话可以附截图或录屏）。
2. **设备与版本**：手机/平板型号、Android 版本和安装的版本号（如 `v0.3.1`，可在「关于」查看）。
3. **日志（可选）**：在应用内点 **`☰` → 帮助(H) → 日志文件** 即可导出日志；**上传前请记得删掉推流码（Stream Key）、账号 Token 等隐私信息**。

> [!TIP]
> 不清楚芯片型号、编码器名称或 `adb logcat` 也没有关系，先把现象描述出来，需要补充信息时再按指引排查即可。

## 2. 提交代码（Pull Requests）

* **基线分支**：所有 PR 请基于 `main` 分支提出，保持每次改动聚焦且模块化。
* **开源合规**：所有新增代码必须遵循 **GPL-2.0-or-later** 许可证，完整保留上游版权与许可声明，不得引入与 GPLv2 不兼容的闭源或冲突协议依赖。
* **构建验证**：修改代码或打包脚本后，请参考 [BUILDING.md](https://github.com/Keee7/OBS-for-Android/blob/main/BUILDING.md) 构建 APK 并完成校验。
* **保持仓库干净**：请勿将编译产物（`.apk`、中间 `.so` 库、构建缓存目录）或私人签名密钥（`.jks` / `.keystore`）提交到 Git。

更多细节请参阅仓库根目录的 [CONTRIBUTING.md](https://github.com/Keee7/OBS-for-Android/blob/main/CONTRIBUTING.md)。
