/* SPDX-License-Identifier: GPL-2.0-or-later */
// Popup menu positioning helper for Android touch input.
// On Android, touch does not update the cached cursor position and QCursor::setPos()
// is a no-op, so callers pass explicit global logical coordinates (e.g. mapped from
// customContextMenuRequested) or anchor to the invoking widget.
// (-1, -1) acts as a sentinel falling back to QCursor::pos().
// On non-Android platforms this always returns QCursor::pos().
#pragma once

#include <QCursor>
#include <QPoint>
#include <QtGlobal>
#include <QWidget>

#ifdef __ANDROID__
#include <util/base.h>

#include <QString>

// 日志标识：优先 objectName，无 objectName 时回退至类名。
inline QString OBSMenuPosAnchorName(const QWidget *anchor)
{
	const QString name = anchor->objectName();
	return name.isEmpty() ? QString::fromUtf8(anchor->metaObject()->className()) : name;
}
#endif

inline QPoint OBSMenuPos(const QPoint &androidGlobalPos)
{
#ifdef __ANDROID__
	if (androidGlobalPos.x() >= 0) {
		const QPoint cursor = QCursor::pos();
		blog(LOG_DEBUG, "OBSMenuPos: 使用事件位置 (%d,%d)（忽略 QCursor 缓存位置 (%d,%d)）",
		     androidGlobalPos.x(), androidGlobalPos.y(), cursor.x(), cursor.y());
		return androidGlobalPos;
	}
	blog(LOG_DEBUG, "OBSMenuPos: 未提供有效坐标，回退使用 QCursor 位置 (%d,%d)", QCursor::pos().x(),
	     QCursor::pos().y());
#else
	Q_UNUSED(androidGlobalPos);
#endif
	return QCursor::pos();
}

// 便捷版：按控件锚定 —— 菜单挂在控件下缘（等于桌面端"点按钮开菜单时光标就在那儿"的观感）。
// 控件不可见/还没布局时返回 (-1,-1) 让上面那个哨兵去兜底。
inline QPoint OBSMenuPosBelow(const QWidget *anchor)
{
	if (anchor && anchor->isVisible() && anchor->height() > 0) {
		const QPoint pos = anchor->mapToGlobal(QPoint(0, anchor->height()));
#ifdef __ANDROID__
		const QString name = OBSMenuPosAnchorName(anchor);
		blog(LOG_DEBUG, "OBSMenuPos: 锚定控件 '%s' 下方 -> (%d,%d)", name.toUtf8().constData(), pos.x(),
		     pos.y());
#endif
		return pos;
	}
	return QPoint(-1, -1);
}

// 便捷版：按控件中心锚定 —— 给"预览面/画面"这类大控件用，长按点在哪不知道，中心是最不误导的猜测。
inline QPoint OBSMenuPosCenter(const QWidget *anchor)
{
	if (anchor && anchor->isVisible() && !anchor->rect().isEmpty()) {
		const QPoint pos = anchor->mapToGlobal(anchor->rect().center());
#ifdef __ANDROID__
		const QString name = OBSMenuPosAnchorName(anchor);
		blog(LOG_DEBUG, "OBSMenuPos: 锚定控件 '%s' 中心 -> (%d,%d)", name.toUtf8().constData(), pos.x(),
		     pos.y());
#endif
		return pos;
	}
	return QPoint(-1, -1);
}
