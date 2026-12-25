/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#ifdef __ANDROID__

#include <QMargins>
#include <QRect>
#include <QSize>
#include "android-layout-policy.hpp"

class QDialog;
class QScreen;
class QScrollArea;
class QWidget;
class QWindow;

QMargins obsAndroidWindowSafeMargins(const QWindow *wh, const QScreen *fallbackScreen = nullptr);
QMargins obsAndroidWindowSafeMargins(const QWidget *w);

QRect androidAvailableWindowRect(const QWidget *w);
QRect androidAvailablePopupRect(const QWidget *popup, const QWidget *anchor = nullptr, int paddingPx = 0);

/* 把顶层窗口缩进屏幕可用区并居中。
 *
 * 两个调用时机，逻辑同一份：
 *
 *   1. **show_sys() 之前**（OBSAndroidInput 在全局 QEvent::Polish 阶段统一调用）——
 *      窗口第一次出现就是最终尺寸，避免按 .ui 设计尺寸先大后小闪一下。
 *
 *   2. **show() 之后**（OBSAndroidInput 在 QEvent::Show 后的 singleShot(0) 兜底）——
 *      尺寸已经合适时直接早退（resized=false），不产生任何可见动作；若控件树在
 *      显示过程中动态撑大，则兜底压缩并记下日志。
 *
 * 返回是否真的动过，以及期望/实际尺寸，供调用方打日志用。 */
struct AndroidFitResult {
	bool resized = false;
	QRect avail; /* 屏幕可用区（已扣掉状态栏等 inset） */
	QSize before;
	QSize target; /* 期望尺寸 */
	QSize actual; /* 实际尺寸：被最小尺寸挡住时会不等于 target */
};

AndroidFitResult androidFitTopLevelToScreen(QWidget *w);

/* For compact windows, scale embedded preview minimum height to 1/5 of available height,
 * clamped to [60, 120]; keep 150 on larger windows, and fall back to 80 if screen info
 * is unavailable. */
int androidPreviewMinHeight(const QWidget *w);

/* 无视频预览的属性对话框（如纯音频源）按内容高度紧凑贴合，避免套用视频预览的大尺寸
 * 而在底部留出大片空白；展开/收起高级选项时可重复调用以平滑同步窗口高度并保持居中。 */
void androidFitCompactPropertiesDialog(QDialog *dlg, QScrollArea *view, QWidget *buttonBar);

#endif
