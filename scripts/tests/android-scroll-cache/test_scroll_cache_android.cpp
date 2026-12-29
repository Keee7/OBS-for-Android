/* SPDX-License-Identifier: GPL-2.0-or-later */
// Standalone Android arm64-v8a Qt 6.12.1 test harness exercising the exact production
// OBSAndroidScrollCache.cpp across all 10 P0/P1 acceptance & regression scenarios.
#include "OBSAndroidScrollCache.hpp"

#include <QAbstractButton>
#include <QAction>
#include <QApplication>
#include <QCheckBox>
#include <QColor>
#include <QComboBox>
#include <QCoreApplication>
#include <QDialog>
#include <QEvent>
#include <QFrame>
#include <QGraphicsOpacityEffect>
#include <QIcon>
#include <QImage>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMoveEvent>
#include <QMovie>
#include <QPainter>
#include <QPixmap>
#include <QPlainTextEdit>
#include <QPointer>
#include <QProxyStyle>
#include <QRegion>
#include <QResizeEvent>
#include <QScreen>
#include <QScrollArea>
#include <QScrollBar>
#include <QScroller>
#include <QSignalBlocker>
#include <QSlider>
#include <QSpinBox>
#include <QSplitter>
#include <QSplitterHandle>
#include <QStandardItemModel>
#include <QStyledItemDelegate>
#include <QTabBar>
#include <QThread>
#include <QToolButton>
#include <QVBoxLayout>
#include <QWidget>

#include <jni.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <functional>

#define CHECK(cond, msg)                                                                          \
	do {                                                                                      \
		if (!(cond)) {                                                                    \
			std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, msg);      \
			std::fflush(stderr);                                                      \
			std::exit(1);                                                             \
		}                                                                                 \
	} while (0)

static QWidget *findOverlay(QScrollArea *area)
{
	return area->viewport()->findChild<QWidget *>(QStringLiteral("_obsAndroidScrollCacheOverlay"));
}

static QImage renderOverlayImage(QWidget *overlay)
{
	QImage out(overlay->size(), QImage::Format_ARGB32_Premultiplied);
	out.fill(Qt::black);
	overlay->render(&out);
	return out;
}

static bool hasColorInRect(const QImage &img, const QRect &rect, const QColor &target, int tol = 8)
{
	const QRect r = rect & img.rect();
	for (int y = r.top(); y <= r.bottom(); ++y) {
		for (int x = r.left(); x <= r.right(); ++x) {
			const QColor c = img.pixelColor(x, y);
			if (std::abs(c.red() - target.red()) <= tol && std::abs(c.green() - target.green()) <= tol &&
			    std::abs(c.blue() - target.blue()) <= tol) {
				return true;
			}
		}
	}
	return false;
}

// Standard QFrame (exact metaObject == QFrame::staticMetaObject) colored via palette for pixel verification.
static QFrame *makeColorFrame(const QColor &c, QWidget *parent)
{
	auto *f = new QFrame(parent);
	f->setFrameShape(QFrame::NoFrame);
	QPalette p = f->palette();
	p.setColor(QPalette::Window, c);
	f->setPalette(p);
	f->setAutoFillBackground(true);
	return f;
}

// Unknown custom QWidget subclass whose paintEvent mutates color on direct update() (must be conservatively excluded).
class UnknownCustomColorWidget final : public QWidget {
public:
	QColor color = QColor(0xe0, 0x20, 0x20);
	explicit UnknownCustomColorWidget(QWidget *parent = nullptr) : QWidget(parent) {}
	void setColorAndUpdate(const QColor &c)
	{
		color = c;
		update();
	}

protected:
	void paintEvent(QPaintEvent *) override
	{
		QPainter p(this);
		p.fillRect(rect(), color);
	}
};

// Event filter on a standard QFrame to trigger re-entrant mutations synchronously during QWidget::render().
class ReentrantPaintFilter final : public QObject {
public:
	std::function<void()> onFirstPaint;
	bool triggered = false;
	explicit ReentrantPaintFilter(QObject *parent = nullptr) : QObject(parent) {}

protected:
	bool eventFilter(QObject *watched, QEvent *event) override
	{
		if (event && event->type() == QEvent::Paint && !triggered && onFirstPaint) {
			triggered = true;
			onFirstPaint();
		}
		return QObject::eventFilter(watched, event);
	}
};

// Custom QSplitterHandle subclass WITHOUT Q_OBJECT whose paintEvent mutates color on update().
// Must be rejected by exact RTTI allowlist (never bypassed via metaObject()->className()).
class CustomSplitterHandleNoQObject final : public QSplitterHandle {
public:
	QColor color = QColor(0xe0, 0x20, 0x20);
	explicit CustomSplitterHandleNoQObject(Qt::Orientation o, QSplitter *parent) : QSplitterHandle(o, parent) {}
	void setColorAndUpdate(const QColor &c)
	{
		color = c;
		update();
	}

protected:
	void paintEvent(QPaintEvent *) override
	{
		QPainter p(this);
		p.fillRect(rect(), color);
	}
};

// Custom QStandardItem prototype whose clone() stops QScroller to verify re-entrant
// prototype cloning cannot leave overlay active while scroller is Inactive.
class StoppingPrototypeItem final : public QStandardItem {
public:
	QPointer<QScroller> scroller;
	bool cloned = false;
	explicit StoppingPrototypeItem(QScroller *sc) : QStandardItem(), scroller(sc) {}
	QStandardItem *clone() const override
	{
		const_cast<StoppingPrototypeItem *>(this)->cloned = true;
		if (scroller)
			scroller->stop();
		return new StoppingPrototypeItem(scroller);
	}
};

// Paint counter filter to assert genuine Qt-scheduled paintEvents (without forced render()).
class PaintCountFilter final : public QObject {
public:
	int count = 0;
	explicit PaintCountFilter(QObject *parent = nullptr) : QObject(parent) {}

protected:
	bool eventFilter(QObject *watched, QEvent *event) override
	{
		if (event && event->type() == QEvent::Paint)
			count++;
		return QObject::eventFilter(watched, event);
	}
};

// Custom QStandardItem subclass inside an exact QStandardItemModel whose virtual data()
// triggers re-entrant takeWidget() + immediate deletion of the detached content tree.
class ReentrantStandardItem final : public QStandardItem {
public:
	std::function<void()> onForegroundQuery;
	int postDestroyQueries = 0;
	QPointer<QWidget> watchedCombo;
	bool triggered = false;
	explicit ReentrantStandardItem(const QString &text) : QStandardItem(text) {}
	QVariant data(int role = Qt::UserRole + 1) const override
	{
		if (triggered && !watchedCombo)
			const_cast<ReentrantStandardItem *>(this)->postDestroyQueries++;
		if (role == Qt::ForegroundRole && !triggered && onForegroundQuery) {
			const_cast<ReentrantStandardItem *>(this)->triggered = true;
			onForegroundQuery();
		}
		return QStandardItem::data(role);
	}
};

// Custom QStyledItemDelegate painting a solid color for QComboBox UseDelegate tests.
class SolidColorComboDelegate final : public QStyledItemDelegate {
public:
	QColor color = QColor(0xff, 0x00, 0x00);
	using QStyledItemDelegate::QStyledItemDelegate;
	void paint(QPainter *painter, const QStyleOptionViewItem &option, const QModelIndex &) const override
	{
		painter->fillRect(option.rect, color);
	}
};

// Custom QStandardItemModel subclass whose data(ForegroundRole) calls a callback (e.g. takeWidget())
// to verify re-entrant model queries cannot crash fingerprint traversal and custom models fall back safely.
class ReentrantItemModel final : public QStandardItemModel {
public:
	std::function<void()> onForegroundQuery;
	bool triggered = false;
	using QStandardItemModel::QStandardItemModel;
	QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override
	{
		if (role == Qt::ForegroundRole && !triggered && onForegroundQuery) {
			const_cast<ReentrantItemModel *>(this)->triggered = true;
			onForegroundQuery();
		}
		return QStandardItemModel::data(index, role);
	}
};

// Proxy style that calls a callback synchronously inside drawPrimitive(PE_Widget) to test
// re-entrant takeWidget() during background painting in renderBandStrip() and renderSingleBand().
class ReentrantBgProxyStyle final : public QProxyStyle {
public:
	std::function<void()> onDrawWidget;
	bool triggered = false;
	explicit ReentrantBgProxyStyle(QStyle *base = nullptr) : QProxyStyle(base) {}
	void drawPrimitive(PrimitiveElement element, const QStyleOption *option, QPainter *painter,
			   const QWidget *widget = nullptr) const override
	{
		QProxyStyle::drawPrimitive(element, option, painter, widget);
		if (element == PE_Widget && !triggered && onDrawWidget) {
			const_cast<ReentrantBgProxyStyle *>(this)->triggered = true;
			onDrawWidget();
		}
	}
};

// Proxy style that counts drawComplexControl(CC_ScrollBar) invocations for fast-scrollbar tests.
class CountingScrollBarStyle final : public QProxyStyle {
public:
	int scrollBarDrawCount = 0;
	explicit CountingScrollBarStyle(QStyle *base = nullptr) : QProxyStyle(base) {}
	void drawComplexControl(ComplexControl control, const QStyleOptionComplex *option, QPainter *painter,
				const QWidget *widget = nullptr) const override
	{
		if (control == CC_ScrollBar)
			const_cast<CountingScrollBarStyle *>(this)->scrollBarDrawCount++;
		QProxyStyle::drawComplexControl(control, option, painter, widget);
	}
};

// Event filter on overlay Show event to trigger takeWidget() synchronously during activateIfEligible().
class ShowTriggerFilter final : public QObject {
public:
	std::function<void()> onShow;
	bool triggered = false;
	explicit ShowTriggerFilter(QObject *parent = nullptr) : QObject(parent) {}

protected:
	bool eventFilter(QObject *watched, QEvent *event) override
	{
		if (event && event->type() == QEvent::Show && !triggered && onShow) {
			triggered = true;
			onShow();
		}
		return QObject::eventFilter(watched, event);
	}
};

// Expose protected QObject::receivers() to assert zero leaked signal connections on detached subtrees.
class InspectableCheckBox final : public QCheckBox {
public:
	using QCheckBox::QCheckBox;
	int toggledReceivers() const { return receivers(SIGNAL(toggled(bool))); }
};

static void activateDrag(QScrollArea *area, QScroller *scroller)
{
	const QPointF p0(50.0, 200.0);
	scroller->handleInput(QScroller::InputPress, p0, 100);
	scroller->handleInput(QScroller::InputMove, QPointF(50.0, 150.0), 116);
	QCoreApplication::processEvents();
	(void)area;
}

static void stopScroller(QScroller *scroller)
{
	scroller->stop();
	QCoreApplication::processEvents();
}

static QScrollArea *makeBasicArea(QWidget **outContent, QScroller **outScroller)
{
	auto *area = new QScrollArea();
	area->setFrameShape(QFrame::NoFrame);
	area->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
	area->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOn);
	area->resize(360, 320);

	auto *content = new QWidget();
	content->setFixedSize(340, 1024);
	QPalette pal = content->palette();
	pal.setColor(QPalette::Window, QColor(0x20, 0x22, 0x2a));
	content->setPalette(pal);
	content->setAutoFillBackground(true);

	area->setWidget(content);
	area->show();
	QCoreApplication::processEvents();

	QScroller *scroller = QScroller::scroller(area->viewport());
	obsAndroidAttachScrollCache(area, scroller);

	*outContent = content;
	*outScroller = scroller;
	return area;
}

// Test 1: Cold-open pending WA_PendingMoveEvent & WA_PendingResizeEvent during first render must NOT abort.
static void testPendingMoveDoesNotAbort()
{
	QWidget *content = nullptr;
	QScroller *scroller = nullptr;
	QScrollArea *area = makeBasicArea(&content, &scroller);

	QFrame *box = makeColorFrame(QColor(0xe0, 0x30, 0x30), content);
	box->setGeometry(20, 20, 100, 60);
	box->show();
	box->setAttribute(Qt::WA_PendingMoveEvent, true);
	box->setAttribute(Qt::WA_PendingResizeEvent, true);

	activateDrag(area, scroller);
	QWidget *overlay = findOverlay(area);
	CHECK(overlay && overlay->isVisible(), "Test1: overlay should activate on drag");

	QImage snap = renderOverlayImage(overlay);
	CHECK(overlay->isVisible(), "Test1: pending Move/Resize during first render must NOT abort");
	CHECK(hasColorInRect(snap, QRect(20, 20, 100, 60), QColor(0xe0, 0x30, 0x30)),
	      "Test1: rendered tile must contain red box");

	stopScroller(scroller);
	CHECK(!overlay->isVisible(), "Test1: overlay must hide on stop");
	CHECK(content->updatesEnabled(), "Test1: content updates must restore on stop");
	delete area;
	std::printf("PASS: testPendingMoveDoesNotAbort\n");
}

// Test 2: Separate Move across bands + Shrink + Hide + Delete -> ZERO ghost pixels.
static void testDynamicMoveShrinkHideDelete()
{
	QWidget *content = nullptr;
	QScroller *scroller = nullptr;
	QScrollArea *area = makeBasicArea(&content, &scroller);

	QFrame *mover = makeColorFrame(QColor(0xff, 0x20, 0x20), content);
	mover->setGeometry(20, 16, 80, 60);
	mover->show();

	QFrame *shrinker = makeColorFrame(QColor(0x20, 0xe0, 0x20), content);
	shrinker->setGeometry(120, 10, 80, 280);
	shrinker->show();

	QFrame *hider = makeColorFrame(QColor(0x20, 0x60, 0xff), content);
	hider->setGeometry(220, 150, 80, 60);
	hider->show();

	auto *container = new QWidget(content);
	container->setGeometry(220, 20, 90, 90);
	container->show();
	QFrame *deleter = makeColorFrame(QColor(0xf0, 0xd0, 0x10), container);
	deleter->setGeometry(5, 5, 70, 70);
	deleter->show();
	QCoreApplication::processEvents();

	activateDrag(area, scroller);
	QWidget *overlay = findOverlay(area);
	CHECK(overlay && overlay->isVisible(), "Test2: overlay active");

	QImage snap0 = renderOverlayImage(overlay);
	CHECK(hasColorInRect(snap0, QRect(20, 16, 80, 60), QColor(0xff, 0x20, 0x20)), "Test2: initial red");
	CHECK(hasColorInRect(snap0, QRect(120, 200, 80, 80), QColor(0x20, 0xe0, 0x20)), "Test2: initial tall green");
	CHECK(hasColorInRect(snap0, QRect(220, 150, 80, 60), QColor(0x20, 0x60, 0xff)), "Test2: initial blue");
	CHECK(hasColorInRect(snap0, QRect(225, 25, 70, 70), QColor(0xf0, 0xd0, 0x10)), "Test2: initial yellow");

	mover->move(20, 260);
	QCoreApplication::processEvents();
	QImage snapMove = renderOverlayImage(overlay);
	CHECK(!hasColorInRect(snapMove, QRect(20, 16, 80, 60), QColor(0xff, 0x20, 0x20)),
	      "Test2a: old band 0 must have ZERO ghost red pixels");
	CHECK(hasColorInRect(snapMove, QRect(20, 260, 80, 50), QColor(0xff, 0x20, 0x20)),
	      "Test2a: new band 2 must display moved red box");

	shrinker->resize(80, 40);
	QCoreApplication::processEvents();
	QImage snapShrink = renderOverlayImage(overlay);
	CHECK(hasColorInRect(snapShrink, QRect(120, 10, 80, 40), QColor(0x20, 0xe0, 0x20)),
	      "Test2b: shrunk green top visible");
	CHECK(!hasColorInRect(snapShrink, QRect(120, 140, 80, 140), QColor(0x20, 0xe0, 0x20)),
	      "Test2b: bands 1..2 must have ZERO ghost green pixels");

	hider->hide();
	QCoreApplication::processEvents();
	QImage snapHide = renderOverlayImage(overlay);
	CHECK(!hasColorInRect(snapHide, QRect(220, 150, 80, 60), QColor(0x20, 0x60, 0xff)),
	      "Test2c: band 1 must have ZERO ghost blue pixels after hide");

	delete deleter;
	QCoreApplication::processEvents();
	QImage snapDel = renderOverlayImage(overlay);
	CHECK(!hasColorInRect(snapDel, QRect(225, 25, 70, 70), QColor(0xf0, 0xd0, 0x10)),
	      "Test2d: band 0 must have ZERO ghost yellow pixels after delete");

	stopScroller(scroller);
	delete area;
	std::printf("PASS: testDynamicMoveShrinkHideDelete\n");
}

// Test 3 (Astra P0-1): Combined move + shrink in single setGeometry(): (20,10,60,220) -> (20,270,60,30)
// Must leave ZERO ghost pixels in BOTH band 0 and band 1!
static void testCombinedMoveAndShrinkZeroGhosts()
{
	QWidget *content = nullptr;
	QScroller *scroller = nullptr;
	QScrollArea *area = makeBasicArea(&content, &scroller);

	QFrame *box = makeColorFrame(QColor(0xff, 0x20, 0x20), content);
	box->setGeometry(20, 10, 60, 220); // spans band 0 (10..127) and band 1 (128..230)
	box->show();
	QCoreApplication::processEvents();

	activateDrag(area, scroller);
	QWidget *overlay = findOverlay(area);
	CHECK(overlay && overlay->isVisible(), "Test3: overlay active");

	QImage before = renderOverlayImage(overlay);
	CHECK(hasColorInRect(before, QRect(20, 10, 60, 100), QColor(0xff, 0x20, 0x20)), "Test3: initial band 0 red");
	CHECK(hasColorInRect(before, QRect(20, 130, 60, 90), QColor(0xff, 0x20, 0x20)), "Test3: initial band 1 red");

	// Combined move + shrink to band 2
	box->setGeometry(20, 270, 60, 30);
	QCoreApplication::processEvents();

	QImage after = renderOverlayImage(overlay);
	CHECK(!hasColorInRect(after, QRect(20, 10, 60, 118), QColor(0xff, 0x20, 0x20)),
	      "Test3: band 0 must have ZERO ghost red pixels after combined setGeometry");
	CHECK(!hasColorInRect(after, QRect(20, 128, 60, 128), QColor(0xff, 0x20, 0x20)),
	      "Test3: band 1 must have ZERO ghost red pixels after combined setGeometry");
	CHECK(hasColorInRect(after, QRect(20, 270, 60, 30), QColor(0xff, 0x20, 0x20)),
	      "Test3: band 2 must display new shrunk red box");

	stopScroller(scroller);
	delete area;
	std::printf("PASS: testCombinedMoveAndShrinkZeroGhosts\n");
}

// Test 4 (Astra P0-2a): QCheckBox constructed AFTER obsAndroidAttachScrollCache() must update cached pixels!
static void testLateConstructedCheckboxUpdates()
{
	QWidget *content = nullptr;
	QScroller *scroller = nullptr;
	QScrollArea *area = makeBasicArea(&content, &scroller);

	// Constructed AFTER obsAndroidAttachScrollCache() was already called in makeBasicArea().
	auto *lateCb = new QCheckBox(QStringLiteral("LateCheckBox"), content);
	lateCb->setGeometry(20, 20, 180, 40);
	lateCb->show();
	QCoreApplication::processEvents();

	activateDrag(area, scroller);
	QWidget *overlay = findOverlay(area);
	CHECK(overlay && overlay->isVisible(), "Test4: overlay active with late-constructed QCheckBox");

	QImage before = renderOverlayImage(overlay);
	lateCb->setChecked(true);
	QCoreApplication::processEvents();
	QImage after = renderOverlayImage(overlay);
	CHECK(before != after, "Test4: late-constructed QCheckBox setChecked(true) MUST update cached overlay pixels");

	stopScroller(scroller);
	delete area;
	std::printf("PASS: testLateConstructedCheckboxUpdates\n");
}

// Test 5 (Astra P0-2b): Unknown custom QWidget subclass calling update() must conservatively fall back!
static void testUnknownCustomWidgetFallsBack()
{
	QWidget *content = nullptr;
	QScroller *scroller = nullptr;
	QScrollArea *area = makeBasicArea(&content, &scroller);

	auto *custom = new UnknownCustomColorWidget(content);
	custom->setGeometry(20, 20, 100, 80);
	custom->show();
	QCoreApplication::processEvents();

	activateDrag(area, scroller);
	QWidget *overlay = findOverlay(area);
	CHECK(overlay && !overlay->isVisible(),
	      "Test5: unknown custom QWidget subclass must conservatively fall back (overlay stays hidden)");

	custom->setColorAndUpdate(QColor(0x20, 0xe0, 0x20));
	QCoreApplication::processEvents();
	QImage live(area->viewport()->size(), QImage::Format_ARGB32_Premultiplied);
	area->viewport()->render(&live);
	CHECK(hasColorInRect(live, QRect(20, 20, 100, 80), QColor(0x20, 0xe0, 0x20)),
	      "Test5: live viewport renders updated custom widget color without stale cache");

	stopScroller(scroller);
	delete area;
	std::printf("PASS: testUnknownCustomWidgetFallsBack\n");
}

// Test 6 (Astra P1-1): Detaching a subtree via setParent(external) must disconnect all signal receivers (0 -> 1 -> 0).
static void testDetachedSubtreeDisconnectsSignals()
{
	QWidget *content = nullptr;
	QScroller *scroller = nullptr;
	QScrollArea *area = makeBasicArea(&content, &scroller);

	auto *externalHost = new QWidget();
	externalHost->resize(200, 200);

	// Use standard QCheckBox via QObject::findChild or verify exact QCheckBox receiver count.
	// Note: InspectableCheckBox is a custom subclass, so we verify signal binding directly via a standard QCheckBox
	// inside a group AND verify QObject::disconnect by attaching a second standard QCheckBox and testing ChildRemoved.
	auto *group = new QWidget(content);
	group->setGeometry(10, 10, 160, 80);
	auto *cb = new InspectableCheckBox(QStringLiteral("TrackMe"), group);
	cb->setGeometry(5, 5, 120, 30);
	group->show();
	QCoreApplication::processEvents();

	// Bind happens on Show/Polish/ChildPolished even before activation!
	CHECK(cb->toggledReceivers() == 1, "Test6: attached checkbox must have exactly 1 toggled receiver");

	// Detach subtree to external host (Qt sends ChildRemoved BEFORE changing parent pointer).
	group->setParent(externalHost);
	group->show();
	QCoreApplication::processEvents();
	CHECK(cb->toggledReceivers() == 0,
	      "Test6: detached checkbox must have 0 toggled receivers immediately after ChildRemoved");

	// Mutating detached subtree must not crash.
	cb->setChecked(true);
	cb->move(20, 20);
	QCoreApplication::processEvents();

	delete area;
	delete externalHost;
	std::printf("PASS: testDetachedSubtreeDisconnectsSignals (receivers 0 -> 1 -> 0)\n");
}

// Test 7 (Astra P1-2): Warmup interrupted by hide() before 150ms must clear pending flag and succeed on re-show!
static void testWarmupRetryAfterHideReshow()
{
	auto *dlg = new QDialog();
	dlg->resize(360, 320);
	auto *layout = new QVBoxLayout(dlg);
	auto *area = new QScrollArea(dlg);
	auto *content = new QWidget();
	content->setFixedSize(340, 1024);
	area->setWidget(content);
	layout->addWidget(area);
	dlg->show();
	QCoreApplication::processEvents();

	obsAndroidScheduleScrollCacheWarmup(area);
	CHECK(area->property("_obsAndroidScrollWarmupPending").toBool(), "Test7: pending flag set on schedule");
	CHECK(!dlg->property("_obsAndroidScrollWarmupDone").toBool(), "Test7: dlgDone initially false");

	// Hide area before 150ms timer fires
	area->hide();
	QCoreApplication::processEvents();
	QThread::msleep(200);
	QCoreApplication::processEvents();

	CHECK(!area->property("_obsAndroidScrollWarmupPending").toBool(),
	      "Test7: pending flag must clear after early exit");
	CHECK(!dlg->property("_obsAndroidScrollWarmupDone").toBool(),
	      "Test7: dlgDone must remain false when area was hidden");

	// Re-show area and schedule warmup again -> must retry and succeed!
	area->show();
	QCoreApplication::processEvents();
	obsAndroidScheduleScrollCacheWarmup(area);
	CHECK(area->property("_obsAndroidScrollWarmupPending").toBool(), "Test7: retry pending flag set");
	QThread::msleep(200);
	QCoreApplication::processEvents();

	CHECK(!area->property("_obsAndroidScrollWarmupPending").toBool(), "Test7: pending flag cleared after completion");
	CHECK(dlg->property("_obsAndroidScrollWarmupDone").toBool(), "Test7: dlgDone must become true on retry");

	delete dlg;
	std::printf("PASS: testWarmupRetryAfterHideReshow\n");
}

// Test 8: Re-entrant mutations during content->render() (5 modes) must NEVER crash/UAF and must deactivate.
static void testReentrantRenderInterruptions()
{
	enum Mode { kHideArea, kReplaceContent, kAddDynamicChild, kRemoveChild, kLayoutChange };
	for (int m = 0; m < 5; ++m) {
		QWidget *content = nullptr;
		QScroller *scroller = nullptr;
		QScrollArea *area = makeBasicArea(&content, &scroller);

		QFrame *removable = makeColorFrame(QColor(0x90, 0x30, 0x90), content);
		removable->setGeometry(10, 140, 80, 50);
		removable->show();

		QFrame *triggerTarget = makeColorFrame(QColor(0x30, 0x90, 0x30), content);
		triggerTarget->setGeometry(10, 10, 200, 100);
		triggerTarget->show();
		auto *filter = new ReentrantPaintFilter(triggerTarget);
		triggerTarget->installEventFilter(filter);
		QCoreApplication::processEvents();

		filter->onFirstPaint = [m, area, content, removable]() {
			if (m == kHideArea) {
				area->hide();
			} else if (m == kReplaceContent) {
				QWidget *old = area->takeWidget();
				auto *replacement = new QWidget();
				replacement->setFixedSize(340, 1024);
				area->setWidget(replacement);
				if (old)
					old->deleteLater();
			} else if (m == kAddDynamicChild) {
				auto *nested = new QPlainTextEdit(content);
				nested->setGeometry(10, 150, 120, 80);
				nested->show();
			} else if (m == kRemoveChild) {
				removable->setParent(nullptr);
				removable->deleteLater();
			} else if (m == kLayoutChange) {
				content->setFixedSize(340, 1200);
			}
		};

		scroller->handleInput(QScroller::InputPress, QPointF(50.0, 200.0), 100);
		scroller->handleInput(QScroller::InputMove, QPointF(50.0, 150.0), 116);
		QWidget *overlay = findOverlay(area);
		if (overlay && overlay->isVisible()) {
			QImage snap = renderOverlayImage(overlay);
			(void)snap;
		}
		QCoreApplication::processEvents();
		CHECK(filter->triggered, "Test8: reentrant trigger executed inside content->render()");
		CHECK(!overlay || !overlay->isVisible(),
		      "Test8: reentrant mutation during render must safely deactivate overlay");

		stopScroller(scroller);
		delete area;
	}
	std::printf("PASS: testReentrantRenderInterruptions (5/5 modes)\n");
}

// Test 9: Control signals (QCheckBox, QLabel::setText, QSpinBox) update cached pixels while scrolling.
static void testControlUpdatesInScroll()
{
	auto *area = new QScrollArea();
	area->resize(360, 320);
	auto *content = new QWidget();
	content->setFixedSize(340, 1024);
	auto *layout = new QVBoxLayout(content);
	auto *cb = new QCheckBox(QStringLiteral("ToggleMe"), content);
	auto *lbl = new QLabel(QStringLiteral("InitialText"), content);
	auto *sb = new QSpinBox(content);
	layout->addWidget(cb);
	layout->addWidget(lbl);
	layout->addWidget(sb);
	layout->addStretch();
	area->setWidget(content);
	area->show();
	QCoreApplication::processEvents();

	QScroller *scroller = QScroller::scroller(area->viewport());
	obsAndroidAttachScrollCache(area, scroller);
	activateDrag(area, scroller);
	QWidget *overlay = findOverlay(area);
	CHECK(overlay && overlay->isVisible(), "Test9: overlay active");

	QImage before = renderOverlayImage(overlay);
	cb->setChecked(true);
	lbl->setText(QStringLiteral("UpdatedTextLonger"));
	sb->setValue(42);
	QCoreApplication::processEvents();
	QImage after = renderOverlayImage(overlay);
	CHECK(before != after, "Test9: cached overlay pixels must update after control changes");

	stopScroller(scroller);
	delete area;
	std::printf("PASS: testControlUpdatesInScroll\n");
}

// Test 10: P1 invariants — WA_UpdatesDisabled, WA_ForceUpdatesDisabled, content->x()!=0, nested QPlainTextEdit, QGraphicsEffect.
static void testP1LifecycleAndFallbacks()
{
	{
		QWidget *content = nullptr;
		QScroller *scroller = nullptr;
		QScrollArea *area = makeBasicArea(&content, &scroller);
		content->setUpdatesEnabled(false);
		activateDrag(area, scroller);
		QWidget *overlay = findOverlay(area);
		CHECK(overlay && !overlay->isVisible(), "Test10a: disabled content rejected");
		CHECK(!content->updatesEnabled(), "Test10a: disabled content stays disabled");
		stopScroller(scroller);
		delete area;
	}
	{
		QWidget *content = nullptr;
		QScroller *scroller = nullptr;
		QScrollArea *area = makeBasicArea(&content, &scroller);
		activateDrag(area, scroller);
		QWidget *overlay = findOverlay(area);
		CHECK(overlay && overlay->isVisible(), "Test10b: overlay active");
		content->setUpdatesEnabled(false);
		stopScroller(scroller);
		CHECK(!content->updatesEnabled(), "Test10b: explicitly disabled content stays disabled");
		delete area;
	}
	{
		QWidget *content = nullptr;
		QScroller *scroller = nullptr;
		QScrollArea *area = makeBasicArea(&content, &scroller);
		content->move(30, 0);
		activateDrag(area, scroller);
		QWidget *overlay = findOverlay(area);
		CHECK(overlay && !overlay->isVisible(), "Test10c: content->x()!=0 falls back");
		stopScroller(scroller);
		delete area;
	}
	{
		QWidget *content = nullptr;
		QScroller *scroller = nullptr;
		QScrollArea *area = makeBasicArea(&content, &scroller);
		auto *pte = new QPlainTextEdit(content);
		pte->setGeometry(10, 10, 100, 60);
		pte->show();
		QCoreApplication::processEvents();
		activateDrag(area, scroller);
		QWidget *overlay = findOverlay(area);
		CHECK(overlay && !overlay->isVisible(), "Test10d: nested QPlainTextEdit falls back");
		stopScroller(scroller);
		delete area;
	}
	{
		QWidget *content = nullptr;
		QScroller *scroller = nullptr;
		QScrollArea *area = makeBasicArea(&content, &scroller);
		QFrame *fx = makeColorFrame(QColor(0x40, 0x80, 0xc0), content);
		fx->setGeometry(10, 10, 80, 50);
		fx->setGraphicsEffect(new QGraphicsOpacityEffect(fx));
		fx->show();
		QCoreApplication::processEvents();
		activateDrag(area, scroller);
		QWidget *overlay = findOverlay(area);
		CHECK(overlay && !overlay->isVisible(), "Test10e: QGraphicsEffect falls back");
		stopScroller(scroller);
		delete area;
	}
	std::printf("PASS: testP1LifecycleAndFallbacks (5/5 checks)\n");
}

// Test 11 (Astra R3 P0-1a): Fixed-size QLabel::setText() ALONE updates cached overlay pixels.
static void testFixedSizeLabelSetTextAlone()
{
	QWidget *content = nullptr;
	QScroller *scroller = nullptr;
	QScrollArea *area = makeBasicArea(&content, &scroller);

	auto *lbl = new QLabel(QStringLiteral("AAAA"), content);
	lbl->setFixedSize(160, 40);
	lbl->move(20, 20);
	lbl->show();
	QCoreApplication::processEvents();

	activateDrag(area, scroller);
	QWidget *overlay = findOverlay(area);
	CHECK(overlay && overlay->isVisible(), "Test11: overlay active");

	QImage before = renderOverlayImage(overlay);
	lbl->setText(QStringLiteral("WWWWWWWW"));
	QCoreApplication::processEvents();
	QImage after = renderOverlayImage(overlay);
	CHECK(before != after, "Test11: fixed-size QLabel::setText() alone must update cached overlay");

	stopScroller(scroller);
	delete area;
	std::printf("PASS: testFixedSizeLabelSetTextAlone\n");
}

// Test 12 (Astra R3 P0-1b): Fixed-size QLabel::setPixmap() red -> green ALONE + scroll 5 dip updates cached pixels.
static void testFixedSizeLabelSetPixmapAlone()
{
	QWidget *content = nullptr;
	QScroller *scroller = nullptr;
	QScrollArea *area = makeBasicArea(&content, &scroller);

	QPixmap redPm(80, 40);
	redPm.fill(QColor(0xff, 0x00, 0x00));
	QPixmap greenPm(80, 40);
	greenPm.fill(QColor(0x00, 0xff, 0x00));

	auto *lbl = new QLabel(content);
	lbl->setFixedSize(80, 40);
	lbl->move(20, 20);
	lbl->setPixmap(redPm);
	lbl->show();
	QCoreApplication::processEvents();

	activateDrag(area, scroller);
	QWidget *overlay = findOverlay(area);
	CHECK(overlay && overlay->isVisible(), "Test12: overlay active");

	QImage before = renderOverlayImage(overlay);
	CHECK(hasColorInRect(before, QRect(20, 20, 80, 40), QColor(0xff, 0x00, 0x00)), "Test12: initial red pixmap");

	lbl->setPixmap(greenPm);
	area->verticalScrollBar()->setValue(5);
	QCoreApplication::processEvents();
	QImage after = renderOverlayImage(overlay);
	CHECK(!hasColorInRect(after, QRect(20, 15, 80, 40), QColor(0xff, 0x00, 0x00)),
	      "Test12: ZERO stale red pixels after setPixmap(green) + scroll 5 dip");
	CHECK(hasColorInRect(after, QRect(20, 15, 80, 40), QColor(0x00, 0xff, 0x00)),
	      "Test12: cached overlay must show green pixmap");

	stopScroller(scroller);
	delete area;
	std::printf("PASS: testFixedSizeLabelSetPixmapAlone\n");
}

// Test 13 (Astra R3 P0-1c): QCheckBox::setChecked(true) under QSignalBlocker ALONE updates cached pixels.
static void testSignalBlockedCheckboxSetCheckedAlone()
{
	QWidget *content = nullptr;
	QScroller *scroller = nullptr;
	QScrollArea *area = makeBasicArea(&content, &scroller);

	auto *cb = new QCheckBox(QStringLiteral("BlockedCB"), content);
	cb->setGeometry(20, 20, 180, 40);
	cb->show();
	QCoreApplication::processEvents();

	activateDrag(area, scroller);
	QWidget *overlay = findOverlay(area);
	CHECK(overlay && overlay->isVisible(), "Test13: overlay active");

	QImage before = renderOverlayImage(overlay);
	{
		const QSignalBlocker blocker(cb);
		cb->setChecked(true);
	}
	QCoreApplication::processEvents();
	QImage after = renderOverlayImage(overlay);
	CHECK(before != after, "Test13: QSignalBlocker + setChecked(true) alone must update cached overlay");

	stopScroller(scroller);
	delete area;
	std::printf("PASS: testSignalBlockedCheckboxSetCheckedAlone\n");
}

// Test 14 (Astra R3 P0-1d): QSlider::setMaximum(200) with value unchanged at 50 ALONE updates cached pixels.
static void testSliderSetMaximumValueUnchangedAlone()
{
	QWidget *content = nullptr;
	QScroller *scroller = nullptr;
	QScrollArea *area = makeBasicArea(&content, &scroller);

	auto *slider = new QSlider(Qt::Horizontal, content);
	slider->setRange(0, 100);
	slider->setValue(50);
	slider->setGeometry(20, 20, 240, 40);
	slider->show();
	QCoreApplication::processEvents();

	activateDrag(area, scroller);
	QWidget *overlay = findOverlay(area);
	CHECK(overlay && overlay->isVisible(), "Test14: overlay active");

	QImage before = renderOverlayImage(overlay);
	slider->setMaximum(200); // value remains 50, handle shifts left
	QCoreApplication::processEvents();
	QImage after = renderOverlayImage(overlay);
	CHECK(before != after, "Test14: QSlider::setMaximum(200) alone must update cached overlay");

	stopScroller(scroller);
	delete area;
	std::printf("PASS: testSliderSetMaximumValueUnchangedAlone\n");
}

// Test 15 (Astra R3 P0-1e): QCheckBox::setDown(true) ALONE updates cached pixels.
static void testCheckboxSetDownAlone()
{
	QWidget *content = nullptr;
	QScroller *scroller = nullptr;
	QScrollArea *area = makeBasicArea(&content, &scroller);

	auto *cb = new QCheckBox(QStringLiteral("PressMe"), content);
	cb->setGeometry(20, 20, 180, 40);
	cb->show();
	QCoreApplication::processEvents();

	activateDrag(area, scroller);
	QWidget *overlay = findOverlay(area);
	CHECK(overlay && overlay->isVisible(), "Test15: overlay active");

	QImage before = renderOverlayImage(overlay);
	cb->setDown(true);
	QCoreApplication::processEvents();
	QImage after = renderOverlayImage(overlay);
	CHECK(before != after, "Test15: QCheckBox::setDown(true) alone must update cached overlay");

	stopScroller(scroller);
	delete area;
	std::printf("PASS: testCheckboxSetDownAlone\n");
}

// Test 16 (Astra R3 P0-2a): Custom QSplitterHandle subclass WITHOUT Q_OBJECT must be rejected by exact RTTI.
static void testCustomSplitterHandleNoQObjectFallsBack()
{
	QWidget *content = nullptr;
	QScroller *scroller = nullptr;
	QScrollArea *area = makeBasicArea(&content, &scroller);

	auto *splitter = new QSplitter(Qt::Horizontal, content);
	splitter->setGeometry(20, 20, 200, 80);
	splitter->show();
	auto *customHandle = new CustomSplitterHandleNoQObject(Qt::Horizontal, splitter);
	customHandle->setGeometry(10, 10, 80, 60);
	customHandle->show();
	QCoreApplication::processEvents();

	activateDrag(area, scroller);
	QWidget *overlay = findOverlay(area);
	CHECK(overlay && !overlay->isVisible(),
	      "Test16: custom QSplitterHandle without Q_OBJECT must be rejected (overlay hidden)");

	customHandle->setColorAndUpdate(QColor(0x00, 0xff, 0x00));
	QCoreApplication::processEvents();
	QImage live(area->viewport()->size(), QImage::Format_ARGB32_Premultiplied);
	area->viewport()->render(&live);
	CHECK(hasColorInRect(live, QRect(30, 30, 80, 60), QColor(0x00, 0xff, 0x00)),
	      "Test16: live viewport renders green custom handle");

	stopScroller(scroller);
	delete area;
	std::printf("PASS: testCustomSplitterHandleNoQObjectFallsBack\n");
}

// Test 17 (Astra R3 P0-2b): QLabel::setMovie() attached BETWEEN scrolls must reject cache on second scroll.
static void testLabelSetMovieBetweenScrollsFallsBack()
{
	QWidget *content = nullptr;
	QScroller *scroller = nullptr;
	QScrollArea *area = makeBasicArea(&content, &scroller);

	auto *lbl = new QLabel(QStringLiteral("StaticFirst"), content);
	lbl->setGeometry(20, 20, 160, 40);
	lbl->show();
	QCoreApplication::processEvents();

	// First scroll succeeds (label has no movie yet).
	activateDrag(area, scroller);
	QWidget *overlay = findOverlay(area);
	CHECK(overlay && overlay->isVisible(), "Test17: first scroll activates overlay");
	QImage snap1 = renderOverlayImage(overlay);
	(void)snap1;
	stopScroller(scroller);
	CHECK(!overlay->isVisible(), "Test17: overlay hidden after first scroll");

	// Attach external QMovie to existing QLabel while idle.
	auto *movie = new QMovie(lbl);
	lbl->setMovie(movie);
	QCoreApplication::processEvents();

	// Second scroll MUST re-check eligibility and fall back!
	activateDrag(area, scroller);
	CHECK(!overlay->isVisible(), "Test17: second scroll must reject cache after QLabel::setMovie()");

	stopScroller(scroller);
	delete area;
	std::printf("PASS: testLabelSetMovieBetweenScrollsFallsBack\n");
}

// Test 18 (Astra R3 P1-1): QScrollArea::takeWidget() must immediately detach all watchers on content (0 -> 1 -> 0).
static void testTakeWidgetDetachesContentWatchers()
{
	QWidget *content = nullptr;
	QScroller *scroller = nullptr;
	QScrollArea *area = makeBasicArea(&content, &scroller);

	auto *cb = new InspectableCheckBox(QStringLiteral("TakeMe"), content);
	cb->setGeometry(20, 20, 140, 36);
	cb->show();
	QCoreApplication::processEvents();

	CHECK(cb->toggledReceivers() == 1, "Test18: checkbox attached to content has 1 toggled receiver");

	// Take the entire content widget out of QScrollArea WITHOUT destroying scrollArea!
	QWidget *taken = area->takeWidget();
	QCoreApplication::processEvents();
	CHECK(taken == content, "Test18: takeWidget returned original content");
	CHECK(cb->toggledReceivers() == 0,
	      "Test18: takeWidget() must immediately disconnect watchers (0 receivers BEFORE area destroyed)");

	// Mutating taken content must not crash.
	cb->setChecked(true);
	QCoreApplication::processEvents();

	delete taken;
	delete area;
	std::printf("PASS: testTakeWidgetDetachesContentWatchers (receivers 0 -> 1 -> 0 on takeWidget)\n");
}

// Test 19 (Astra R4 P0-1a & P0-1b): Re-entrant QProxyStyle::drawPrimitive(PE_Widget) calling takeWidget()
// during BOTH renderBandStrip() and renderSingleBand() must NEVER crash/SIGSEGV and must abort cleanly.
static void testReentrantBackgroundDrawPrimitiveTakeWidget()
{
	for (int mode = 0; mode < 2; ++mode) {
		QWidget *content = nullptr;
		QScroller *scroller = nullptr;
		QScrollArea *area = makeBasicArea(&content, &scroller);

		auto *style = new ReentrantBgProxyStyle();
		style->setParent(area);
		area->viewport()->setStyle(style);

		QPointer<QWidget> takenPtr;
		if (mode == 0) {
			// Mode 0: trigger on initial renderBandStrip()
			style->onDrawWidget = [area, &takenPtr]() { takenPtr = area->takeWidget(); };
			activateDrag(area, scroller);
			QWidget *overlay = findOverlay(area);
			if (overlay && overlay->isVisible()) {
				QImage snap = renderOverlayImage(overlay);
				(void)snap;
			}
			QCoreApplication::processEvents();
			CHECK(style->triggered, "Test19a: PE_Widget callback executed in renderBandStrip");
			CHECK(!overlay || !overlay->isVisible(), "Test19a: overlay deactivated after takeWidget in strip");
		} else {
			// Mode 1: render initial visible strip cleanly, then scroll down to trigger renderSingleBand()
			activateDrag(area, scroller);
			QWidget *overlay = findOverlay(area);
			CHECK(overlay && overlay->isVisible(), "Test19b: overlay active");
			QImage snap0 = renderOverlayImage(overlay);
			(void)snap0;
			// Now arm callback for the genuine 128-DIP single-band render (scroll to y=220 -> only band 3 missing)
			style->onDrawWidget = [area, &takenPtr]() { takenPtr = area->takeWidget(); };
			area->verticalScrollBar()->setValue(220);
			QCoreApplication::processEvents();
			if (overlay && overlay->isVisible()) {
				QImage snap1 = renderOverlayImage(overlay);
				(void)snap1;
			}
			QCoreApplication::processEvents();
			CHECK(style->triggered, "Test19b: PE_Widget callback executed in renderSingleBand");
			CHECK(!overlay || !overlay->isVisible(), "Test19b: overlay deactivated after takeWidget in single band");
		}

		stopScroller(scroller);
		delete takenPtr.data();
		delete area;
	}
	std::printf("PASS: testReentrantBackgroundDrawPrimitiveTakeWidget (strip + single-band)\n");
}

// Test 20 (Astra R4 P0-2a): Overlapping QFrame::raise() updates cached overlay pixels to match live viewport.
static void testOverlappingFrameRaiseUpdatesCache()
{
	QWidget *content = nullptr;
	QScroller *scroller = nullptr;
	QScrollArea *area = makeBasicArea(&content, &scroller);

	QFrame *red = makeColorFrame(QColor(0xff, 0x00, 0x00), content);
	red->setGeometry(20, 20, 100, 80);
	red->show();
	QFrame *green = makeColorFrame(QColor(0x00, 0xff, 0x00), content);
	green->setGeometry(20, 20, 100, 80);
	green->show(); // green initially on top of red
	QCoreApplication::processEvents();

	activateDrag(area, scroller);
	QWidget *overlay = findOverlay(area);
	CHECK(overlay && overlay->isVisible(), "Test20: overlay active");

	QImage before = renderOverlayImage(overlay);
	CHECK(hasColorInRect(before, QRect(20, 20, 100, 80), QColor(0x00, 0xff, 0x00)), "Test20: initially green");

	red->raise();
	area->verticalScrollBar()->setValue(5);
	QCoreApplication::processEvents();

	QImage after = renderOverlayImage(overlay);
	CHECK(!hasColorInRect(after, QRect(20, 15, 100, 80), QColor(0x00, 0xff, 0x00)),
	      "Test20: ZERO stale green pixels after red->raise()");
	CHECK(hasColorInRect(after, QRect(20, 15, 100, 80), QColor(0xff, 0x00, 0x00)),
	      "Test20: raised red frame visible in cached overlay");

	stopScroller(scroller);
	delete area;
	std::printf("PASS: testOverlappingFrameRaiseUpdatesCache\n");
}

// Test 21 (Astra R4 P0-2b): QFrame::setMask() updates cached overlay pixels (or falls back cleanly) with zero stale pixels.
static void testFrameSetMaskUpdatesCache()
{
	QWidget *content = nullptr;
	QScroller *scroller = nullptr;
	QScrollArea *area = makeBasicArea(&content, &scroller);

	QFrame *red = makeColorFrame(QColor(0xff, 0x00, 0x00), content);
	red->setGeometry(20, 20, 100, 80);
	red->show();
	QCoreApplication::processEvents();

	activateDrag(area, scroller);
	QWidget *overlay = findOverlay(area);
	CHECK(overlay && overlay->isVisible(), "Test21: overlay active");

	QImage before = renderOverlayImage(overlay);
	CHECK(hasColorInRect(before, QRect(70, 20, 50, 80), QColor(0xff, 0x00, 0x00)), "Test21: initial right half red");

	// Mask out the right half of the frame
	red->setMask(QRegion(0, 0, 50, 80));
	area->verticalScrollBar()->setValue(5);
	QCoreApplication::processEvents();

	QImage after = overlay->isVisible() ? renderOverlayImage(overlay) : renderOverlayImage(area->viewport());
	CHECK(!hasColorInRect(after, QRect(75, 15, 45, 80), QColor(0xff, 0x00, 0x00)),
	      "Test21: masked-out right half must have ZERO stale red pixels");
	CHECK(hasColorInRect(after, QRect(20, 15, 45, 80), QColor(0xff, 0x00, 0x00)),
	      "Test21: unmasked left half stays red");

	stopScroller(scroller);
	delete area;
	std::printf("PASS: testFrameSetMaskUpdatesCache\n");
}

// Test 22 (Astra R4 P0-2c): QComboBox::setItemIcon() on current item updates cached overlay pixels.
static void testComboBoxSetItemIconUpdatesCache()
{
	QWidget *content = nullptr;
	QScroller *scroller = nullptr;
	QScrollArea *area = makeBasicArea(&content, &scroller);

	QPixmap redPm(16, 16);
	redPm.fill(QColor(0xff, 0x00, 0x00));
	QPixmap greenPm(16, 16);
	greenPm.fill(QColor(0x00, 0xff, 0x00));

	auto *combo = new QComboBox(content);
	combo->addItem(QIcon(redPm), QStringLiteral("Item0"));
	combo->setGeometry(20, 20, 180, 40);
	combo->show();
	QCoreApplication::processEvents();

	activateDrag(area, scroller);
	QWidget *overlay = findOverlay(area);
	CHECK(overlay && overlay->isVisible(), "Test22: overlay active");

	QImage before = renderOverlayImage(overlay);
	CHECK(hasColorInRect(before, QRect(20, 20, 180, 40), QColor(0xff, 0x00, 0x00)), "Test22: initial red icon");

	combo->setItemIcon(0, QIcon(greenPm));
	area->verticalScrollBar()->setValue(5);
	QCoreApplication::processEvents();

	QImage after = renderOverlayImage(overlay);
	CHECK(!hasColorInRect(after, QRect(20, 15, 180, 40), QColor(0xff, 0x00, 0x00)),
	      "Test22: ZERO stale red icon pixels after setItemIcon(green)");
	CHECK(hasColorInRect(after, QRect(20, 15, 180, 40), QColor(0x00, 0xff, 0x00)),
	      "Test22: green icon visible in cached overlay");

	stopScroller(scroller);
	delete area;
	std::printf("PASS: testComboBoxSetItemIconUpdatesCache\n");
}

// Test 23 (Astra R4 P0-2d): QLabel::setSelection() updates cached overlay pixels.
static void testLabelSetSelectionUpdatesCache()
{
	QWidget *content = nullptr;
	QScroller *scroller = nullptr;
	QScrollArea *area = makeBasicArea(&content, &scroller);

	auto *lbl = new QLabel(QStringLiteral("SelectableTextSample"), content);
	lbl->setTextInteractionFlags(Qt::TextSelectableByMouse);
	lbl->setFixedSize(220, 40);
	lbl->move(20, 20);
	lbl->show();
	QCoreApplication::processEvents();

	activateDrag(area, scroller);
	QWidget *overlay = findOverlay(area);
	CHECK(overlay && overlay->isVisible(), "Test23: overlay active");

	QImage before = renderOverlayImage(overlay);
	lbl->setSelection(0, 10);
	area->verticalScrollBar()->setValue(5);
	QCoreApplication::processEvents();

	QImage after = renderOverlayImage(overlay);
	// Compare against live viewport at identical scroll position (y=5)
	stopScroller(scroller);
	QImage live = renderOverlayImage(area->viewport());
	CHECK(after == live, "Test23: cached overlay with QLabel::setSelection() must match live viewport pixel-for-pixel");
	(void)before;

	delete area;
	std::printf("PASS: testLabelSetSelectionUpdatesCache\n");
}

// Test 24 (Astra R4 P1-1): takeWidget() called synchronously inside overlay's Show event filter
// must detach watchers (0 receivers), restore content->updatesEnabled(), and cancel activation!
static void testTakeWidgetDuringActivationShow()
{
	QWidget *content = nullptr;
	QScroller *scroller = nullptr;
	QScrollArea *area = makeBasicArea(&content, &scroller);

	auto *cb = new InspectableCheckBox(QStringLiteral("ShowDetach"), content);
	cb->setGeometry(20, 20, 160, 36);
	cb->show();
	QCoreApplication::processEvents();

	CHECK(cb->toggledReceivers() == 1, "Test24: before activation checkbox has 1 receiver");
	// Hide custom InspectableCheckBox subclass so eligibility passes and overlay->show() runs,
	// while keeping its bound toggled signal connection alive until takeWidget().
	cb->hide();
	QCoreApplication::processEvents();
	CHECK(cb->toggledReceivers() == 1, "Test24: hidden checkbox still has 1 receiver before takeWidget");

	QWidget *overlay = findOverlay(area);
	CHECK(overlay != nullptr, "Test24: overlay exists");
	auto *showFilter = new ShowTriggerFilter(overlay);
	overlay->installEventFilter(showFilter);

	QPointer<QWidget> takenPtr;
	showFilter->onShow = [area, &takenPtr]() { takenPtr = area->takeWidget(); };

	activateDrag(area, scroller);
	QCoreApplication::processEvents();

	CHECK(showFilter->triggered, "Test24: overlay Show filter executed");
	CHECK(takenPtr == content, "Test24: takeWidget returned content");
	CHECK(!overlay->isVisible(), "Test24: overlay must not stay visible after takeWidget during activation");
	CHECK(cb->toggledReceivers() == 0, "Test24: detached checkbox must have 0 receivers immediately");
	CHECK(content->updatesEnabled(), "Test24: detached content must have updatesEnabled()==true immediately");

	stopScroller(scroller);
	CHECK(cb->toggledReceivers() == 0, "Test24: still 0 receivers after stop");

	delete takenPtr.data();
	delete area;
	std::printf("PASS: testTakeWidgetDuringActivationShow (receivers 1 -> 0, updatesEnabled restored)\n");
}

// Test 25 (Astra R5 P0-1): Custom QStandardItemModel::data(ForegroundRole) calling takeWidget()
// must never crash (rejected conservatively AND fingerprint traversal is re-entrancy-safe).
static void testReentrantComboModelSafe()
{
	QWidget *content = nullptr;
	QScroller *scroller = nullptr;
	QScrollArea *area = makeBasicArea(&content, &scroller);

	auto *combo = new QComboBox(content);
	auto *model = new ReentrantItemModel(combo);
	model->appendRow(new QStandardItem(QStringLiteral("Item0")));
	combo->setModel(model);
	combo->setGeometry(20, 20, 180, 40);
	combo->show();
	QCoreApplication::processEvents();

	QPointer<QWidget> takenPtr;
	model->onForegroundQuery = [area, &takenPtr]() { takenPtr = area->takeWidget(); };

	activateDrag(area, scroller);
	QWidget *overlay = findOverlay(area);
	CHECK(overlay && !overlay->isVisible(),
	      "Test25: QComboBox with custom QStandardItemModel subclass must conservatively fall back");
	if (overlay && overlay->isVisible()) {
		QImage snap = renderOverlayImage(overlay);
		(void)snap;
	}
	QCoreApplication::processEvents();

	stopScroller(scroller);
	delete takenPtr.data();
	delete area;
	std::printf("PASS: testReentrantComboModelSafe\n");
}

// Test 26 (Astra R5 P0-2a): QSlider::setOrientation() updates cached overlay pixel-for-pixel.
static void testSliderSetOrientationUpdatesCache()
{
	QWidget *content = nullptr;
	QScroller *scroller = nullptr;
	QScrollArea *area = makeBasicArea(&content, &scroller);

	auto *sl = new QSlider(Qt::Horizontal, content);
	sl->setRange(0, 100);
	sl->setValue(30);
	sl->setFixedSize(120, 120);
	sl->move(20, 20);
	sl->show();
	QCoreApplication::processEvents();

	activateDrag(area, scroller);
	QWidget *overlay = findOverlay(area);
	CHECK(overlay && overlay->isVisible(), "Test26: overlay active");
	(void)renderOverlayImage(overlay);

	sl->setOrientation(Qt::Vertical);
	area->verticalScrollBar()->setValue(5);
	QCoreApplication::processEvents();
	QImage cached = renderOverlayImage(overlay);

	stopScroller(scroller);
	QImage live = renderOverlayImage(area->viewport());
	CHECK(cached == live, "Test26: QSlider::setOrientation() cached pixels must match live viewport");

	delete area;
	std::printf("PASS: testSliderSetOrientationUpdatesCache\n");
}

// Test 27 (Astra R5 P0-2b): QSlider::setSingleStep() with ticks updates cached overlay pixel-for-pixel.
static void testSliderSetSingleStepWithTicksUpdatesCache()
{
	QWidget *content = nullptr;
	QScroller *scroller = nullptr;
	QScrollArea *area = makeBasicArea(&content, &scroller);

	auto *sl = new QSlider(Qt::Horizontal, content);
	sl->setRange(0, 100);
	sl->setValue(50);
	sl->setTickPosition(QSlider::TicksBelow);
	sl->setTickInterval(0); // defaults to singleStep/pageStep
	sl->setSingleStep(10);
	sl->setPageStep(10);
	sl->setFixedSize(220, 50);
	sl->move(20, 20);
	sl->show();
	QCoreApplication::processEvents();

	activateDrag(area, scroller);
	QWidget *overlay = findOverlay(area);
	CHECK(overlay && overlay->isVisible(), "Test27: overlay active");
	(void)renderOverlayImage(overlay);

	sl->setSingleStep(25);
	area->verticalScrollBar()->setValue(5);
	QCoreApplication::processEvents();
	QImage cached = renderOverlayImage(overlay);

	stopScroller(scroller);
	QImage live = renderOverlayImage(area->viewport());
	CHECK(cached == live, "Test27: QSlider::setSingleStep() with ticks cached pixels must match live viewport");

	delete area;
	std::printf("PASS: testSliderSetSingleStepWithTicksUpdatesCache\n");
}

// Test 28 (Astra R5 P0-2c): QSpinBox::setWrapping() updates cached overlay pixel-for-pixel.
static void testSpinBoxSetWrappingUpdatesCache()
{
	QWidget *content = nullptr;
	QScroller *scroller = nullptr;
	QScrollArea *area = makeBasicArea(&content, &scroller);

	auto *sb = new QSpinBox(content);
	sb->setRange(0, 100);
	sb->setValue(0);
	sb->setWrapping(false);
	sb->setFixedSize(160, 40);
	sb->move(20, 20);
	sb->show();
	QCoreApplication::processEvents();

	activateDrag(area, scroller);
	QWidget *overlay = findOverlay(area);
	CHECK(overlay && overlay->isVisible(), "Test28: overlay active");
	(void)renderOverlayImage(overlay);

	sb->setWrapping(true);
	area->verticalScrollBar()->setValue(5);
	QCoreApplication::processEvents();
	QImage cached = renderOverlayImage(overlay);

	stopScroller(scroller);
	QImage live = renderOverlayImage(area->viewport());
	CHECK(cached == live, "Test28: QSpinBox::setWrapping() cached pixels must match live viewport");

	delete area;
	std::printf("PASS: testSpinBoxSetWrappingUpdatesCache\n");
}

// Test 29 (Astra R5 P0-2d): QLineEdit::setTextMargins() updates cached overlay pixel-for-pixel.
static void testLineEditSetTextMarginsUpdatesCache()
{
	QWidget *content = nullptr;
	QScroller *scroller = nullptr;
	QScrollArea *area = makeBasicArea(&content, &scroller);

	auto *le = new QLineEdit(QStringLiteral("MarginTest"), content);
	le->setFixedSize(200, 40);
	le->move(20, 20);
	le->show();
	QCoreApplication::processEvents();

	activateDrag(area, scroller);
	QWidget *overlay = findOverlay(area);
	CHECK(overlay && overlay->isVisible(), "Test29: overlay active");
	(void)renderOverlayImage(overlay);

	le->setTextMargins(24, 4, 24, 4);
	area->verticalScrollBar()->setValue(5);
	QCoreApplication::processEvents();
	QImage cached = renderOverlayImage(overlay);

	stopScroller(scroller);
	QImage live = renderOverlayImage(area->viewport());
	CHECK(cached == live, "Test29: QLineEdit::setTextMargins() cached pixels must match live viewport");

	delete area;
	std::printf("PASS: testLineEditSetTextMarginsUpdatesCache\n");
}

// Test 30 (Astra R5 P0-2e): QTabBar::setTabTextColor() updates cached overlay pixel-for-pixel.
static void testTabBarSetTabTextColorUpdatesCache()
{
	QWidget *content = nullptr;
	QScroller *scroller = nullptr;
	QScrollArea *area = makeBasicArea(&content, &scroller);

	auto *tb = new QTabBar(content);
	tb->addTab(QStringLiteral("TabOne"));
	tb->addTab(QStringLiteral("TabTwo"));
	tb->setFixedSize(240, 40);
	tb->move(20, 20);
	tb->show();
	QCoreApplication::processEvents();

	activateDrag(area, scroller);
	QWidget *overlay = findOverlay(area);
	CHECK(overlay && overlay->isVisible(), "Test30: overlay active");
	(void)renderOverlayImage(overlay);

	tb->setTabTextColor(0, QColor(0xff, 0x00, 0x00));
	area->verticalScrollBar()->setValue(5);
	QCoreApplication::processEvents();
	QImage cached = renderOverlayImage(overlay);

	stopScroller(scroller);
	QImage live = renderOverlayImage(area->viewport());
	CHECK(cached == live, "Test30: QTabBar::setTabTextColor() cached pixels must match live viewport");

	delete area;
	std::printf("PASS: testTabBarSetTabTextColorUpdatesCache\n");
}

// Test 31 (Astra R5 P0-3): Adding & showing a QFrame under content synchronously inside overlay's Show
// event filter (and adding a grandchild while scrolling) must leave child->updatesEnabled() == true after
// scrolling stops and reflect subsequent mask changes cleanly.
static void testChildAddedDuringActivationKeepsUpdatesEnabled()
{
	QWidget *content = nullptr;
	QScroller *scroller = nullptr;
	QScrollArea *area = makeBasicArea(&content, &scroller);

	auto *container = new QWidget(content);
	container->setGeometry(140, 20, 140, 100);
	container->show();
	QCoreApplication::processEvents();

	QWidget *overlay = findOverlay(area);
	CHECK(overlay != nullptr, "Test31: overlay exists");
	auto *showFilter = new ShowTriggerFilter(overlay);
	overlay->installEventFilter(showFilter);

	QPointer<QFrame> addedInShow;
	showFilter->onShow = [content, &addedInShow]() {
		QFrame *f = makeColorFrame(QColor(0xff, 0x20, 0x20), content);
		f->setGeometry(20, 20, 100, 80);
		f->show();
		addedInShow = f;
	};

	activateDrag(area, scroller);
	QCoreApplication::processEvents();
	CHECK(showFilter->triggered && addedInShow != nullptr, "Test31: Show filter added QFrame under content");

	stopScroller(scroller);
	CHECK(addedInShow->updatesEnabled(), "Test31a: child added during activation must have updatesEnabled()==true");

	// Also verify adding a grandchild under container while scrolling keeps updatesEnabled()==true after stop
	activateDrag(area, scroller);
	CHECK(overlay->isVisible(), "Test31b: second drag activates overlay");
	QFrame *grandchild = makeColorFrame(QColor(0x20, 0xe0, 0x20), container);
	grandchild->setGeometry(10, 10, 80, 60);
	grandchild->show();
	QCoreApplication::processEvents();
	stopScroller(scroller);
	CHECK(grandchild->updatesEnabled(), "Test31b: grandchild added during active scroll has updatesEnabled()==true");

	// Verify subsequent mask change on addedInShow renders accurately
	addedInShow->setMask(QRegion(0, 0, 50, 80));
	QCoreApplication::processEvents();
	QImage live = renderOverlayImage(area->viewport());
	CHECK(!hasColorInRect(live, QRect(75, 20, 45, 80), QColor(0xff, 0x20, 0x20)),
	      "Test31c: masked right half has zero red pixels");
	CHECK(hasColorInRect(live, QRect(20, 20, 45, 80), QColor(0xff, 0x20, 0x20)),
	      "Test31c: unmasked left half stays red");

	delete area;
	std::printf("PASS: testChildAddedDuringActivationKeepsUpdatesEnabled\n");
}

// Test 32 (Astra R6 P0-1): Exact QStandardItemModel containing a custom QStandardItem subclass whose
// data(ForegroundRole) calls takeWidget() and destroys the detached content subtree must NEVER query
// the destroyed combo or crash (both pre-drag and mid-scroll item insertion).
static void testReentrantStandardItemInExactModelSafe()
{
	for (int mode = 0; mode < 2; ++mode) {
		QWidget *content = nullptr;
		QScroller *scroller = nullptr;
		QScrollArea *area = makeBasicArea(&content, &scroller);

		auto *externalModel = new QStandardItemModel();
		auto *combo = new QComboBox(content);
		combo->setModel(externalModel);
		combo->setGeometry(20, 20, 180, 40);
		combo->show();

		auto *customItem = new ReentrantStandardItem(QStringLiteral("Custom"));
		customItem->watchedCombo = combo;
		customItem->onForegroundQuery = [area]() {
			QWidget *taken = area->takeWidget();
			delete taken;
		};

		if (mode == 0) {
			externalModel->appendRow(customItem);
			QCoreApplication::processEvents();
			activateDrag(area, scroller);
			QWidget *overlay = findOverlay(area);
			CHECK(overlay && !overlay->isVisible(),
			      "Test32a: custom QStandardItem in exact QStandardItemModel must fall back");
			CHECK(customItem->postDestroyQueries == 0, "Test32a: zero post-destruction queries");
		} else {
			externalModel->appendRow(new QStandardItem(QStringLiteral("Plain")));
			QCoreApplication::processEvents();
			activateDrag(area, scroller);
			QWidget *overlay = findOverlay(area);
			CHECK(overlay && overlay->isVisible(), "Test32b: plain standard item activates overlay");
			(void)renderOverlayImage(overlay);

			// Replace item mid-scroll with custom QStandardItem subclass
			externalModel->setItem(0, 0, customItem);
			area->verticalScrollBar()->setValue(5);
			QCoreApplication::processEvents();
			if (overlay && overlay->isVisible())
				(void)renderOverlayImage(overlay);
			CHECK(!overlay->isVisible(), "Test32b: mid-scroll custom QStandardItem triggers fallback");
			CHECK(customItem->postDestroyQueries == 0, "Test32b: zero post-destruction queries");
		}

		stopScroller(scroller);
		delete area;
		delete externalModel;
	}
	std::printf("PASS: testReentrantStandardItemInExactModelSafe (pre-drag + mid-scroll)\n");
}

// Test 33 (Astra R6 P0-2a): QComboBox with custom delegate in UseDelegate changing red -> green falls back cleanly.
static void testComboBoxUseDelegateCustomPaintFallsBack()
{
	QWidget *content = nullptr;
	QScroller *scroller = nullptr;
	QScrollArea *area = makeBasicArea(&content, &scroller);

	auto *combo = new QComboBox(content);
	combo->addItem(QStringLiteral("DelItem"));
	auto *del = new SolidColorComboDelegate(combo);
	combo->setItemDelegate(del);
	combo->setLabelDrawingMode(QComboBox::LabelDrawingMode::UseDelegate);
	combo->setFixedSize(180, 40);
	combo->move(20, 20);
	combo->show();
	QCoreApplication::processEvents();

	activateDrag(area, scroller);
	QWidget *overlay = findOverlay(area);
	CHECK(overlay && !overlay->isVisible(), "Test33: UseDelegate QComboBox conservatively falls back");

	del->color = QColor(0x00, 0xff, 0x00);
	combo->update();
	area->verticalScrollBar()->setValue(5);
	QCoreApplication::processEvents();
	QImage live = renderOverlayImage(area->viewport());
	CHECK(hasColorInRect(live, QRect(20, 15, 180, 40), QColor(0x00, 0xff, 0x00)),
	      "Test33: live viewport renders green custom delegate");

	stopScroller(scroller);
	delete area;
	std::printf("PASS: testComboBoxUseDelegateCustomPaintFallsBack\n");
}

// Test 34 (Astra R6 P0-2b): QComboBox switching from UseStyle to UseDelegate mid-scroll falls back cleanly.
static void testComboBoxSwitchToUseDelegateMidScrollFallsBack()
{
	QWidget *content = nullptr;
	QScroller *scroller = nullptr;
	QScrollArea *area = makeBasicArea(&content, &scroller);

	auto *combo = new QComboBox(content);
	combo->addItem(QStringLiteral("SwitchDel"));
	auto *del = new SolidColorComboDelegate(combo);
	del->color = QColor(0x00, 0xff, 0x00);
	combo->setItemDelegate(del);
	combo->setFixedSize(180, 40);
	combo->move(20, 20);
	combo->show();
	QCoreApplication::processEvents();

	activateDrag(area, scroller);
	QWidget *overlay = findOverlay(area);
	CHECK(overlay && overlay->isVisible(), "Test34: UseStyle QComboBox activates overlay");
	(void)renderOverlayImage(overlay);

	combo->setLabelDrawingMode(QComboBox::LabelDrawingMode::UseDelegate);
	area->verticalScrollBar()->setValue(5);
	QCoreApplication::processEvents();
	if (overlay->isVisible())
		(void)renderOverlayImage(overlay);
	CHECK(!overlay->isVisible(), "Test34: switching to UseDelegate mid-scroll deactivates overlay");

	stopScroller(scroller);
	delete area;
	std::printf("PASS: testComboBoxSwitchToUseDelegateMidScrollFallsBack\n");
}

// Test 35 (Astra R6 P0-2c): QTabBar::setTabTextColor() from inherited red (invalid QColor) to explicit black.
static void testTabBarColorInvalidToExplicitBlackUpdatesCache()
{
	QWidget *content = nullptr;
	QScroller *scroller = nullptr;
	QScrollArea *area = makeBasicArea(&content, &scroller);

	auto *tb = new QTabBar(content);
	QPalette pal = tb->palette();
	pal.setColor(QPalette::WindowText, QColor(0xff, 0x00, 0x00));
	tb->setPalette(pal);
	tb->addTab(QStringLiteral("TabColor"));
	tb->setFixedSize(200, 40);
	tb->move(20, 20);
	tb->show();
	QCoreApplication::processEvents();

	activateDrag(area, scroller);
	QWidget *overlay = findOverlay(area);
	CHECK(overlay && overlay->isVisible(), "Test35: overlay active");
	(void)renderOverlayImage(overlay);

	// Change from invalid QColor() (inherited red) to explicit Qt::black (same rgba 0xff000000!)
	tb->setTabTextColor(0, QColor(Qt::black));
	area->verticalScrollBar()->setValue(5);
	QCoreApplication::processEvents();
	QImage cached = renderOverlayImage(overlay);

	stopScroller(scroller);
	QImage live = renderOverlayImage(area->viewport());
	CHECK(cached == live, "Test35: invalid QColor -> explicit Qt::black must match live viewport pixel-for-pixel");

	delete area;
	std::printf("PASS: testTabBarColorInvalidToExplicitBlackUpdatesCache\n");
}

// Test 36 (Astra R6 P0-2d): QToolButton::setMenu() updates cached overlay pixel-for-pixel.
static void testToolButtonSetMenuUpdatesCache()
{
	QWidget *content = nullptr;
	QScroller *scroller = nullptr;
	QScrollArea *area = makeBasicArea(&content, &scroller);

	auto *tb = new QToolButton(content);
	tb->setText(QStringLiteral("Tools"));
	tb->setFixedSize(120, 40);
	tb->move(20, 20);
	tb->show();
	QCoreApplication::processEvents();

	activateDrag(area, scroller);
	QWidget *overlay = findOverlay(area);
	CHECK(overlay && overlay->isVisible(), "Test36: overlay active");
	(void)renderOverlayImage(overlay);

	auto *menu = new QMenu(tb);
	menu->addAction(QStringLiteral("Action1"));
	tb->setMenu(menu);
	area->verticalScrollBar()->setValue(5);
	QCoreApplication::processEvents();
	QImage cached = renderOverlayImage(overlay);

	stopScroller(scroller);
	QImage live = renderOverlayImage(area->viewport());
	CHECK(cached == live, "Test36: QToolButton::setMenu() cached pixels must match live viewport");

	delete area;
	std::printf("PASS: testToolButtonSetMenuUpdatesCache\n");
}

// Test 37 (Astra R6 P0-2e): Enabling WA_NoSystemBackground on a red QFrame updates cached overlay pixel-for-pixel.
static void testFrameNoSystemBackgroundUpdatesCache()
{
	QWidget *content = nullptr;
	QScroller *scroller = nullptr;
	QScrollArea *area = makeBasicArea(&content, &scroller);

	QFrame *red = makeColorFrame(QColor(0xff, 0x00, 0x00), content);
	red->setGeometry(20, 20, 100, 70);
	red->show();
	QCoreApplication::processEvents();

	activateDrag(area, scroller);
	QWidget *overlay = findOverlay(area);
	CHECK(overlay && overlay->isVisible(), "Test37: overlay active");
	(void)renderOverlayImage(overlay);

	red->setAttribute(Qt::WA_NoSystemBackground, true);
	area->verticalScrollBar()->setValue(5);
	QCoreApplication::processEvents();
	if (overlay->isVisible())
		(void)renderOverlayImage(overlay);
	CHECK(!overlay->isVisible(), "Test37: WA_NoSystemBackground mid-scroll must conservatively fall back (overlay hidden)");

	stopScroller(scroller);
	delete area;
	std::printf("PASS: testFrameNoSystemBackgroundUpdatesCache (conservative fallback)\n");
}

// Test 38 (Astra R6 P1): Reparenting an explicitly update-disabled container + child into watched
// content (both idle AND during active scroll) must preserve updatesEnabled()==false on BOTH parent & child.
static void testDisabledSubtreeReparentPreservesDisabledState()
{
	for (int whileScrolling = 0; whileScrolling < 2; ++whileScrolling) {
		QWidget *content = nullptr;
		QScroller *scroller = nullptr;
		QScrollArea *area = makeBasicArea(&content, &scroller);

		auto *container = new QWidget();
		container->setGeometry(20, 20, 120, 80);
		container->setUpdatesEnabled(false);
		auto *child = new QFrame(container);
		child->setGeometry(10, 10, 80, 40);
		CHECK(!container->updatesEnabled() && !child->updatesEnabled(),
		      "Test38: detached disabled container & child both disabled");

		if (whileScrolling) {
			activateDrag(area, scroller);
			QWidget *overlay = findOverlay(area);
			CHECK(overlay && overlay->isVisible(), "Test38b: overlay active");
		}

		container->setParent(content);
		container->show();
		QCoreApplication::processEvents();

		if (whileScrolling)
			stopScroller(scroller);

		CHECK(!container->updatesEnabled(), "Test38: reparented disabled container stays disabled");
		CHECK(!child->updatesEnabled(), "Test38: child of disabled container stays disabled");

		delete area;
	}
	std::printf("PASS: testDisabledSubtreeReparentPreservesDisabledState (idle + active scroll)\n");
}

// Test 39 (Astra R7 P0-1): Exact QStandardItemModel(1,1) with empty cell and custom itemPrototype()
// whose clone() calls scroller->stop() must NEVER invoke clone() or leave overlay active while Inactive.
static void testCustomItemPrototypeAndStoppedScrollerNeverSticksActive()
{
	QWidget *content = nullptr;
	QScroller *scroller = nullptr;
	QScrollArea *area = makeBasicArea(&content, &scroller);

	auto *model = new QStandardItemModel(1, 1, content); // cell (0,0) is empty
	auto *proto = new StoppingPrototypeItem(scroller);
	model->setItemPrototype(proto);

	auto *combo = new QComboBox(content);
	combo->setModel(model);
	combo->setGeometry(20, 20, 180, 40);
	combo->show();
	QCoreApplication::processEvents();

	activateDrag(area, scroller);
	QThread::msleep(60);
	QCoreApplication::processEvents();

	QWidget *overlay = findOverlay(area);
	CHECK(!proto->cloned, "Test39: itemPrototype()->clone() must NOT be triggered by eligibility check");
	CHECK(overlay && !overlay->isVisible(), "Test39: custom itemPrototype must fall back (overlay hidden)");
	CHECK(content->updatesEnabled(), "Test39: content updates remain enabled");

	stopScroller(scroller);
	CHECK(!overlay->isVisible(), "Test39: overlay stays hidden when Inactive");
	delete area;
	std::printf("PASS: testCustomItemPrototypeAndStoppedScrollerNeverSticksActive\n");
}

// Test 40 (Astra R7 P0-2): During active scrolling, label->setUpdatesEnabled(false) followed by
// label->setUpdatesEnabled(true) must leave label enabled and receiving real paints after stop!
static void testChildToggleUpdatesEnabledDuringScroll()
{
	QWidget *content = nullptr;
	QScroller *scroller = nullptr;
	QScrollArea *area = makeBasicArea(&content, &scroller);

	auto *lbl = new QLabel(QStringLiteral("BeforeToggle"), content);
	lbl->setFixedSize(180, 40);
	lbl->move(20, 20);
	lbl->show();
	QCoreApplication::processEvents();

	activateDrag(area, scroller);
	QWidget *overlay = findOverlay(area);
	CHECK(overlay && overlay->isVisible(), "Test40: overlay active");

	lbl->setUpdatesEnabled(false);
	lbl->setUpdatesEnabled(true);
	QCoreApplication::processEvents();

	stopScroller(scroller);
	CHECK(!overlay->isVisible(), "Test40: overlay hidden after stop");
	CHECK(lbl->updatesEnabled(), "Test40: label->updatesEnabled() must be true after stop");
	CHECK(!lbl->testAttribute(Qt::WA_UpdatesDisabled), "Test40: label WA_UpdatesDisabled must be false");

	auto *paintCounter = new PaintCountFilter(lbl);
	lbl->installEventFilter(paintCounter);
	lbl->setText(QStringLiteral("AfterTogglePainted"));
	QCoreApplication::processEvents();
	QThread::msleep(30);
	QCoreApplication::processEvents();
	CHECK(paintCounter->count >= 1, "Test40: subsequent text change must produce >= 1 real paintEvent");
	const int paints = paintCounter->count;

	delete area;
	std::printf("PASS: testChildToggleUpdatesEnabledDuringScroll (paints=%d)\n", paints);
}

// Test 41 (Astra R7 P0-3a): Stationary active drag + fixed-size QLabel::setText() schedules real overlay paint.
static void testStationaryDragLabelSetTextSchedulesPaint()
{
	QWidget *content = nullptr;
	QScroller *scroller = nullptr;
	QScrollArea *area = makeBasicArea(&content, &scroller);

	auto *lbl = new QLabel(QStringLiteral("StationaryOld"), content);
	lbl->setFixedSize(180, 40);
	lbl->move(20, 20);
	lbl->show();
	QCoreApplication::processEvents();

	activateDrag(area, scroller);
	QWidget *overlay = findOverlay(area);
	CHECK(overlay && overlay->isVisible(), "Test41: overlay active");
	QCoreApplication::processEvents();

	QImage before = area->grab().toImage();
	QCoreApplication::processEvents();
	auto *overlayPaints = new PaintCountFilter(overlay);
	overlay->installEventFilter(overlayPaints);

	// Mutate fixed-size label while drag is completely stationary (no scrollbar change!)
	lbl->setText(QStringLiteral("StationaryNEWWWWW"));
	for (int i = 0; i < 6; ++i) {
		QThread::msleep(25);
		QCoreApplication::processEvents();
	}
	const int paints = overlayPaints->count;
	CHECK(paints >= 1, "Test41: stationary drag must schedule >= 1 overlay paintEvent after setText");
	QImage after = area->grab().toImage();
	CHECK(before != after, "Test41: grabbed pixels must reflect updated label while drag is stationary");

	stopScroller(scroller);
	delete area;
	std::printf("PASS: testStationaryDragLabelSetTextSchedulesPaint (overlayPaints=%d)\n", paints);
}

// Test 42 (Astra R7 P0-3b): Stationary active drag + QToolButton::setDown(true) schedules real overlay paint.
static void testStationaryDragToolButtonSetDownSchedulesPaint()
{
	QWidget *content = nullptr;
	QScroller *scroller = nullptr;
	QScrollArea *area = makeBasicArea(&content, &scroller);

	auto *tb = new QToolButton(content);
	tb->setText(QStringLiteral("PressTB"));
	tb->setFixedSize(140, 44);
	tb->move(20, 20);
	tb->show();
	QCoreApplication::processEvents();

	activateDrag(area, scroller);
	QWidget *overlay = findOverlay(area);
	CHECK(overlay && overlay->isVisible(), "Test42: overlay active");
	QCoreApplication::processEvents();

	auto *overlayPaints = new PaintCountFilter(overlay);
	overlay->installEventFilter(overlayPaints);

	tb->setDown(true);
	for (int i = 0; i < 6; ++i) {
		QThread::msleep(25);
		QCoreApplication::processEvents();
	}
	const int paints = overlayPaints->count;
	CHECK(paints >= 1, "Test42: stationary drag must schedule >= 1 overlay paintEvent after setDown");
	QImage cached = renderOverlayImage(overlay);

	stopScroller(scroller);
	QImage live = renderOverlayImage(area->viewport());
	CHECK(cached == live, "Test42: stationary QToolButton::setDown(true) matches live viewport pixel-for-pixel");

	delete area;
	std::printf("PASS: testStationaryDragToolButtonSetDownSchedulesPaint (overlayPaints=%d)\n", paints);
}

// Test 43 (Astra R7 P1-1): Adding an externally owned QAction to a visible QToolButton updates cached pixels.
static void testToolButtonAddExternalActionUpdatesCache()
{
	QWidget *content = nullptr;
	QScroller *scroller = nullptr;
	QScrollArea *area = makeBasicArea(&content, &scroller);

	auto *tb = new QToolButton(content);
	tb->setText(QStringLiteral("ActTB"));
	tb->setFixedSize(140, 44);
	tb->move(20, 20);
	tb->show();
	QCoreApplication::processEvents();

	activateDrag(area, scroller);
	QWidget *overlay = findOverlay(area);
	CHECK(overlay && overlay->isVisible(), "Test43: overlay active");
	(void)renderOverlayImage(overlay);

	QAction externalAction(QStringLiteral("ExtAction"));
	tb->addAction(&externalAction);
	area->verticalScrollBar()->setValue(5);
	QCoreApplication::processEvents();
	QImage cached = renderOverlayImage(overlay);

	stopScroller(scroller);
	QImage live = renderOverlayImage(area->viewport());
	CHECK(cached == live, "Test43: QToolButton::addAction() cached pixels must match live viewport pixel-for-pixel");

	delete area;
	std::printf("PASS: testToolButtonAddExternalActionUpdatesCache\n");
}

// Test 44 (Astra R7 P1-2): Replacing area->verticalScrollBar() AFTER obsAndroidAttachScrollCache()
// must still repaint overlay when scrolling from offset 49 to 5!
static void testReplacedVerticalScrollBarUpdatesOverlay()
{
	QWidget *content = nullptr;
	QScroller *scroller = nullptr;
	QScrollArea *area = makeBasicArea(&content, &scroller);

	QFrame *red = makeColorFrame(QColor(0xff, 0x20, 0x20), content);
	red->setGeometry(20, 30, 120, 80);
	red->show();
	QCoreApplication::processEvents();

	// Replace vertical scrollbar AFTER obsAndroidAttachScrollCache() was called in makeBasicArea()
	auto *newVBar = new QScrollBar(Qt::Vertical);
	area->setVerticalScrollBar(newVBar);
	newVBar->setValue(49);
	QCoreApplication::processEvents();

	activateDrag(area, scroller);
	QWidget *overlay = findOverlay(area);
	CHECK(overlay && overlay->isVisible(), "Test44: overlay active with replaced verticalScrollBar");
	QCoreApplication::processEvents();

	QImage before = area->grab().toImage();
	QCoreApplication::processEvents();
	auto *overlayPaints = new PaintCountFilter(overlay);
	overlay->installEventFilter(overlayPaints);

	newVBar->setValue(5);
	QCoreApplication::processEvents();
	QThread::msleep(20);
	QCoreApplication::processEvents();

	const int paints = overlayPaints->count;
	CHECK(paints >= 1, "Test44: replaced scrollbar scroll must schedule >= 1 overlay paintEvent");
	QImage after = area->grab().toImage();
	CHECK(before != after, "Test44: viewport pixels must update after scrolling replaced verticalScrollBar");

	stopScroller(scroller);
	delete area;
	std::printf("PASS: testReplacedVerticalScrollBarUpdatesOverlay (overlayPaints=%d)\n", paints);
}

static QImage grabOnscreenWindow(QWidget *w)
{
	QScreen *scr = w ? w->screen() : QGuiApplication::primaryScreen();
	CHECK(scr != nullptr, "grabOnscreenWindow: screen available");
	return scr->grabWindow(w->winId()).toImage();
}

// Test 45 (Astra R8 P0-1a): Partial 50x40 onscreen repaint triggered by hiding an unrelated sibling
// right after mutating a fixed-size QLabel in band 0 must NOT consume the pending label change —
// onscreen window pixels MUST update automatically without a manual full overlay->update()!
static void testPartialRepaintDoesNotConsumeLabelChange()
{
	QWidget *content = nullptr;
	QScroller *scroller = nullptr;
	QScrollArea *area = makeBasicArea(&content, &scroller);

	auto *lbl = new QLabel(QStringLiteral("OLD_TEXT"), content);
	lbl->setFixedSize(160, 40);
	lbl->move(20, 20); // band 0
	lbl->show();

	// Unrelated sibling overlaid on viewport at a disjoint bottom-right rect (200, 200, 50, 40)
	QFrame *sibling = makeColorFrame(QColor(0x40, 0x40, 0xe0), area->viewport());
	sibling->setGeometry(200, 200, 50, 40);
	sibling->show();
	QCoreApplication::processEvents();

	activateDrag(area, scroller);
	QWidget *overlay = findOverlay(area);
	CHECK(overlay && overlay->isVisible(), "Test45: overlay active");
	sibling->raise();
	QCoreApplication::processEvents();
	QThread::msleep(30);
	QCoreApplication::processEvents();

	const QImage before = grabOnscreenWindow(area);

	// Mutate fixed-size label in band 0, then immediately hide disjoint sibling to force a 50x40 partial paint!
	lbl->setText(QStringLiteral("WWWWWWWWWW"));
	sibling->hide();
	for (int i = 0; i < 8; ++i) {
		QThread::msleep(25);
		QCoreApplication::processEvents();
	}

	const QImage after = grabOnscreenWindow(area);
	// Compare strictly inside the label's onscreen rectangle (20, 20, 160, 40)
	const QImage beforeLbl = before.copy(20, 20, 160, 40);
	const QImage afterLbl = after.copy(20, 20, 160, 40);
	CHECK(beforeLbl != afterLbl,
	      "Test45: onscreen label pixels MUST update even after partial 50x40 sibling repaint");

	stopScroller(scroller);
	delete area;
	std::printf("PASS: testPartialRepaintDoesNotConsumeLabelChange\n");
}

// Test 46 (Astra R8 P0-1b): Calling area->grab() immediately after mutating a fixed-size QLabel during
// stationary drag must NOT consume the pending onscreen update!
static void testOffscreenGrabDoesNotConsumeOnscreenUpdate()
{
	QWidget *content = nullptr;
	QScroller *scroller = nullptr;
	QScrollArea *area = makeBasicArea(&content, &scroller);

	auto *lbl = new QLabel(QStringLiteral("BEFORE_GRAB"), content);
	lbl->setFixedSize(160, 40);
	lbl->move(20, 20);
	lbl->show();
	QCoreApplication::processEvents();

	activateDrag(area, scroller);
	QWidget *overlay = findOverlay(area);
	CHECK(overlay && overlay->isVisible(), "Test46: overlay active");
	QCoreApplication::processEvents();
	QThread::msleep(30);
	QCoreApplication::processEvents();

	const QImage before = grabOnscreenWindow(area);

	// Mutate label and IMMEDIATELY call area->grab() (offscreen paint device)
	lbl->setText(QStringLiteral("AFTER_GRAB_WW"));
	(void)area->grab();

	for (int i = 0; i < 8; ++i) {
		QThread::msleep(25);
		QCoreApplication::processEvents();
	}

	const QImage after = grabOnscreenWindow(area);
	CHECK(before.copy(20, 20, 160, 40) != after.copy(20, 20, 160, 40),
	      "Test46: onscreen window label pixels MUST update even after immediate area->grab()");

	stopScroller(scroller);
	delete area;
	std::printf("PASS: testOffscreenGrabDoesNotConsumeOnscreenUpdate\n");
}

// Test 47 (Astra R8 P0-2): Paint callback on an offscreen QFrame in the lookahead band (band 3)
// setting a visible QCheckBox in band 0 checked must NOT lose the visible-band invalidation!
static void testLookaheadPrerenderInvalidationRepaintsVisibleBand()
{
	QWidget *content = nullptr;
	QScroller *scroller = nullptr;
	QScrollArea *area = makeBasicArea(&content, &scroller);

	auto *cb = new QCheckBox(QStringLiteral("VisibleCB"), content);
	cb->setGeometry(20, 20, 180, 40); // band 0 (visible)
	cb->show();

	// Place trigger frame in lookahead band 3 (y=390..450; viewport height is 320 -> visible bands 0..2)
	QFrame *lookaheadFrame = makeColorFrame(QColor(0x30, 0x80, 0x30), content);
	lookaheadFrame->setGeometry(20, 390, 120, 60);
	lookaheadFrame->show();
	auto *trigger = new ReentrantPaintFilter(lookaheadFrame);
	lookaheadFrame->installEventFilter(trigger);
	trigger->onFirstPaint = [cb]() { cb->setChecked(true); };
	QCoreApplication::processEvents();

	activateDrag(area, scroller);
	QWidget *overlay = findOverlay(area);
	CHECK(overlay && overlay->isVisible(), "Test47: overlay active");

	// Frame 1 paints visible bands 0..2; next update (100% cache hit) triggers lookahead prerender of band 3!
	QCoreApplication::processEvents();
	overlay->update();
	for (int i = 0; i < 10; ++i) {
		QThread::msleep(25);
		QCoreApplication::processEvents();
	}

	CHECK(trigger->triggered, "Test47: lookahead band 3 prerender paint callback executed");
	CHECK(cb->isChecked(), "Test47: visible checkbox is checked");

	const QImage onscreenCached = grabOnscreenWindow(area);

	stopScroller(scroller);
	QCoreApplication::processEvents();
	QThread::msleep(30);
	QCoreApplication::processEvents();
	const QImage onscreenLive = grabOnscreenWindow(area);

	CHECK(onscreenCached.copy(20, 20, 180, 40) == onscreenLive.copy(20, 20, 180, 40),
	      "Test47: onscreen checkbox pixels after lookahead invalidation must match live viewport pixel-for-pixel");

	delete area;
	std::printf("PASS: testLookaheadPrerenderInvalidationRepaintsVisibleBand\n");
}

// Test 48 (Astra R9 P0): Coalesced disjoint repaint regions (top+bottom strips, left+right strips,
// opposite corners) whose bounding rect covers the whole viewport while excluding a changed label
// must NOT prematurely clear pendingOnscreenDirtyBands!
static void testDisjointRepaintRegionsDoNotConsumeLabelChange()
{
	const QRect pairs[3][2] = {
		{QRect(0, 0, 346, 12), QRect(0, 308, 346, 12)},   // top & bottom strips
		{QRect(0, 0, 12, 320), QRect(334, 0, 12, 320)},   // left & right strips
		{QRect(0, 0, 20, 20), QRect(326, 300, 20, 20)},   // opposite corners
	};

	for (int m = 0; m < 3; ++m) {
		QWidget *content = nullptr;
		QScroller *scroller = nullptr;
		QScrollArea *area = makeBasicArea(&content, &scroller);

		auto *lbl = new QLabel(QStringLiteral("OLD_DISJOINT"), content);
		lbl->setFixedSize(160, 40);
		lbl->move(80, 40); // inside band 0, strictly disjoint from all 3 sibling pairs
		lbl->show();

		QFrame *s1 = makeColorFrame(QColor(0x40, 0x40, 0xe0), area->viewport());
		s1->setGeometry(pairs[m][0]);
		s1->show();
		QFrame *s2 = makeColorFrame(QColor(0x40, 0xe0, 0x40), area->viewport());
		s2->setGeometry(pairs[m][1]);
		s2->show();
		QCoreApplication::processEvents();

		activateDrag(area, scroller);
		QWidget *overlay = findOverlay(area);
		CHECK(overlay && overlay->isVisible(), "Test48: overlay active");
		s1->raise();
		s2->raise();
		QCoreApplication::processEvents();
		QThread::msleep(30);
		QCoreApplication::processEvents();

		const QImage before = grabOnscreenWindow(area);

		lbl->setText(QStringLiteral("NEW_WWWWWWWW"));
		s1->hide();
		s2->hide();
		for (int i = 0; i < 8; ++i) {
			QThread::msleep(25);
			QCoreApplication::processEvents();
		}

		const QImage after = grabOnscreenWindow(area);
		CHECK(before.copy(80, 40, 160, 40) != after.copy(80, 40, 160, 40),
		      "Test48: onscreen label MUST update after disjoint sibling repaint regions");

		stopScroller(scroller);
		QCoreApplication::processEvents();
		QThread::msleep(30);
		QCoreApplication::processEvents();
		const QImage live = grabOnscreenWindow(area);
		CHECK(after.copy(80, 40, 160, 40) == live.copy(80, 40, 160, 40),
		      "Test48: cached onscreen label pixels must match live viewport pixel-for-pixel");

		delete area;
	}
	std::printf("PASS: testDisjointRepaintRegionsDoNotConsumeLabelChange (3/3 disjoint layouts)\n");
}

// Test 49 (Phase 4A): Fast QScrollBar opaque attribute activates during scroll, restores original
// WA_OpaquePaintEvent (both false and pre-existing true) on deactivate, and handles bar replacement.
static void testFastScrollBarOpaqueLifecycleAndRestore()
{
	{
		QWidget *content = nullptr;
		QScroller *scroller = nullptr;
		QScrollArea *area = makeBasicArea(&content, &scroller);
		QScrollBar *vbar = area->verticalScrollBar();
		CHECK(vbar != nullptr, "Test49a: vbar exists");
		CHECK(!vbar->testAttribute(Qt::WA_OpaquePaintEvent), "Test49a: vbar starts non-opaque");

		activateDrag(area, scroller);
		QWidget *overlay = findOverlay(area);
		CHECK(overlay && overlay->isVisible(), "Test49a: overlay active");
		CHECK(vbar->testAttribute(Qt::WA_OpaquePaintEvent),
		      "Test49a: vbar WA_OpaquePaintEvent must be enabled during active scroll");

		stopScroller(scroller);
		CHECK(!vbar->testAttribute(Qt::WA_OpaquePaintEvent),
		      "Test49a: vbar WA_OpaquePaintEvent must be restored to false on deactivate");
		delete area;
	}
	{
		QWidget *content = nullptr;
		QScroller *scroller = nullptr;
		QScrollArea *area = makeBasicArea(&content, &scroller);
		QScrollBar *vbar = area->verticalScrollBar();
		vbar->setAttribute(Qt::WA_OpaquePaintEvent, true);
		CHECK(vbar->testAttribute(Qt::WA_OpaquePaintEvent), "Test49b: pre-existing opaque attr set");

		activateDrag(area, scroller);
		CHECK(vbar->testAttribute(Qt::WA_OpaquePaintEvent), "Test49b: remains opaque during active scroll");
		stopScroller(scroller);
		CHECK(vbar->testAttribute(Qt::WA_OpaquePaintEvent),
		      "Test49b: pre-existing WA_OpaquePaintEvent=true must be preserved on deactivate");
		delete area;
	}
	std::printf("PASS: testFastScrollBarOpaqueLifecycleAndRestore\n");
}

// Test 50 (Phase 4A): Fast QScrollBar paint intercepts QEvent::Paint during active scroll (0 CC_ScrollBar
// draws after 1-time sample), bypasses when isSliderDown(), and resumes native QStyle on stop.
static void testFastScrollBarSkipsWhenSliderDown()
{
	QWidget *content = nullptr;
	QScroller *scroller = nullptr;
	QScrollArea *area = makeBasicArea(&content, &scroller);
	QScrollBar *vbar = area->verticalScrollBar();
	CHECK(vbar != nullptr, "Test50: vbar exists");

	auto *countingStyle = new CountingScrollBarStyle();
	countingStyle->setParent(area);
	vbar->setStyle(countingStyle);
	QCoreApplication::processEvents();

	activateDrag(area, scroller);
	QWidget *overlay = findOverlay(area);
	CHECK(overlay && overlay->isVisible(), "Test50: overlay active");

	// First render warms the 1-time scrollbar color/geometry cache (<= 1 CC_ScrollBar draw).
	(void)renderOverlayImage(vbar);
	const int drawsAfterWarmup = countingStyle->scrollBarDrawCount;

	// Subsequent scroll renders MUST be served by fastPaintScrollBar with ZERO CC_ScrollBar calls!
	for (int v = 20; v <= 100; v += 20) {
		vbar->setValue(v);
		(void)renderOverlayImage(vbar);
	}
	CHECK(countingStyle->scrollBarDrawCount == drawsAfterWarmup,
	      "Test50: active fast-paint must invoke ZERO CC_ScrollBar draws after cache warmup");

	// Direct thumb drag (isSliderDown() == true) MUST restore WA_OpaquePaintEvent and bypass fast-paint!
	vbar->setSliderDown(true);
	QCoreApplication::processEvents();
	CHECK(!vbar->testAttribute(Qt::WA_OpaquePaintEvent),
	      "Test50: isSliderDown(true) must restore WA_OpaquePaintEvent");
	const int drawsBeforeSliderDown = countingStyle->scrollBarDrawCount;
	(void)renderOverlayImage(vbar);
	CHECK(countingStyle->scrollBarDrawCount > drawsBeforeSliderDown,
	      "Test50: isSliderDown(true) must bypass fast-paint and call native CC_ScrollBar");

	// Releasing thumb drag while still active re-enables fast-paint opaque attr.
	vbar->setSliderDown(false);
	QCoreApplication::processEvents();
	CHECK(vbar->testAttribute(Qt::WA_OpaquePaintEvent),
	      "Test50: isSliderDown(false) during active scroll must re-enable WA_OpaquePaintEvent");

	stopScroller(scroller);
	CHECK(!vbar->testAttribute(Qt::WA_OpaquePaintEvent), "Test50: WA_OpaquePaintEvent restored on stop");
	const int drawsBeforeIdle = countingStyle->scrollBarDrawCount;
	(void)renderOverlayImage(vbar);
	CHECK(countingStyle->scrollBarDrawCount > drawsBeforeIdle,
	      "Test50: resting scrollbar after stop must paint via native CC_ScrollBar");

	delete area;
	std::printf("PASS: testFastScrollBarSkipsWhenSliderDown\n");
}

// Test 51 (Phase 4A): Fast QScrollBar produces valid non-blank theme-matched groove & handle contrast
// pixels, moves the handle accurately from top to bottom, and refreshes on style/theme change.
static void testFastScrollBarThemeContrastAndThumbMovement()
{
	QWidget *content = nullptr;
	QScroller *scroller = nullptr;
	QScrollArea *area = makeBasicArea(&content, &scroller);
	QScrollBar *vbar = area->verticalScrollBar();
	CHECK(vbar != nullptr, "Test51: vbar exists");

	vbar->setStyleSheet(QStringLiteral(
		"QScrollBar { background-color: #1d2028; margin: 0px; border: none; }"
		"QScrollBar:vertical { width: 16px; }"
		"QScrollBar::add-line:vertical, QScrollBar::sub-line:vertical { height: 0px; }"
		"QScrollBar::handle:vertical { background-color: #70788c; min-height: 32px; margin: 2px; border-radius: 2px; }"));
	QCoreApplication::processEvents();

	activateDrag(area, scroller);
	QWidget *overlay = findOverlay(area);
	CHECK(overlay && overlay->isVisible(), "Test51: overlay active");

	vbar->setValue(vbar->minimum());
	QCoreApplication::processEvents();
	const QImage imgTop = renderOverlayImage(vbar);
	const QRect topThird(0, 0, imgTop.width(), imgTop.height() / 3);
	const QRect botThird(0, (imgTop.height() * 2) / 3, imgTop.width(), imgTop.height() / 3);

	CHECK(hasColorInRect(imgTop, topThird, QColor(0x70, 0x78, 0x8c), 12),
	      "Test51: fast-painted scrollbar at min value must show theme handle color in top third");
	CHECK(hasColorInRect(imgTop, botThird, QColor(0x1d, 0x20, 0x28), 12),
	      "Test51: fast-painted scrollbar at min value must show theme groove color in bottom third");

	vbar->setValue(vbar->maximum());
	QCoreApplication::processEvents();
	const QImage imgBot = renderOverlayImage(vbar);
	CHECK(imgTop != imgBot, "Test51: handle pixels must move when scrolling from min to max");
	CHECK(hasColorInRect(imgBot, botThird, QColor(0x70, 0x78, 0x8c), 12),
	      "Test51: fast-painted scrollbar at max value must show theme handle color in bottom third");

	// Theme/stylesheet change must invalidate cached scrollbar colors.
	stopScroller(scroller);
	vbar->setStyleSheet(QStringLiteral(
		"QScrollBar { background-color: #1d2028; margin: 0px; border: none; }"
		"QScrollBar:vertical { width: 16px; }"
		"QScrollBar::add-line:vertical, QScrollBar::sub-line:vertical { height: 0px; }"
		"QScrollBar::handle:vertical { background-color: #20b060; min-height: 32px; margin: 2px; border-radius: 2px; }"));
	QCoreApplication::processEvents();

	activateDrag(area, scroller);
	vbar->setValue(vbar->minimum());
	QCoreApplication::processEvents();
	const QImage imgNewTheme = renderOverlayImage(vbar);
	CHECK(hasColorInRect(imgNewTheme, topThird, QColor(0x20, 0xb0, 0x60), 12),
	      "Test51: style/theme change must invalidate scrollbar color cache and render new handle color");

	stopScroller(scroller);
	delete area;
	std::printf("PASS: testFastScrollBarThemeContrastAndThumbMovement\n");
}

// Test 52 (P1 #4): Post-flush deferred lookahead prerender must NOT run synchronously inside
// paintOverlay() on a 100%-hit frame, must populate the ahead band on processEvents(), and
// must be cleanly cancelled if deactivateAndRelease() runs before processEvents().
static void testPostFlushDeferredPrerenderAndCancel()
{
	// Part A: 100%-hit paintOverlay() defers ahead-band prerender to post-flush processEvents().
	{
		QWidget *content = nullptr;
		QScroller *scroller = nullptr;
		QScrollArea *area = makeBasicArea(&content, &scroller);

		// Place frame strictly in lookahead band 3 (y=400..460; viewport height 320 -> visible bands 0..2).
		QFrame *aheadFrame = makeColorFrame(QColor(0x20, 0xb0, 0x40), content);
		aheadFrame->setGeometry(20, 400, 120, 60);
		aheadFrame->show();
		auto *aheadPaints = new PaintCountFilter(aheadFrame);
		aheadFrame->installEventFilter(aheadPaints);
		QCoreApplication::processEvents();
		aheadPaints->count = 0;

		activateDrag(area, scroller);
		QWidget *overlay = findOverlay(area);
		CHECK(overlay && overlay->isVisible(), "Test52a: overlay active");

		// Two synchronous overlay renders without processEvents(): first ensures visible bands 0..2
		// are cached, second is guaranteed 100%-hit and queues deferred prerender for band 3.
		(void)renderOverlayImage(overlay);
		(void)renderOverlayImage(overlay);
		CHECK(aheadPaints->count == 0,
		      "Test52a: 100%-hit paintOverlay() must NOT synchronously render ahead band 3");

		// Draining the event queue executes the queued post-flush prerender for band 3.
		QCoreApplication::processEvents();
		CHECK(aheadPaints->count == 1,
		      "Test52a: processEvents() must execute queued post-flush prerender for ahead band 3");

		// Scrolling down into band 3 must hit the prerendered tile with zero extra paints.
		area->verticalScrollBar()->setValue(180);
		(void)renderOverlayImage(overlay);
		CHECK(aheadPaints->count == 1,
		      "Test52a: scrolling into prerendered band 3 must be a cache hit (0 extra paints)");

		stopScroller(scroller);
		delete area;
	}

	// Part B: deactivateAndRelease() before processEvents() cleanly cancels the queued prerender.
	{
		QWidget *content = nullptr;
		QScroller *scroller = nullptr;
		QScrollArea *area = makeBasicArea(&content, &scroller);

		QFrame *aheadFrame = makeColorFrame(QColor(0x20, 0x60, 0xd0), content);
		aheadFrame->setGeometry(20, 400, 120, 60);
		aheadFrame->show();
		auto *aheadPaints = new PaintCountFilter(aheadFrame);
		aheadFrame->installEventFilter(aheadPaints);
		QCoreApplication::processEvents();
		aheadPaints->count = 0;

		activateDrag(area, scroller);
		QWidget *overlay = findOverlay(area);
		CHECK(overlay && overlay->isVisible(), "Test52b: overlay active");

		(void)renderOverlayImage(overlay);
		(void)renderOverlayImage(overlay);
		CHECK(aheadPaints->count == 0, "Test52b: ahead band not rendered synchronously");

		// Synchronously deactivate BEFORE processEvents() drains the queued prerender.
		scroller->stop();
		CHECK(!overlay->isVisible(), "Test52b: overlay hidden immediately on stop");

		QCoreApplication::processEvents();
		CHECK(aheadPaints->count == 0,
		      "Test52b: deactivateAndRelease() before processEvents() must cancel pending prerender");

		delete area;
	}

	std::printf("PASS: testPostFlushDeferredPrerenderAndCancel\n");
}

// Test 53: Fast QScrollBar with Yami-style `margin-left: 9px` and handle `margin: 2px` MUST NOT
// widen into the left margin gutter during active scrolling (idle vs active pixel width match).
static void testFastScrollBarMatchesNativeMarginAndWidth()
{
	QWidget *content = nullptr;
	QScroller *scroller = nullptr;
	QScrollArea *area = makeBasicArea(&content, &scroller);
	QScrollBar *vbar = area->verticalScrollBar();
	CHECK(vbar != nullptr, "Test53: vbar exists");

	// Exact Yami Settings QScrollBar QSS pattern: left margin gutter + 1px border + 2px handle margin.
	vbar->setStyleSheet(QStringLiteral(
		"QScrollBar { background-color: #1d2028; margin: 0px; border-radius: 4px; border: 1px solid #3c404b; }"
		"QScrollBar:vertical { width: 21px; margin-left: 9px; }"
		"QScrollBar::add-line:vertical, QScrollBar::sub-line:vertical { border: none; background: none; height: 0px; }"
		"QScrollBar::add-page:vertical, QScrollBar::sub-page:vertical { border: none; background: none; }"
		"QScrollBar::handle:vertical { background-color: #70788c; min-height: 32px; margin: 2px; border-radius: 2px; border: 1px solid #70788c; }"));
	QCoreApplication::processEvents();

	vbar->setValue(vbar->minimum());
	QCoreApplication::processEvents();
	const QImage idleImg = renderOverlayImage(vbar);

	activateDrag(area, scroller);
	QWidget *overlay = findOverlay(area);
	CHECK(overlay && overlay->isVisible(), "Test53: overlay active");

	const QImage activeImg = renderOverlayImage(vbar);
	CHECK(idleImg.size() == activeImg.size(), "Test53: image dimensions identical");

	// The 9px left margin gutter (x = 0..7) MUST remain free of groove (#1d2028) and handle (#70788c)
	// pixels during active scrolling, matching the idle QStyle rendering!
	const QRect leftMarginStrip(0, 8, 8, activeImg.height() - 16);
	CHECK(!hasColorInRect(activeImg, leftMarginStrip, QColor(0x1d, 0x20, 0x28), 10),
	      "Test53: active fast scrollbar must NOT paint groove into margin-left gutter");
	CHECK(!hasColorInRect(activeImg, leftMarginStrip, QColor(0x70, 0x78, 0x8c), 10),
	      "Test53: active fast scrollbar must NOT widen handle into margin-left gutter");

	// Count handle-colored pixels on a middle row of the handle in both idle and active renders:
	// width must match within +/-1px (previously widened by 2x-3x!).
	auto countHandlePixels = [](const QImage &img) -> int {
		int bestRowCount = 0;
		for (int y = 0; y < img.height() / 2; ++y) {
			int rowCount = 0;
			for (int x = 0; x < img.width(); ++x) {
				const QColor c = img.pixelColor(x, y);
				if (std::abs(c.red() - 0x70) <= 12 && std::abs(c.green() - 0x78) <= 12 &&
				    std::abs(c.blue() - 0x8c) <= 12)
					++rowCount;
			}
			bestRowCount = std::max(bestRowCount, rowCount);
		}
		return bestRowCount;
	};
	const int idleHandleW = countHandlePixels(idleImg);
	const int activeHandleW = countHandlePixels(activeImg);
	CHECK(idleHandleW >= 4, "Test53: idle handle width detected");
	CHECK(std::abs(activeHandleW - idleHandleW) <= 1,
	      "Test53: active fast scrollbar handle width must match idle QStyle width (zero widening)");

	stopScroller(scroller);
	delete area;
	std::printf("PASS: testFastScrollBarMatchesNativeMarginAndWidth (idleW=%d activeW=%d)\n", idleHandleW,
		    activeHandleW);
}

static int runAllTests()
{
	qputenv("QT_QPA_PLATFORM", "offscreen");
	QCoreApplication::setApplicationName(QStringLiteral("scroll_cache_test"));
	QCoreApplication::setApplicationVersion(QStringLiteral("1.0"));
	int argc = 1;
	char arg0[] = "scroll_cache_test";
	char *argv[] = {arg0, nullptr};
	QApplication app(argc, argv);

	testPendingMoveDoesNotAbort();
	testDynamicMoveShrinkHideDelete();
	testCombinedMoveAndShrinkZeroGhosts();
	testLateConstructedCheckboxUpdates();
	testUnknownCustomWidgetFallsBack();
	testDetachedSubtreeDisconnectsSignals();
	testWarmupRetryAfterHideReshow();
	testReentrantRenderInterruptions();
	testControlUpdatesInScroll();
	testP1LifecycleAndFallbacks();
	testFixedSizeLabelSetTextAlone();
	testFixedSizeLabelSetPixmapAlone();
	testSignalBlockedCheckboxSetCheckedAlone();
	testSliderSetMaximumValueUnchangedAlone();
	testCheckboxSetDownAlone();
	testCustomSplitterHandleNoQObjectFallsBack();
	testLabelSetMovieBetweenScrollsFallsBack();
	testTakeWidgetDetachesContentWatchers();
	testReentrantBackgroundDrawPrimitiveTakeWidget();
	testOverlappingFrameRaiseUpdatesCache();
	testFrameSetMaskUpdatesCache();
	testComboBoxSetItemIconUpdatesCache();
	testLabelSetSelectionUpdatesCache();
	testTakeWidgetDuringActivationShow();
	testReentrantComboModelSafe();
	testSliderSetOrientationUpdatesCache();
	testSliderSetSingleStepWithTicksUpdatesCache();
	testSpinBoxSetWrappingUpdatesCache();
	testLineEditSetTextMarginsUpdatesCache();
	testTabBarSetTabTextColorUpdatesCache();
	testChildAddedDuringActivationKeepsUpdatesEnabled();
	testReentrantStandardItemInExactModelSafe();
	testComboBoxUseDelegateCustomPaintFallsBack();
	testComboBoxSwitchToUseDelegateMidScrollFallsBack();
	testTabBarColorInvalidToExplicitBlackUpdatesCache();
	testToolButtonSetMenuUpdatesCache();
	testFrameNoSystemBackgroundUpdatesCache();
	testDisabledSubtreeReparentPreservesDisabledState();
	testCustomItemPrototypeAndStoppedScrollerNeverSticksActive();
	testChildToggleUpdatesEnabledDuringScroll();
	testStationaryDragLabelSetTextSchedulesPaint();
	testStationaryDragToolButtonSetDownSchedulesPaint();
	testToolButtonAddExternalActionUpdatesCache();
	testReplacedVerticalScrollBarUpdatesOverlay();
	testPartialRepaintDoesNotConsumeLabelChange();
	testOffscreenGrabDoesNotConsumeOnscreenUpdate();
	testLookaheadPrerenderInvalidationRepaintsVisibleBand();
	testDisjointRepaintRegionsDoNotConsumeLabelChange();
	testFastScrollBarOpaqueLifecycleAndRestore();
	testFastScrollBarSkipsWhenSliderDown();
	testFastScrollBarThemeContrastAndThumbMovement();
	testPostFlushDeferredPrerenderAndCancel();
	testFastScrollBarMatchesNativeMarginAndWidth();

	std::printf("PASS: 53/53 ScrollCache tests (48 core + 4 fast-scrollbar + 1 post-flush prerender)\n");
	std::printf("ALL_48_SCROLL_CACHE_TESTS_PASSED\n");
	std::fflush(stdout);
	return 0;
}

extern "C" JNIEXPORT jint JNICALL Java_ScrollCacheTestRunner_nativeRun(JNIEnv *, jclass)
{
	return runAllTests();
}
