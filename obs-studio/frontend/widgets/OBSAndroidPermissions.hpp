/* SPDX-License-Identifier: GPL-2.0-or-later */
// Runtime permission request bridge backed by ObsPermissionHost.java.
// Displays the system permission prompt and queries current grant state;
// onRequestPermissionsResult is owned by QtActivityDelegate, so callers
// re-query the grant state on subsequent events.
#pragma once

#include <QString>
#include <functional>

class QWidget;

// 起一次申请（缺的几个并成一个系统框）。detail 带 Java describe() 的原文，供 blog/冒烟。
// 返回 false 只代表"没拿到 Activity"，不代表用户拒绝。
bool obsAndroidPermissionsRequestStartup(QString *detail = nullptr);

// 一行状态快照（各权限授予态 + 请求次数 + 最后一次动作/错误）。
QString obsAndroidPermissionsStatus();

// Registers the camera permission and capture-allowed callbacks into libobs
// (obs_android_*). Capture availability is updated from Qt's applicationStateChanged
// signal. Idempotent; call once during app startup.
void obsAndroidPermissionsRegisterCameraBus();

// 注册屏幕采集的授权弹窗和开发者选项入口。采集插件直接查询并控制投影会话。
void obsAndroidPermissionsRegisterScreenBus();

// 监听主窗口首次暴露（QtSurface 就绪）后统一放行启动期延后的系统授权弹窗（运行时权限 / 录屏 / USB）。
void obsAndroidPermissionsAttachMainWindowReadyGate(QWidget *mainWindow);

// 若主窗口尚未就绪则将 task 按 dedupKey 去重入队并返回 true；已就绪则返回 false（由调用方立即执行）。
bool obsAndroidPermissionsDeferUntilMainWindowReady(const char *dedupKey, std::function<void()> task);
