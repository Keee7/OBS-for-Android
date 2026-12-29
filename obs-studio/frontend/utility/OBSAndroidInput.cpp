/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "OBSAndroidInput.hpp"
#include "OBSAndroidScrollCache.hpp"
#include "OBSAndroidScrollFilter.hpp"
#include "OBSAndroidVSyncAnimationDriver.hpp"

#include <OBSApp.hpp>
#include <utility/android-window-fit.hpp>
#include <widgets/OBSAndroidDisplay.hpp>
#include <widgets/OBSBasicStats.hpp>
#include <widgets/OBSProjector.hpp>
#include <util/base.h>

#include <QAbstractButton>
#include <QAbstractItemView>
#include <QAbstractScrollArea>
#include <QAbstractSlider>
#include <QAbstractSpinBox>
#include <QApplication>
#include <QComboBox>
#include <QContextMenuEvent>
#include <QCoreApplication>
#include <QCursor>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDockWidget>
#include <QElapsedTimer>
#include <QFormLayout>
#include <QGestureEvent>
#include <QGridLayout>
#include <QGroupBox>
#include <QGuiApplication>
#include <QInputMethod>
#include <QKeyEvent>
#include <QLayout>
#include <QLineEdit>
#include <QMenu>
#include <QMessageBox>
#include <QMouseEvent>
#include <QPlainTextEdit>
#include <QPointer>
#include <QPointingDevice>
#include <QResizeEvent>
#include <QScreen>
#include <QScrollArea>
#include <QScopedValueRollback>
#include <QScrollBar>
#include <QScrollEvent>
#include <QScrollPrepareEvent>
#include <QScroller>
#include <QScrollerProperties>
#include <QSizeGrip>
#include <QSlider>
#include <QSplitter>
#include <QStackedWidget>
#include <QStyle>
#include <QTabBar>
#include <QTabWidget>
#include <QTextEdit>
#include <QTimer>
#include <QToolButton>
#include <QTouchEvent>
#include <QVBoxLayout>
#include <QWheelEvent>
#include <QWidget>
#include <QWindow>

#include <algorithm>
#include <cmath>
#include <memory>
/* Android 上把长按转换成 Qt 上下文菜单事件，把独立窗口的返回键转换成 Escape。 */
/* 把顶层窗口压进屏幕可用区（全局兜底）。
 *
 * OBS 的对话框尺寸按桌面设计，手机横屏可用区更小，底部按钮和右侧内容会落在屏外、点不到。
 * 这里改成全局兜底：任何顶层窗口显示后，只要比可用区大就压到可用区并居中。
 * 覆盖全部对话框，以后新增的也自动受益。
 *
 * 两个注意点：
 * 1) 用 singleShot(0) 延迟一拍，不在 Show 里同步 resize —— Show 那一刻布局还没跑完，
 *    此时 size() 还是 .ui 里的设计尺寸，改完会被随后的布局覆盖。
 * 2) resize() is constrained by widget minimum sizes (minimumSize / layout minimumSizeHint).
 *    When clamping is blocked, actual exceeds target; both sizes are logged for diagnostics.
 *    Such dialogs require wrapping content in a QScrollArea or relaxing layout constraints. */
static QScroller *flickScrollerForArea(QAbstractScrollArea *area);

static QSize layoutlessDialogContentSize(const QDialog *dlg)
{
	if (!dlg)
		return {};
	const QList<QWidget *> children = dlg->findChildren<QWidget *>(Qt::FindDirectChildrenOnly);
	if (children.isEmpty())
		return {};
	QRect bounds;
	for (const QWidget *cw : children) {
		if (!cw || cw->isWindow())
			continue;
		const QRect g = cw->geometry();
		if (g.isValid())
			bounds = bounds.isEmpty() ? g : bounds.united(g);
	}
	if (bounds.isEmpty())
		return dlg->size();
	const int padX = qMax(0, bounds.left());
	const int padY = qMax(0, bounds.top());
	return QSize(qMax(dlg->width(), bounds.right() + padX + 1),
		     qMax(dlg->height(), bounds.bottom() + padY + 1));
}

static int scrollContentHeightForWidth(const QWidget *container, int viewportW)
{
	if (!container)
		return 0;
	int h = container->sizeHint().height();
	if (viewportW > 0 && container->hasHeightForWidth()) {
		const int hfw = container->heightForWidth(viewportW);
		if (hfw > h)
			h = hfw;
	}
	return h;
}

class AndroidDialogScrollArea final : public QScrollArea {
public:
	using QScrollArea::QScrollArea;

	QSize sizeHint() const override
	{
		if (QWidget *w = widget()) {
			const QSize wh = w->sizeHint();
			if (wh.isValid()) {
				const int sb = style() ? style()->pixelMetric(QStyle::PM_ScrollBarExtent, nullptr, this)
						       : 16;
				const int pad = qMax(sb + 4, 16);
				const QRect avail = androidAvailableWindowRect(window());
				const int maxViewW =
					avail.isEmpty() ? wh.width()
							: qMax(120, OBSAndroidLayout::fitLimit(avail.width(), 8) - pad);
				const int viewW = qMin(wh.width(), maxViewW);
				const int contentH = scrollContentHeightForWidth(w, viewW);
				return QSize(viewW + pad, contentH + 4);
			}
		}
		return QScrollArea::sizeHint();
	}

protected:
	void resizeEvent(QResizeEvent *e) override
	{
		QScrollArea::resizeEvent(e);
		if (widgetResizable()) {
			if (QWidget *w = widget(); w && viewport()) {
				const int h = scrollContentHeightForWidth(w, viewport()->width());
				if (h > 0 && w->minimumHeight() != h)
					w->setMinimumHeight(h);
			}
		}
	}
};

static bool wrapOversizedDialogInScrollArea(QWidget *w)
{
	auto *dlg = qobject_cast<QDialog *>(w);
	if (!dlg || dlg->property("_obsAndroidScrollWrapped").toBool())
		return false;

	/* QWizardPrivate and QInputDialogPrivate hold raw d->mainLayout pointers to
	 * dlg->layout(); deleting oldLayout here would leave a dangling pointer (UAF).
	 * QProgressDialog lays out its children manually in resizeEvent() without a QLayout. */
	if (dlg->inherits("QWizard") || dlg->inherits("QInputDialog") || dlg->inherits("QProgressDialog"))
		return false;

	QLayout *oldLayout = dlg->layout();
	const bool dlgVisible = dlg->isVisible();
	QWidget *container = new QWidget();
	QDialogButtonBox *pinnedButtons = nullptr;
	bool resizableContent = true;

	auto reparentPreservingVisibility = [dlgVisible](QWidget *cw, QWidget *newParent) {
		if (!cw)
			return;
		const bool keepVisible = !cw->isHidden();
		cw->setParent(newParent);
		if (keepVisible && dlgVisible)
			cw->show();
	};
	auto reparentItemPreservingVisibility = [&](auto &&self, QLayoutItem *it, QWidget *newParent) -> void {
		if (!it)
			return;
		if (QWidget *cw = it->widget()) {
			reparentPreservingVisibility(cw, newParent);
		} else if (QLayout *sub = it->layout()) {
			for (int i = 0; i < sub->count(); ++i)
				self(self, sub->itemAt(i), newParent);
		}
	};

	if (!oldLayout) {
		/* 无根布局的绝对定位对话框（例如 obs-websocket 的 ConnectInfo）：
		 * 将所有直接子控件按原坐标迁入固定尺寸容器并套入 QScrollArea，
		 * 避免压小窗口时直接裁切内容或因无滚动区而溢出屏幕不可操作。 */
		const QList<QWidget *> children = dlg->findChildren<QWidget *>(Qt::FindDirectChildrenOnly);
		QList<QWidget *> movable;
		for (QWidget *cw : children) {
			if (cw && !cw->isWindow() && !qobject_cast<QSizeGrip *>(cw))
				movable.push_back(cw);
		}
		if (movable.isEmpty()) {
			delete container;
			return false;
		}
		const QSize contentSize = layoutlessDialogContentSize(dlg);
		container->setFixedSize(contentSize);
		for (QWidget *cw : movable) {
			const QRect geo = cw->geometry();
			reparentPreservingVisibility(cw, container);
			cw->setGeometry(geo);
		}
		resizableContent = false;
	} else if (auto *oldGrid = qobject_cast<QGridLayout *>(oldLayout)) {
		struct GridEntry {
			QLayoutItem *item;
			int r, c, rs, cs;
		};
		QList<GridEntry> entries;
		while (oldGrid->count() > 0) {
			int r = 0, c = 0, rs = 1, cs = 1;
			oldGrid->getItemPosition(0, &r, &c, &rs, &cs);
			QLayoutItem *it = oldGrid->takeAt(0);
			if (!it)
				continue;
			if (!pinnedButtons) {
				if (auto *bb = qobject_cast<QDialogButtonBox *>(it->widget())) {
					pinnedButtons = bb;
					delete it;
					continue;
				}
			}
			entries.push_back({it, r, c, rs, cs});
		}
		auto *newGrid = new QGridLayout(container);
		newGrid->setContentsMargins(oldGrid->contentsMargins());
		newGrid->setHorizontalSpacing(oldGrid->horizontalSpacing());
		newGrid->setVerticalSpacing(oldGrid->verticalSpacing());
		for (int r = 0; r < oldGrid->rowCount(); ++r)
			newGrid->setRowStretch(r, oldGrid->rowStretch(r));
		for (int c = 0; c < oldGrid->columnCount(); ++c)
			newGrid->setColumnStretch(c, oldGrid->columnStretch(c));
		for (const auto &e : entries) {
			reparentItemPreservingVisibility(reparentItemPreservingVisibility, e.item, container);
			if (QLayout *sub = e.item->layout()) {
				sub->setParent(nullptr);
				newGrid->addLayout(sub, e.r, e.c, e.rs, e.cs, e.item->alignment());
			} else {
				newGrid->addItem(e.item, e.r, e.c, e.rs, e.cs, e.item->alignment());
			}
		}
		delete oldLayout;
	} else if (auto *oldForm = qobject_cast<QFormLayout *>(oldLayout)) {
		struct FormRow {
			QLayoutItem *label = nullptr;
			QLayoutItem *field = nullptr;
			QLayoutItem *spanning = nullptr;
		};
		QList<FormRow> rows;
		const int rowCount = oldForm->rowCount();
		rows.reserve(rowCount);
		for (int row = 0; row < rowCount; ++row) {
			QFormLayout::TakeRowResult taken = oldForm->takeRow(0);
			if (!pinnedButtons && taken.labelItem && !taken.fieldItem) {
				if (auto *bb = qobject_cast<QDialogButtonBox *>(taken.labelItem->widget())) {
					pinnedButtons = bb;
					delete taken.labelItem;
					continue;
				}
			}
			if (!pinnedButtons && !taken.labelItem && taken.fieldItem) {
				if (auto *bb = qobject_cast<QDialogButtonBox *>(taken.fieldItem->widget())) {
					pinnedButtons = bb;
					delete taken.fieldItem;
					continue;
				}
			}
			FormRow fr;
			if (taken.labelItem && !taken.fieldItem)
				fr.spanning = taken.labelItem;
			else {
				fr.label = taken.labelItem;
				fr.field = taken.fieldItem;
			}
			rows.push_back(fr);
		}
		auto *newForm = new QFormLayout(container);
		newForm->setContentsMargins(oldForm->contentsMargins());
		newForm->setHorizontalSpacing(oldForm->horizontalSpacing());
		newForm->setVerticalSpacing(oldForm->verticalSpacing());
		newForm->setRowWrapPolicy(oldForm->rowWrapPolicy());
		newForm->setFieldGrowthPolicy(oldForm->fieldGrowthPolicy());
		newForm->setFormAlignment(oldForm->formAlignment());
		newForm->setLabelAlignment(oldForm->labelAlignment());
		auto addFormItem = [&](int row, QFormLayout::ItemRole role, QLayoutItem *it) {
			if (!it)
				return;
			reparentItemPreservingVisibility(reparentItemPreservingVisibility, it, container);
			if (QLayout *sub = it->layout()) {
				sub->setParent(nullptr);
				newForm->setLayout(row, role, sub);
			} else {
				newForm->setItem(row, role, it);
			}
		};
		for (int r = 0; r < rows.size(); ++r) {
			if (rows[r].spanning) {
				addFormItem(r, QFormLayout::SpanningRole, rows[r].spanning);
			} else {
				addFormItem(r, QFormLayout::LabelRole, rows[r].label);
				addFormItem(r, QFormLayout::FieldRole, rows[r].field);
			}
		}
		delete oldLayout;
	} else {
		auto *oldBox = qobject_cast<QBoxLayout *>(oldLayout);
		auto *newBox = new QBoxLayout(oldBox ? oldBox->direction() : QBoxLayout::TopToBottom, container);
		newBox->setContentsMargins(oldLayout->contentsMargins());
		newBox->setSpacing(oldLayout->spacing());
		while (oldLayout->count() > 0) {
			const int stretch = oldBox ? oldBox->stretch(0) : 0;
			QLayoutItem *it = oldLayout->takeAt(0);
			if (!it)
				continue;
			if (!pinnedButtons) {
				if (auto *bb = qobject_cast<QDialogButtonBox *>(it->widget())) {
					pinnedButtons = bb;
					delete it;
					continue;
				}
			}
			reparentItemPreservingVisibility(reparentItemPreservingVisibility, it, container);
			if (QLayout *sub = it->layout()) {
				sub->setParent(nullptr);
				newBox->addLayout(sub, stretch);
			} else {
				newBox->addItem(it);
				if (stretch > 0)
					newBox->setStretch(newBox->count() - 1, stretch);
			}
		}
		delete oldLayout;
	}

	dlg->setProperty("_obsAndroidScrollWrapped", true);

	/* 部分对话框（如 OBSBasicTransform）把主内容和 QDialogButtonBox 一起包在一个
	 * 内层容器里，直接遍历根布局拿不到它；若容器内仅存在唯一的可见顶层动作按钮栏，则提取
	 * 固定到窗口底部，保证“关闭/取消/确定/重置”始终无需滚动即可点击（跳过 QWizard）。 */
	if (resizableContent && !pinnedButtons && !dlg->inherits("QWizard")) {
		const QList<QDialogButtonBox *> boxes = container->findChildren<QDialogButtonBox *>();
		if (boxes.size() == 1) {
			QDialogButtonBox *candidate = boxes.first();
			bool nestedInSection = candidate->isHidden();
			for (const QWidget *p = candidate->parentWidget(); !nestedInSection && p && p != container;
			     p = p->parentWidget()) {
				if (qobject_cast<const QGroupBox *>(p) || qobject_cast<const QTabWidget *>(p) ||
				    qobject_cast<const QStackedWidget *>(p) ||
				    qobject_cast<const QAbstractScrollArea *>(p)) {
					nestedInSection = true;
					break;
				}
			}
			if (!nestedInSection) {
				if (QWidget *parentWidget = candidate->parentWidget();
				    parentWidget && parentWidget->layout()) {
					parentWidget->layout()->removeWidget(candidate);
				}
				pinnedButtons = candidate;
			}
		}
	}

	/* setWidgetResizable(true) 的 QScrollArea 仅保证子容器不小于 minimumSizeHint，
	 * 若表单控件允许纵向压缩（如 obs-websocket SettingsDialog），仍会被压成细线；
	 * 将容器最小高度锁为其自然 sizeHint，确保所有控件按完整高度舒展并触发纵向滚动。 */
	if (resizableContent && container->layout()) {
		container->layout()->activate();
		const int naturalH = container->sizeHint().height();
		if (naturalH > 0)
			container->setMinimumHeight(naturalH);
	}

	QScrollArea *scroll = new AndroidDialogScrollArea(dlg);
	scroll->setWidgetResizable(resizableContent);
	scroll->setFrameShape(QFrame::NoFrame);
	if (!resizableContent)
		scroll->setAlignment(Qt::AlignHCenter | Qt::AlignTop);
	scroll->setWidget(container);
	flickScrollerForArea(scroll);

	QVBoxLayout *root = new QVBoxLayout(dlg);
	root->setContentsMargins(0, 0, 0, 0);
	root->setSpacing(0);
	root->addWidget(scroll, 1);
	if (pinnedButtons) {
		reparentPreservingVisibility(pinnedButtons, dlg);
		QVBoxLayout *btnWrap = new QVBoxLayout();
		btnWrap->setContentsMargins(8, 4, 8, 8);
		btnWrap->addWidget(pinnedButtons);
		root->addLayout(btnWrap);
	}
	if (dlgVisible) {
		container->show();
		scroll->show();
	}
	dlg->setMinimumSize(0, 0);
	dlg->setMaximumSize(QWIDGETSIZE_MAX, QWIDGETSIZE_MAX);
	const int sbExtent =
		dlg->style() ? dlg->style()->pixelMetric(QStyle::PM_ScrollBarExtent, nullptr, scroll) : 16;
	const int pad = qMax(sbExtent + 4, 16);
	if (!resizableContent) {
		if (dlg->width() < container->width() + pad)
			dlg->resize(container->width() + pad, dlg->height());
		const QSize prevPref = dlg->property("_obsAndroidPreferredSize").toSize();
		const QSize wrappedPref(container->width() + pad, container->height() + pad);
		dlg->setProperty("_obsAndroidPreferredSize",
				 prevPref.isValid() ? prevPref.expandedTo(wrappedPref) : wrappedPref);
	} else {
		/* 对话框初始尺寸若小于可用区（如 NDI 设置动态追加说明后触发压缩包裹），
		 * 包裹后应按内容自然尺寸 + 滚动条/按钮栏适当撑开到可用区上限并居中，
		 * 避免窗口停留在过小的初始尺寸上同时挤出横向与纵向滚动条。 */
		const QRect avail = androidAvailableWindowRect(dlg);
		if (!avail.isEmpty()) {
			const int margin = 8;
			const int maxW = OBSAndroidLayout::fitLimit(avail.width(), margin);
			const int maxH = OBSAndroidLayout::fitLimit(avail.height(), margin);
			const QSize hint = container->sizeHint();
			const int targetW = qMin(qMax(dlg->width(), hint.width() + pad), maxW);
			const int contentH = scrollContentHeightForWidth(container, qMax(120, targetW - pad));
			if (contentH > 0)
				container->setMinimumHeight(contentH);
			const int btnH = pinnedButtons ? (pinnedButtons->sizeHint().height() + 12) : 0;
			const int targetH = qMin(qMax(dlg->height(), contentH + btnH + 8), maxH);
			const QSize prevPref = dlg->property("_obsAndroidPreferredSize").toSize();
			const QSize wrappedPref(qMax(dlg->width(), hint.width() + pad),
						qMax(dlg->height(), contentH + btnH + 8));
			dlg->setProperty("_obsAndroidPreferredSize",
					 prevPref.isValid() ? prevPref.expandedTo(wrappedPref) : wrappedPref);
			if (targetW != dlg->width() || targetH != dlg->height()) {
				dlg->resize(targetW, targetH);
				if (dlg->width() <= avail.width() && dlg->height() <= avail.height())
					dlg->move(avail.center() - QPoint(dlg->width() / 2, dlg->height() / 2));
			}
		}
	}
	return true;
}

static bool dialogHasCrushedControls(QDialog *dlg)
{
	/* Only inspect child widget heights after the dialog is shown and its showEvent()
	 * (e.g. QMessageBoxPrivate::updateSize()) has completed initial layout. */
	if (!dlg || !dlg->isVisible() || !dlg->layout() || dlg->property("_obsAndroidScrollWrapped").toBool())
		return false;

	/* 自带主滚动区/分隔条/分页容器的复杂对话框交由其内部管理，不做外层整窗包裹。 */
	for (const QWidget *child : dlg->findChildren<QWidget *>(Qt::FindDirectChildrenOnly)) {
		if (qobject_cast<const QScrollArea *>(child) || qobject_cast<const QSplitter *>(child) ||
		    qobject_cast<const QStackedWidget *>(child) || qobject_cast<const QTabWidget *>(child))
			return false;
	}

	dlg->layout()->activate();
	for (QWidget *child : dlg->findChildren<QWidget *>()) {
		if (child && child->layout())
			child->layout()->activate();
	}

	for (const QWidget *c : dlg->findChildren<QWidget *>()) {
		if (!c || !c->isVisibleTo(dlg) || c->isWindow())
			continue;
		const bool isFormCtrl = qobject_cast<const QLineEdit *>(c) ||
					qobject_cast<const QAbstractSpinBox *>(c) ||
					qobject_cast<const QComboBox *>(c) || qobject_cast<const QAbstractButton *>(c);
		if (!isFormCtrl)
			continue;
		bool insideScrollOrButtons = false;
		for (const QWidget *p = c->parentWidget(); p && p != dlg; p = p->parentWidget()) {
			if (qobject_cast<const QAbstractScrollArea *>(p) ||
			    qobject_cast<const QDialogButtonBox *>(p)) {
				insideScrollOrButtons = true;
				break;
			}
		}
		if (insideScrollOrButtons)
			continue;
		const QSize sh = c->sizeHint();
		if (sh.height() >= 18 && c->height() > 0 && c->height() + 4 < sh.height())
			return true;
	}
	return false;
}

/* Expand master-detail QDialogs (containing a horizontal QSplitter with a QScrollArea)
 * when dynamic content (e.g. switching from an empty placeholder to a form page) overflows
 * the detail pane horizontally while plenty of screen width remains available. */
static void expandMasterDetailDialogIfClipped(QDialog *dlg)
{
	if (!dlg || !dlg->isVisible())
		return;
	const QRect avail = androidAvailableWindowRect(dlg);
	if (avail.isEmpty())
		return;
	const int maxW = OBSAndroidLayout::fitLimit(avail.width(), 8);
	const int maxH = OBSAndroidLayout::fitLimit(avail.height(), 8);
	if (dlg->width() >= maxW && dlg->height() >= maxH)
		return;

	QSplitter *horizSplitter = nullptr;
	int extraW = 0;
	int extraH = 0;
	for (QSplitter *sp : dlg->findChildren<QSplitter *>()) {
		if (!sp || !sp->isVisibleTo(dlg) || sp->orientation() != Qt::Horizontal)
			continue;
		for (QScrollArea *sa : sp->findChildren<QScrollArea *>()) {
			if (!sa || !sa->isVisibleTo(dlg) || !sa->widget() || !sa->viewport())
				continue;
			const QSize hint = sa->widget()->sizeHint();
			const QSize vp = sa->viewport()->size();
			if (vp.width() > 0 && hint.width() > vp.width() + 4) {
				extraW = qMax(extraW, hint.width() - vp.width() + 24);
				horizSplitter = sp;
			}
			if (vp.height() > 0 && hint.height() > vp.height() + 4) {
				extraH = qMax(extraH, hint.height() - vp.height() + 16);
				horizSplitter = sp;
			}
		}
	}
	if (!horizSplitter || (extraW <= 0 && extraH <= 0))
		return;

	const int targetW = qMin(maxW, dlg->width() + extraW);
	const int targetH = qMin(maxH, dlg->height() + extraH);
	const int addedW = targetW - dlg->width();
	if (targetW == dlg->width() && targetH == dlg->height())
		return;

	dlg->resize(targetW, targetH);
	const QSize prevPref = dlg->property("_obsAndroidPreferredSize").toSize();
	dlg->setProperty("_obsAndroidPreferredSize",
			 prevPref.isValid() ? prevPref.expandedTo(QSize(targetW, targetH)) : QSize(targetW, targetH));
	if (addedW > 0 && horizSplitter->count() == 2) {
		QList<int> sizes = horizSplitter->sizes();
		if (sizes.size() == 2 && sizes[1] > 0) {
			sizes[1] += addedW;
			horizSplitter->setSizes(sizes);
		}
	}
	if (dlg->width() <= avail.width() && dlg->height() <= avail.height())
		dlg->move(avail.center() - QPoint(dlg->width() / 2, dlg->height() / 2));
}

static void clampTopLevelToScreen(QWidget *w)
{
	if (!w || w->property("_obsAndroidClamping").toBool())
		return;
	w->setProperty("_obsAndroidClamping", true);
	struct ClampReset {
		QPointer<QWidget> target;
		~ClampReset()
		{
			if (target)
				target->setProperty("_obsAndroidClamping", false);
		}
	} guard{w};

	/* 无根布局的绝对定位 QDialog（如 obs-websocket ConnectInfo）：
	 * 若子控件总尺寸超出屏幕可用区，先套 QScrollArea 再压尺寸，防止直接裁切。 */
	if (auto *dlg = qobject_cast<QDialog *>(w);
	    dlg && !dlg->layout() && !dlg->property("_obsAndroidScrollWrapped").toBool()) {
		const QRect avail = androidAvailableWindowRect(dlg);
		if (!avail.isEmpty()) {
			const int margin = 8;
			const QSize maxSize(OBSAndroidLayout::fitLimit(avail.width(), margin),
					    OBSAndroidLayout::fitLimit(avail.height(), margin));
			const QSize content = layoutlessDialogContentSize(dlg);
			if (content.width() > maxSize.width() || content.height() > maxSize.height())
				wrapOversizedDialogInScrollArea(dlg);
		}
	}

	AndroidFitResult r = androidFitTopLevelToScreen(w);

	auto *dlg = qobject_cast<QDialog *>(w);
	if (dlg)
		expandMasterDetailDialogIfClipped(dlg);
	const bool needsScrollWrap = (r.resized && r.actual != r.target) || (dlg && dialogHasCrushedControls(dlg));
	if (needsScrollWrap && wrapOversizedDialogInScrollArea(w)) {
		r = androidFitTopLevelToScreen(w);
		obsAndroidDisplayLog("CLAMP-SCROLL-WRAPPED %s -> 目标 %dx%d 实际 %dx%d（可用 %dx%d）",
				     w->metaObject()->className(), r.target.width(), r.target.height(),
				     r.actual.width(), r.actual.height(), r.avail.width(), r.avail.height());
		return;
	}

	if (!r.resized)
		return; /* 尺寸已经合适（或本来就不该压），不产生任何可见动作 */

	/* resize 被挡住，说明这个对话框还带着"桌面尺寸假设"（.ui 里写死的 minimumSize
	 * 或某个子控件的 minimumHeight），需要在它的构造函数里放宽 —— 见
	 * OBSBasicSourceSelect / OBSBasicSettings 的 #ifdef __ANDROID__ 块。
	 *
	 * 常见三类来源：
	 *   ① .ui 里写死 minimumHeight；
	 *   ② 布局首次 show 时把窗口自己的 minimumSize 设成布局最小尺寸
	 *      （QLayout 默认 SetDefaultConstraint），QWidget::resize() 被它夹住；
	 *   ③ QLayout 算最小尺寸走 qSmartMinSize()（qlayoutengine.cpp:321-333）：
	 *      sizePolicy 没有 ShrinkFlag 时取 max(sizeHint, minimumSizeHint)。
	 * ②③ 都能用"在源码里放宽最小尺寸"绕开，不需要去碰这些机制。 */
	if (r.actual != r.target) {
		/* 诊断：找出最占高度的那个子控件，够定位了（不再排前 5 名）。 */
		QString worst;
		int worstH = 0;
		for (QWidget *c : w->findChildren<QWidget *>()) {
			const int h = c->minimumSizeHint().height();
			if (h > worstH) {
				worstH = h;
				worst = QStringLiteral("%1/%2 minH=%3 sizeHint=%4")
						.arg(QString::fromLatin1(c->metaObject()->className()),
						     c->objectName())
						.arg(c->minimumHeight())
						.arg(c->sizeHint().height());
			}
		}

		/* Intentionally avoid forcing size via setMinimumSize(0, 0) + SetNoConstraint:
		 * shrinking a window below its layout minimum creates an inconsistent state where
		 * child widgets clip outside the window and list scrolling/hit-testing break.
		 *
		 * Fix dialogs by relaxing minimum sizes in their own constructors (see #ifdef __ANDROID__
		 * blocks in OBSBasicSourceSelect / OBSBasicSettings). This log identifies dialogs that
		 * still need source-level minimum-size adjustments. */
		obsAndroidDisplayLog(
			"CLAMP-BLOCKED %s：目标 %dx%d 实际 %dx%d；最占高度=%s —— 该对话框需要在源码里放宽最小尺寸",
			w->metaObject()->className(), r.target.width(), r.target.height(), r.actual.width(),
			r.actual.height(), worst.toUtf8().constData());
	}

	obsAndroidDisplayLog("CLAMP %s %dx%d -> 目标 %dx%d 实际 %dx%d（可用 %dx%d）", w->metaObject()->className(),
			     r.before.width(), r.before.height(), r.target.width(), r.target.height(),
			     r.actual.width(), r.actual.height(), r.avail.width(), r.avail.height());
}

/* 为滚动区启用单指触摸滑动（QScroller + AndroidTouchScrollGuard）。
 *
 * 不直接挂 QScroller::grabGesture(LeftMouseButtonGesture) + MousePressEventDelay：
 *   Qt 6 内置单例 PressDelayHandler::sendingEvent 在派发单击触发的模态循环
 *   （例如点控制按钮里的“设置”进入 OBSBasicSettings::exec()）期间全程保持 true，
 *   会导致弹窗内的所有 QScroller 被全局 shouldEventBeIgnored() 吞掉而无法滑动。
 *   改为仅配置 QScroller 实例，统一由 AndroidTouchScrollGuard 负责 150ms 延迟按下、
 *   拖拽防误触、以及 QSlider 垂直/水平方向分流；同时关闭越界回弹移位。 */
static bool canScrollAxis(const QScrollBar *bar)
{
	return bar && bar->maximum() > bar->minimum();
}

static bool canScrollAreaAnyDirection(const QAbstractScrollArea *area)
{
	return area && (canScrollAxis(area->horizontalScrollBar()) || canScrollAxis(area->verticalScrollBar()));
}

static QComboBox *comboBoxForPopup(const QWidget *popup)
{
	if (!popup || popup->windowType() != Qt::Popup)
		return nullptr;
	auto *combo = qobject_cast<QComboBox *>(popup->parentWidget());
	return combo && combo->view()->window() == popup ? combo : nullptr;
}

static bool isAndroidScrollTargetAllowed(const QWidget *area)
{
	if (!area)
		return false;
	const QWidget *win = area->window();
	if (!win)
		return true;
	if (win->windowType() == Qt::ToolTip || win->inherits("QDockWidgetGroupWindow"))
		return false;
	if (win->windowType() == Qt::Popup)
		return comboBoxForPopup(win) != nullptr;
	return true;
}

static bool isTabBarVertical(const QTabBar *bar)
{
	if (!bar)
		return false;
	const QTabBar::Shape s = bar->shape();
	return s == QTabBar::RoundedWest || s == QTabBar::RoundedEast || s == QTabBar::TriangularWest ||
	       s == QTabBar::TriangularEast;
}

static bool tabBarScrollRange(const QTabBar *bar, qreal &posOut, qreal &maxOut, qreal &viewportOut)
{
	posOut = 0.0;
	maxOut = 0.0;
	viewportOut = 0.0;
	if (!bar || bar->count() <= 1)
		return false;

	const bool vertical = isTabBarVertical(bar);
	int firstStart = 0;
	int lastEnd = 0;
	bool found = false;
	for (int i = 0; i < bar->count(); ++i) {
		if (!bar->isTabVisible(i))
			continue;
		const QRect r = bar->tabRect(i);
		if (r.isEmpty())
			continue;
		const int s = vertical ? r.top() : r.left();
		const int e = vertical ? r.bottom() : r.right();
		if (!found) {
			firstStart = s;
			lastEnd = e;
			found = true;
		} else {
			firstStart = qMin(firstStart, s);
			lastEnd = qMax(lastEnd, e);
		}
	}
	if (!found)
		return false;

	int arrowExtent = 0;
	for (const QToolButton *btn : bar->findChildren<QToolButton *>(Qt::FindDirectChildrenOnly)) {
		if (!btn || !btn->isVisibleTo(bar))
			continue;
		const Qt::ArrowType at = btn->arrowType();
		if (at == Qt::LeftArrow || at == Qt::RightArrow || at == Qt::UpArrow || at == Qt::DownArrow)
			arrowExtent += vertical ? btn->height() : btn->width();
	}

	const int totalExtent = vertical ? bar->height() : bar->width();
	const int viewExtent = qMax(1, totalExtent - arrowExtent);
	const int contentExtent = lastEnd - firstStart + 1;
	const int maxScroll = qMax(0, contentExtent - viewExtent);
	if (maxScroll <= 0)
		return false;

	posOut = static_cast<qreal>(qBound(0, -firstStart, maxScroll));
	maxOut = static_cast<qreal>(maxScroll);
	viewportOut = static_cast<qreal>(viewExtent);
	return true;
}

static const QPointingDevice *androidTabPixelScrollDevice()
{
	static QPointingDevice dev(QStringLiteral("AndroidTabScroll"), 0, QInputDevice::DeviceType::TouchPad,
				   QPointingDevice::PointerType::Finger,
				   QInputDevice::Capability::Position | QInputDevice::Capability::PixelScroll, 1, 0);
	return &dev;
}

static void applyTabBarScrollDelta(QTabBar *bar, int deltaPx)
{
	if (!bar || deltaPx == 0)
		return;
	const bool vertical = isTabBarVertical(bar);
	int d = deltaPx;
	if (!vertical && bar->layoutDirection() == Qt::RightToLeft)
		d = -d;
	const QPoint pixelDelta = vertical ? QPoint(0, d) : QPoint(d, 0);
	const QPoint angleDelta = vertical ? QPoint(0, d > 0 ? 120 : -120) : QPoint(d > 0 ? 120 : -120, 0);
	const QPointF center = QRectF(bar->rect()).center();
	const QPointF globalCenter = bar->mapToGlobal(center);
	QWheelEvent ev(center, globalCenter, pixelDelta, angleDelta, Qt::NoButton, Qt::NoModifier, Qt::ScrollUpdate,
		       false, Qt::MouseEventSynthesizedByQt, androidTabPixelScrollDevice());
	QApplication::sendEvent(bar, &ev);
}

static QScroller *configureFlickScroller(QWidget *target)
{
	if (!target)
		return nullptr;
	if (QScroller::hasScroller(target))
		return QScroller::scroller(target);

	QScroller *scroller = QScroller::scroller(target);
	if (!scroller)
		return nullptr;
	QScrollerProperties props = scroller->scrollerProperties();
	props.setScrollMetric(QScrollerProperties::DragStartDistance, 0.002);
	props.setScrollMetric(QScrollerProperties::MousePressEventDelay, 0.0);
	props.setScrollMetric(QScrollerProperties::HorizontalOvershootPolicy, QScrollerProperties::OvershootAlwaysOff);
	props.setScrollMetric(QScrollerProperties::VerticalOvershootPolicy, QScrollerProperties::OvershootAlwaysOff);
	scroller->setScrollerProperties(props);
	return scroller;
}

static QScroller *flickScrollerForArea(QAbstractScrollArea *area)
{
	if (!isAndroidScrollTargetAllowed(area))
		return nullptr;

	QWidget *vp = area->viewport();
	if (!vp)
		return nullptr;
	if (QScroller::hasScroller(vp)) {
		QScroller *existing = QScroller::scroller(vp);
		if (existing)
			obsAndroidAttachScrollCache(area, existing);
		return existing;
	}

	if (auto *itemView = qobject_cast<QAbstractItemView *>(area)) {
		itemView->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
		itemView->setHorizontalScrollMode(QAbstractItemView::ScrollPerPixel);
	}

	QScroller *scroller = configureFlickScroller(vp);
	if (scroller)
		obsAndroidAttachScrollCache(area, scroller);
	return scroller;
}

static void fitPopupToSafeArea(QWidget *popup, const QWidget *anchor, int paddingPx, bool clampSize)
{
	if (!popup || !popup->isVisible())
		return;
	const QRect available = androidAvailablePopupRect(popup, anchor, paddingPx);
	if (available.isEmpty())
		return;

	QRect geometry = popup->geometry();
	if (clampSize)
		geometry.setSize(geometry.size().boundedTo(available.size()));
	if (geometry.width() <= available.width()) {
		geometry.moveLeft(qBound(available.left(), geometry.left(), available.right() - geometry.width() + 1));
	} else {
		geometry.moveLeft(available.left());
	}
	if (geometry.height() <= available.height()) {
		geometry.moveTop(qBound(available.top(), geometry.top(), available.bottom() - geometry.height() + 1));
	} else {
		geometry.moveTop(available.top());
	}
	if (geometry != popup->geometry())
		popup->setGeometry(geometry);
}

static void fitComboBoxPopup(QWidget *popup, const QComboBox *combo)
{
	fitPopupToSafeArea(popup, combo, 8, true);

	QAbstractItemView *view = combo->view();
	flickScrollerForArea(view);
	view->scrollTo(view->currentIndex());
}

static void fitAndroidPopup(QWidget *pw)
{
	if (!pw || !pw->isVisible())
		return;
	if (const auto *combo = comboBoxForPopup(pw)) {
		fitComboBoxPopup(pw, combo);
	} else if (qobject_cast<QMenu *>(pw)) {
		fitPopupToSafeArea(pw, pw->parentWidget(), 0, false);
	}
}

class AndroidTouchScrollGuard : public QObject {
public:
	static AndroidTouchScrollGuard *&globalSlot()
	{
		static AndroidTouchScrollGuard *guard = nullptr;
		return guard;
	}

	static AndroidTouchScrollGuard *current() { return globalSlot(); }

	bool isCancelRelease(const QEvent *e) const
	{
		return cancelingScroll && e && e->type() == QEvent::MouseButtonRelease;
	}

	int delayedPressElapsedMs(const QEvent *e) const
	{
		if (replayingEvent != e || !monotonicClock.isValid())
			return 0;
		return int(qBound(qint64(0), monotonicClock.elapsed() - pressElapsedMs, qint64(400)));
	}

	void sendCancelRelease(QApplication *app, QWidget *target, const QMouseEvent *refEvent = nullptr)
	{
		if (!app || !target)
			return;
		const QPointF farAway(-1e6, -1e6);
		QMouseEvent cancelRelease(QEvent::MouseButtonRelease, farAway, farAway, farAway, Qt::LeftButton,
					  Qt::NoButton, refEvent ? refEvent->modifiers() : Qt::NoModifier,
					  refEvent ? refEvent->source() : Qt::MouseEventSynthesizedByQt,
					  refEvent ? refEvent->pointingDevice() : QPointingDevice::primaryPointingDevice());
		if (refEvent)
			cancelRelease.setTimestamp(refEvent->timestamp());
		ScopedAssign<bool> cancelScope(cancelingScroll, true);
		dispatchReplayedEvent(app, target, &cancelRelease);
	}

	explicit AndroidTouchScrollGuard(QObject *parent) : QObject(parent)
	{
		monotonicClock.start();
		holdTimer.setSingleShot(true);
		connect(&holdTimer, &QTimer::timeout, this, [this] {
			if (pendingTarget && qApp)
				promotePendingToWidget(static_cast<QApplication *>(qApp));
		});
	}

	~AndroidTouchScrollGuard() override
	{
		if (globalSlot() == this)
			globalSlot() = nullptr;
	}

	bool beforeNotify(QApplication *app, QObject *receiver, QEvent *e, bool &outResult)
	{
		if (replayingEvent == e)
			return false;

		const QEvent::Type type = e->type();
		if (type == QEvent::ApplicationStateChange) {
			const auto state = QGuiApplication::applicationState();
			if (state == Qt::ApplicationSuspended || state == Qt::ApplicationHidden) {
				touchMousePointId = -1;
				inTouchEndSynthesis = false;
				reset();
			}
			return false;
		}
		if (type == QEvent::TouchBegin || type == QEvent::TouchUpdate || type == QEvent::TouchEnd) {
			if (qobject_cast<QWindow *>(receiver) != nullptr) {
				if (type == QEvent::TouchBegin) {
					inTouchEndSynthesis = false;
					auto *te = static_cast<QTouchEvent *>(e);
					touchMousePointId = te->points().isEmpty() ? -1 : te->points().first().id();
				} else if (type == QEvent::TouchUpdate) {
					inTouchEndSynthesis = false;
					auto *te = static_cast<QTouchEvent *>(e);
					if (touchMousePointId < 0 && !te->points().isEmpty())
						touchMousePointId = te->points().first().id();
					if (touchMousePointId >= 0) {
						for (const auto &pt : te->points()) {
							if (pt.id() == touchMousePointId &&
							    pt.state() == QEventPoint::State::Released) {
								inTouchEndSynthesis = true;
								touchMousePointId = -1;
								break;
							}
						}
					}
				} else {
					inTouchEndSynthesis = true;
					touchMousePointId = -1;
				}
			}
			return false;
		}
		if (type == QEvent::TouchCancel) {
			handleTouchCancel(app);
			return false;
		}
		if (type == QEvent::UngrabMouse) {
			if (receiver == pendingTarget || receiver == postHoldTarget || receiver == activeHoldTarget ||
			    receiver == scrollerTarget || receiver == lastTouchTarget)
				reset();
			return false;
		}
		if (type == QEvent::Hide) {
			QWidget *trackedWin = activeWindow();
			if (trackedWin && receiver == trackedWin)
				reset();
			return false;
		}
		if (type == QEvent::WindowDeactivate) {
			// On Android, Qt's topmost non-modal floating window (e.g. Stats / Multiview)
			// can bounce QEvent::WindowDeactivate to OBSBasic mid-touch while the finger is
			// still physically on OBSBasic. Only cancel the in-flight scroll-guard press
			// when the app leaves foreground, a modal/popup interrupts input, or the
			// deactivated window is itself a floating window.
			QWidget *trackedWin = activeWindow();
			if (trackedWin && receiver == trackedWin && obsAndroidShouldCancelOnWindowDeactivate(trackedWin))
				reset();
			return false;
		}
		if (type != QEvent::MouseButtonPress && type != QEvent::MouseButtonDblClick &&
		    type != QEvent::MouseMove && type != QEvent::MouseButtonRelease)
			return false;

		auto *me = static_cast<QMouseEvent *>(e);

		if (type == QEvent::MouseButtonPress || type == QEvent::MouseButtonDblClick)
			return handlePress(me, receiver, outResult);
		if (type == QEvent::MouseMove)
			return handleMove(app, me, outResult);
		return handleRelease(app, receiver, me, outResult);
	}

	void afterNotify(QEvent *e)
	{
		if (replayingEvent == e)
			return;
		if (e->type() == QEvent::MouseButtonRelease) {
			inTouchEndSynthesis = false;
			activeHoldTarget.clear();
			postHoldTarget.clear();
			postHoldArea.clear();
			postHoldViewport.clear();
			lastTouchTarget.clear();
		}
	}

private:
	static constexpr int HOLD_DELAY_MS = 150;
	static constexpr int AXIS_SLOP_LOGICAL_PX = 10;
	static constexpr int POST_HOLD_SLOP_LOGICAL_PX = 18;

	template<typename T> struct ScopedAssign {
		T &slot;
		T prev;
		explicit ScopedAssign(T &s, T v) : slot(s), prev(s) { slot = v; }
		~ScopedAssign() { slot = prev; }
	};

	QWidget *activeWindow() const
	{
		QWidget *w = pendingTarget
				     ? pendingTarget.data()
				     : (postHoldTarget ? postHoldTarget.data()
						       : (activeHoldTarget ? activeHoldTarget.data()
									   : (scrollerTarget ? scrollerTarget.data()
											     : lastTouchTarget.data())));
		return w ? w->window() : nullptr;
	}

	static QWidget *findScrollTarget(QWidget *leaf, QAbstractScrollArea **outArea)
	{
		if (outArea)
			*outArea = nullptr;
		if (!leaf)
			return nullptr;
		if (QWidget *pop = QApplication::activePopupWidget(); pop && !pop->isAncestorOf(leaf) && pop != leaf)
			return nullptr;

		/* Overflowing or movable QTabBar (including dock tab bars like 混音器 / 转场动画 / 多路推流):
		 * reuse the exact same single-finger touch scroll guard + QScroller flow as
		 * draggable item views (SourceTree/SceneTree):
		 *   - quick tap -> switch tab
		 *   - immediate swipe (< 150ms) -> smooth QScroller scroll (never accidental drag)
		 *   - hold (>= 150ms) then drag -> tab reorder (when bar->isMovable() is true).
		 * Leave the bar's ◀/▶ scroll arrows untouched. */
		if (!qobject_cast<QToolButton *>(leaf)) {
			for (QWidget *cur = leaf; cur; cur = cur->isWindow() ? nullptr : cur->parentWidget()) {
				auto *bar = qobject_cast<QTabBar *>(cur);
				if (!bar)
					continue;
				qreal pos = 0.0, maxScroll = 0.0, vpW = 0.0;
				if (isAndroidScrollTargetAllowed(bar) &&
				    (tabBarScrollRange(bar, pos, maxScroll, vpW) || bar->isMovable()))
					return bar;
				break;
			}
		}

		for (QWidget *cur = leaf; cur; cur = cur->isWindow() ? nullptr : cur->parentWidget()) {
			auto *area = qobject_cast<QAbstractScrollArea *>(cur->parentWidget());
			if (!area || area->viewport() != cur)
				continue;
			if (!isAndroidScrollTargetAllowed(area))
				return nullptr;
			if (canScrollAreaAnyDirection(area)) {
				if (outArea)
					*outArea = area;
				return cur;
			}
		}
		return nullptr;
	}

	static bool canHoldTransitionToScroll(const QWidget *target, const QAbstractScrollArea *area)
	{
		if (!target || qobject_cast<const QAbstractItemView *>(area))
			return false;
		if (const auto *bar = qobject_cast<const QTabBar *>(target); bar && bar->isMovable())
			return false;
		return !qobject_cast<const QSlider *>(target) && !qobject_cast<const QComboBox *>(target) &&
		       !qobject_cast<const QAbstractSpinBox *>(target) && !qobject_cast<const QLineEdit *>(target) &&
		       !qobject_cast<const QTextEdit *>(target) && !qobject_cast<const QPlainTextEdit *>(target);
	}

	static std::unique_ptr<QMouseEvent> cloneMouseEvent(const QMouseEvent *me)
	{
		return std::unique_ptr<QMouseEvent>(static_cast<QMouseEvent *>(me->clone()));
	}

	void dispatchReplayedEvent(QApplication *app, QWidget *target, QEvent *ev)
	{
		ScopedAssign<QEvent *> scope(replayingEvent, ev);
		app->QApplication::notify(target, ev);
	}

	void clearPending()
	{
		holdTimer.stop();
		heldPress.reset();
		pendingTarget.clear();
		pendingSlider.clear();
		pendingArea.clear();
		pendingViewport.clear();
	}

	static bool isInsideDragEnabledItemView(const QWidget *w)
	{
		if (!w || qobject_cast<const QAbstractButton *>(w))
			return false;
		for (const QWidget *cur = w; cur; cur = cur->isWindow() ? nullptr : cur->parentWidget()) {
			if (const auto *view = qobject_cast<const QAbstractItemView *>(cur))
				return view->dragEnabled();
		}
		return false;
	}

	void handleTouchCancel(QApplication *app)
	{
		touchMousePointId = -1;
		inTouchEndSynthesis = false;
		const bool hadPending = (pendingTarget != nullptr);
		const bool hadScroller = (scrollerTarget != nullptr);
		QPointer<QWidget> cancelTarget =
			postHoldTarget ? postHoldTarget
				       : (activeHoldTarget ? activeHoldTarget
							   : (!hadPending ? lastTouchTarget : QPointer<QWidget>{}));
		reset();
		if (hadPending || hadScroller || cancelTarget)
			suppressNextRelease = true;
		/* Android sends ACTION_CANCEL (TouchCancel) the instant View.startDragAndDrop()
		 * begins. Sending a synthetic far-away MouseButtonRelease to a drag-enabled
		 * QAbstractItemView (SourceTree, SceneTree, Filters) clears its selection mid-drag,
		 * causing dropEvent() to see empty selectedIndexes() and do nothing. */
		if (cancelTarget && !cancelTarget->inherits("OBSBasicPreview") &&
		    !cancelTarget->inherits("OBSProjector") && !isInsideDragEnabledItemView(cancelTarget))
			sendCancelRelease(app, cancelTarget);
	}

	static void detectScrollableAxes(QWidget *vp, bool &allowX, bool &allowY)
	{
		allowX = true;
		allowY = true;
		if (!vp)
			return;
		if (qobject_cast<QTabBar *>(vp)) {
			allowX = true;
			allowY = false;
			return;
		}
		if (auto *area = qobject_cast<QAbstractScrollArea *>(vp->parentWidget())) {
			const bool canX = canScrollAxis(area->horizontalScrollBar());
			const bool canY = canScrollAxis(area->verticalScrollBar());
			if (canX || canY) {
				allowX = canX;
				allowY = canY;
			}
		}
	}

	bool handlePress(const QMouseEvent *me, QObject *receiver, bool &outResult)
	{
		suppressNextRelease = false;
		if (me->button() != Qt::LeftButton)
			return false;
		if (me->source() == Qt::MouseEventNotSynthesized)
			return false;
		reset();

		auto *widget = qobject_cast<QWidget *>(receiver);
		if (!widget)
			return false;

		lastTouchTarget = widget;

		QAbstractScrollArea *area = nullptr;
		QWidget *vp = findScrollTarget(widget, &area);
		auto *tabBar = qobject_cast<QTabBar *>(vp);
		if (!vp || (!area && !tabBar))
			return false;

		const qint64 nowMs = monotonicClock.elapsed();
		const bool useEvtTs = (me->timestamp() > 0);
		const qint64 inputTs = obs_android_scroll_filter::TouchScrollInputFilter::pickEventTimestampMs(
			me->timestamp(), nowMs);

		QScroller *scroller = QScroller::hasScroller(vp) ? QScroller::scroller(vp) : nullptr;
		if (scroller && scroller->state() != QScroller::Inactive) {
			const QPointF pressLocal = vp->mapFromGlobal(me->globalPosition());
			const bool consumed = scroller->handleInput(QScroller::InputPress, pressLocal, inputTs);
			if (consumed && scroller->state() != QScroller::Inactive) {
				scrollerTarget = vp;
				bool allowX = true;
				bool allowY = true;
				detectScrollableAxes(vp, allowX, allowY);
				scrollFilter.beginDrag(pressLocal.x(), pressLocal.y(), inputTs, useEvtTs, allowX,
						       allowY);
				outResult = true;
				return true;
			}
			if (scroller->state() != QScroller::Inactive)
				scroller->stop();
		}

		if (area) {
			if (auto *slider = qobject_cast<QSlider *>(widget); slider && slider->isEnabled()) {
				const bool canScrollPerp =
					(slider->orientation() == Qt::Horizontal)
						? canScrollAxis(area->verticalScrollBar())
						: canScrollAxis(area->horizontalScrollBar());
				if (!canScrollPerp) {
					activeHoldTarget = slider;
					return false;
				}
				pendingSlider = slider;
			}
		}

		pendingTarget = widget;
		pendingArea = area;
		pendingViewport = vp;
		pressGlobal = me->globalPosition().toPoint();
		pressGlobalF = me->globalPosition();
		pressElapsedMs = nowMs;
		pressInputTimestampMs = inputTs;
		pressUseEventTimestamp = useEvtTs;
		heldPress = cloneMouseEvent(me);
		// Keep the press pending in dropdowns so a slow drag cannot start item selection.
		if (!area || !comboBoxForPopup(area->window()))
			holdTimer.start(HOLD_DELAY_MS);
		outResult = true;
		return true;
	}

	bool handleMove(QApplication *app, const QMouseEvent *me, bool &outResult)
	{
		if (activeHoldTarget)
			return false;
		if (scrollerTarget) {
			const bool fromTouchEnd = inTouchEndSynthesis && (me->source() != Qt::MouseEventNotSynthesized);
			const QPointF localPos = scrollerTarget->mapFromGlobal(me->globalPosition());
			const auto step = scrollFilter.filterMove(localPos.x(), localPos.y(), me->timestamp(),
								  monotonicClock.elapsed(), fromTouchEnd);
			if (step.deliver) {
				QScroller::scroller(scrollerTarget)
					->handleInput(QScroller::InputMove, QPointF(step.x, step.y), step.tsMs);
			}
			outResult = true;
			return true;
		}
		if (pendingTarget) {
			if (!pendingViewport || !heldPress) {
				reset();
				return false;
			}
			const QPoint delta = me->globalPosition().toPoint() - pressGlobal;
			const int dx = qAbs(delta.x());
			const int dy = qAbs(delta.y());
			const int slop = qMax(AXIS_SLOP_LOGICAL_PX, QApplication::startDragDistance());
			if (dx + dy < slop) {
				outResult = true;
				return true;
			}
			if (pendingSlider && pendingSlider->isEnabled()) {
				const bool alongSlider =
					(pendingSlider->orientation() == Qt::Horizontal) ? (dx >= dy) : (dy >= dx);
				if (alongSlider) {
					promotePendingToWidget(app);
					return false;
				}
			}
			if (!promotePendingToScroller(me)) {
				/* Non-overflowing movable QTabBar: ignore fast accidental swipe before
				 * HOLD_DELAY_MS instead of starting tab drag; user can hold >= 150ms to drag. */
				if (auto *bar = qobject_cast<QTabBar *>(pendingViewport.data());
				    bar && bar->isMovable()) {
					clearPending();
					suppressNextRelease = true;
					outResult = true;
					return true;
				}
				promotePendingToWidget(app);
				return false;
			}
			outResult = true;
			return true;
		}
		if (postHoldTarget) {
			if (!postHoldViewport || (!postHoldArea && !qobject_cast<QTabBar *>(postHoldViewport)) ||
			    QApplication::activePopupWidget()) {
				postHoldTarget.clear();
				postHoldArea.clear();
				postHoldViewport.clear();
				return false;
			}
			const QPoint delta = me->globalPosition().toPoint() - pressGlobal;
			if (qAbs(delta.x()) + qAbs(delta.y()) < POST_HOLD_SLOP_LOGICAL_PX)
				return false;
			if (promotePostHoldToScroller(app, me)) {
				outResult = true;
				return true;
			}
			return false;
		}
		return false;
	}

	bool handleRelease(QApplication *app, QObject *receiver, const QMouseEvent *me, bool &outResult)
	{
		const bool fromTouchEnd = inTouchEndSynthesis && (me->source() != Qt::MouseEventNotSynthesized);
		inTouchEndSynthesis = false;
		// Qt 6.12 synthesizes MouseButtonRelease after TouchCancel with MouseEventNotSynthesized,
		// so suppressNextRelease must not filter on me->source().
		if (suppressNextRelease && me->button() == Qt::LeftButton) {
			suppressNextRelease = false;
			outResult = true;
			return true;
		}
		if (scrollerTarget) {
			QPointer<QWidget> vp = scrollerTarget;
			scrollerTarget.clear();
			if (vp) {
				const QPointF localPos = vp->mapFromGlobal(me->globalPosition());
				const auto rel = scrollFilter.filterRelease(localPos.x(), localPos.y(), me->timestamp(),
									    monotonicClock.elapsed(), fromTouchEnd);
				QScroller::scroller(vp)->handleInput(QScroller::InputRelease, QPointF(rel.x, rel.y),
								     rel.tsMs);
			} else {
				scrollFilter.reset();
			}
			outResult = true;
			return true;
		}
		if (pendingTarget) {
			QPointer<QWidget> target = pendingTarget;
			QPointer<QObject> recGuard(receiver);
			auto press = std::move(heldPress);
			clearPending();
			if (target && press)
				dispatchReplayedEvent(app, target, press.get());
			if (!recGuard) {
				outResult = true;
				return true;
			}
			return false;
		}
		return false;
	}

	void promotePendingToWidget(QApplication *app)
	{
		QPointer<QWidget> target = pendingTarget;
		QPointer<QAbstractScrollArea> area = pendingArea;
		QPointer<QWidget> vp = pendingViewport;
		auto press = std::move(heldPress);
		clearPending();
		if (!target)
			return;
		if (canHoldTransitionToScroll(target, area) && vp) {
			postHoldTarget = target;
			postHoldArea = area;
			postHoldViewport = vp;
		} else {
			activeHoldTarget = target;
		}
		if (press)
			dispatchReplayedEvent(app, target, press.get());
	}

	bool startScrollerDrag(QWidget *vp, QAbstractSlider *slider, const QMouseEvent *moveEvent)
	{
		if (!vp || !moveEvent)
			return false;
		// Hidden pages and untouched controls do not need a scroller.
		QScroller *scroller = nullptr;
		if (auto *bar = qobject_cast<QTabBar *>(vp)) {
			if (!isAndroidScrollTargetAllowed(bar))
				return false;
			scroller = configureFlickScroller(bar);
		} else {
			scroller = flickScrollerForArea(qobject_cast<QAbstractScrollArea *>(vp->parentWidget()));
		}
		if (!scroller)
			return false;
		if (!slider) {
			if (QWidget *child = vp->childAt(vp->mapFromGlobal(pressGlobalF.toPoint()))) {
				if (!qobject_cast<QScrollBar *>(child))
					slider = qobject_cast<QAbstractSlider *>(child);
			}
		}
		QPointer<QAbstractSlider> sliderGuard(slider);
		const bool wasTransparent = slider && slider->testAttribute(Qt::WA_TransparentForMouseEvents);
		// QAbstractScrollAreaPrivate::canStartScrollingAt rejects ScrollPrepare over a QAbstractSlider.
		if (slider && !wasTransparent)
			slider->setAttribute(Qt::WA_TransparentForMouseEvents, true);
		const QPointF pressLocal = vp->mapFromGlobal(pressGlobalF);
		scroller->handleInput(QScroller::InputPress, pressLocal, pressInputTimestampMs);
		if (sliderGuard && !wasTransparent)
			sliderGuard->setAttribute(Qt::WA_TransparentForMouseEvents, false);
		if (scroller->state() == QScroller::Inactive)
			return false;
		scrollerTarget = vp;
		bool allowX = true;
		bool allowY = true;
		detectScrollableAxes(vp, allowX, allowY);
		scrollFilter.beginDrag(pressLocal.x(), pressLocal.y(), pressInputTimestampMs, pressUseEventTimestamp,
				       allowX, allowY);
		const QPointF moveLocal = vp->mapFromGlobal(moveEvent->globalPosition());
		const auto step = scrollFilter.filterMove(moveLocal.x(), moveLocal.y(), moveEvent->timestamp(),
							  monotonicClock.elapsed(), false);
		if (step.deliver)
			scroller->handleInput(QScroller::InputMove, QPointF(step.x, step.y), step.tsMs);
		return true;
	}

	bool promotePendingToScroller(const QMouseEvent *moveEvent)
	{
		if (!startScrollerDrag(pendingViewport, pendingSlider, moveEvent))
			return false;
		clearPending();
		return true;
	}

	bool promotePostHoldToScroller(QApplication *app, const QMouseEvent *moveEvent)
	{
		QPointer<QWidget> target = postHoldTarget;
		QPointer<QWidget> vp = postHoldViewport;
		postHoldTarget.clear();
		postHoldArea.clear();
		postHoldViewport.clear();
		if (target) {
			// Cancel button highlight and long-press timer without triggering clicked() or context menus.
			sendCancelRelease(app, target, moveEvent);
		}
		return startScrollerDrag(vp, nullptr, moveEvent);
	}

	void reset()
	{
		scrollFilter.reset();
		inTouchEndSynthesis = false;
		clearPending();
		activeHoldTarget.clear();
		postHoldTarget.clear();
		postHoldArea.clear();
		postHoldViewport.clear();
		lastTouchTarget.clear();
		if (scrollerTarget) {
			QScroller *scroller = QScroller::scroller(scrollerTarget);
			if (scroller && scroller->state() == QScroller::Dragging)
				scroller->stop();
		}
		scrollerTarget.clear();
	}

	QTimer holdTimer;
	QElapsedTimer monotonicClock;
	obs_android_scroll_filter::TouchScrollInputFilter scrollFilter;
	QPointer<QWidget> pendingTarget;
	QPointer<QSlider> pendingSlider;
	QPointer<QAbstractScrollArea> pendingArea;
	QPointer<QWidget> pendingViewport;
	QPointer<QWidget> activeHoldTarget;
	QPointer<QWidget> postHoldTarget;
	QPointer<QAbstractScrollArea> postHoldArea;
	QPointer<QWidget> postHoldViewport;
	QPointer<QWidget> scrollerTarget;
	QPointer<QWidget> lastTouchTarget;
	QPoint pressGlobal;
	QPointF pressGlobalF;
	qint64 pressElapsedMs = 0;
	qint64 pressInputTimestampMs = 0;
	bool pressUseEventTimestamp = false;
	int touchMousePointId = -1;
	bool inTouchEndSynthesis = false;
	std::unique_ptr<QMouseEvent> heldPress;
	QEvent *replayingEvent = nullptr;
	bool cancelingScroll = false;
	bool suppressNextRelease = false;
};

class AndroidInputFilter : public QObject {
public:
	explicit AndroidInputFilter(QObject *parent = nullptr) : QObject(parent)
	{
		timer.setSingleShot(true);
		/* 到点只是"长按到位"，不当场弹菜单 —— OBS 的上下文菜单结尾是阻塞的 popup.exec()，
		 * 手指还按着的时候弹出去，会被随后那发 touch 当成"点在菜单外"立刻 dismiss。
		 * 真正的弹出发放延到松手那一刻。 */
		connect(&timer, &QTimer::timeout, this, [this] { armed = true; });

		refitTimer.setSingleShot(true);
		refitTimer.setInterval(120);
		connect(&refitTimer, &QTimer::timeout, this, [this] { refitVisibleDialogs(); });

		connectScreenSignals(QGuiApplication::primaryScreen());
		if (qGuiApp) {
			connect(qGuiApp, &QGuiApplication::primaryScreenChanged, this,
				[this](QScreen *scr) { connectScreenSignals(scr); });
			/* Qt 6.12.1 queues QtWindow::windowFocusChanged(true, parentId) asynchronously
			 * on touch; when a tap on the main window synchronously opens a modal QDialog
			 * (or the user taps outside a modal dialog), that delayed focus event can steal
			 * QGuiApplication::focusWindow() back to the modal-blocked parent window.
			 * Because processKeyEvent() skips sendSpontaneousEvent() on blocked windows,
			 * Key_Back then minimizes the Activity instead of closing the dialog. */
			connect(qGuiApp, &QGuiApplication::focusWindowChanged, this,
				[this](QWindow *newFocus) { restoreModalFocusIfStolen(newFocus); });
			connect(qGuiApp, &QGuiApplication::focusWindowChanged, this,
				&AndroidInputFilter::restoreSubmenuFocus, Qt::QueuedConnection);
		}
	}

protected:
	bool eventFilter(QObject *watched, QEvent *ev) override
	{
		if (ev->type() == QEvent::ApplicationStateChange) {
			if (watched == qApp) {
				const auto state = QGuiApplication::applicationState();
				if (state == Qt::ApplicationSuspended || state == Qt::ApplicationHidden) {
					backEaten = false;
					multiTouchActive = false;
					cancelLongPress();
				} else if (state == Qt::ApplicationActive) {
					scheduleVisibleDialogRefit();
					QTimer::singleShot(0, this, [this] {
						restoreModalFocusIfStolen(QGuiApplication::focusWindow());
					});
				}
			}
			return false;
		}

		/* Android 的返回键必须在 isWidgetType() 过滤之前拦截：
		 * 1) 模态对话框（OBSBasicSettings / NameDialog / QMessageBox 等）打开而 Qt 的
		 *    focusWindow 仍指向主窗 QWidgetWindow 时，QWidgetWindow::handleKeyEvent 会因
		 *    modalState() 吞掉事件且不转发给任何 QWidget；
		 * 2) 非模态对话框（OBSBasicProperties / OBSBasicFilters / OBSBasicTransform 等）在
		 *    Qt 6.12.1 下常因主窗触摸产生的延迟 windowFocusChanged 丢失 focusWindow，或其内部
		 *    原生子 QWindow（OBSQTDisplay 预览）接收按键而未直接命中顶层 QWidgetWindow。
		 * 优先处理弹层，再定位前景窗口，避免 Key_Back 漏给 Activity 退回后台。 */
		if (ev->type() == QEvent::KeyPress || ev->type() == QEvent::KeyRelease) {
			auto *ke = static_cast<QKeyEvent *>(ev);
			if (ke->key() == Qt::Key_Back)
				return handleBackKey(watched, ke);
		}

		/* Cancel long-press arming on any multi-touch sequence (e.g. two-finger pinch-zoom on
		 * OBSBasicPreview where the anchored finger stays within MOVE_SLOP for >= HOLD_MS).
		 * Must run before isWidgetType() because QTouchEvent is first delivered to QWidgetWindow. */
		if (ev->type() == QEvent::TouchBegin || ev->type() == QEvent::TouchUpdate ||
		    ev->type() == QEvent::TouchEnd || ev->type() == QEvent::TouchCancel) {
			auto *te = static_cast<QTouchEvent *>(ev);
			if (ev->type() == QEvent::TouchCancel) {
				multiTouchActive = false;
				cancelLongPress();
			} else if (ev->type() == QEvent::TouchEnd) {
				multiTouchActive = false;
			} else if (te->points().size() > 1) {
				multiTouchActive = true;
				cancelLongPress();
			} else if (ev->type() == QEvent::TouchBegin) {
				multiTouchActive = false;
			}
			return false;
		}

		if (!watched->isWidgetType())
			return false;

		switch (ev->type()) {
		case QEvent::WindowActivate: {
			auto *window = static_cast<QWidget *>(watched);
			if (window->isWindow() && window != static_cast<OBSApp *>(qApp)->GetMainWindow())
				recordBackWindow(window);
			break;
		}
		case QEvent::WindowDeactivate:
			if (!obsAndroidShouldCancelOnWindowDeactivate(qobject_cast<QWidget *>(watched)))
				break;
			multiTouchActive = false;
			cancelLongPress();
			break;
		case QEvent::UngrabMouse:
			multiTouchActive = false;
			cancelLongPress();
			break;
		case QEvent::Polish: {
			auto *pw = qobject_cast<QWidget *>(watched);
			/* Only pre-clamp dialogs that already have an explicit size (WA_Resized) and
			 * do not defer their real sizing to showEvent()/setVisible() (QMessageBox,
			 * QWizard, QInputDialog, QProgressDialog, un-resized QColorDialog/QFontDialog).
			 * All other dialogs are fitted on QEvent::Show after Qt completes initial layout. */
			if (pw && pw->isWindow() && pw != static_cast<OBSApp *>(qApp)->GetMainWindow() &&
			    pw->testAttribute(Qt::WA_Resized) && !qobject_cast<QMessageBox *>(pw) &&
			    !pw->inherits("QWizard") && !pw->inherits("QInputDialog") &&
			    !pw->inherits("QProgressDialog"))
				clampTopLevelToScreen(pw);
			break;
		}
		case QEvent::ScrollPrepare: {
			if (auto *bar = qobject_cast<QTabBar *>(watched)) {
				qreal pos = 0.0, maxScroll = 0.0, vpExtent = 0.0;
				auto *spe = static_cast<QScrollPrepareEvent *>(ev);
				if (tabBarScrollRange(bar, pos, maxScroll, vpExtent)) {
					const bool vertical = isTabBarVertical(bar);
					spe->setViewportSize(vertical ? QSizeF(bar->width(), vpExtent)
								      : QSizeF(vpExtent, bar->height()));
					spe->setContentPosRange(vertical ? QRectF(0.0, 0.0, 0.0, maxScroll)
									 : QRectF(0.0, 0.0, maxScroll, 0.0));
					spe->setContentPos(vertical ? QPointF(0.0, pos) : QPointF(pos, 0.0));
					spe->accept();
					return true;
				}
			}
			break;
		}
		case QEvent::Scroll: {
			if (auto *bar = qobject_cast<QTabBar *>(watched)) {
				qreal curPos = 0.0, maxScroll = 0.0, vpExtent = 0.0;
				if (tabBarScrollRange(bar, curPos, maxScroll, vpExtent)) {
					auto *se = static_cast<QScrollEvent *>(ev);
					const bool vertical = isTabBarVertical(bar);
					const qreal targetPos = vertical ? se->contentPos().y() : se->contentPos().x();
					const int delta = qRound(curPos - targetPos);
					if (delta != 0)
						applyTabBarScrollDelta(bar, delta);
					se->accept();
					return true;
				}
			}
			break;
		}
		case QEvent::Show:
		case QEvent::Hide:
		case QEvent::Close:
		case QEvent::Expose: {
			QWidget *pw = static_cast<QWidget *>(watched);
			if (longPressMenuShown && ev->type() == QEvent::Show && qobject_cast<QMenu *>(pw))
				*longPressMenuShown = true;
			if (ev->type() == QEvent::Show) {
				if (auto *scrollArea = qobject_cast<QScrollArea *>(pw)) {
					obsAndroidScheduleScrollCacheWarmup(scrollArea);
					if (auto *dlg = qobject_cast<QDialog *>(scrollArea->window());
					    dlg && dlg->isVisible() && !dlg->property("_obsAndroidExpandScheduled").toBool()) {
						dlg->setProperty("_obsAndroidExpandScheduled", true);
						QPointer<QDialog> safeDlg(dlg);
						QTimer::singleShot(0, dlg, [safeDlg] {
							if (!safeDlg)
								return;
							safeDlg->setProperty("_obsAndroidExpandScheduled", false);
							if (safeDlg->isVisible())
								expandMasterDetailDialogIfClipped(safeDlg);
						});
					}
				}
			}
			if (!pw->isWindow() || pw == static_cast<OBSApp *>(qApp)->GetMainWindow())
				break;
			if (ev->type() == QEvent::Show)
				recordBackWindow(pw);
			else if (ev->type() == QEvent::Hide)
				recentBackWindows.removeAll(pw);
			const Qt::WindowFlags flags = pw->windowFlags();
			const QRect geo = pw->geometry();
			const char *kind = ev->type() == QEvent::Show
						   ? "SHOW"
						   : ev->type() == QEvent::Hide
							     ? "HIDE"
							     : ev->type() == QEvent::Close ? "CLOSE" : "EXPOSE";
			obsAndroidDisplayLog(
				"P8-W %s cls=%s obj=%s geo=%dx%d+%d+%d popup=%d tool=%d dialog=%d vis=%d act=%d", kind,
				pw->metaObject()->className(), pw->objectName().toUtf8().constData(), geo.x(), geo.y(),
				geo.width(), geo.height(), int(flags.testFlag(Qt::Popup)), int(flags.testFlag(Qt::Tool)),
				int(flags.testFlag(Qt::Dialog)), int(pw->isVisible()),
				int(qApp->activePopupWidget() == pw));

			/* 等 Qt 完成布局后，约束下拉框、上下文菜单和普通对话框的位置。 */
			if (ev->type() == QEvent::Show) {
				if (pw->windowType() == Qt::Popup)
					fitAndroidPopup(pw);
				QPointer<QWidget> safePw(pw);
				QTimer::singleShot(0, pw, [this, safePw] {
					if (!safePw)
						return;
					if (safePw->windowType() == Qt::Popup) {
						fitAndroidPopup(safePw);
						return;
					}
					clampTopLevelToScreen(safePw);
					if (safePw->isModal())
						restoreModalFocusIfStolen(QGuiApplication::focusWindow());
				});
			}
			break;
		}
		case QEvent::LayoutRequest: {
			QDialog *dlg = qobject_cast<QDialog *>(watched);
			if (!dlg) {
				if (auto *sa = qobject_cast<QScrollArea *>(watched); sa && sa->isVisible())
					dlg = qobject_cast<QDialog *>(sa->window());
			}
			if (dlg && dlg->isWindow() && dlg->isVisible() &&
			    !dlg->property("_obsAndroidClamping").toBool() &&
			    !dlg->property("_obsAndroidExpandScheduled").toBool()) {
				dlg->setProperty("_obsAndroidExpandScheduled", true);
				QPointer<QDialog> safeDlg(dlg);
				QTimer::singleShot(0, dlg, [safeDlg] {
					if (!safeDlg)
						return;
					safeDlg->setProperty("_obsAndroidExpandScheduled", false);
					if (safeDlg->isVisible())
						expandMasterDetailDialogIfClipped(safeDlg);
				});
			}
			break;
		}
		case QEvent::Resize: {
			auto *pw = qobject_cast<QWidget *>(watched);
			QWidget *mainWin = static_cast<OBSApp *>(qApp)->GetMainWindow();
			if (pw && pw == mainWin && pw->isVisible()) {
				scheduleVisibleDialogRefit();
				break;
			}
			const auto appState = QGuiApplication::applicationState();
			if (appState == Qt::ApplicationSuspended || appState == Qt::ApplicationHidden)
				break;
			if (pw && pw->isWindow() && pw->isVisible() && pw->inherits("QDialog") && pw != mainWin &&
			    !pw->property("_obsAndroidClamping").toBool() &&
			    !pw->property("_obsAndroidClampScheduled").toBool()) {
				const QRect avail = androidAvailableWindowRect(pw);
				if (!avail.isEmpty() &&
				    (pw->width() > avail.width() || pw->height() > avail.height() ||
				     !avail.contains(pw->frameGeometry()))) {
					pw->setProperty("_obsAndroidClampScheduled", true);
					QPointer<QWidget> safePw(pw);
					QTimer::singleShot(0, pw, [safePw] {
						if (!safePw)
							return;
						safePw->setProperty("_obsAndroidClampScheduled", false);
						const auto st = QGuiApplication::applicationState();
						if (safePw->isVisible() && st != Qt::ApplicationSuspended &&
						    st != Qt::ApplicationHidden)
							clampTopLevelToScreen(safePw);
					});
				}
			}
			break;
		}
		case QEvent::Gesture: {
			QGestureEvent *ge = static_cast<QGestureEvent *>(ev);
			if (ge->gesture(Qt::PinchGesture))
				cancelLongPress();
			if (QGesture *g = ge->gesture(Qt::TapAndHoldGesture))
				obsAndroidDisplayLog("P8-G tapandhold state=%d recv=%s accepted=%d", (int)g->state(),
						       watched->metaObject()->className(), int(ev->isAccepted()));
			break;
		}
		case QEvent::MouseButtonPress: {
			QWidget *pw = static_cast<QWidget *>(watched);
			const QRect geo = pw->geometry();
			obsAndroidDisplayLog("P8-PRESS cls=%s obj=%s geo=%dx%d+%d+%d combo=%d win=%s",
					     pw->metaObject()->className(), pw->objectName().toUtf8().constData(), geo.x(),
					     geo.y(), geo.width(), geo.height(),
					     int(qobject_cast<QComboBox *>(pw) != nullptr),
					     pw->window() ? pw->window()->metaObject()->className() : "?");
			QMouseEvent *me = static_cast<QMouseEvent *>(ev);
			if (me->button() != Qt::LeftButton || me->source() == Qt::MouseEventNotSynthesized ||
			    multiTouchActive)
				break;
			/* 组合框弹层：Qt 会在按下时自己建弹层，但这发松手送到的是主窗的 widget，不是刚建出来的
			 * 弹层，`QComboBoxPrivateContainer::eventFilter` 对落在弹层外的 MouseButtonRelease
			 * 一律 hidePopup ⇒ 弹层"开在松手之前的 1 ms 里、又被这发松手关掉"。
			 * ⇒ 最小干预：**不替 Qt 弹**，只记下"这发按下落在组合框上"，
			 *   到松手那一刻再看弹层立没立着（见下面 release 分支）。
			 * 判定必须放到松手时：按下时读 `activePopupWidget()` 恒为 null
			 *   （Qt 登记活动弹层要到下一轮事件循环）。
			 * 弹层已经立着时不记：那一下该由 Qt 的"点外面就关"收尾，不抢。
			 * 长按那套（armed/timer）这里一并跳过：弹层刚立起来，再补一发合成右键只会把它按死。 */
			if (QComboBox *cb = qobject_cast<QComboBox *>(pw)) {
				if (!qApp->activePopupWidget())
					comboPress = cb;
				break;
			}
			if (comboBoxForPopup(pw->window()) || qobject_cast<QScrollBar *>(pw)) {
				timer.stop();
				armed = false;
				target.clear();
				break;
			}
			target = static_cast<QWidget *>(watched);
			pressGlobal = me->globalPosition().toPoint();
			armed = false;
			{
				int holdMs = HOLD_MS;
				if (auto *guard = AndroidTouchScrollGuard::current())
					holdMs = qMax(100, HOLD_MS - guard->delayedPressElapsedMs(ev));
				timer.start(holdMs);
			}
			break;
		}
		case QEvent::MouseMove: {
			QMouseEvent *me = static_cast<QMouseEvent *>(ev);
			if ((me->globalPosition().toPoint() - pressGlobal).manhattanLength() > MOVE_SLOP) {
				timer.stop(); // 这是拖动/滚动，不是长按
				armed = false;
			}
			break;
		}
		case QEvent::MouseButtonRelease:
		case QEvent::MouseButtonDblClick:
			if (ev->type() == QEvent::MouseButtonRelease) {
				if (auto *guard = AndroidTouchScrollGuard::current();
				    guard && guard->isCancelRelease(ev)) {
					timer.stop();
					armed = false;
					comboPress = nullptr;
					target.clear();
					return false;
				}
				QMouseEvent *re = static_cast<QMouseEvent *>(ev);
				QWidget *rp = static_cast<QWidget *>(watched);
				QWidget *pop = qApp->activePopupWidget();
				blog(LOG_DEBUG, "AndroidInputFilter: mouseRelease cls=%s at=(%d,%d) activePopup=%s consumed=%d",
				     rp->metaObject()->className(), re->globalPosition().toPoint().x(),
				     re->globalPosition().toPoint().y(), pop ? pop->metaObject()->className() : "none",
				     int(comboPress != nullptr));
			}
			/* If this release completes a press on a combo box whose popup is now active,
			 * consume it so Qt does not immediately dismiss the popup as an outside release.
			 * Checked on release because the active popup is registered on the next event
			 * loop turn; clearing comboPress ensures at most one release event is consumed. */
			if (comboPress) {
				QWidget *pop = qApp->activePopupWidget();
				comboPress = nullptr;
				if (pop && pop->inherits("QComboBoxPrivateContainer")) {
					obsAndroidDisplayLog("P8-EAT 忽略本次触摸释放，保持下拉框打开：%s", pop->metaObject()->className());
					return true;
				}
			}
			timer.stop();
			if (armed) {
				armed = false;
				/* Suppress the release event only when a context menu was actually shown,
				 * avoiding an unintended click while preserving normal clicked() behavior
				 * for controls that do not open a popup on long-press. */
				return showLongPressMenu();
			}
			break;
		default:
			break;
		}
		return false;
	}

private:
	static constexpr int HOLD_MS = 500;
	static constexpr int MOVE_SLOP = 24;

	void cancelLongPress()
	{
		timer.stop();
		armed = false;
		comboPress = nullptr;
		target.clear();
	}

	bool showLongPressMenu()
	{
		QPointer<QWidget> pressedWidget = target;
		QWidget *receiver = target.data();
		target.clear();
		if (!receiver || !receiver->isVisible() || QApplication::activePopupWidget())
			return false;

		/* Android may deliver a press over the native preview to the main window. */
		if (QWidget *hit = receiver->childAt(receiver->mapFromGlobal(pressGlobal)))
			receiver = hit;

		/* Do not open Qt's untranslated desktop scrollbar context menu on touch long-press. */
		if (qobject_cast<QScrollBar *>(receiver))
			return false;

		/* Qt applies the widget policies and routes scroll-area viewport events
		 * through the owner with the viewport position intact. */
		QContextMenuEvent event(QContextMenuEvent::Mouse, receiver->mapFromGlobal(pressGlobal), pressGlobal);
		bool menuShown = false;
		QScopedValueRollback watch(longPressMenuShown, &menuShown);
		QApplication::sendEvent(receiver, &event);
		if (menuShown && pressedWidget && !pressedWidget->inherits("OBSBasicPreview")) {
			if (auto *guard = AndroidTouchScrollGuard::current(); guard && qApp)
				guard->sendCancelRelease(static_cast<QApplication *>(qApp), pressedWidget);
		}
		return menuShown;
	}

	void connectScreenSignals(QScreen *scr)
	{
		if (!scr || scr == observedScreen)
			return;
		QObject::disconnect(screenAvailConn);
		QObject::disconnect(screenGeoConn);
		QObject::disconnect(screenOrientConn);
		observedScreen = scr;
		screenAvailConn = connect(scr, &QScreen::availableGeometryChanged, this,
					  [this] { scheduleVisibleDialogRefit(); });
		screenGeoConn = connect(scr, &QScreen::geometryChanged, this,
					[this] { scheduleVisibleDialogRefit(); });
		screenOrientConn = connect(scr, &QScreen::orientationChanged, this,
					   [this] { scheduleVisibleDialogRefit(); });
	}

	void scheduleVisibleDialogRefit()
	{
		const auto state = QGuiApplication::applicationState();
		if (state == Qt::ApplicationSuspended || state == Qt::ApplicationHidden)
			return;
		refitTimer.start();
	}

	void refitVisibleDialogs()
	{
		const auto state = QGuiApplication::applicationState();
		if (state == Qt::ApplicationSuspended || state == Qt::ApplicationHidden)
			return;
		QWidget *mainWin = static_cast<OBSApp *>(qApp)->GetMainWindow();
		for (QWidget *top : QApplication::topLevelWidgets()) {
			auto *dlg = qobject_cast<QDialog *>(top);
			if (!dlg || !dlg->isWindow() || !dlg->isVisible() || dlg == mainWin)
				continue;
			clampTopLevelToScreen(dlg);
		}
	}

	// QtWindow posts focus changes for each touch, including the release that follows
	// opening a submenu. A late parent focus moves it above the child in Qt's popup
	// stack, so the next tap on the child is treated as an outside press. Recheck
	// after the focus transition, when closing menus have finished hiding.
	void restoreSubmenuFocus(QWindow *newFocus)
	{
		auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget());
		if (!menu || !newFocus || menu->windowHandle() != newFocus ||
		    QGuiApplication::focusWindow() != newFocus ||
		    QGuiApplication::applicationState() != Qt::ApplicationActive)
			return;

		QAction *action = menu->activeAction();
		QMenu *child = action ? action->menu() : nullptr;
		if (!child || !child->isVisible())
			return;
		QWindow *popup = child->windowHandle();
		if (popup && popup->isVisible() && popup->transientParent() == newFocus)
			popup->requestActivate();
	}

	void restoreModalFocusIfStolen(QWindow *newFocus)
	{
		if (restoringModalFocus)
			return;
		if (QGuiApplication::applicationState() != Qt::ApplicationActive)
			return;
		if (QApplication::activePopupWidget() != nullptr)
			return;

		QWidget *modal = QApplication::activeModalWidget();
		if (!modal || !modal->isVisible())
			return;
		QWindow *modalWin = modal->windowHandle();
		if (!modalWin || !modalWin->isVisible() || newFocus == modalWin)
			return;

		const Qt::WindowType modalType = modalWin->type();
		if (modalType != Qt::Window && modalType != Qt::Dialog)
			return;

		/* Do not steal focus from popups or child/transient windows owned by the modal dialog. */
		if (newFocus && (modalWin->isAncestorOf(newFocus, QWindow::IncludeTransients) ||
				 (newFocus->flags() & Qt::WindowType_Mask) == Qt::Popup))
			return;

		if (modal->windowModality() == Qt::WindowModal && newFocus) {
			/* Mirror QGuiApplicationPrivate::isWindowBlocked() for Qt::WindowModal:
			 * walk newFocus's parent/transient chain so native child QWindows
			 * (such as OBSQTDisplay / OBSBasicPreview inside OBSBasic) and
			 * transient siblings blocked by this modal also restore modal focus. */
			bool isBlockedByModal = false;
			for (QWindow *cur = newFocus; cur && !isBlockedByModal;
			     cur = cur->parent(QWindow::IncludeTransients)) {
				if (cur->isAncestorOf(modalWin, QWindow::IncludeTransients)) {
					isBlockedByModal = true;
					break;
				}
				for (QWidget *p = modal->parentWidget(); p; p = p->parentWidget()) {
					if (QWindow *pw = p->window() ? p->window()->windowHandle() : nullptr;
					    pw && pw == cur) {
						isBlockedByModal = true;
						break;
					}
				}
			}
			if (!isBlockedByModal)
				return;
		}

		QScopedValueRollback guard(restoringModalFocus, true);
		modal->raise();
		modal->activateWindow();
	}

	static bool isBackWindow(QWidget *window)
	{
		if (auto *projector = qobject_cast<OBSProjector *>(window))
			return !projector->IsAndroidExternalDisplay();
		return qobject_cast<QDialog *>(window) || qobject_cast<OBSBasicStats *>(window);
	}

	void recordBackWindow(QWidget *window)
	{
		if (!isBackWindow(window))
			return;
		recentBackWindows.removeIf([window](const QPointer<QWidget> &w) { return !w || w == window; });
		recentBackWindows.append(window);
	}

	bool handleBackKey(QObject *watched, QKeyEvent *key)
	{
		// A closing popup can move focus before the release. Consume the whole
		// sequence so a held Back key cannot dismiss the next layer as well.
		if (key->type() == QEvent::KeyRelease || key->isAutoRepeat()) {
			if (!backEaten)
				return false;
			if (!key->isAutoRepeat())
				backEaten = false;
			key->accept();
			return true;
		}

		backEaten = false;
		QWidget *top = QApplication::activePopupWidget();
		QComboBox *combo = comboBoxForPopup(top);
		if (top) {
			// Leave custom popups (e.g. completers) to their own key handlers.
			if (!combo && !qobject_cast<QMenu *>(top))
				return false;
		} else {
			QWidget *mainWin = static_cast<OBSApp *>(qApp)->GetMainWindow();
			top = resolveBackTarget(watched, mainWin);
			if (!top || top == mainWin)
				return false;
		}

		backEaten = true;
		key->accept();
		/* Qt 6.12.1 delivers Key_Back from the Android UI thread via BlockingQueuedConnection.
		 * Dispatch the dismiss action asynchronously so any nested modal exec() (e.g.
		 * OBSBasicSettings::QueryChanges() / OBSBasicProperties::ConfirmQuit() QMessageBox)
		 * cannot deadlock the blocked Android UI thread and trigger an ANR. */
		if (combo) {
			QPointer<QComboBox> safeCombo(combo);
			QMetaObject::invokeMethod(
				combo,
				[safeCombo] {
					if (safeCombo)
						safeCombo->hidePopup();
				},
				Qt::QueuedConnection);
		} else if (qobject_cast<OBSBasicStats *>(top) || qobject_cast<OBSProjector *>(top)) {
			// Stats is a QFrame. A projector's Escape shortcut requires keyboard focus.
			QPointer<QWidget> safeTop(top);
			QMetaObject::invokeMethod(
				top,
				[safeTop] {
					if (safeTop && safeTop->isVisible())
						safeTop->close();
				},
				Qt::QueuedConnection);
		} else {
			QPointer<QWidget> safeTop(top);
			QMetaObject::invokeMethod(
				top,
				[safeTop] {
					if (!safeTop || !safeTop->isVisible())
						return;
					QKeyEvent esc(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier);
					QApplication::sendEvent(safeTop, &esc);
				},
				Qt::QueuedConnection);
		}
		return true;
	}

	QWidget *resolveBackTarget(QObject *watched, QWidget *mainWin)
	{
		/* 1. Active modal dialog always wins (Settings, Plugin Manager, ConfirmQuit, NameDialog, etc.). */
		if (QWidget *modal = QApplication::activeModalWidget(); modal && modal->isVisible()) {
			QWidget *modalTop = modal->window();
			if (modalTop && modalTop != mainWin)
				return modalTop;
		}

		/* 2. Top-level secondary window owning `watched` (including native child QWindows like OBSQTDisplay). */
		if (watched->isWidgetType()) {
			QWidget *wTop = static_cast<QWidget *>(watched)->window();
			if (wTop && wTop->isVisible() && wTop != mainWin && !qobject_cast<QDockWidget *>(wTop))
				return wTop;
		} else if (auto *win = qobject_cast<QWindow *>(watched)) {
			/* Pass 1: exact match on the watched QWindow itself so a non-modal parent
			 * encountered earlier in QApplication::topLevelWidgets() cannot shadow its child. */
			for (QWidget *tlw : QApplication::topLevelWidgets()) {
				if (!tlw || !tlw->isVisible() || tlw == mainWin || qobject_cast<QDockWidget *>(tlw))
					continue;
				if (tlw->windowHandle() == win)
					return tlw;
			}
			/* Pass 2: walk up parent / transientParent chain to find the nearest owning
			 * secondary top-level widget (e.g. native child OBSQTDisplay inside a projector). */
			QWindow *cur = win->parent() ? win->parent() : win->transientParent();
			for (int depth = 0; cur && depth < 16; ++depth) {
				for (QWidget *tlw : QApplication::topLevelWidgets()) {
					if (!tlw || !tlw->isVisible() || tlw == mainWin ||
					    qobject_cast<QDockWidget *>(tlw))
						continue;
					if (tlw->windowHandle() == cur)
						return tlw;
				}
				cur = cur->parent() ? cur->parent() : cur->transientParent();
			}
		}

		/* 3. Active secondary top-level window (e.g. non-modal QDialog or floating projector). */
		if (QWidget *active = QApplication::activeWindow();
		    active && active->isVisible() && active != mainWin && !qobject_cast<QDockWidget *>(active))
			return active;

		/* 4. A touch on the main window can leave a non-modal window visible but unfocused.
		 * Prefer the most recently shown or activated one, including non-QDialog windows. */
		auto eligible = [mainWin](QWidget *w) {
			return w && w != mainWin && w->isWindow() && w->isVisible() && !w->isMinimized() &&
			       isBackWindow(w);
		};
		for (auto it = recentBackWindows.crbegin(); it != recentBackWindows.crend(); ++it) {
			if (eligible(*it))
				return *it;
		}
		for (QWidget *tlw : QApplication::topLevelWidgets()) {
			if (eligible(tlw))
				return tlw;
		}
		return nullptr;
	}

	QTimer timer{this};
	QTimer refitTimer{this};
	QList<QPointer<QWidget>> recentBackWindows;
	QPointer<QScreen> observedScreen;
	QMetaObject::Connection screenAvailConn;
	QMetaObject::Connection screenGeoConn;
	QMetaObject::Connection screenOrientConn;
	QPointer<QWidget> target;
	QPoint pressGlobal;
	bool armed = false;
	bool multiTouchActive = false;
	bool restoringModalFocus = false;
	bool *longPressMenuShown = nullptr;
	bool backEaten = false;
	QPointer<QComboBox> comboPress; // 这发按下落在组合框上（松手时据此决定吃不吃）
};


void InstallAndroidAppFilters(QApplication *app)
{
	app->installEventFilter(new AndroidInputFilter(app));
	AndroidTouchScrollGuard::globalSlot() = new AndroidTouchScrollGuard(app);
	OBSAndroidVSyncAnimationDriver::installForApplication(app);
}

bool AndroidBeforeAppNotify(QApplication *app, QObject *receiver, QEvent *e, bool &result)
{
	if (auto *guard = AndroidTouchScrollGuard::current(); guard && !QCoreApplication::closingDown())
		return guard->beforeNotify(app, receiver, e, result);
	return false;
}

void AndroidAfterAppNotify(QEvent *e)
{
	if (auto *guard = AndroidTouchScrollGuard::current(); guard && !QCoreApplication::closingDown())
		guard->afterNotify(e);
}

bool obsAndroidShouldCancelOnWindowDeactivate(const QWidget *window)
{
	const auto state = QGuiApplication::applicationState();
	if (state == Qt::ApplicationSuspended || state == Qt::ApplicationHidden ||
	    QApplication::activeModalWidget() != nullptr || QApplication::activePopupWidget() != nullptr)
		return true;
	if (window) {
		const QWidget *top = window->window();
		const QWidget *main = static_cast<OBSApp *>(qApp)->GetMainWindow();
		if (top && main && top != main)
			return true;
	}
	return false;
}
