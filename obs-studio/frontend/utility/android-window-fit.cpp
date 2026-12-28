/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifdef __ANDROID__

#include "android-window-fit.hpp"
#include "AndroidJniContext.hpp"

#include <QApplication>
#include <QDialog>
#include <QGuiApplication>
#include <QJniEnvironment>
#include <QJniObject>
#include <QLayout>
#include <QMainWindow>
#include <QPoint>
#include <QScreen>
#include <QScrollArea>
#include <QWidget>
#include <QWindow>
#include <QtGlobal>
#include <QtMath>

namespace {

bool queryJniSafeMargins(const QWindow *wh, qreal dpr, QMargins &outMargins)
{
	const QJniObject activity = obsAndroidActivity();
	if (!activity.isValid())
		return false;

	jobject viewObj = (wh && wh->handle()) ? reinterpret_cast<jobject>(wh->winId()) : nullptr;
	const QJniObject result = QJniObject::callStaticObjectMethod(
		"com/obsproject/studio/ObsWindowInsetsHost", "getSafeInsetsPx",
		"(Landroid/app/Activity;Landroid/view/View;)[I", activity.object(), viewObj);
	if (!result.isValid())
		return false;

	QJniEnvironment env;
	const auto arr = result.object<jintArray>();
	if (!arr || env->GetArrayLength(arr) < 4)
		return false;

	jint px[4] = {0, 0, 0, 0};
	env->GetIntArrayRegion(arr, 0, 4, px);
	const auto toLogical = [dpr](jint val) -> int {
		return val > 0 ? static_cast<int>(qCeil(val / dpr)) : 0;
	};
	outMargins = QMargins(toLogical(px[0]), toLogical(px[1]), toLogical(px[2]), toLogical(px[3]));
	return true;
}

QMargins mergeMaxMargins(const QMargins &a, const QMargins &b)
{
	return QMargins(qMax(a.left(), b.left()), qMax(a.top(), b.top()),
			qMax(a.right(), b.right()), qMax(a.bottom(), b.bottom()));
}

QRect applySafeRect(const QRect &screenAvail, const QRect &hostRect, const QMargins &safe,
		    bool intersectHostMargins, int paddingPx = 0)
{
	QRect available = screenAvail;
	if (intersectHostMargins) {
		if (!hostRect.isEmpty())
			available = available.intersected(hostRect.marginsRemoved(safe));
		else
			available = available.marginsRemoved(safe);
	} else {
		if (!hostRect.isEmpty()) {
			const QRect intersection = available.intersected(hostRect);
			if (!intersection.isEmpty())
				available = intersection;
		}
		if (!safe.isNull()) {
			const QRect safeRect = available.marginsRemoved(safe);
			if (!safeRect.isEmpty())
				available = safeRect;
		}
	}
	if (paddingPx > 0)
		available = available.marginsRemoved(QMargins(paddingPx, paddingPx, paddingPx, paddingPx));
	return available;
}

const QWidget *resolveActivityHostWindow(const QWidget *exclude, const QScreen *scr)
{
	const QWidget *fallback = nullptr;
	for (QWidget *top : QApplication::topLevelWidgets()) {
		if (!top || top == exclude || !top->isVisible())
			continue;
		if (scr && top->screen() && top->screen() != scr)
			continue;
		if (qobject_cast<QMainWindow *>(top))
			return top;
		if (!fallback && (top->isMaximized() || top->isFullScreen()))
			fallback = top;
	}
	return fallback;
}

} // namespace

QMargins obsAndroidWindowSafeMargins(const QWindow *wh, const QScreen *fallbackScreen)
{
	const QMargins qtMargins = wh ? wh->safeAreaMargins() : QMargins();
	const qreal dpr = wh ? wh->devicePixelRatio()
			     : (fallbackScreen ? fallbackScreen->devicePixelRatio() : 1.0);
	if (dpr <= 0.0)
		return qtMargins;

	QMargins jniMargins;
	if (!queryJniSafeMargins(wh, dpr, jniMargins))
		return qtMargins;

	return mergeMaxMargins(qtMargins, jniMargins);
}

QMargins obsAndroidWindowSafeMargins(const QWidget *w)
{
	const QWidget *top = w ? w->window() : nullptr;
	return obsAndroidWindowSafeMargins(top ? top->windowHandle() : nullptr,
					   top ? top->screen() : nullptr);
}

QRect androidAvailableWindowRect(const QWidget *w)
{
	const QScreen *scr = w ? w->screen() : nullptr;
	if (!scr)
		return {};
	// Dialogs and floating windows must fit the Activity window in Android
	// multi-window mode, not a smaller active floating dialog/projector.
	const QWidget *host = resolveActivityHostWindow(w, scr);
	if (!host) {
		const QWidget *parent = w->parentWidget();
		const QWidget *candidate = parent ? parent->window() : nullptr;
		if (!candidate || candidate == w) {
			if (QWidget *active = QApplication::activeWindow(); active && active != w)
				candidate = active->window();
		}
		if (candidate && candidate->isVisible() &&
		    (qobject_cast<const QMainWindow *>(candidate) || candidate->isMaximized() ||
		     candidate->isFullScreen()))
			host = candidate;
	}
	const QRect hostRect = (host && host->isVisible()) ? QRect(host->mapToGlobal(QPoint()), host->size()) : QRect();
	const QMargins safe = host ? obsAndroidWindowSafeMargins(host)
				   : obsAndroidWindowSafeMargins(nullptr, scr);
	return applySafeRect(scr->availableGeometry(), hostRect, safe, false);
}

QRect androidAvailablePopupRect(const QWidget *popup, const QWidget *anchor, int paddingPx)
{
	if (!popup)
		return {};
	const QWidget *ref = anchor ? anchor : popup;
	const QScreen *scr = ref->screen() ? ref->screen()
					   : (ref->window() ? ref->window()->screen() : QGuiApplication::primaryScreen());
	if (!scr)
		return {};

	const QWindow *host = nullptr;
	if (const QWidget *mainHost = resolveActivityHostWindow(popup, scr)) {
		host = mainHost->windowHandle();
	} else {
		if (anchor && anchor->window())
			host = anchor->window()->windowHandle();
		else if (popup->windowHandle() && popup->windowHandle()->transientParent())
			host = popup->windowHandle()->transientParent();
		else if (QWidget *active = QApplication::activeWindow())
			host = active->windowHandle();

		while (host && host->transientParent())
			host = host->transientParent();
	}

	const QRect hostRect = host ? host->geometry() : QRect();
	const QMargins safe = obsAndroidWindowSafeMargins(host, scr);
	return applySafeRect(scr->availableGeometry(), hostRect, safe, true, paddingPx);
}

AndroidFitResult androidFitTopLevelToScreen(QWidget *w)
{
	AndroidFitResult r;

	if (!w || !w->isWindow())
		return r;

	/* 弹层/工具提示/正在拖动的 dock 不参与：弹层位置由 Qt 相对锚点算，dock 由 QMainWindowLayout 管理。 */
	const Qt::WindowFlags flags = w->windowFlags();
	if (flags.testFlag(Qt::Popup) || flags.testFlag(Qt::ToolTip) || w->inherits("QDockWidget") ||
	    w->inherits("QDockWidgetGroupWindow"))
		return r;

	const QScreen *scr = w->screen();
	if (!scr)
		return r;

	const QRect avail = androidAvailableWindowRect(w);
	if (avail.isEmpty())
		return r;
	const int margin = 8;
	const QSize maxSize(OBSAndroidLayout::fitLimit(avail.width(), margin),
			    OBSAndroidLayout::fitLimit(avail.height(), margin));

	const QSize before = w->size();
	r.avail = avail;
	r.before = before;

	/* 满屏窗口（投影仪 / Multiview / 主窗）不要压：它们本来就该铺满，压到 avail-16
	 * 再居中的话四周会留一圈黑边。但插件 QDialog（如 obs-websocket SettingsDialog、
	 * frontend-tools OutputTimer）在 Android QPA 下若未预先 resize，会被系统拉伸成整屏
	 * 尺寸，必须按 sizeHint 收缩回可用区并居中，不能被此处的整屏豁免放过。 */
	const bool isDialog = w->inherits("QDialog");
	if (w->isFullScreen() || (!isDialog && before == scr->geometry().size()))
		return r;

	/* Before show(), a QDialog without an explicit resize() still reports Qt's
	 * 640x480 placeholder size. Never clamp or snapshot that placeholder during
	 * QEvent::Polish, or WA_Resized becomes true and skips Qt's adjustSize(). */
	if (isDialog && !w->isVisible() && !w->testAttribute(Qt::WA_Resized))
		return r;

	const QSize scrSize = scr->geometry().size();
	const QSize qpaStretched(qMin(scrSize.width(), w->maximumWidth()),
				 qMin(scrSize.height(), w->maximumHeight()));
	const bool stretchedByQpa = isDialog && (before == scrSize ||
						 (before == qpaStretched &&
						  (before.width() == scrSize.width() ||
						   before.height() == scrSize.height())));

	QSize target = before;
	if (isDialog) {
		/* Preserve the dialog's natural/unclamped size across temporary shrinks
		 * (e.g. backgrounding to a portrait launcher or rotating portrait <-> landscape)
		 * so the dialog re-expands cleanly when wider screen space returns. */
		QSize preferred = w->property("_obsAndroidPreferredSize").toSize();
		const bool wasClamped = w->property("_obsAndroidWasClamped").toBool();
		if (!preferred.isValid() || preferred.isEmpty()) {
			preferred = (stretchedByQpa && w->sizeHint().isValid()) ? w->sizeHint() : before;
			if (preferred.isValid() && !preferred.isEmpty())
				w->setProperty("_obsAndroidPreferredSize", preferred);
		} else if (!wasClamped && !stretchedByQpa && before.isValid() && !before.isEmpty() &&
			   before != preferred) {
			preferred = before;
			w->setProperty("_obsAndroidPreferredSize", preferred);
		}
		if (preferred.isValid() && !preferred.isEmpty())
			target = preferred;
	} else if (stretchedByQpa) {
		const QSize hint = w->sizeHint();
		if (hint.isValid())
			target = hint;
	}
	const QSize unclampedTarget = target;
	if (target.width() > maxSize.width())
		target.setWidth(maxSize.width());
	if (target.height() > maxSize.height())
		target.setHeight(maxSize.height());
	if (isDialog && (target.width() < unclampedTarget.width() || target.height() < unclampedTarget.height()))
		w->setProperty("_obsAndroidWasClamped", true);

	const bool outOfBounds = isDialog && w->isVisible() && !avail.contains(w->frameGeometry());
	if (target == before && !stretchedByQpa && !outOfBounds)
		return r; /* 本来就装得下且在可用区内，不动 */

	/* 对于有根布局的 QDialog，若 .ui/源码写死了超过屏幕可用区的 minimumSize（如
	 * OAuthLogin 400x400、OBSMissingFiles 700x320、SettingsDialog minW=675），
	 * 先把窗口自身的 minimumSize 压到 maxSize 以内再尝试 resize；若内部控件本身
	 * 仍然撑大，则 after != target，由调用方自动套 QScrollArea。
	 * 无根布局的绝对定位对话框不在此处放宽，由调用方先套 QScrollArea 避免裁切。 */
	if (isDialog && w->layout() != nullptr) {
		const int minW = qMin(w->minimumWidth(), maxSize.width());
		const int minH = qMin(w->minimumHeight(), maxSize.height());
		if (minW != w->minimumWidth() || minH != w->minimumHeight())
			w->setMinimumSize(minW, minH);

		/* Narrowing a fixed-height word-wrapping dialog (such as QMessageBox after
		 * setFixedSize() when rotating landscape -> portrait) requires more vertical
		 * space for wrapped lines; relax maximumHeight so text is not clipped. */
		if (target.width() < unclampedTarget.width() && w->maximumHeight() < maxSize.height() &&
		    w->layout()->hasHeightForWidth()) {
			w->setMaximumHeight(maxSize.height());
			const int wrappedH = w->layout()->heightForWidth(target.width());
			if (wrappedH > target.height())
				target.setHeight(qMin(maxSize.height(), wrappedH));
		}
	}

	if (target != before)
		w->resize(target);
	const QSize after = w->size();

	/* If the window exceeds the available area, anchor to the top-left rather than
	 * centering so the title bar does not move to negative coordinates off-screen. */
	if (after.width() > avail.width() || after.height() > avail.height())
		w->move(avail.topLeft());
	else
		w->move(avail.center() - QPoint(after.width() / 2, after.height() / 2));

	r.resized = true;
	r.target = target;
	r.actual = after;
	return r;
}

int androidPreviewMinHeight(const QWidget *w)
{
	const QRect available = androidAvailableWindowRect(w);
	const int availH = available.height();
	if (availH <= 0)
		return 80;
	if (!OBSAndroidLayout::compact(available.width(), availH))
		return 150;
	return qBound(60, availH / 5, 120);
}

void androidFitCompactPropertiesDialog(QDialog *dlg, QScrollArea *view, QWidget *buttonBar)
{
	if (!dlg || !view)
		return;

	const QRect avail = androidAvailableWindowRect(dlg);
	if (avail.isEmpty())
		return;

	const int margin = 8;
	const int maxW = OBSAndroidLayout::fitLimit(avail.width(), margin);
	const int maxH = OBSAndroidLayout::fitLimit(avail.height(), margin);
	if (maxW <= 0 || maxH <= 0)
		return;

	if (QWidget *inner = view->widget()) {
		if (QLayout *innerLayout = inner->layout())
			innerLayout->activate();
		inner->adjustSize();
	}

	const QMargins dlgMargins = dlg->layout() ? dlg->layout()->contentsMargins() : QMargins(12, 12, 12, 12);
	const int dlgSpacing = dlg->layout() ? qMax(0, dlg->layout()->spacing()) : 8;
	const int contentH = view->widget() ? view->widget()->sizeHint().height() : 160;
	const int frameH = view->frameWidth() * 2;
	const int btnH = buttonBar ? qMax(buttonBar->sizeHint().height(), buttonBar->height()) : 44;
	const int desiredH = dlgMargins.top() + dlgMargins.bottom() + dlgSpacing + contentH + frameH + btnH + 20;

	const int targetW = qMin(640, maxW);
	const int minH = qMin(200, maxH);
	const int targetH = qBound(minH, desiredH, maxH);

	dlg->setProperty("_obsAndroidPreferredSize", QSize(640, qMax(minH, desiredH)));
	dlg->setProperty("_obsAndroidWasClamped", true);

	if (dlg->minimumHeight() > targetH)
		dlg->setMinimumHeight(minH);
	if (dlg->size() != QSize(targetW, targetH))
		dlg->resize(targetW, targetH);

	if (dlg->width() > avail.width() || dlg->height() > avail.height())
		dlg->move(avail.topLeft());
	else
		dlg->move(avail.center() - QPoint(dlg->width() / 2, dlg->height() / 2));
}

#endif
