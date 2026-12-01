/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#ifdef __ANDROID__

#include <QMargins>
#include <QRect>
#include <QSize>
#include "android-layout-policy.hpp"

class QScreen;
class QWidget;
class QWindow;

QMargins obsAndroidWindowSafeMargins(const QWindow *wh, const QScreen *fallbackScreen = nullptr);
QMargins obsAndroidWindowSafeMargins(const QWidget *w);

QRect androidAvailableWindowRect(const QWidget *w);
QRect androidAvailablePopupRect(const QWidget *popup, const QWidget *anchor = nullptr, int paddingPx = 0);

/* 把一个顶层窗口缩进屏幕可用区并居中。
 *
 * 两个调用时机，逻辑同一份：
 *
 *   1. **show() 之前**（对话框构造函数里）—— 窗口第一次出现就是最终尺寸。
 *      Qt 的 show() 顺序是 ensurePolished() → show_sys()（创建并映射原生窗口）
 *      → 发送 QShowEvent。等 QShowEvent 到达时，窗口已经按 .ui 的设计尺寸画出来
 *      了，此时再 resize 用户就会看到"先大后小"闪一下。所以预先是唯一能消除
 *      闪烁的位置。
 *
 *   2. **show() 之后**（OBSApp 的全局兜底 clampTopLevelToScreen）—— 尺寸已经
 *      合适时这里直接早退（resized=false），不产生任何可见动作；只有还没做
 *      源码级修复的窗口才会被动，并被 CLAMP-BLOCKED 日志点名。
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

/* 紧凑窗口的内嵌预览按可用高取 1/5，夹在 [60, 120]；宽大窗口保留 150。
 *
 * 不能写死 80 —— 那是按 393 高的手机挑的：在 800 高的平板上只占 10%，
 * 白白浪费；在 288 高的矮屏上又占 28%，属性区就没地方了。
 * 拿不到屏幕信息时退回 80（原来的经验值）。 */
int androidPreviewMinHeight(const QWidget *w);

#endif
