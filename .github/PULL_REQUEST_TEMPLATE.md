## 变更说明 / Summary

<!-- 请简述本次 PR 解决的问题、改动内容与原因 / Briefly describe what this PR changes and why -->

- 关联 Issue / Related Issue: <!-- Closes # -->

## 改动范围 / Scope

- [ ] OBS 核心 / 原生 C++ (`obs-studio/`) / OBS Core & Native C++
- [ ] Android 采集、编码、插件机制或 Java/JNI / Android Capture, Encoding, Plugins & Java/JNI
- [ ] Qt 界面、触控或布局适配 / Qt UI, Touch & Layout
- [ ] 第三方依赖、构建、打包或 CI (`deps-android/`, `scripts/`, `.github/`) / Deps, Build, Packaging & CI
- [ ] 文档、教程或示例 (`README*`, `BUILDING*`, `docs/`, `examples/`) / Docs, Tutorials & Examples
- [ ] 其他 / Other

## 验证情况 / Verification

<!-- 请如实说明已完成与未完成的验证项 / Clearly state what was verified and on which device/environment -->

- [ ] 已构建 APK 并通过成品校验（如涉及代码或打包变更） / Built APK and passed verification checks (for code/packaging changes)
- [ ] 已在 Android 真机验证修改路径 / Tested on a physical Android device
  - 测试机型与系统 / Device & OS:
  - 验证场景与结果 / Scenarios & results:

## 合规与提交检查 / Checklist

- [ ] 基于 `main` 分支创建，提交范围聚焦且不包含无关改动 / Based on `main` with focused changes
- [ ] 新增代码遵循 **GPL-2.0-or-later**，未引入不兼容依赖并保留原有版权声明 / Complies with **GPL-2.0-or-later** and preserves upstream notices
- [ ] 未提交编译产物（APK、`.so`、构建缓存）或私人签名证书 / No build artifacts (APKs, `.so`, caches) or private keystores committed
- [ ] 如影响用户使用方式或构建流程，已同步更新相关文档 / Updated relevant docs if behavior or build steps changed
