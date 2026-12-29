/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "OBSAndroidScrollCache.hpp"

#ifdef __ANDROID__

#include <QAbstractButton>
#include <QAbstractScrollArea>
#include <QAbstractSlider>
#include <QAbstractSpinBox>
#include <QAction>
#include <QApplication>
#include <QBackingStore>
#include <QCheckBox>
#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDoubleSpinBox>
#include <QEvent>
#include <QFrame>
#include <QGroupBox>
#include <QGuiApplication>
#include <QHash>
#include <QImage>
#include <QInputMethod>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMetaObject>
#include <QMoveEvent>
#include <QObject>
#include <QPaintEvent>
#include <QPainter>
#include <QPicture>
#include <QPixmap>
#include <QPlainTextEdit>
#include <QPointer>
#include <QPushButton>
#include <QRadioButton>
#include <QResizeEvent>
#include <QScreen>
#include <QScrollArea>
#include <QScrollBar>
#include <QScroller>
#include <QSet>
#include <QSlider>
#include <QSpinBox>
#include <QSplitter>
#include <QSplitterHandle>
#include <QStackedWidget>
#include <QStandardItemModel>
#include <QStyle>
#include <QStyleOption>
#include <QStyleOptionSlider>
#include <QTabBar>
#include <QTabWidget>
#include <QTextEdit>
#include <QTimer>
#include <QToolButton>
#include <QTransform>
#include <QVector>
#include <QWidget>

#include <android/log.h>
#include <sys/system_properties.h>
#include <time.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <typeinfo>

namespace {

// 128 dip yields exact integer physical heights across all standard Android DPRs
// (1.0, 1.25, 1.5, 1.75, 2.0, 2.25, 2.5, 2.625, 2.75, 3.0, 3.5, 4.0) while halving
// per-fling renderSingleBand() tree-walk frequency vs 64 dip; cold-start visible bands
// are coalesced into one renderBandStrip() call to eliminate multi-band startup spikes.
constexpr int kTileHeightDip = 128;
constexpr int kPrerenderMarginBands = 1; // 128 dip lookahead above & below
constexpr int kMaxPooledTileBuffers = 3;
constexpr qint64 kDiagPropRefreshNs = 1000000000LL;
constexpr qint64 kInitialBandEmaUs = 2600;
constexpr qint64 kMinBandEmaSampleUs = 400;
constexpr qint64 kMaxBandEmaSampleUs = 6000;
constexpr int kWarmupDelayMs = 150;
constexpr int kStationaryCheckIntervalMs = 32;
constexpr char kScrollCacheProp[] = "_obsAndroidScrollCacheAttached";
constexpr char kScrollWarmupPendingProp[] = "_obsAndroidScrollWarmupPending";
constexpr char kScrollWarmupDoneProp[] = "_obsAndroidScrollWarmupDone";

qint64 monotonicNs()
{
	struct timespec ts = {};
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return static_cast<qint64>(ts.tv_sec) * 1000000000LL + static_cast<qint64>(ts.tv_nsec);
}

bool scrollCacheDiagEnabled()
{
	static std::atomic<qint64> nextCheckNs{0};
	static std::atomic<bool> cached{false};
	const qint64 now = monotonicNs();
	if (now < nextCheckNs.load(std::memory_order_relaxed))
		return cached.load(std::memory_order_relaxed);
	nextCheckNs.store(now + kDiagPropRefreshNs, std::memory_order_relaxed);
	char val[PROP_VALUE_MAX] = {0};
	const bool enabled = __system_property_get("debug.obs.display_stats", val) > 0 && val[0] == '1' &&
			     val[1] == '\0';
	cached.store(enabled, std::memory_order_relaxed);
	return enabled;
}

inline quint64 fnv1aMix(quint64 h, quint64 v)
{
	h ^= v;
	h *= 1099511628211ULL;
	return h;
}

inline quint64 doubleBits(double v)
{
	quint64 bits = 0;
	static_assert(sizeof(bits) == sizeof(v));
	std::memcpy(&bits, &v, sizeof(bits));
	return bits;
}

inline quint64 splitMix64(quint64 x)
{
	x += 0x9e3779b97f4a7c15ULL;
	x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
	x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
	return x ^ (x >> 31);
}

inline quint64 fnv1aColor(quint64 h, const QColor &c)
{
	h = fnv1aMix(h, c.isValid() ? 1ULL : 0ULL);
	if (c.isValid())
		h = fnv1aMix(h, static_cast<quint64>(c.rgba()));
	return h;
}

inline quint64 fnv1aString(quint64 h, const QString &s)
{
	h = fnv1aMix(h, static_cast<quint64>(s.size()));
	const QChar *data = s.constData();
	const qsizetype n = s.size();
	for (qsizetype i = 0; i < n; ++i)
		h = fnv1aMix(h, static_cast<quint64>(data[i].unicode()));
	return h;
}

bool isKnownObservableStaticWidget(const QWidget *w)
{
	if (!w)
		return false;

	// Strict exact C++ RTTI (typeid(*w)) checks ONLY — never rely on metaObject()->className(),
	// so no custom subclass (even without Q_OBJECT) can bypass the allowlist.
	const std::type_info &ti = typeid(*w);
	if (ti == typeid(QWidget) || ti == typeid(QFrame) || ti == typeid(QGroupBox) ||
	    ti == typeid(QStackedWidget) || ti == typeid(QSplitter) || ti == typeid(QSplitterHandle) ||
	    ti == typeid(QTabWidget) || ti == typeid(QTabBar) || ti == typeid(QDialogButtonBox) ||
	    ti == typeid(QLabel) || ti == typeid(QCheckBox) || ti == typeid(QRadioButton) ||
	    ti == typeid(QPushButton) || ti == typeid(QToolButton) || ti == typeid(QComboBox) ||
	    ti == typeid(QSpinBox) || ti == typeid(QDoubleSpinBox) || ti == typeid(QSlider) ||
	    ti == typeid(QLineEdit)) {
		return true;
	}

	// Exact Itanium C++ ABI typeid(*w).name() for known OBS static form control wrappers.
	// Any subclass of these wrappers produces a distinct mangled RTTI name and is rejected.
	const char *rttiName = ti.name();
	if (!rttiName)
		return false;
	return std::strcmp(rttiName, "N3OBS7SpinBoxE") == 0 ||
	       std::strcmp(rttiName, "N3OBS13DoubleSpinBoxE") == 0 ||
	       std::strcmp(rttiName, "N3OBS18AutoSelectLineEditE") == 0 ||
	       std::strcmp(rttiName, "14AbsoluteSlider") == 0 ||
	       std::strcmp(rttiName, "18SliderIgnoreScroll") == 0 ||
	       std::strcmp(rttiName, "12DoubleSlider") == 0 ||
	       std::strcmp(rttiName, "19SpinBoxIgnoreScroll") == 0 ||
	       std::strcmp(rttiName, "20ComboBoxIgnoreScroll") == 0 ||
	       std::strcmp(rttiName, "13UrlPushButton") == 0 ||
	       std::strcmp(rttiName, "9IconLabel") == 0 ||
	       std::strcmp(rttiName, "14ClickableLabel") == 0 ||
	       std::strcmp(rttiName, "14OBSSourceLabel") == 0 ||
	       std::strcmp(rttiName, "14OBSHotkeyLabel") == 0 ||
	       std::strcmp(rttiName, "13OBSHotkeyEdit") == 0 ||
	       std::strcmp(rttiName, "15OBSHotkeyWidget") == 0;
}

bool isUnsupportedDynamicWidget(const QWidget *w)
{
	if (!w)
		return false;
	if (w->testAttribute(Qt::WA_PaintOnScreen) || w->testAttribute(Qt::WA_NativeWindow) ||
	    w->testAttribute(Qt::WA_NoSystemBackground) || w->testAttribute(Qt::WA_OpaquePaintEvent))
		return true;
	if (w->graphicsEffect() != nullptr)
		return true;
	if (auto *lbl = qobject_cast<const QLabel *>(w); lbl && (lbl->movie() != nullptr || !lbl->picture().isNull()))
		return true;
	// Custom QAbstractItemModel subclasses, custom item prototypes, custom QStandardItem subclasses,
	// tree-rooted models, or delegate-painted QComboBox labels (UseDelegate) can return dynamic data,
	// draw custom visuals, or run re-entrant callbacks during queries; conservatively fall back.
	if (auto *combo = qobject_cast<const QComboBox *>(w)) {
		if (combo->labelDrawingMode() != QComboBox::LabelDrawingMode::UseStyle)
			return true;
		const QAbstractItemModel *m = combo->model();
		if (m) {
			if (typeid(*m) != typeid(QStandardItemModel))
				return true;
			const auto *sm = static_cast<const QStandardItemModel *>(m);
			if (sm->itemPrototype() != nullptr)
				return true;
			if (combo->rootModelIndex().isValid())
				return true;
			const int curIdx = combo->currentIndex();
			if (curIdx >= 0 && curIdx < sm->rowCount()) {
				// Use pure read-only sm->item() (never itemFromIndex() which can clone).
				if (const QStandardItem *item = sm->item(curIdx, combo->modelColumn());
				    item && typeid(*item) != typeid(QStandardItem))
					return true;
			}
		}
	}
	// Nested QAbstractScrollArea covers nested QScrollArea, QAbstractItemView (list/tree/table),
	// QPlainTextEdit, QTextEdit, and QGraphicsView whose internal viewport updates are not
	// reliably observable from the outer QScrollArea.
	if (qobject_cast<const QAbstractScrollArea *>(w))
		return true;
	if (w->inherits("OBSQTDisplay") || w->inherits("VolumeMeter") || w->inherits("QOpenGLWidget") ||
	    w->inherits("QVideoWidget") || w->inherits("QQuickWidget") || w->inherits("QProgressBar") ||
	    w->inherits("OBSPropertiesView")) {
		return true;
	}
	return !isKnownObservableStaticWidget(w);
}

bool hasUnsupportedDynamicDescendant(const QWidget *root, const char **rejectClassOut = nullptr)
{
	if (!root)
		return true;
	if (isUnsupportedDynamicWidget(root)) {
		if (rejectClassOut)
			*rejectClassOut = typeid(*root).name();
		return true;
	}
	const auto children = root->findChildren<QWidget *>();
	for (const QWidget *w : children) {
		if (!w || w->isWindow())
			continue;
		if (!w->isVisibleTo(root))
			continue;
		if (isUnsupportedDynamicWidget(w)) {
			if (rejectClassOut)
				*rejectClassOut = typeid(*w).name();
			return true;
		}
	}
	return false;
}

bool isFocusInside(const QWidget *root)
{
	const QWidget *focused = QApplication::focusWidget();
	if (!focused || !root)
		return false;
	// Bail out if focus is on an actively editable/animated input control (blinking caret).
	if (focused->testAttribute(Qt::WA_InputMethodEnabled) && (focused == root || root->isAncestorOf(focused)))
		return true;
	return false;
}

// Hashes all visual state of a known-observable standard widget so in-place mutations that do
// not emit signals or layout requests (fixed-size QLabel::setText/setPixmap, QSignalBlocker +
// setChecked, QSlider::setMaximum, QCheckBox::setDown, palette/enabled/geometry changes, etc.)
// are always caught before blitting a cached tile.
bool hashWidgetVisualState(const QWidget *w, const QRect &rectInContent, quint64 &h)
{
	if (!w)
		return true;
	if (isUnsupportedDynamicWidget(w))
		return false;

	h = fnv1aMix(h, reinterpret_cast<quint64>(w));
	h = fnv1aMix(h, reinterpret_cast<quint64>(w->style()));
	const quint64 paintAttrFlags =
		(w->isEnabled() ? 1ULL : 0ULL) | (w->autoFillBackground() ? (1ULL << 1) : 0ULL) |
		(w->hasFocus() ? (1ULL << 2) : 0ULL) | (w->underMouse() ? (1ULL << 3) : 0ULL) |
		(w->testAttribute(Qt::WA_NoSystemBackground) ? (1ULL << 4) : 0ULL) |
		(w->testAttribute(Qt::WA_OpaquePaintEvent) ? (1ULL << 5) : 0ULL) |
		(w->testAttribute(Qt::WA_StyledBackground) ? (1ULL << 6) : 0ULL) |
		(w->testAttribute(Qt::WA_TranslucentBackground) ? (1ULL << 7) : 0ULL) |
		(w->testAttribute(Qt::WA_SetPalette) ? (1ULL << 8) : 0ULL) |
		(w->testAttribute(Qt::WA_SetFont) ? (1ULL << 9) : 0ULL) |
		(w->testAttribute(Qt::WA_SetStyle) ? (1ULL << 10) : 0ULL) |
		(static_cast<quint64>(w->layoutDirection()) << 12) |
		(static_cast<quint64>(w->backgroundRole()) << 16) |
		(static_cast<quint64>(w->foregroundRole()) << 24);
	h = fnv1aMix(h, paintAttrFlags);
	h = fnv1aMix(h, static_cast<quint64>(rectInContent.x()) ^ (static_cast<quint64>(rectInContent.y()) << 32));
	h = fnv1aMix(h, static_cast<quint64>(rectInContent.width()) ^
				(static_cast<quint64>(rectInContent.height()) << 32));
	// Include exact stacking index within parent so QWidget::raise()/lower()/stackUnder()
	// always invalidates affected bands even under order-independent band accumulation.
	int zIndex = 0;
	if (const QWidget *parent = w->parentWidget())
		zIndex = static_cast<int>(parent->children().indexOf(const_cast<QWidget *>(w)));
	h = fnv1aMix(h, static_cast<quint64>(static_cast<quint32>(zIndex)));

	const QMargins cm = w->contentsMargins();
	h = fnv1aMix(h, static_cast<quint64>(static_cast<quint16>(cm.left())) |
				(static_cast<quint64>(static_cast<quint16>(cm.top())) << 16) |
				(static_cast<quint64>(static_cast<quint16>(cm.right())) << 32) |
				(static_cast<quint64>(static_cast<quint16>(cm.bottom())) << 48));

	const QRegion mask = w->mask();
	if (!mask.isEmpty()) {
		if (mask.rectCount() > 32)
			return false;
		h = fnv1aMix(h, static_cast<quint64>(mask.rectCount()) | (1ULL << 63));
		for (const QRect &mr : mask) {
			h = fnv1aMix(h, static_cast<quint64>(static_cast<quint32>(mr.x())) ^
						(static_cast<quint64>(static_cast<quint32>(mr.y())) << 32));
			h = fnv1aMix(h, static_cast<quint64>(static_cast<quint32>(mr.width())) ^
						(static_cast<quint64>(static_cast<quint32>(mr.height())) << 32));
		}
	}

	h = fnv1aMix(h, static_cast<quint64>(w->palette().cacheKey()));
	h = fnv1aMix(h, static_cast<quint64>(qHash(w->font())));
	h = fnv1aString(h, w->styleSheet());

	if (auto *lbl = qobject_cast<const QLabel *>(w)) {
		h = fnv1aString(h, lbl->text());
		const QPixmap pm = lbl->pixmap();
		h = fnv1aMix(h, static_cast<quint64>(pm.cacheKey()));
		h = fnv1aMix(h, static_cast<quint64>(pm.width()) ^ (static_cast<quint64>(pm.height()) << 32));
		h = fnv1aMix(h, static_cast<quint64>(lbl->alignment()));
		h = fnv1aMix(h, static_cast<quint64>(lbl->indent()) ^ (static_cast<quint64>(lbl->margin()) << 32));
		h = fnv1aMix(h, static_cast<quint64>(lbl->wordWrap() ? 1 : 0) |
					(static_cast<quint64>(lbl->hasScaledContents() ? 2 : 0)) |
					(static_cast<quint64>(lbl->hasSelectedText() ? 4 : 0)) |
					(static_cast<quint64>(lbl->buddy() != nullptr ? 8 : 0)) |
					(static_cast<quint64>(lbl->textFormat()) << 4) |
					(static_cast<quint64>(lbl->textInteractionFlags()) << 12));
		if (lbl->hasSelectedText()) {
			h = fnv1aMix(h, static_cast<quint64>(static_cast<quint32>(lbl->selectionStart())) ^
						(static_cast<quint64>(static_cast<quint32>(lbl->selectedText().size()))
						 << 32));
		}
	}
	if (auto *btn = qobject_cast<const QAbstractButton *>(w)) {
		const quint64 flags = (btn->isCheckable() ? 1ULL : 0ULL) | (btn->isChecked() ? 2ULL : 0ULL) |
				      (btn->isDown() ? 4ULL : 0ULL) | (btn->autoExclusive() ? 8ULL : 0ULL);
		h = fnv1aMix(h, flags);
		h = fnv1aString(h, btn->text());
		h = fnv1aMix(h, static_cast<quint64>(btn->icon().cacheKey()));
		const QSize isz = btn->iconSize();
		h = fnv1aMix(h, static_cast<quint64>(isz.width()) ^ (static_cast<quint64>(isz.height()) << 32));
	}
	if (auto *cb = qobject_cast<const QCheckBox *>(w)) {
		h = fnv1aMix(h, static_cast<quint64>(cb->checkState()) |
					(static_cast<quint64>(cb->isTristate() ? 1 : 0) << 8));
	}
	if (auto *pb = qobject_cast<const QPushButton *>(w)) {
		const quint64 flags = (pb->isDefault() ? 1ULL : 0ULL) | (pb->isFlat() ? 2ULL : 0ULL) |
				      (pb->autoDefault() ? 4ULL : 0ULL) | (pb->menu() != nullptr ? 8ULL : 0ULL);
		h = fnv1aMix(h, flags);
	}
	if (auto *tb = qobject_cast<const QToolButton *>(w)) {
		const auto acts = tb->actions();
		if (acts.size() > 32)
			return false;
		h = fnv1aMix(h, static_cast<quint64>(tb->toolButtonStyle()) |
					(static_cast<quint64>(tb->arrowType()) << 4) |
					(static_cast<quint64>(tb->popupMode()) << 8) |
					(static_cast<quint64>(tb->autoRaise() ? 1 : 0) << 12) |
					(static_cast<quint64>(tb->menu() != nullptr ? 1 : 0) << 13) |
					(static_cast<quint64>(tb->defaultAction() != nullptr ? 1 : 0) << 14));
		auto hashAction = [&h](const QAction *a) {
			if (!a)
				return;
			h = fnv1aMix(h, (a->isVisible() ? 1ULL : 0ULL) | (a->isEnabled() ? 2ULL : 0ULL) |
						(a->isCheckable() ? 4ULL : 0ULL) | (a->isChecked() ? 8ULL : 0ULL) |
						(a->menu() != nullptr ? 16ULL : 0ULL) |
						(a->isSeparator() ? 32ULL : 0ULL));
			h = fnv1aString(h, a->text());
			h = fnv1aMix(h, static_cast<quint64>(a->icon().cacheKey()));
		};
		hashAction(tb->defaultAction());
		h = fnv1aMix(h, static_cast<quint64>(acts.size()));
		for (const QAction *a : acts)
			hashAction(a);
	}
	if (auto *sl = qobject_cast<const QAbstractSlider *>(w)) {
		h = fnv1aMix(h, static_cast<quint64>(static_cast<quint32>(sl->value())));
		h = fnv1aMix(h, static_cast<quint64>(static_cast<quint32>(sl->sliderPosition())));
		h = fnv1aMix(h, static_cast<quint64>(static_cast<quint32>(sl->minimum())));
		h = fnv1aMix(h, static_cast<quint64>(static_cast<quint32>(sl->maximum())));
		h = fnv1aMix(h, static_cast<quint64>(static_cast<quint32>(sl->singleStep())) ^
					(static_cast<quint64>(static_cast<quint32>(sl->pageStep())) << 32));
		h = fnv1aMix(h, static_cast<quint64>(sl->orientation()) |
					(static_cast<quint64>(sl->invertedAppearance() ? 1 : 0) << 4) |
					(static_cast<quint64>(sl->invertedControls() ? 1 : 0) << 5) |
					(static_cast<quint64>(sl->isSliderDown() ? 1 : 0) << 6));
	}
	if (auto *slider = qobject_cast<const QSlider *>(w)) {
		h = fnv1aMix(h, static_cast<quint64>(slider->tickPosition()) ^
					(static_cast<quint64>(static_cast<quint32>(slider->tickInterval())) << 8));
	}
	if (auto *asb = qobject_cast<const QAbstractSpinBox *>(w)) {
		h = fnv1aMix(h, static_cast<quint64>(asb->isReadOnly() ? 1 : 0) |
					(static_cast<quint64>(asb->hasFrame() ? 2 : 0)) |
					(static_cast<quint64>(asb->wrapping() ? 4 : 0)) |
					(static_cast<quint64>(asb->buttonSymbols()) << 4) |
					(static_cast<quint64>(asb->alignment()) << 8));
		h = fnv1aString(h, asb->specialValueText());
		h = fnv1aString(h, asb->text());
	}
	if (auto *sb = qobject_cast<const QSpinBox *>(w)) {
		h = fnv1aMix(h, static_cast<quint64>(static_cast<quint32>(sb->value())));
		h = fnv1aMix(h, static_cast<quint64>(static_cast<quint32>(sb->minimum())));
		h = fnv1aMix(h, static_cast<quint64>(static_cast<quint32>(sb->maximum())));
		h = fnv1aMix(h, static_cast<quint64>(static_cast<quint32>(sb->singleStep())) ^
					(static_cast<quint64>(static_cast<quint32>(sb->displayIntegerBase())) << 32));
		h = fnv1aString(h, sb->prefix());
		h = fnv1aString(h, sb->suffix());
	}
	if (auto *dsb = qobject_cast<const QDoubleSpinBox *>(w)) {
		h = fnv1aMix(h, doubleBits(dsb->value()));
		h = fnv1aMix(h, doubleBits(dsb->minimum()));
		h = fnv1aMix(h, doubleBits(dsb->maximum()));
		h = fnv1aMix(h, doubleBits(dsb->singleStep()));
		h = fnv1aMix(h, static_cast<quint64>(dsb->decimals()));
		h = fnv1aString(h, dsb->prefix());
		h = fnv1aString(h, dsb->suffix());
	}
	if (auto *combo = qobject_cast<const QComboBox *>(w)) {
		QPointer<const QComboBox> safeCombo(combo);
		const int curIdx = combo->currentIndex();
		h = fnv1aMix(h, static_cast<quint64>(static_cast<quint32>(curIdx)));
		h = fnv1aMix(h, static_cast<quint64>(static_cast<quint32>(combo->count())));
		h = fnv1aMix(h, static_cast<quint64>(combo->isEditable() ? 1 : 0) |
					(static_cast<quint64>(combo->hasFrame() ? 2 : 0)) |
					(static_cast<quint64>(combo->sizeAdjustPolicy()) << 4));
		h = fnv1aString(h, combo->currentText());
		if (!safeCombo)
			return false;
		h = fnv1aString(h, combo->placeholderText());
		const QSize isz = combo->iconSize();
		h = fnv1aMix(h, static_cast<quint64>(isz.width()) ^ (static_cast<quint64>(isz.height()) << 32));
		if (curIdx >= 0 && curIdx < combo->count()) {
			const QIcon ico = combo->itemIcon(curIdx);
			if (!safeCombo)
				return false;
			h = fnv1aMix(h, static_cast<quint64>(ico.cacheKey()));
			const QVariant fg = combo->itemData(curIdx, Qt::ForegroundRole);
			if (!safeCombo)
				return false;
			h = fnv1aMix(h, fg.isValid() ? 0x1111ULL : 0ULL);
			if (fg.isValid()) {
				const QBrush br = fg.canConvert<QBrush>() ? fg.value<QBrush>()
									  : QBrush(fg.value<QColor>());
				h = fnv1aMix(h, static_cast<quint64>(br.style()));
				h = fnv1aColor(h, br.color());
			}
			const QVariant bg = combo->itemData(curIdx, Qt::BackgroundRole);
			if (!safeCombo)
				return false;
			h = fnv1aMix(h, bg.isValid() ? 0x2222ULL : 0ULL);
			if (bg.isValid()) {
				const QBrush br = bg.canConvert<QBrush>() ? bg.value<QBrush>()
									  : QBrush(bg.value<QColor>());
				h = fnv1aMix(h, static_cast<quint64>(br.style()));
				h = fnv1aColor(h, br.color());
			}
			const QVariant fn = combo->itemData(curIdx, Qt::FontRole);
			if (!safeCombo)
				return false;
			h = fnv1aMix(h, fn.isValid() ? 0x3333ULL : 0ULL);
			if (fn.isValid())
				h = fnv1aMix(h, static_cast<quint64>(qHash(fn.value<QFont>())));
		}
	}
	if (auto *le = qobject_cast<const QLineEdit *>(w)) {
		h = fnv1aString(h, le->text());
		h = fnv1aString(h, le->displayText());
		h = fnv1aString(h, le->placeholderText());
		h = fnv1aMix(h, static_cast<quint64>(le->isReadOnly() ? 1 : 0) |
					(static_cast<quint64>(le->hasFrame() ? 2 : 0)) |
					(static_cast<quint64>(le->isClearButtonEnabled() ? 4 : 0)) |
					(static_cast<quint64>(le->hasSelectedText() ? 8 : 0)) |
					(static_cast<quint64>(le->echoMode()) << 4) |
					(static_cast<quint64>(le->alignment()) << 8));
		h = fnv1aMix(h, static_cast<quint64>(static_cast<quint32>(le->cursorPosition())) ^
					(static_cast<quint64>(static_cast<quint32>(le->selectionStart())) << 32));
		const QMargins tm = le->textMargins();
		h = fnv1aMix(h, static_cast<quint64>(static_cast<quint16>(tm.left())) |
					(static_cast<quint64>(static_cast<quint16>(tm.top())) << 16) |
					(static_cast<quint64>(static_cast<quint16>(tm.right())) << 32) |
					(static_cast<quint64>(static_cast<quint16>(tm.bottom())) << 48));
		const auto leActs = le->actions();
		if (leActs.size() > 16)
			return false;
		h = fnv1aMix(h, static_cast<quint64>(leActs.size()));
		for (const QAction *a : leActs) {
			if (!a)
				continue;
			h = fnv1aMix(h, (a->isVisible() ? 1ULL : 0ULL) | (a->isEnabled() ? 2ULL : 0ULL));
			h = fnv1aMix(h, static_cast<quint64>(a->icon().cacheKey()));
		}
		if (le->hasSelectedText())
			h = fnv1aMix(h, static_cast<quint64>(static_cast<quint32>(le->selectedText().size())));
	}
	if (auto *gb = qobject_cast<const QGroupBox *>(w)) {
		const quint64 flags = (gb->isCheckable() ? 1ULL : 0ULL) | (gb->isChecked() ? 2ULL : 0ULL) |
				      (gb->isFlat() ? 4ULL : 0ULL) | (static_cast<quint64>(gb->alignment()) << 8);
		h = fnv1aMix(h, flags);
		h = fnv1aString(h, gb->title());
	}
	if (auto *fr = qobject_cast<const QFrame *>(w)) {
		h = fnv1aMix(h, static_cast<quint64>(fr->frameShape()) | (static_cast<quint64>(fr->frameShadow()) << 8) |
					(static_cast<quint64>(fr->lineWidth()) << 16) |
					(static_cast<quint64>(fr->midLineWidth()) << 24));
	}
	if (auto *sp = qobject_cast<const QSplitter *>(w)) {
		h = fnv1aMix(h, static_cast<quint64>(sp->handleWidth()) |
					(static_cast<quint64>(sp->orientation()) << 16) |
					(static_cast<quint64>(sp->opaqueResize() ? 1 : 0) << 24));
	}
	if (auto *sh = qobject_cast<const QSplitterHandle *>(w)) {
		h = fnv1aMix(h, static_cast<quint64>(sh->orientation()) |
					(static_cast<quint64>(sh->opaqueResize() ? 1 : 0) << 8));
	}
	if (auto *bb = qobject_cast<const QDialogButtonBox *>(w)) {
		h = fnv1aMix(h, static_cast<quint64>(bb->orientation()) |
					(static_cast<quint64>(bb->centerButtons() ? 1 : 0) << 4) |
					(static_cast<quint64>(bb->standardButtons()) << 8));
	}
	if (auto *tb = qobject_cast<const QTabBar *>(w)) {
		if (tb->count() > 64)
			return false;
		h = fnv1aMix(h, static_cast<quint64>(static_cast<quint32>(tb->currentIndex())) ^
					(static_cast<quint64>(static_cast<quint32>(tb->count())) << 32));
		h = fnv1aMix(h, static_cast<quint64>(tb->shape()) | (static_cast<quint64>(tb->expanding() ? 1 : 0) << 8) |
					(static_cast<quint64>(tb->tabsClosable() ? 1 : 0) << 9) |
					(static_cast<quint64>(tb->drawBase() ? 1 : 0) << 10) |
					(static_cast<quint64>(tb->documentMode() ? 1 : 0) << 11) |
					(static_cast<quint64>(tb->elideMode()) << 12));
		const QSize isz = tb->iconSize();
		h = fnv1aMix(h, static_cast<quint64>(isz.width()) ^ (static_cast<quint64>(isz.height()) << 32));
		const int n = tb->count();
		for (int i = 0; i < n; ++i) {
			h = fnv1aString(h, tb->tabText(i));
			h = fnv1aMix(h, static_cast<quint64>(tb->tabIcon(i).cacheKey()) ^
						(static_cast<quint64>(tb->isTabEnabled(i) ? 1 : 0) << 62) ^
						(static_cast<quint64>(tb->isTabVisible(i) ? 1 : 0) << 63));
			h = fnv1aColor(h, tb->tabTextColor(i));
			const QRect tr = tb->tabRect(i);
			h = fnv1aMix(h, static_cast<quint64>(static_cast<quint32>(tr.x())) ^
						(static_cast<quint64>(static_cast<quint32>(tr.width())) << 32));
		}
	}
	if (auto *tw = qobject_cast<const QTabWidget *>(w)) {
		h = fnv1aMix(h, static_cast<quint64>(static_cast<quint32>(tw->currentIndex())) ^
					(static_cast<quint64>(static_cast<quint32>(tw->count())) << 32));
		h = fnv1aMix(h, static_cast<quint64>(tw->tabPosition()) |
					(static_cast<quint64>(tw->tabShape()) << 8) |
					(static_cast<quint64>(tw->documentMode() ? 1 : 0) << 16) |
					(static_cast<quint64>(tw->tabsClosable() ? 1 : 0) << 17) |
					(static_cast<quint64>(tw->elideMode()) << 20));
	}
	if (auto *sw = qobject_cast<const QStackedWidget *>(w)) {
		h = fnv1aMix(h, static_cast<quint64>(static_cast<quint32>(sw->currentIndex())) ^
					(static_cast<quint64>(static_cast<quint32>(sw->count())) << 32));
		h = fnv1aMix(h, reinterpret_cast<quint64>(sw->currentWidget()));
	}
	return true;
}

class AndroidScrollCacheController;

class ScrollCacheOverlay final : public QWidget {
public:
	ScrollCacheOverlay(QWidget *viewport, AndroidScrollCacheController *owner)
		: QWidget(viewport),
		  controller(owner)
	{
		setObjectName(QStringLiteral("_obsAndroidScrollCacheOverlay"));
		setAttribute(Qt::WA_StyledBackground, false);
		setAttribute(Qt::WA_OpaquePaintEvent, true);
		setAttribute(Qt::WA_NoSystemBackground, true);
		setAttribute(Qt::WA_TransparentForMouseEvents, true);
		setFocusPolicy(Qt::NoFocus);
		hide();
	}

protected:
	bool event(QEvent *e) override
	{
		const bool res = QWidget::event(e);
		if (e && (e->type() == QEvent::Polish || e->type() == QEvent::StyleChange)) {
			setAttribute(Qt::WA_StyledBackground, false);
			setAttribute(Qt::WA_OpaquePaintEvent, true);
			setAttribute(Qt::WA_NoSystemBackground, true);
		}
		return res;
	}

	void paintEvent(QPaintEvent *event) override;

private:
	AndroidScrollCacheController *controller;
};

class AndroidScrollCacheController final : public QObject {
public:
	AndroidScrollCacheController(QScrollArea *scrollArea, QScroller *scrollerObj)
		: QObject(scrollArea),
		  area(scrollArea),
		  viewport(scrollArea ? scrollArea->viewport() : nullptr),
		  scroller(scrollerObj)
	{
		if (!area || !viewport || !scroller)
			return;

		overlay = new ScrollCacheOverlay(viewport, this);

		stationaryCheckTimer.setSingleShot(true);
		stationaryCheckTimer.setInterval(kStationaryCheckIntervalMs);
		connect(&stationaryCheckTimer, &QTimer::timeout, this, [this]() { onStationaryCheckTick(); });

		viewport->installEventFilter(this);
		area->installEventFilter(this);
		attachContentFilter(area->widget());

		connect(scroller, &QScroller::stateChanged, this, [this](QScroller::State st) {
			if (st == QScroller::Dragging || st == QScroller::Scrolling) {
				activateIfEligible();
			} else {
				deactivateAndRelease("state");
			}
		});

		syncScrollBarConnections();

		if (qGuiApp) {
			connect(qGuiApp, &QGuiApplication::applicationStateChanged, this,
				[this](Qt::ApplicationState state) {
					if (active && state != Qt::ApplicationActive)
						deactivateAndRelease("appstate");
				});
			connect(qGuiApp, &QGuiApplication::focusObjectChanged, this, [this](QObject *) {
				if (active && content && isFocusInside(content))
					deactivateAndRelease("focus");
			});
		}

		const QScroller::State initialState = scroller->state();
		if (initialState == QScroller::Dragging || initialState == QScroller::Scrolling)
			activateIfEligible();
	}

	~AndroidScrollCacheController() override
	{
		deactivateAndRelease("destroy");
		detachScrollBar(connectedVBar, vbarConns, vbarFastState, false);
		detachScrollBar(connectedHBar, hbarConns, hbarFastState, false);
		detachContentWatchers();
	}

	void paintOverlay(QPainter &painter, const QRegion &clipRegion)
	{
		if (renderingBand)
			return;
		if (!active || !validateActiveState()) {
			deactivateAndRelease("paint_invalid");
			return;
		}

		const bool diag = scrollCacheDiagEnabled();
		const qint64 t0 = monotonicNs();
		lastPaintOverlayStartNs = t0;

		const QSize vpSize = viewport->size();
		const qreal dpr = std::max(viewport->devicePixelRatioF(), 1.0);
		if (cachedVpSize != vpSize || !qFuzzyCompare(cachedDpr, dpr) || cachedContentSize != content->size()) {
			clearTilesAndPool();
			cacheEpoch++;
			cachedVpSize = vpSize;
			cachedDpr = dpr;
			cachedContentSize = content->size();
		}

		if (content->x() != 0) {
			deactivateAndRelease("x_offset");
			return;
		}

		const int scrollY = std::max(0, -content->y());
		const int contentH = content->height();
		if (contentH <= 0 || vpSize.isEmpty())
			return;

		const int maxBand = (contentH - 1) / kTileHeightDip;
		const int firstVis = std::clamp(scrollY / kTileHeightDip, 0, maxBand);
		const int lastVis = std::clamp((scrollY + vpSize.height() - 1) / kTileHeightDip, 0, maxBand);

		// Evict tiles outside [firstVis - margin, lastVis + margin] into the active buffer pool.
		const int keepMin = std::max(0, firstVis - kPrerenderMarginBands);
		const int keepMax = std::min(maxBand, lastVis + kPrerenderMarginBands);
		for (auto it = tiles.begin(); it != tiles.end();) {
			if (it.key() < keepMin || it.key() > keepMax) {
				tileFingerprints.remove(it.key());
				recycleTileBuffer(std::move(it.value()));
				it = tiles.erase(it);
			} else {
				++it;
			}
		}

		// Verify per-band visual state fingerprints for all cached visible bands before blitting.
		// Catches in-place mutations that do not emit signals or layout requests (fixed-size
		// QLabel::setText/setPixmap, QSignalBlocker + setChecked, QSlider::setMaximum,
		// QCheckBox::setDown, external QMovie attachment, etc.).
		QPointer<AndroidScrollCacheController> self(this);
		QVector<quint64> visFingerprints(lastVis - firstVis + 1, 0);
		if (!computeRangeBandFingerprints(firstVis, lastVis, maxBand, visFingerprints)) {
			if (!self)
				return;
			if (active)
				deactivateAndRelease("dynamic_child");
			return;
		}
		if (!self || !active)
			return;
		for (int b = firstVis; b <= lastVis; ++b) {
			const auto it = tiles.find(b);
			if (it != tiles.end()) {
				const auto fpIt = tileFingerprints.constFind(b);
				if (fpIt == tileFingerprints.constEnd() ||
				    *fpIt != visFingerprints[b - firstVis]) {
					tileFingerprints.remove(b);
					pendingOnscreenDirtyBands.insert(b);
					recycleTileBuffer(std::move(it.value()));
					tiles.erase(it);
					stats.bandInvalidations++;
				}
			} else {
				pendingOnscreenDirtyBands.insert(b);
			}
		}

		// Render missing visible bands, coalescing contiguous missing runs into a single
		// content->render() call (eliminates multi-band cold-start tree-walk spikes).
		int renderedVisibleNow = 0;
		const bool exactBandPhys = std::abs(kTileHeightDip * dpr - std::round(kTileHeightDip * dpr)) < 1e-4;
		int band = firstVis;
		while (band <= lastVis) {
			if (tiles.contains(band)) {
				if (diag)
					stats.cacheHits++;
				++band;
				continue;
			}

			int runEnd = band;
			if (exactBandPhys) {
				while (runEnd + 1 <= lastVis && !tiles.contains(runEnd + 1))
					++runEnd;
			}

			bool ok = false;
			if (runEnd > band)
				ok = renderBandStrip(band, runEnd, dpr);
			else
				ok = renderSingleBand(band, dpr, false);

			if (!self)
				return;
			if (!ok || !active) {
				// Rendering was interrupted, failed allocation, or mutated the widget;
				// bail out safely so Qt paints the live widget tree instead of stale/blank bands.
				if (active)
					deactivateAndRelease("render_mutated");
				return;
			}
			renderedVisibleNow += (runEnd - band + 1);
			band = runEnd + 1;
		}

		// Verify all visible bands are present and non-null (defensive guard).
		for (int b = firstVis; b <= lastVis; ++b) {
			const auto it = tiles.constFind(b);
			if (it == tiles.constEnd() || it->isNull()) {
				deactivateAndRelease("missing_vis");
				return;
			}
		}

		painter.setCompositionMode(QPainter::CompositionMode_Source);
		if (!clipRegion.isEmpty())
			painter.setClipRegion(clipRegion);

		const QTransform devT = painter.deviceTransform();
		const bool canPixelBlit = exactBandPhys && (devT.type() <= QTransform::TxScale) &&
					  qFuzzyCompare(devT.m11(), dpr) && qFuzzyCompare(devT.m22(), dpr) &&
					  painter.worldTransform().isIdentity();
		const qint64 blitStartNs = diag ? monotonicNs() : 0;

		if (canPixelBlit) {
			const int fullBandPhysH = std::max(1, static_cast<int>(std::llround(kTileHeightDip * dpr)));
			const int scrollYPhys = static_cast<int>(std::llround(scrollY * dpr));
			const int vpPhysW = std::max(1, static_cast<int>(std::ceil(vpSize.width() * dpr)) + 1);
			const int vpPhysH = std::max(1, static_cast<int>(std::ceil(vpSize.height() * dpr)) + 1);
			const qreal snapDx = std::round(devT.dx()) - devT.dx();
			const qreal snapDy = std::round(devT.dy()) - devT.dy();

			painter.save();
			painter.setWorldTransform(QTransform(1.0 / dpr, 0.0, 0.0, 1.0 / dpr, snapDx / dpr, snapDy / dpr));

			int paintedBottomPhys = 0;
			for (int b = firstVis; b <= lastVis; ++b) {
				const auto it = tiles.constFind(b);
				if (it == tiles.constEnd() || it->isNull())
					continue;
				const QImage &tile = *it;
				// Non-owning dpr=1.0 view so QRasterPaintEngine hits the pure integer memcpy fast path.
				const QImage rawTile(tile.constBits(), tile.width(), tile.height(), tile.bytesPerLine(),
						     tile.format());
				const int drawYPhys = b * fullBandPhysH - scrollYPhys;
				painter.drawImage(QPoint(0, drawYPhys), rawTile);
				paintedBottomPhys = std::max(paintedBottomPhys, drawYPhys + tile.height());
			}

			if (paintedBottomPhys < vpPhysH) {
				painter.fillRect(QRect(0, paintedBottomPhys, vpPhysW, vpPhysH - paintedBottomPhys),
						 resolvedBackgroundColor());
			}
			painter.restore();
		} else {
			int paintedBottom = 0;
			for (int b = firstVis; b <= lastVis; ++b) {
				const auto it = tiles.constFind(b);
				if (it == tiles.constEnd() || it->isNull())
					continue;
				const int bandTopDip = b * kTileHeightDip;
				const int drawY = bandTopDip - scrollY;
				const int bandH = std::min(kTileHeightDip, contentH - bandTopDip);
				painter.drawImage(QPoint(0, drawY), *it);
				paintedBottom = std::max(paintedBottom, drawY + bandH);
			}

			if (paintedBottom < vpSize.height()) {
				painter.fillRect(QRect(0, paintedBottom, vpSize.width(), vpSize.height() - paintedBottom),
						 resolvedBackgroundColor());
			}
		}

		if (diag) {
			const qint64 blitUs = (monotonicNs() - blitStartNs) / 1000LL;
			stats.blitUsSum += blitUs;
			stats.blitUsMax = std::max(stats.blitUsMax, blitUs);
		}

		// Clear onscreen damage ONLY for bands whose full visible area was painted to the
		// real onscreen backingstore (not clipped by a partial repaint or redirected to an
		// offscreen QWidget::grab()/render() paint device).
		QBackingStore *bs = overlay ? overlay->backingStore() : nullptr;
		QPaintDevice *bsDev = bs ? bs->paintDevice() : nullptr;
		const bool isOnscreenPaint =
			(bsDev != nullptr && painter.paintEngine() != nullptr &&
			 painter.paintEngine() == bsDev->paintEngine());
		const QRegion visibleOverlayRegion = overlay ? overlay->visibleRegion() : QRegion();
		bool hasRemainingVisibleDamage = false;
		for (int b = firstVis; b <= lastVis; ++b) {
			if (!pendingOnscreenDirtyBands.contains(b))
				continue;
			const int bandTopDip = b * kTileHeightDip;
			const int bandHDip = std::min(kTileHeightDip, contentH - bandTopDip);
			const QRect bandRect(0, bandTopDip - scrollY, vpSize.width(), bandHDip);
			const QRegion bandVis = visibleOverlayRegion.intersected(bandRect);
			if (bandVis.isEmpty() ||
			    (isOnscreenPaint && bandVis.subtracted(clipRegion).isEmpty())) {
				pendingOnscreenDirtyBands.remove(b);
			} else {
				hasRemainingVisibleDamage = true;
			}
		}

		// Post-flush deferred lookahead pre-rendering: never run renderSingleBand()
		// synchronously inside paintOverlay() before rhiFlush()/eglSwapBuffers().
		// Schedule a coalesced queued task so the current frame presents early, then
		// pre-render 1 ahead band in the remaining idle window before the next VSync.
		if (renderedVisibleNow == 0) {
			int aheadBand = -1;
			for (int step = 1; step <= kPrerenderMarginBands; ++step) {
				const int candidate = (scrollDirection < 0) ? (firstVis - step) : (lastVis + step);
				if (candidate >= keepMin && candidate <= keepMax && !tiles.contains(candidate)) {
					aheadBand = candidate;
					break;
				}
			}
			if (aheadBand >= 0)
				scheduleDeferredPrerender(aheadBand, dpr);
		}

		// If partial paint, offscreen grab(), or lookahead prerender left visible bands with
		// pending onscreen damage or missing tiles, schedule a queued full overlay repaint.
		if (active && !hasRemainingVisibleDamage) {
			for (int b = firstVis; b <= lastVis; ++b) {
				if (pendingOnscreenDirtyBands.contains(b) || !tiles.contains(b)) {
					hasRemainingVisibleDamage = true;
					break;
				}
			}
		}
		if (active && hasRemainingVisibleDamage)
			scheduleDeferredOverlayUpdate();

		if (diag && active) {
			const qint64 elapsedUs = (monotonicNs() - t0) / 1000LL;
			stats.frames++;
			stats.paintUsSum += elapsedUs;
			stats.paintUsMax = std::max(stats.paintUsMax, elapsedUs);
			updatePeakMemoryStats(0);
		}
		if (active)
			stationaryCheckTimer.start();
	}

protected:
	bool eventFilter(QObject *watched, QEvent *event) override
	{
		if (!watched || !event)
			return false;
		const QEvent::Type t = event->type();

		if ((connectedVBar && watched == connectedVBar) || (connectedHBar && watched == connectedHBar)) {
			QScrollBar *bar = (watched == connectedVBar) ? connectedVBar.data() : connectedHBar.data();
			FastScrollBarState &st = (watched == connectedVBar) ? vbarFastState : hbarFastState;
			if (t == QEvent::Paint) {
				if (fastPaintScrollBar(bar, st))
					return true;
				return false;
			}
			if (t == QEvent::StyleChange || t == QEvent::PaletteChange || t == QEvent::FontChange ||
			    t == QEvent::DevicePixelRatioChange || t == QEvent::Resize || t == QEvent::Polish) {
				st.invalidateCache();
				if ((t == QEvent::StyleChange || t == QEvent::Polish) && active &&
				    st.opaqueOverridden && bar->isVisible() && bar->isEnabled() &&
				    !bar->isSliderDown() && bar->maximum() > bar->minimum()) {
					bar->setAttribute(Qt::WA_OpaquePaintEvent, true);
				}
			} else if (t == QEvent::EnabledChange) {
				st.invalidateCache();
				if (!bar->isEnabled())
					restoreFastScrollBar(bar, st, true);
				else if (active)
					enableFastScrollBar(bar, st);
			} else if (t == QEvent::Show) {
				if (active)
					enableFastScrollBar(bar, st);
			} else if (t == QEvent::Hide) {
				restoreFastScrollBar(bar, st, false);
			}
			return false;
		}

		if (active && t == QEvent::Paint) {
			if (watched == content && !renderingBand) {
				stats.contentPaints++;
			} else if (watched == viewport) {
				stats.vpPaints++;
			} else if (watched == area) {
				stats.areaPaints++;
				if (scrollCacheDiagEnabled()) {
					const QRect pr = static_cast<QPaintEvent *>(event)->rect();
					stats.areaPaintAreaMax =
						std::max<qint64>(stats.areaPaintAreaMax,
								 static_cast<qint64>(pr.width()) * pr.height());
				}
			}
		}
		// Always process content/subtree detachment even if activating (e.g. an event filter
		// on overlay's Show event calling area->takeWidget() or reparenting a child).
		if (watched == viewport && t == QEvent::ChildRemoved) {
			QObject *removedObj = static_cast<QChildEvent *>(event)->child();
			if (overlay && removedObj == overlay)
				return false;
			if (active)
				deactivateAndRelease("event");
			// When QScrollArea::takeWidget() or setWidget() detaches content from
			// viewport, immediately detach all watchers and restore updates on content.
			if (content && removedObj == content) {
				detachContentWatchers();
				content = nullptr;
				eligibilityChecked = false;
				eligibleContent = false;
			}
			return false;
		}
		// Always process child additions/removals on content and descendants even if activating
		// (e.g., an overlay Show event filter adding or detaching widgets under content).
		if (watched != viewport && watched != area && (t == QEvent::ChildAdded || t == QEvent::ChildRemoved)) {
			QWidget *pw = qobject_cast<QWidget *>(watched);
			if (!pw || !content || (pw != content && !content->isAncestorOf(pw))) {
				unwatchObject(watched);
				return false;
			}
			eligibilityChecked = false;
			QObject *childObj = static_cast<QChildEvent *>(event)->child();
			QWidget *childWidget = qobject_cast<QWidget *>(childObj);
			if (t == QEvent::ChildAdded) {
				if (pw == content) {
					if (active)
						deactivateAndRelease("child_changed");
					if (childWidget && !childWidget->isWindow())
						watchSubtree(childWidget, /*duringChildAdded=*/true);
				} else {
					if (childWidget && !childWidget->isWindow())
						watchSubtree(childWidget, /*duringChildAdded=*/true);
					if (active) {
						if (!recheckEligibility())
							deactivateAndRelease("dynamic_child");
						else
							invalidateBandsForWidget(pw);
					}
				}
			} else {
				QRect removedPrevRect;
				if (pw != content && childObj) {
					if (const auto it = watchedWidgets.constFind(childObj);
					    it != watchedWidgets.constEnd())
						removedPrevRect = it->lastContentRect;
				}
				if (childWidget)
					unwatchSubtree(childWidget);
				else if (childObj)
					unwatchObject(childObj);
				if (pw == content) {
					if (active)
						deactivateAndRelease("child_changed");
				} else if (active) {
					if (!recheckEligibility()) {
						deactivateAndRelease("dynamic_child");
					} else {
						invalidateBandsForWidget(pw, removedPrevRect.isValid()
										     ? &removedPrevRect
										     : nullptr);
					}
				}
			}
			return false;
		}
		if (activating)
			return false;

		if (watched == viewport || watched == area) {
			if (t == QEvent::StyleChange || t == QEvent::PaletteChange || t == QEvent::FontChange ||
			    t == QEvent::DevicePixelRatioChange) {
				vbarFastState.invalidateCache();
				hbarFastState.invalidateCache();
			}
			if (t == QEvent::Resize || t == QEvent::StyleChange || t == QEvent::PaletteChange ||
			    t == QEvent::FontChange || t == QEvent::DevicePixelRatioChange || t == QEvent::Hide ||
			    t == QEvent::Close || t == QEvent::ChildAdded || t == QEvent::ChildRemoved) {
				if (watched == viewport && (t == QEvent::ChildAdded || t == QEvent::ChildRemoved) &&
				    overlay) {
					if (auto *ce = static_cast<QChildEvent *>(event); ce->child() == overlay)
						return false;
				}
				if (active)
					deactivateAndRelease("event");
			}
			return false;
		}

		if (watched == content) {
			if (t == QEvent::ChildPolished) {
				eligibilityChecked = false;
				if (auto *cw = qobject_cast<QWidget *>(static_cast<QChildEvent *>(event)->child())) {
					if (!cw->isWindow())
						ensureTypedSignalsBound(cw);
				}
				return false;
			}
			if (t == QEvent::Resize || t == QEvent::StyleChange || t == QEvent::PaletteChange ||
			    t == QEvent::FontChange || t == QEvent::DevicePixelRatioChange || t == QEvent::Hide ||
			    t == QEvent::Close) {
				if (active)
					deactivateAndRelease("content_event");
				return false;
			}
			if (t == QEvent::Move && active && content) {
				if (content->x() != 0) {
					deactivateAndRelease("x_offset");
				} else {
					// Drive overlay repaint directly from content's scroll movement so
					// replacing area->verticalScrollBar() after attach always stays in sync.
					const int newScrollY = std::max(0, -content->y());
					if (lastScrollY >= 0) {
						if (newScrollY > lastScrollY)
							scrollDirection = 1;
						else if (newScrollY < lastScrollY)
							scrollDirection = -1;
					}
					lastScrollY = newScrollY;
					if (overlay && overlay->isVisible())
						overlay->update();
				}
				return false;
			}
			if (t == QEvent::LayoutRequest && active) {
				if (content && content->size() != cachedContentSize) {
					deactivateAndRelease("content_layout");
				} else {
					invalidateAllBands();
				}
			}
			return false;
		}

		// Descendant widget inside content.
		QWidget *w = qobject_cast<QWidget *>(watched);
		if (!w || !content)
			return false;
		if (w != content && !content->isAncestorOf(w)) {
			unwatchObject(w);
			return false;
		}

		if (t == QEvent::ChildPolished) {
			eligibilityChecked = false;
			if (auto *cw = qobject_cast<QWidget *>(static_cast<QChildEvent *>(event)->child())) {
				if (!cw->isWindow())
					ensureTypedSignalsBound(cw);
			}
			return false;
		}

		if (t == QEvent::Show || t == QEvent::Hide) {
			eligibilityChecked = false;
			ensureTypedSignalsBound(w);
			if (active) {
				if (!recheckEligibility())
					deactivateAndRelease("dynamic_child");
				else
					invalidateBandsForWidget(w);
			} else {
				updateTrackedRect(w);
			}
			return false;
		}

		if (t == QEvent::Polish) {
			ensureTypedSignalsBound(w);
			updateTrackedRect(w);
			return false;
		}

		if (!active) {
			if (t == QEvent::Move || t == QEvent::Resize)
				updateTrackedRect(w);
			return false;
		}

		if (t == QEvent::Move) {
			auto *me = static_cast<QMoveEvent *>(event);
			// QWidgetPrivate::prepareToRender() dispatches pending zero-displacement Move events
			// (WA_PendingMoveEvent set, oldPos() == pos()) for off-screen children on first render.
			// Ignore only this exact benign pending notification; real moves still invalidate/abort.
			if (renderingBand && w->testAttribute(Qt::WA_PendingMoveEvent) && me->oldPos() == me->pos()) {
				updateTrackedRect(w);
				return false;
			}
			if (renderingBand && scrollCacheDiagEnabled() && stats.lastAbortEventType < 0)
				stats.lastAbortEventType = static_cast<int>(t);
			QRect oldRect = trackedRectFor(w);
			if (QWidget *parent = w->parentWidget();
			    parent && (parent == content || content->isAncestorOf(parent))) {
				const QPoint oldInContent =
					(parent == content) ? me->oldPos() : parent->mapTo(content, me->oldPos());
				const QRect eventOldRect(oldInContent, w->size());
				oldRect = oldRect.isValid() ? oldRect.united(eventOldRect) : eventOldRect;
			}
			invalidateBandsForWidget(w, oldRect.isValid() ? &oldRect : nullptr);
			return false;
		}

		if (t == QEvent::Resize) {
			auto *re = static_cast<QResizeEvent *>(event);
			// Mirror QWidgetPrivate::sendPendingMoveAndResizeEvents(): initial pending resize
			// has WA_PendingResizeEvent set and an invalid oldSize().
			if (renderingBand && w->testAttribute(Qt::WA_PendingResizeEvent) && !re->oldSize().isValid()) {
				updateTrackedRect(w);
				return false;
			}
			if (renderingBand && scrollCacheDiagEnabled() && stats.lastAbortEventType < 0)
				stats.lastAbortEventType = static_cast<int>(t);
			QRect oldRect = trackedRectFor(w);
			if (re->oldSize().isValid()) {
				const QPoint topLeft = w->mapTo(content, QPoint(0, 0));
				const QRect eventOldRect(topLeft, re->oldSize());
				oldRect = oldRect.isValid() ? oldRect.united(eventOldRect) : eventOldRect;
			}
			invalidateBandsForWidget(w, oldRect.isValid() ? &oldRect : nullptr);
			return false;
		}

		if (!renderingBand &&
		    (t == QEvent::EnabledChange || t == QEvent::StyleChange || t == QEvent::PaletteChange ||
		     t == QEvent::FontChange || t == QEvent::DynamicPropertyChange ||
		     t == QEvent::ContentsRectChange || t == QEvent::LayoutRequest || t == QEvent::UpdateLater ||
		     t == QEvent::ZOrderChange || t == QEvent::ActionAdded || t == QEvent::ActionRemoved ||
		     t == QEvent::ActionChanged)) {
			invalidateBandsForWidget(w);
		} else if (renderingBand && (t == QEvent::EnabledChange || t == QEvent::PaletteChange ||
					     t == QEvent::FontChange || t == QEvent::DynamicPropertyChange ||
					     t == QEvent::ZOrderChange || t == QEvent::ActionAdded ||
					     t == QEvent::ActionRemoved || t == QEvent::ActionChanged)) {
			if (t == QEvent::DynamicPropertyChange) {
				const QByteArray propName =
					static_cast<QDynamicPropertyChangeEvent *>(event)->propertyName();
				if (propName.startsWith("_q_"))
					return false;
			}
			if (scrollCacheDiagEnabled() && stats.lastAbortEventType < 0)
				stats.lastAbortEventType = static_cast<int>(t);
			invalidateBandsForWidget(w);
		}
		return false;
	}

private:
	struct WatchedEntry {
		QVector<QMetaObject::Connection> conns;
		QRect lastContentRect;
		bool typedSignalsBound = false;
	};

	struct Stats {
		qint64 frames = 0;
		qint64 tilesRendered = 0;
		qint64 tilesPrerendered = 0;
		qint64 stripRenders = 0;
		qint64 stripUsMax = 0;
		qint64 cacheHits = 0;
		qint64 poolHits = 0;
		qint64 prerenderSkippedBudget = 0;
		qint64 bandInvalidations = 0;
		qint64 renderAborted = 0;
		qint64 paintUsSum = 0;
		qint64 paintUsMax = 0;
		qint64 blitUsSum = 0;
		qint64 blitUsMax = 0;
		qint64 tileUsSum = 0;
		qint64 tileUsMax = 0;
		int tileUsMaxBand = -1;
		bool tileUsMaxPrerender = false;
		qint64 maxTiles = 0;
		qint64 maxBytes = 0;
		qint64 contentPaints = 0;
		qint64 vpPaints = 0;
		qint64 areaPaints = 0;
		qint64 areaPaintAreaMax = 0;
		qint64 fastScrollBarPaints = 0;
		int lastAbortEventType = -1;
		void reset() { *this = Stats{}; }
	};

	struct FastScrollBarState {
		bool opaqueOverridden = false;
		bool prevOpaqueAttr = false;
		bool cacheValid = false;
		QSize cachedSize;
		qreal cachedDpr = 0.0;
		QRect grooveRect;
		QColor outerBgColor;
		QColor grooveColor;
		QColor handleColor;
		int handleInset = 2;
		int minHandleLen = 28;
		qreal grooveRadius = 4.0;
		qreal handleRadius = 2.0;
		QImage grooveBgImg;   // dpr=1.0 physical-pixel cached bar background + rounded groove
		QImage handlePillImg; // dpr=1.0 physical-pixel cached rounded handle pill over grooveColor
		QSize cachedHandlePhysSize;

		void clearImages()
		{
			grooveBgImg = QImage();
			handlePillImg = QImage();
			cachedHandlePhysSize = QSize();
		}

		void invalidateCache()
		{
			cacheValid = false;
			clearImages();
		}
	};

	QRect computeContentRect(const QWidget *w) const
	{
		if (!w || !content)
			return QRect();
		if (w != content && !content->isAncestorOf(w))
			return QRect();
		const QPoint topLeft = (w == content) ? QPoint(0, 0) : w->mapTo(content, QPoint(0, 0));
		return QRect(topLeft, w->size());
	}

	QRect trackedRectFor(const QWidget *w) const
	{
		if (!w)
			return QRect();
		const auto it = watchedWidgets.constFind(const_cast<QWidget *>(w));
		if (it != watchedWidgets.constEnd())
			return it->lastContentRect;
		return QRect();
	}

	void updateTrackedRect(QWidget *w)
	{
		if (!w || !content)
			return;
		auto it = watchedWidgets.find(w);
		if (it == watchedWidgets.end())
			return;
		const QRect r = computeContentRect(w);
		if (r.isValid())
			it->lastContentRect = r;
	}

	// Computes deterministic visual-state fingerprints for bands [startBand..endBand] using
	// the tracked widget list (O(visible widgets), ~5-15us). Returns false if any visible
	// widget became unsupported dynamically (e.g., QLabel::setMovie() / setGraphicsEffect()).
	// Computes deterministic visual-state fingerprints for bands [startBand..endBand] using
	// a local QPointer snapshot of tracked widgets so any re-entrant mutation of watchedWidgets
	// (or destruction of the controller/content) during a getter call can never invalidate an
	// iterator or dereference freed memory.
	bool computeRangeBandFingerprints(int startBand, int endBand, int maxBand, QVector<quint64> &out)
	{
		if (fingerprinting || !active || !content || startBand > endBand)
			return false;

		QPointer<AndroidScrollCacheController> self(this);
		QPointer<QWidget> fpContent(content);
		const quint64 fpEpoch = cacheEpoch;
		fingerprinting = true;

		auto abortFp = [&]() -> bool {
			if (self)
				fingerprinting = false;
			return false;
		};

		quint64 contentSeed = 14695981039346656037ULL;
		if (!hashWidgetVisualState(fpContent, QRect(QPoint(0, 0), fpContent->size()), contentSeed))
			return abortFp();
		if (!self || !active || !fpContent || content != fpContent || fpEpoch != cacheEpoch)
			return abortFp();
		const quint64 baseSeed = splitMix64(contentSeed);

		const int count = endBand - startBand + 1;
		out.assign(count, baseSeed);

		const int minY = startBand * kTileHeightDip;
		const int maxY = (endBand + 1) * kTileHeightDip - 1;

		QVector<QPointer<QWidget>> snapshot;
		snapshot.reserve(watchedWidgets.size());
		for (auto it = watchedWidgets.constBegin(); it != watchedWidgets.constEnd(); ++it) {
			if (auto *w = qobject_cast<QWidget *>(it.key()))
				snapshot.push_back(QPointer<QWidget>(w));
		}

		for (const QPointer<QWidget> &wp : snapshot) {
			if (!self || !active || !fpContent || content != fpContent || fpEpoch != cacheEpoch)
				return abortFp();
			QWidget *w = wp.data();
			if (!w || w == fpContent || w->isWindow() || !w->isVisibleTo(fpContent))
				continue;
			const QRect r = computeContentRect(w);
			if (!r.isValid())
				continue;
			if (auto it = watchedWidgets.find(w); it != watchedWidgets.end())
				it->lastContentRect = r;
			// Pad slightly to match band invalidation padding for QSS borders/focus rings.
			const int top = r.top() - 6;
			const int bottom = r.bottom() + 6;
			if (bottom < minY || top > maxY)
				continue;

			const int b0 = std::max(startBand, std::clamp(top / kTileHeightDip, 0, maxBand));
			const int b1 = std::min(endBand, std::clamp(bottom / kTileHeightDip, 0, maxBand));
			quint64 wh = 14695981039346656037ULL;
			if (!hashWidgetVisualState(w, r, wh))
				return abortFp();
			if (!self || !active || !fpContent || content != fpContent || fpEpoch != cacheEpoch)
				return abortFp();
			// Order-independent additive accumulation of avalanched per-widget hashes so
			// QHash iteration order changes never cause spurious band invalidations.
			const quint64 contrib = splitMix64(wh);
			for (int b = b0; b <= b1; ++b)
				out[b - startBand] += contrib;
		}
		fingerprinting = false;
		return true;
	}

	void snapshotAllTrackedRectsAndSignals()
	{
		if (!content)
			return;
		const auto descendants = content->findChildren<QWidget *>();
		for (QWidget *child : descendants) {
			if (child && !child->isWindow())
				watchWidget(child, /*duringChildAdded=*/false);
		}
		for (auto it = watchedWidgets.begin(); it != watchedWidgets.end(); ++it) {
			auto *w = qobject_cast<QWidget *>(it.key());
			if (!w)
				continue;
			if (!it->typedSignalsBound && w != content)
				bindTypedSignals(w, it.value());
			const QRect r = computeContentRect(w);
			if (r.isValid())
				it->lastContentRect = r;
		}
	}

	void updatePeakMemoryStats(qint64 extraBytes)
	{
		if (!scrollCacheDiagEnabled())
			return;
		qint64 bytesNow = extraBytes;
		for (const QImage &img : std::as_const(tiles))
			bytesNow += img.sizeInBytes();
		for (const QImage &img : std::as_const(tilePool))
			bytesNow += img.sizeInBytes();
		bytesNow += vbarFastState.grooveBgImg.sizeInBytes() + vbarFastState.handlePillImg.sizeInBytes() +
			    hbarFastState.grooveBgImg.sizeInBytes() + hbarFastState.handlePillImg.sizeInBytes();
		stats.maxTiles = std::max<qint64>(stats.maxTiles, tiles.size());
		stats.maxBytes = std::max(stats.maxBytes, bytesNow);
	}

	void unwatchObject(QObject *obj)
	{
		if (!obj)
			return;
		const auto it = watchedWidgets.find(obj);
		if (it == watchedWidgets.end())
			return;
		QVector<QMetaObject::Connection> conns = std::move(it->conns);
		watchedWidgets.erase(it);
		for (QMetaObject::Connection &conn : conns)
			QObject::disconnect(conn);
		obj->removeEventFilter(this);
	}

	void unwatchSubtree(QWidget *root)
	{
		if (!root)
			return;
		unwatchObject(root);
		const auto children = root->findChildren<QWidget *>();
		for (QWidget *child : children) {
			if (child)
				unwatchObject(child);
		}
	}

	void detachContentWatchers()
	{
		QHash<QObject *, WatchedEntry> toDetach;
		toDetach.swap(watchedWidgets);
		for (auto it = toDetach.begin(); it != toDetach.end(); ++it) {
			for (QMetaObject::Connection &conn : it->conns)
				QObject::disconnect(conn);
			if (it.key())
				it.key()->removeEventFilter(this);
		}
	}

	void bindTypedSignals(QWidget *w, WatchedEntry &entry)
	{
		if (!w || w == content || entry.typedSignalsBound)
			return;
		entry.typedSignalsBound = true;

		QPointer<QWidget> wp(w);
		auto onMutated = [this, wp]() {
			if (active && wp)
				invalidateBandsForWidget(wp);
		};

		if (auto *btn = qobject_cast<QAbstractButton *>(w)) {
			entry.conns.push_back(connect(btn, &QAbstractButton::toggled, this, onMutated));
			entry.conns.push_back(connect(btn, &QAbstractButton::pressed, this, onMutated));
			entry.conns.push_back(connect(btn, &QAbstractButton::released, this, onMutated));
		}
		if (auto *cb = qobject_cast<QCheckBox *>(w)) {
			entry.conns.push_back(connect(cb, &QCheckBox::checkStateChanged, this, onMutated));
		}
		if (auto *sb = qobject_cast<QSpinBox *>(w)) {
			entry.conns.push_back(connect(sb, qOverload<int>(&QSpinBox::valueChanged), this, onMutated));
		}
		if (auto *dsb = qobject_cast<QDoubleSpinBox *>(w)) {
			entry.conns.push_back(
				connect(dsb, qOverload<double>(&QDoubleSpinBox::valueChanged), this, onMutated));
		}
		if (auto *sl = qobject_cast<QAbstractSlider *>(w)) {
			entry.conns.push_back(connect(sl, &QAbstractSlider::valueChanged, this, onMutated));
			entry.conns.push_back(connect(sl, &QAbstractSlider::rangeChanged, this, onMutated));
		}
		if (auto *combo = qobject_cast<QComboBox *>(w)) {
			entry.conns.push_back(connect(combo, &QComboBox::currentIndexChanged, this, onMutated));
			entry.conns.push_back(connect(combo, &QComboBox::currentTextChanged, this, onMutated));
		}
		if (auto *le = qobject_cast<QLineEdit *>(w)) {
			entry.conns.push_back(connect(le, &QLineEdit::textChanged, this, onMutated));
		}
		if (auto *pte = qobject_cast<QPlainTextEdit *>(w)) {
			entry.conns.push_back(connect(pte, &QPlainTextEdit::textChanged, this, onMutated));
		}
		if (auto *te = qobject_cast<QTextEdit *>(w)) {
			entry.conns.push_back(connect(te, &QTextEdit::textChanged, this, onMutated));
		}
		if (auto *gb = qobject_cast<QGroupBox *>(w)) {
			entry.conns.push_back(connect(gb, &QGroupBox::toggled, this, onMutated));
		}
	}

	void ensureTypedSignalsBound(QWidget *w)
	{
		if (!w || w == content || w == overlay || w->isWindow())
			return;
		auto it = watchedWidgets.find(w);
		if (it == watchedWidgets.end()) {
			watchWidget(w, /*duringChildAdded=*/false);
			return;
		}
		if (!it->typedSignalsBound)
			bindTypedSignals(w, it.value());
	}

	void watchWidget(QWidget *w, bool duringChildAdded)
	{
		if (!w || w == overlay || w->isWindow())
			return;
		if (auto it = watchedWidgets.find(w); it != watchedWidgets.end()) {
			if (!duringChildAdded && !it->typedSignalsBound && w != content)
				bindTypedSignals(w, it.value());
			return;
		}

		WatchedEntry entry;
		w->installEventFilter(this);
		entry.lastContentRect = computeContentRect(w);

		QObject *obj = w;
		entry.conns.push_back(
			connect(obj, &QObject::destroyed, this, [this, obj]() { watchedWidgets.remove(obj); }));

		if (w == content) {
			entry.typedSignalsBound = true;
		} else if (!duringChildAdded) {
			bindTypedSignals(w, entry);
		}

		watchedWidgets.insert(obj, std::move(entry));
	}

	void watchSubtree(QWidget *root, bool duringChildAdded)
	{
		if (!root || root->isWindow())
			return;
		watchWidget(root, duringChildAdded);
		const auto children = root->findChildren<QWidget *>();
		for (QWidget *child : children) {
			if (child && !child->isWindow())
				watchWidget(child, duringChildAdded);
		}
	}

	void detachScrollBar(QPointer<QScrollBar> &slot, QVector<QMetaObject::Connection> &conns,
			     FastScrollBarState &st, bool scheduleRepaint)
	{
		restoreFastScrollBar(slot, st, scheduleRepaint);
		st.invalidateCache();
		for (QMetaObject::Connection &c : conns)
			QObject::disconnect(c);
		conns.clear();
		if (slot)
			slot->removeEventFilter(this);
		slot = nullptr;
	}

	void syncScrollBarConnections()
	{
		if (!area)
			return;
		QScrollBar *vbar = area->verticalScrollBar();
		if (vbar != connectedVBar) {
			detachScrollBar(connectedVBar, vbarConns, vbarFastState, true);
			connectedVBar = vbar;
			if (vbar) {
				vbar->installEventFilter(this);
				vbarConns.push_back(connect(vbar, &QScrollBar::valueChanged, this, [this](int val) {
					if (!active)
						return;
					if (!validateActiveState()) {
						deactivateAndRelease("invalid");
						return;
					}
					if (lastScrollY >= 0) {
						if (val > lastScrollY)
							scrollDirection = 1;
						else if (val < lastScrollY)
							scrollDirection = -1;
					}
					lastScrollY = val;
					if (overlay && overlay->isVisible())
						overlay->update();
				}));
				vbarConns.push_back(connect(vbar, &QAbstractSlider::sliderPressed, this, [this]() {
					restoreFastScrollBar(connectedVBar, vbarFastState, true);
				}));
				vbarConns.push_back(connect(vbar, &QAbstractSlider::sliderReleased, this, [this]() {
					if (active)
						enableFastScrollBar(connectedVBar, vbarFastState);
				}));
				vbarConns.push_back(
					connect(vbar, &QAbstractSlider::rangeChanged, this, [this](int minV, int maxV) {
						if (!active)
							return;
						if (maxV <= minV)
							restoreFastScrollBar(connectedVBar, vbarFastState, true);
						else
							enableFastScrollBar(connectedVBar, vbarFastState);
					}));
				if (active)
					enableFastScrollBar(connectedVBar, vbarFastState);
			}
		}
		QScrollBar *hbar = area->horizontalScrollBar();
		if (hbar != connectedHBar) {
			detachScrollBar(connectedHBar, hbarConns, hbarFastState, true);
			connectedHBar = hbar;
			if (hbar) {
				hbar->installEventFilter(this);
				hbarConns.push_back(connect(hbar, &QScrollBar::valueChanged, this, [this](int val) {
					if (active && val != 0)
						deactivateAndRelease("hscroll");
				}));
				hbarConns.push_back(connect(hbar, &QAbstractSlider::sliderPressed, this, [this]() {
					restoreFastScrollBar(connectedHBar, hbarFastState, true);
				}));
				hbarConns.push_back(connect(hbar, &QAbstractSlider::sliderReleased, this, [this]() {
					if (active)
						enableFastScrollBar(connectedHBar, hbarFastState);
				}));
				hbarConns.push_back(
					connect(hbar, &QAbstractSlider::rangeChanged, this, [this](int minV, int maxV) {
						if (!active)
							return;
						if (maxV <= minV)
							restoreFastScrollBar(connectedHBar, hbarFastState, true);
						else
							enableFastScrollBar(connectedHBar, hbarFastState);
					}));
				if (active)
					enableFastScrollBar(connectedHBar, hbarFastState);
			}
		}
	}

	void scheduleDeferredOverlayUpdate()
	{
		if (deferredUpdateScheduled || !active || !overlay)
			return;
		deferredUpdateScheduled = true;
		QPointer<AndroidScrollCacheController> self(this);
		QMetaObject::invokeMethod(
			this,
			[self]() {
				if (!self)
					return;
				self->deferredUpdateScheduled = false;
				if (self->active && self->overlay && self->overlay->isVisible())
					self->overlay->update();
			},
			Qt::QueuedConnection);
	}

	// Fires ONLY when active and no paintOverlay() has occurred for kStationaryCheckIntervalMs
	// (e.g., stationary held drag). Detects in-place mutations that do not emit Qt signals or
	// layout requests (fixed-size QLabel::setText(), QToolButton::setDown(), etc.), missing
	// visible tiles (e.g., invalidated during lookahead prerender), and pending onscreen damage
	// from partial/offscreen paints. Stopped immediately on deactivateAndRelease() (0 idle overhead).
	void onStationaryCheckTick()
	{
		if (!active || renderingBand || fingerprinting)
			return;
		QPointer<AndroidScrollCacheController> self(this);
		if (!validateActiveState()) {
			if (self && active)
				deactivateAndRelease("stationary_invalid");
			return;
		}
		if (!self || !active || !content || !viewport || !overlay)
			return;
		const int contentH = content->height();
		const QSize vpSize = viewport->size();
		if (contentH <= 0 || vpSize.isEmpty())
			return;
		const int scrollY = std::max(0, -content->y());
		const int maxBand = (contentH - 1) / kTileHeightDip;
		const int firstVis = std::clamp(scrollY / kTileHeightDip, 0, maxBand);
		const int lastVis = std::clamp((scrollY + vpSize.height() - 1) / kTileHeightDip, 0, maxBand);

		QVector<quint64> visFingerprints(lastVis - firstVis + 1, 0);
		if (!computeRangeBandFingerprints(firstVis, lastVis, maxBand, visFingerprints)) {
			if (self && active)
				deactivateAndRelease("dynamic_child");
			return;
		}
		if (!self || !active)
			return;

		bool anyDirty = false;
		for (int b = firstVis; b <= lastVis; ++b) {
			if (pendingOnscreenDirtyBands.contains(b))
				anyDirty = true;
			const auto it = tiles.find(b);
			if (it == tiles.end()) {
				pendingOnscreenDirtyBands.insert(b);
				anyDirty = true;
				continue;
			}
			const auto fpIt = tileFingerprints.constFind(b);
			if (fpIt == tileFingerprints.constEnd() ||
			    *fpIt != visFingerprints[b - firstVis]) {
				tileFingerprints.remove(b);
				pendingOnscreenDirtyBands.insert(b);
				recycleTileBuffer(std::move(it.value()));
				tiles.erase(it);
				stats.bandInvalidations++;
				anyDirty = true;
			}
		}
		if (anyDirty && overlay && overlay->isVisible())
			overlay->update();
		if (active)
			stationaryCheckTimer.start();
	}

	void attachContentFilter(QWidget *w)
	{
		if (content == w)
			return;
		detachContentWatchers();
		content = w;
		eligibilityChecked = false;
		eligibleContent = false;
		if (content)
			watchSubtree(content, /*duringChildAdded=*/false);
	}

	bool recheckEligibility(const char **rejectClassOut = nullptr)
	{
		if (!content) {
			eligibleContent = false;
			eligibilityChecked = true;
			return false;
		}
		eligibleContent = !hasUnsupportedDynamicDescendant(content, rejectClassOut);
		eligibilityChecked = true;
		return eligibleContent;
	}

	void invalidateAllBands()
	{
		if (!active)
			return;
		cacheEpoch++;
		clearTilesAndPool();
		stats.bandInvalidations++;
		if (!renderingBand && overlay && overlay->isVisible())
			overlay->update();
	}

	void invalidateBandRange(int b0, int b1, int maxBand)
	{
		bool anyRemovedOrPending = false;
		for (int b = b0; b <= b1; ++b) {
			if (renderingBand) {
				invalidatedBandsDuringRender.insert(b);
				anyRemovedOrPending = true;
			}
			pendingOnscreenDirtyBands.insert(b);
			tileFingerprints.remove(b);
			const auto it = tiles.find(b);
			if (it != tiles.end()) {
				recycleTileBuffer(std::move(it.value()));
				tiles.erase(it);
				anyRemovedOrPending = true;
			}
		}

		if (!anyRemovedOrPending)
			return;

		stats.bandInvalidations++;
		if (overlay && overlay->isVisible() && content && viewport) {
			const int scrollY = std::max(0, -content->y());
			const int firstVis = std::clamp(scrollY / kTileHeightDip, 0, maxBand);
			const int lastVis = std::clamp((scrollY + viewport->height() - 1) / kTileHeightDip, 0, maxBand);
			if (b1 >= firstVis && b0 <= lastVis) {
				if (renderingBand)
					scheduleDeferredOverlayUpdate();
				else
					overlay->update();
			}
		}
	}

	void invalidateBandsForWidget(QWidget *w, const QRect *extraOldRect = nullptr)
	{
		if (!active || !w || !content || !viewport)
			return;
		if (w != content && !content->isAncestorOf(w)) {
			invalidateAllBands();
			return;
		}
		const int contentH = content->height();
		if (contentH <= 0)
			return;

		const QRect prevTracked = trackedRectFor(w);
		const QRect curRaw = computeContentRect(w);
		updateTrackedRect(w);

		QRect curRect = curRaw;
		if (curRect.isEmpty())
			curRect = QRect(curRect.topLeft(), QSize(1, 1));
		// Pad slightly to cover QSS focus rings / borders / groupbox titles.
		curRect.adjust(0, -6, 0, 6);

		QRect combinedOld;
		if (prevTracked.isValid())
			combinedOld = prevTracked;
		if (extraOldRect && extraOldRect->isValid())
			combinedOld = combinedOld.isValid() ? combinedOld.united(*extraOldRect) : *extraOldRect;

		const int maxBand = (contentH - 1) / kTileHeightDip;
		const int curB0 = std::clamp(curRect.top() / kTileHeightDip, 0, maxBand);
		const int curB1 = std::clamp(curRect.bottom() / kTileHeightDip, 0, maxBand);

		if (combinedOld.isValid()) {
			QRect oldRect = combinedOld;
			if (oldRect.isEmpty())
				oldRect = QRect(oldRect.topLeft(), QSize(1, 1));
			oldRect.adjust(0, -6, 0, 6);
			const int oldB0 = std::clamp(oldRect.top() / kTileHeightDip, 0, maxBand);
			const int oldB1 = std::clamp(oldRect.bottom() / kTileHeightDip, 0, maxBand);
			if (oldB1 + 1 >= curB0 && curB1 + 1 >= oldB0) {
				invalidateBandRange(std::min(oldB0, curB0), std::max(oldB1, curB1), maxBand);
			} else {
				invalidateBandRange(oldB0, oldB1, maxBand);
				invalidateBandRange(curB0, curB1, maxBand);
			}
			return;
		}

		invalidateBandRange(curB0, curB1, maxBand);
	}

	qint64 currentFramePeriodUs() const
	{
		qreal hz = 60.0;
		if (viewport) {
			if (QScreen *scr = viewport->screen()) {
				const qreal r = scr->refreshRate();
				if (r >= 50.0 && r <= 240.0)
					hz = r;
			}
		}
		return static_cast<qint64>(std::llround(1000000.0 / hz));
	}

	void scheduleDeferredPrerender(int band, qreal dpr)
	{
		if (!active || renderingBand || band < 0)
			return;
		deferredPrerenderBand = band;
		deferredPrerenderDpr = dpr;
		deferredPrerenderEpoch = cacheEpoch;
		if (deferredPrerenderScheduled)
			return;
		deferredPrerenderScheduled = true;
		QPointer<AndroidScrollCacheController> self(this);
		QMetaObject::invokeMethod(
			this,
			[self]() {
				if (!self)
					return;
				self->runDeferredPrerender();
			},
			Qt::QueuedConnection);
	}

	void runDeferredPrerender()
	{
		if (!deferredPrerenderScheduled)
			return;
		deferredPrerenderScheduled = false;
		const int aheadBand = deferredPrerenderBand;
		const qreal dpr = deferredPrerenderDpr;
		const quint64 scheduledEpoch = deferredPrerenderEpoch;
		deferredPrerenderBand = -1;

		if (!active || renderingBand || fingerprinting || aheadBand < 0 || scheduledEpoch != cacheEpoch)
			return;
		if (!content || !viewport || !overlay || !overlay->isVisible())
			return;

		QPointer<AndroidScrollCacheController> self(this);
		if (!validateActiveState()) {
			if (self && active)
				deactivateAndRelease("prerender_invalid");
			return;
		}
		if (!self || !active || scheduledEpoch != cacheEpoch || tiles.contains(aheadBand))
			return;

		const int contentH = content->height();
		const QSize vpSize = viewport->size();
		if (contentH <= 0 || vpSize.isEmpty())
			return;
		if (cachedVpSize != vpSize || !qFuzzyCompare(cachedDpr, dpr) || cachedContentSize != content->size())
			return;

		const int scrollY = std::max(0, -content->y());
		const int maxBand = (contentH - 1) / kTileHeightDip;
		const int firstVis = std::clamp(scrollY / kTileHeightDip, 0, maxBand);
		const int lastVis = std::clamp((scrollY + vpSize.height() - 1) / kTileHeightDip, 0, maxBand);
		const int keepMin = std::max(0, firstVis - kPrerenderMarginBands);
		const int keepMax = std::min(maxBand, lastVis + kPrerenderMarginBands);
		if (aheadBand < keepMin || aheadBand > keepMax)
			return;

		// Budget check: rhiFlush() has already presented the current frame; allow the
		// deferred band prerender to use the idle window up to slightly past the next
		// VSync (the next 100%-hit frame only needs ~3ms to blit + swap, well inside
		// its own 8.33ms deadline) while skipping pathological multi-frame stalls.
		const qint64 framePeriodUs = currentFramePeriodUs();
		const qint64 postFlushBudgetUs = std::max<qint64>(2000, framePeriodUs + framePeriodUs / 5);
		const qint64 sincePaintStartUs =
			(lastPaintOverlayStartNs > 0)
				? std::max<qint64>(0, (monotonicNs() - lastPaintOverlayStartNs) / 1000LL)
				: 0;
		const bool withinCurrentFrame = (lastPaintOverlayStartNs > 0 && sincePaintStartUs < framePeriodUs);
		const qint64 effectiveElapsedUs = withinCurrentFrame ? sincePaintStartUs : 0;
		if (effectiveElapsedUs + emaSingleBandUs > postFlushBudgetUs) {
			if (scrollCacheDiagEnabled())
				stats.prerenderSkippedBudget++;
			return;
		}

		renderSingleBand(aheadBand, dpr, true);
		if (!self || !active)
			return;

		// If rendering the ahead band invalidated any currently visible band, schedule an
		// overlay repaint so the visible band updates promptly.
		for (int b = firstVis; b <= lastVis; ++b) {
			if (pendingOnscreenDirtyBands.contains(b) || !tiles.contains(b)) {
				scheduleDeferredOverlayUpdate();
				break;
			}
		}
	}

	QImage acquireTileBuffer(int physW, int physH, qreal dpr)
	{
		for (qsizetype i = tilePool.size() - 1; i >= 0; --i) {
			const QImage &cand = tilePool.at(i);
			if (!cand.isNull() && cand.width() == physW && cand.height() == physH &&
			    cand.format() == QImage::Format_ARGB32_Premultiplied && cand.isDetached()) {
				QImage reused = std::move(tilePool[i]);
				tilePool.removeAt(i);
				reused.setDevicePixelRatio(dpr);
				stats.poolHits++;
				return reused;
			}
		}
		QImage img(physW, physH, QImage::Format_ARGB32_Premultiplied);
		if (!img.isNull())
			img.setDevicePixelRatio(dpr);
		return img;
	}

	void recycleTileBuffer(QImage &&img)
	{
		if (img.isNull() || !active)
			return;
		if (tilePool.size() < kMaxPooledTileBuffers && img.isDetached())
			tilePool.push_back(std::move(img));
	}

	void clearTilesAndPool()
	{
		tiles.clear();
		tileFingerprints.clear();
		tilePool.clear();
	}

	QColor resolvedBackgroundColor() const
	{
		if (viewport) {
			const QColor c = viewport->palette().color(viewport->backgroundRole());
			if (c.isValid() && c.alpha() == 255)
				return c;
		}
		if (area) {
			const QColor c = area->palette().color(QPalette::Window);
			if (c.isValid() && c.alpha() == 255)
				return c;
		}
		return QColor(0x27, 0x2a, 0x33);
	}

	QColor resolvedScrollBarOuterBgColor(const QScrollBar *bar) const
	{
		if (bar) {
			for (const QWidget *p = bar->parentWidget(); p; p = p->parentWidget()) {
				const QColor c = p->palette().color(p->backgroundRole());
				if (c.isValid() && c.alpha() == 255)
					return c;
				if (p == area)
					break;
			}
		}
		return resolvedBackgroundColor();
	}

	void enableFastScrollBar(QScrollBar *bar, FastScrollBarState &st)
	{
		if (!bar || !active || !bar->isVisible() || !bar->isEnabled() || bar->isSliderDown() ||
		    bar->maximum() <= bar->minimum())
			return;
		if (!st.opaqueOverridden) {
			st.prevOpaqueAttr = bar->testAttribute(Qt::WA_OpaquePaintEvent);
			st.opaqueOverridden = true;
			bar->setAttribute(Qt::WA_OpaquePaintEvent, true);
		}
	}

	void restoreFastScrollBar(QScrollBar *bar, FastScrollBarState &st, bool scheduleRepaint)
	{
		if (!st.opaqueOverridden)
			return;
		st.opaqueOverridden = false;
		if (bar) {
			bar->setAttribute(Qt::WA_OpaquePaintEvent, st.prevOpaqueAttr);
			if (scheduleRepaint && bar->isVisible())
				bar->update();
		}
	}

	bool ensureScrollBarCache(QScrollBar *bar, FastScrollBarState &st)
	{
		if (!bar)
			return false;
		const QSize sz = bar->size();
		if (sz.isEmpty())
			return false;
		const qreal dpr = std::max(bar->devicePixelRatioF(), 1.0);
		if (st.cacheValid && st.cachedSize == sz && qFuzzyCompare(st.cachedDpr, dpr))
			return true;

		QStyle *style = bar->style();
		if (!style)
			return false;

		QStyleOptionSlider opt;
		opt.initFrom(bar);
		opt.orientation = bar->orientation();
		opt.minimum = bar->minimum();
		opt.maximum = bar->maximum();
		opt.sliderPosition = bar->sliderPosition();
		opt.sliderValue = bar->value();
		opt.singleStep = bar->singleStep();
		opt.pageStep = bar->pageStep();
		opt.upsideDown = bar->invertedAppearance();
		opt.subControls = QStyle::SC_All;
		opt.activeSubControls = QStyle::SC_None;
		if (opt.orientation == Qt::Horizontal)
			opt.state |= QStyle::State_Horizontal;

		const QRect barRect = bar->rect();
		QRect grooveRect = style->subControlRect(QStyle::CC_ScrollBar, &opt, QStyle::SC_ScrollBarGroove, bar);
		grooveRect = grooveRect.intersected(barRect);
		if (grooveRect.isEmpty())
			grooveRect = barRect;

		QRect sliderRect = style->subControlRect(QStyle::CC_ScrollBar, &opt, QStyle::SC_ScrollBarSlider, bar);
		sliderRect = sliderRect.intersected(grooveRect);

		const QColor outerBg = resolvedScrollBarOuterBgColor(bar);
		QColor grooveColor;
		QColor handleColor;

		// Sample the active QStyle/QSS once into a small 1x image so groove and handle colors
		// match any OBS theme (Yami Dark/Light/Acri/Rachni/Classic/System) accurately.
		const qint64 areaPx = static_cast<qint64>(sz.width()) * static_cast<qint64>(sz.height());
		if (areaPx > 0 && areaPx <= 65536) {
			QImage sample(sz, QImage::Format_ARGB32_Premultiplied);
			if (!sample.isNull()) {
				sample.fill(outerBg);
				QPointer<AndroidScrollCacheController> self(this);
				QPointer<QScrollBar> safeBar(bar);
				samplingScrollBar = true;
				{
					QPainter sp(&sample);
					style->drawComplexControl(QStyle::CC_ScrollBar, &opt, &sp, bar);
				}
				if (!self)
					return false;
				samplingScrollBar = false;
				if (!safeBar || !active)
					return false;

				if (!sliderRect.isEmpty() && sample.rect().contains(sliderRect.center())) {
					const QColor c = sample.pixelColor(sliderRect.center());
					if (c.isValid() && c.alpha() == 255)
						handleColor = c;
				}

				QPoint grooveSamplePt(-1, -1);
				if (bar->orientation() == Qt::Vertical) {
					if (!sliderRect.isEmpty() && grooveRect.bottom() - sliderRect.bottom() >= 4) {
						grooveSamplePt = QPoint(grooveRect.center().x(),
									(sliderRect.bottom() + grooveRect.bottom()) / 2);
					} else if (!sliderRect.isEmpty() && sliderRect.top() - grooveRect.top() >= 4) {
						grooveSamplePt = QPoint(grooveRect.center().x(),
									(grooveRect.top() + sliderRect.top()) / 2);
					} else {
						grooveSamplePt = QPoint(grooveRect.center().x(), grooveRect.top() + 1);
					}
				} else {
					if (!sliderRect.isEmpty() && grooveRect.right() - sliderRect.right() >= 4) {
						grooveSamplePt = QPoint((sliderRect.right() + grooveRect.right()) / 2,
									grooveRect.center().y());
					} else if (!sliderRect.isEmpty() && sliderRect.left() - grooveRect.left() >= 4) {
						grooveSamplePt = QPoint((grooveRect.left() + sliderRect.left()) / 2,
									grooveRect.center().y());
					} else {
						grooveSamplePt = QPoint(grooveRect.left() + 1, grooveRect.center().y());
					}
				}
				if (sample.rect().contains(grooveSamplePt)) {
					const QColor c = sample.pixelColor(grooveSamplePt);
					if (c.isValid() && c.alpha() == 255)
						grooveColor = c;
				}
			}
		}

		if (!grooveColor.isValid() || grooveColor.alpha() < 255)
			grooveColor = outerBg;

		if (!handleColor.isValid() || handleColor.alpha() < 255 || handleColor == grooveColor) {
			const QColor palMid = bar->palette().color(QPalette::Midlight);
			const QColor palBtn = bar->palette().color(QPalette::Button);
			if (palMid.isValid() && palMid.alpha() == 255 && palMid != grooveColor)
				handleColor = palMid;
			else if (palBtn.isValid() && palBtn.alpha() == 255 && palBtn != grooveColor)
				handleColor = palBtn;
			else
				handleColor = (grooveColor.lightness() < 128) ? grooveColor.lighter(155)
									      : grooveColor.darker(135);
		}

		const bool vertical = (bar->orientation() == Qt::Vertical);
		int insetCross = 2;
		if (!sliderRect.isEmpty()) {
			const int d0 = vertical ? (sliderRect.left() - grooveRect.left())
						: (sliderRect.top() - grooveRect.top());
			const int d1 = vertical ? (grooveRect.right() - sliderRect.right())
						: (grooveRect.bottom() - sliderRect.bottom());
			insetCross = std::clamp(std::min(d0, d1), 0, 4);
		}
		const int crossDim = vertical ? grooveRect.width() : grooveRect.height();
		if (crossDim - 2 * insetCross < 4)
			insetCross = std::max(0, (crossDim - 4) / 2);

		const int styleMinLen = style->pixelMetric(QStyle::PM_ScrollBarSliderMin, &opt, bar);
		const int minLen = std::clamp(styleMinLen > 0 ? styleMinLen : 28, 24, 48);

		st.cachedSize = sz;
		st.cachedDpr = dpr;
		st.grooveRect = grooveRect;
		st.outerBgColor = outerBg;
		st.grooveColor = grooveColor;
		st.handleColor = handleColor;
		st.handleInset = insetCross;
		st.minHandleLen = minLen;
		st.grooveRadius = std::min(4.0, std::min(grooveRect.width(), grooveRect.height()) * 0.5);
		st.handleRadius = std::min(3.0, std::max(1.0, (crossDim - 2 * insetCross) * 0.5));
		st.clearImages();
		st.cacheValid = true;
		return true;
	}

	bool fastPaintScrollBar(QScrollBar *bar, FastScrollBarState &st)
	{
		if (!bar || !active || activating || renderingBand || samplingScrollBar)
			return false;
		if (!bar->isEnabled() || bar->isSliderDown())
			return false;
		const int minVal = bar->minimum();
		const int maxVal = bar->maximum();
		const int range = maxVal - minVal;
		if (range <= 0)
			return false;

		if (!ensureScrollBarCache(bar, st))
			return false;

		const int pageStep = std::max(1, bar->pageStep());
		const bool vertical = (bar->orientation() == Qt::Vertical);
		const int grooveLen = vertical ? st.grooveRect.height() : st.grooveRect.width();
		const int inset = st.handleInset;
		const int usableLen = std::max(1, grooveLen - 2 * inset);
		const qint64 totalSpan = static_cast<qint64>(range) + static_cast<qint64>(pageStep);
		int handleLen = static_cast<int>((static_cast<qint64>(usableLen) * pageStep) / totalSpan);
		handleLen = std::clamp(handleLen, std::min(st.minHandleLen, usableLen), usableLen);
		const int travel = std::max(0, usableLen - handleLen);
		const int clampedVal = std::clamp(bar->value(), minVal, maxVal);
		const int rawOffset = static_cast<int>((static_cast<qint64>(clampedVal - minVal) * travel) / range);
		const int offset = bar->invertedAppearance() ? (travel - rawOffset) : rawOffset;

		QRectF handleRect;
		if (vertical) {
			const int x = st.grooveRect.left() + inset;
			const int w = std::max(2, st.grooveRect.width() - 2 * inset);
			const int y = st.grooveRect.top() + inset + offset;
			handleRect = QRectF(x, y, w, handleLen);
		} else {
			const int y = st.grooveRect.top() + inset;
			const int h = std::max(2, st.grooveRect.height() - 2 * inset);
			const int x = st.grooveRect.left() + inset + offset;
			handleRect = QRectF(x, y, handleLen, h);
		}

		QPainter painter(bar);
		if (!painter.isActive())
			return false;

		const QRect barRect = bar->rect();
		const qreal dpr = st.cachedDpr;
		const QTransform devT = painter.deviceTransform();
		const bool canPixelBlit = (devT.type() <= QTransform::TxScale) && qFuzzyCompare(devT.m11(), dpr) &&
					  qFuzzyCompare(devT.m22(), dpr) && painter.worldTransform().isIdentity();

		bool blitted = false;
		if (canPixelBlit) {
			const int barPhysW = std::max(1, static_cast<int>(std::ceil(barRect.width() * dpr)) + 1);
			const int barPhysH = std::max(1, static_cast<int>(std::ceil(barRect.height() * dpr)) + 1);

			if (st.grooveBgImg.isNull() || st.grooveBgImg.width() != barPhysW ||
			    st.grooveBgImg.height() != barPhysH) {
				QImage bgImg(barPhysW, barPhysH, QImage::Format_ARGB32_Premultiplied);
				if (!bgImg.isNull()) {
					bgImg.fill(st.outerBgColor);
					if (st.grooveColor != st.outerBgColor) {
						QPainter gp(&bgImg);
						gp.setPen(Qt::NoPen);
						const QRectF groovePhys(st.grooveRect.x() * dpr,
									st.grooveRect.y() * dpr,
									st.grooveRect.width() * dpr,
									st.grooveRect.height() * dpr);
						if (st.grooveRadius > 0.5) {
							gp.setRenderHint(QPainter::Antialiasing, true);
							gp.setBrush(st.grooveColor);
							gp.drawRoundedRect(groovePhys, st.grooveRadius * dpr,
									   st.grooveRadius * dpr);
						} else {
							gp.fillRect(groovePhys.toAlignedRect(), st.grooveColor);
						}
					}
					st.grooveBgImg = std::move(bgImg);
				}
			}

			const int handlePhysW = std::max(1, static_cast<int>(std::llround(handleRect.width() * dpr)));
			const int handlePhysH = std::max(1, static_cast<int>(std::llround(handleRect.height() * dpr)));
			const QSize handlePhysSize(handlePhysW, handlePhysH);

			if (st.handlePillImg.isNull() || st.cachedHandlePhysSize != handlePhysSize) {
				QImage pillImg(handlePhysW, handlePhysH, QImage::Format_ARGB32_Premultiplied);
				if (!pillImg.isNull()) {
					pillImg.fill(Qt::transparent);
					{
						QPainter hp(&pillImg);
						hp.setPen(Qt::NoPen);
						hp.setRenderHint(QPainter::Antialiasing, true);
						hp.setBrush(st.handleColor);
						const qreal hr = std::min(st.handleRadius * dpr,
									  std::min(handlePhysW, handlePhysH) * 0.5);
						hp.drawRoundedRect(QRectF(0.0, 0.0, handlePhysW, handlePhysH), hr, hr);
					}
					st.handlePillImg = std::move(pillImg);
					st.cachedHandlePhysSize = handlePhysSize;
				}
			}

			if (!st.grooveBgImg.isNull() && !st.handlePillImg.isNull()) {
				const int groovePhysLeft =
					std::max(0, static_cast<int>(std::llround(st.grooveRect.left() * dpr)));
				const int groovePhysTop =
					std::max(0, static_cast<int>(std::llround(st.grooveRect.top() * dpr)));
				const int groovePhysRight = std::min(
					barPhysW,
					static_cast<int>(std::llround((st.grooveRect.left() + st.grooveRect.width()) *
								      dpr)));
				const int groovePhysBottom = std::min(
					barPhysH,
					static_cast<int>(std::llround((st.grooveRect.top() + st.grooveRect.height()) *
								      dpr)));
				const int maxPhysX = std::max(groovePhysLeft, groovePhysRight - handlePhysW);
				const int maxPhysY = std::max(groovePhysTop, groovePhysBottom - handlePhysH);
				const int handlePhysX = std::clamp(
					static_cast<int>(std::llround(handleRect.x() * dpr)), groovePhysLeft,
					maxPhysX);
				const int handlePhysY = std::clamp(
					static_cast<int>(std::llround(handleRect.y() * dpr)), groovePhysTop,
					maxPhysY);
				// Floor-snap so x_phys=0 lands at floor(devT.dx()) <= devT.dx() and
				// barPhysW = ceil(w*dpr)+1 covers 100% of the widget's physical clip rect.
				const qreal snapDx = std::floor(devT.dx()) - devT.dx();
				const qreal snapDy = std::floor(devT.dy()) - devT.dy();

				painter.save();
				painter.setCompositionMode(QPainter::CompositionMode_Source);
				painter.setWorldTransform(
					QTransform(1.0 / dpr, 0.0, 0.0, 1.0 / dpr, snapDx / dpr, snapDy / dpr));
				painter.drawImage(QPoint(0, 0), st.grooveBgImg);
				painter.setCompositionMode(QPainter::CompositionMode_SourceOver);
				painter.drawImage(QPoint(handlePhysX, handlePhysY), st.handlePillImg);
				painter.restore();
				blitted = true;
			}
		}

		if (!blitted) {
			painter.setCompositionMode(QPainter::CompositionMode_Source);
			painter.fillRect(barRect, st.outerBgColor);

			painter.setCompositionMode(QPainter::CompositionMode_SourceOver);
			painter.setPen(Qt::NoPen);
			if (st.grooveColor != st.outerBgColor) {
				if (st.grooveRadius > 0.5) {
					painter.setRenderHint(QPainter::Antialiasing, true);
					painter.setBrush(st.grooveColor);
					painter.drawRoundedRect(QRectF(st.grooveRect), st.grooveRadius,
								st.grooveRadius);
				} else {
					painter.fillRect(st.grooveRect, st.grooveColor);
				}
			}

			painter.setRenderHint(QPainter::Antialiasing, true);
			painter.setBrush(st.handleColor);
			painter.drawRoundedRect(handleRect, st.handleRadius, st.handleRadius);
		}

		if (scrollCacheDiagEnabled())
			stats.fastScrollBarPaints++;
		return true;
	}

	bool validateActiveState(const char **rejectReason = nullptr, const char **rejectClass = nullptr,
				 bool forceRecheckEligibility = false)
	{
		auto reject = [&](const char *why) {
			if (rejectReason)
				*rejectReason = why;
			return false;
		};
		if (!area || !viewport || !overlay || !area->isVisible() || !viewport->isVisible())
			return reject("not_visible");
		if (!scroller)
			return reject("no_scroller");
		if (const QScroller::State st = scroller->state();
		    st != QScroller::Dragging && st != QScroller::Scrolling)
			return reject("scroller_inactive");
		if (area->inherits("OBSPropertiesView"))
			return reject("properties_view");
		syncScrollBarConnections();
		QWidget *curContent = area->widget();
		if (!curContent || !curContent->isVisible())
			return reject("no_content");
		if (curContent != content)
			attachContentFilter(curContent);
		// Reject content whose updates were explicitly disabled by the caller/parent.
		if (!content->updatesEnabled() || content->testAttribute(Qt::WA_UpdatesDisabled) ||
		    content->testAttribute(Qt::WA_ForceUpdatesDisabled))
			return reject("updates_disabled");
		if (content->x() != 0)
			return reject("x_offset");
		if (forceRecheckEligibility || !eligibilityChecked) {
			QPointer<AndroidScrollCacheController> self(this);
			recheckEligibility(rejectClass);
			if (!self || !scroller || !area || !viewport || !overlay || !content ||
			    area->widget() != content)
				return reject("eligibility_mutated");
			if (const QScroller::State stAfter = scroller->state();
			    stAfter != QScroller::Dragging && stAfter != QScroller::Scrolling)
				return reject("scroller_inactive");
		}
		if (!eligibleContent)
			return reject("dynamic_child");
		if (QGuiApplication::applicationState() != Qt::ApplicationActive)
			return reject("app_inactive");
		if (QInputMethod *im = QGuiApplication::inputMethod(); im && im->isVisible())
			return reject("ime_visible");
		if (isFocusInside(content))
			return reject("focus_input");
		const QScrollBar *vbar = area->verticalScrollBar();
		const QScrollBar *hbar = area->horizontalScrollBar();
		if (!vbar || vbar->maximum() <= vbar->minimum())
			return reject("not_vscrollable");
		if (hbar && hbar->value() != 0)
			return reject("hscrolled");
		if (viewport->size().isEmpty())
			return reject("empty_vp");
		return true;
	}

	void activateIfEligible()
	{
		if (active || renderingBand)
			return;
		QPointer<AndroidScrollCacheController> self(this);
		const char *why = nullptr;
		const char *rejectCls = nullptr;
		// Always re-verify dynamic eligibility on every scroll activation (catches mutations
		// made between scrolls such as QLabel::setMovie() or setGraphicsEffect()).
		if (!validateActiveState(&why, &rejectCls, /*forceRecheckEligibility=*/true)) {
			if (self && why && scrollCacheDiagEnabled()) {
				__android_log_print(ANDROID_LOG_INFO, "OBS-scroll-cache",
						    "ScrollCache skip: %s (%s)", why,
						    rejectCls ? rejectCls : "-");
			}
			return;
		}
		if (!self)
			return;

		// Ensure all descendants constructed after attach have typed signals bound and
		// fresh geometry snapshots before the first cached band is rendered.
		snapshotAllTrackedRectsAndSignals();

		active = true;
		cacheEpoch++;
		stats.reset();
		clearTilesAndPool();
		emaSingleBandUs = kInitialBandEmaUs;
		lastPaintOverlayStartNs = 0;
		deferredPrerenderScheduled = false;
		deferredPrerenderBand = -1;
		cachedVpSize = viewport->size();
		cachedDpr = std::max(viewport->devicePixelRatioF(), 1.0);
		cachedContentSize = content->size();
		lastScrollY = std::max(0, -content->y());
		scrollDirection = 1;

		QPointer<QWidget> expectedContent(content);
		activating = true;
		overlay->setGeometry(viewport->rect());
		overlay->raise();
		overlay->show();
		if (!self)
			return;
		activating = false;
		if (!active || !area || !viewport || !overlay || !expectedContent ||
		    area->widget() != expectedContent || content != expectedContent ||
		    !validateActiveState(nullptr, nullptr, /*forceRecheckEligibility=*/true)) {
			if (self)
				deactivateAndRelease("activate_mutated");
			return;
		}
		// Re-assert opacity after QStyleSheetStyle::polish() runs on show(), which otherwise
		// clears WA_OpaquePaintEvent under app-wide QWidget stylesheets. Opaque overlay on top
		// of content subtracts content from Qt's paint region via subtractOpaqueSiblings without
		// touching content's WA_UpdatesDisabled attribute.
		overlay->setAttribute(Qt::WA_StyledBackground, false);
		overlay->setAttribute(Qt::WA_OpaquePaintEvent, true);
		overlay->setAttribute(Qt::WA_NoSystemBackground, true);
		enableFastScrollBar(connectedVBar, vbarFastState);
		enableFastScrollBar(connectedHBar, hbarFastState);
		stationaryCheckTimer.start();
		overlay->update();
	}

	void deactivateAndRelease(const char *reason)
	{
		stationaryCheckTimer.stop();
		deferredUpdateScheduled = false;
		deferredPrerenderScheduled = false;
		deferredPrerenderBand = -1;
		lastPaintOverlayStartNs = 0;
		const bool wasActive = active;
		active = false;
		cacheEpoch++;
		invalidatedBandsDuringRender.clear();
		pendingOnscreenDirtyBands.clear();
		if (overlay && overlay->isVisible())
			overlay->hide();
		restoreFastScrollBar(connectedVBar, vbarFastState, wasActive);
		restoreFastScrollBar(connectedHBar, hbarFastState, wasActive);
		vbarFastState.clearImages();
		hbarFastState.clearImages();
		clearTilesAndPool();
		lastScrollY = -1;
		if (wasActive && scrollCacheDiagEnabled()) {
			if (stats.frames == 0) {
				__android_log_print(ANDROID_LOG_INFO, "OBS-scroll-cache",
						    "ScrollCache deactivate0: %s (abort=%lld inval=%lld ev=%d)", reason,
						    static_cast<long long>(stats.renderAborted),
						    static_cast<long long>(stats.bandInvalidations),
						    stats.lastAbortEventType);
			} else {
				const qint64 n = stats.frames;
				const qint64 totalTiles = stats.tilesRendered + stats.tilesPrerendered;
				__android_log_print(
					ANDROID_LOG_INFO, "OBS-scroll-cache",
					"ScrollCache %s: frames=%lld hits=%lld rendered=%lld prerender=%lld "
					"strips=%lld(max=%lld) pre_skip=%lld pool_hit=%lld inval=%lld abort=%lld "
					"max_tiles=%lld max_kb=%lld paint_us[avg=%lld max=%lld] blit_us[avg=%lld max=%lld] "
					"tile_us[avg=%lld max=%lld band=%d pre=%d] extra_paints[content=%lld vp=%lld area=%lld maxpx=%lld] sb_fast=%lld",
					reason, static_cast<long long>(n), static_cast<long long>(stats.cacheHits),
					static_cast<long long>(stats.tilesRendered),
					static_cast<long long>(stats.tilesPrerendered),
					static_cast<long long>(stats.stripRenders),
					static_cast<long long>(stats.stripUsMax),
					static_cast<long long>(stats.prerenderSkippedBudget),
					static_cast<long long>(stats.poolHits),
					static_cast<long long>(stats.bandInvalidations),
					static_cast<long long>(stats.renderAborted),
					static_cast<long long>(stats.maxTiles),
					static_cast<long long>(stats.maxBytes / 1024LL),
					static_cast<long long>(stats.paintUsSum / n),
					static_cast<long long>(stats.paintUsMax),
					static_cast<long long>(stats.blitUsSum / n),
					static_cast<long long>(stats.blitUsMax),
					static_cast<long long>(totalTiles > 0 ? stats.tileUsSum / totalTiles : 0),
					static_cast<long long>(stats.tileUsMax), stats.tileUsMaxBand,
					stats.tileUsMaxPrerender ? 1 : 0,
					static_cast<long long>(stats.contentPaints),
					static_cast<long long>(stats.vpPaints),
					static_cast<long long>(stats.areaPaints),
					static_cast<long long>(stats.areaPaintAreaMax),
					static_cast<long long>(stats.fastScrollBarPaints));
			}
		}
		stats.reset();
		if (wasActive && viewport && viewport->isVisible())
			viewport->update();
	}

	bool renderSingleBand(int band, qreal dpr, bool isPrerender)
	{
		if (renderingBand || !active || !content || !viewport)
			return false;
		const qint64 t0 = monotonicNs();

		const int contentH = content->height();
		const int bandTopDip = band * kTileHeightDip;
		const int bandHDip = std::min(kTileHeightDip, contentH - bandTopDip);
		const int bandWDip = viewport->width();
		if (bandWDip <= 0 || bandHDip <= 0)
			return false;

		const int maxBand = (contentH - 1) / kTileHeightDip;
		QVector<quint64> bandFp;
		if (!computeRangeBandFingerprints(band, band, maxBand, bandFp))
			return false;

		const int physW = std::max(1, static_cast<int>(std::ceil(bandWDip * dpr)) + 1);
		const int physH = std::max(1, static_cast<int>(std::ceil(bandHDip * dpr)));

		QImage img = acquireTileBuffer(physW, physH, dpr);
		if (img.isNull())
			return false;
		img.fill(resolvedBackgroundColor());

		const quint64 renderEpoch = cacheEpoch;
		QPointer<AndroidScrollCacheController> self(this);
		QPointer<QWidget> renderedContent(content);
		invalidatedBandsDuringRender.clear();
		renderingBand = true;

		// Paint viewport's styled background first so translucent content widgets match idle 1:1.
		// Guard with renderingBand/self/epoch so a re-entrant QProxyStyle::drawPrimitive(PE_Widget)
		// mutating or detaching content can never cause a null dereference or UAF.
		if (QStyle *vpStyle = viewport->style()) {
			QPainter bgPainter(&img);
			QStyleOption opt;
			opt.initFrom(viewport);
			opt.rect = QRect(0, 0, bandWDip, bandHDip);
			vpStyle->drawPrimitive(QStyle::PE_Widget, &opt, &bgPainter, viewport);
		}
		if (!self)
			return false;
		if (!active || !content || !viewport || content != renderedContent || renderEpoch != cacheEpoch ||
		    invalidatedBandsDuringRender.contains(band)) {
			renderingBand = false;
			invalidatedBandsDuringRender.clear();
			stats.renderAborted++;
			recycleTileBuffer(std::move(img));
			return false;
		}

		const QRect sourceBand(0, bandTopDip, std::min(bandWDip, renderedContent->width()), bandHDip);
		renderedContent->render(&img, QPoint(0, 0), QRegion(sourceBand),
					QWidget::DrawWindowBackground | QWidget::DrawChildren);
		if (!self)
			return false;
		renderingBand = false;

		const bool interrupted = !active || !content || !viewport || content != renderedContent ||
					 renderEpoch != cacheEpoch || invalidatedBandsDuringRender.contains(band);
		invalidatedBandsDuringRender.clear();
		if (interrupted) {
			stats.renderAborted++;
			recycleTileBuffer(std::move(img));
			return false;
		}

		tiles.insert(band, std::move(img));
		tileFingerprints.insert(band, bandFp[0]);
		updatePeakMemoryStats(0);

		const qint64 us = (monotonicNs() - t0) / 1000LL;
		const qint64 clampedSample = std::clamp(us, kMinBandEmaSampleUs, kMaxBandEmaSampleUs);
		emaSingleBandUs = (emaSingleBandUs * 3 + clampedSample) / 4;

		if (scrollCacheDiagEnabled()) {
			if (isPrerender)
				stats.tilesPrerendered++;
			else
				stats.tilesRendered++;
			stats.tileUsSum += us;
			if (us > stats.tileUsMax) {
				stats.tileUsMax = us;
				stats.tileUsMaxBand = band;
				stats.tileUsMaxPrerender = isPrerender;
			}
		}
		return true;
	}

	bool renderBandStrip(int startBand, int endBand, qreal dpr)
	{
		if (renderingBand || !active || !content || !viewport)
			return false;
		const qint64 t0 = monotonicNs();

		const int stripTopDip = startBand * kTileHeightDip;
		const int contentH = content->height();
		const int stripBottomDip = std::min(contentH, (endBand + 1) * kTileHeightDip);
		const int stripHDip = stripBottomDip - stripTopDip;
		const int bandWDip = viewport->width();
		if (bandWDip <= 0 || stripHDip <= 0)
			return false;

		const int maxBand = (contentH - 1) / kTileHeightDip;
		QVector<quint64> stripFps;
		if (!computeRangeBandFingerprints(startBand, endBand, maxBand, stripFps))
			return false;

		const int physW = std::max(1, static_cast<int>(std::ceil(bandWDip * dpr)) + 1);
		const int fullBandPhysH = std::max(1, static_cast<int>(std::llround(kTileHeightDip * dpr)));
		const int stripPhysH = std::max(1, static_cast<int>(std::ceil(stripHDip * dpr)));

		// Keep strip strictly stack-local so any re-entrant clearTilesAndPool()/deactivateAndRelease()
		// triggered during content->render() can never free the paint target out from under QPainter.
		QImage strip(physW, stripPhysH, QImage::Format_ARGB32_Premultiplied);
		if (strip.isNull())
			return false;
		strip.setDevicePixelRatio(dpr);
		strip.fill(resolvedBackgroundColor());

		const quint64 renderEpoch = cacheEpoch;
		QPointer<AndroidScrollCacheController> self(this);
		QPointer<QWidget> renderedContent(content);
		invalidatedBandsDuringRender.clear();
		renderingBand = true;

		if (QStyle *vpStyle = viewport->style()) {
			QPainter bgPainter(&strip);
			QStyleOption opt;
			opt.initFrom(viewport);
			opt.rect = QRect(0, 0, bandWDip, stripHDip);
			vpStyle->drawPrimitive(QStyle::PE_Widget, &opt, &bgPainter, viewport);
		}
		if (!self)
			return false;
		if (!active || !content || !viewport || content != renderedContent || renderEpoch != cacheEpoch) {
			renderingBand = false;
			invalidatedBandsDuringRender.clear();
			stats.renderAborted++;
			return false;
		}

		const QRect sourceStrip(0, stripTopDip, std::min(bandWDip, renderedContent->width()), stripHDip);
		renderedContent->render(&strip, QPoint(0, 0), QRegion(sourceStrip),
					QWidget::DrawWindowBackground | QWidget::DrawChildren);
		if (!self)
			return false;
		renderingBand = false;

		if (!active || !content || !viewport || content != renderedContent || renderEpoch != cacheEpoch) {
			invalidatedBandsDuringRender.clear();
			stats.renderAborted++;
			return false;
		}

		const qsizetype rowBytes = strip.bytesPerLine();
		bool allBandsClean = true;
		for (int b = startBand; b <= endBand; ++b) {
			if (invalidatedBandsDuringRender.contains(b)) {
				stats.renderAborted++;
				allBandsClean = false;
				continue;
			}
			const int srcRow = (b - startBand) * fullBandPhysH;
			const int bandHDip = std::min(kTileHeightDip, contentH - b * kTileHeightDip);
			const int bandPhysH = std::min(stripPhysH - srcRow,
						       std::max(1, static_cast<int>(std::ceil(bandHDip * dpr))));
			if (bandPhysH <= 0 || srcRow < 0 || srcRow + bandPhysH > stripPhysH)
				continue;

			QImage tile = acquireTileBuffer(physW, bandPhysH, dpr);
			if (tile.isNull()) {
				allBandsClean = false;
				break;
			}
			if (tile.bytesPerLine() == rowBytes) {
				std::memcpy(tile.bits(), strip.constScanLine(srcRow),
					    static_cast<size_t>(rowBytes) * static_cast<size_t>(bandPhysH));
			} else {
				const size_t copyBytes =
					static_cast<size_t>(std::min(tile.bytesPerLine(), strip.bytesPerLine()));
				for (int y = 0; y < bandPhysH; ++y)
					std::memcpy(tile.scanLine(y), strip.constScanLine(srcRow + y), copyBytes);
			}
			tiles.insert(b, std::move(tile));
			tileFingerprints.insert(b, stripFps[b - startBand]);
		}
		// Account for true peak memory while local strip is still alive alongside sliced tiles.
		updatePeakMemoryStats(strip.sizeInBytes());
		invalidatedBandsDuringRender.clear();

		const qint64 us = (monotonicNs() - t0) / 1000LL;
		const int count = endBand - startBand + 1;
		if (scrollCacheDiagEnabled()) {
			stats.stripRenders++;
			stats.stripUsMax = std::max(stats.stripUsMax, us);
			stats.tilesRendered += count;
			stats.tileUsSum += us;
			if (us > stats.tileUsMax) {
				stats.tileUsMax = us;
				stats.tileUsMaxBand = startBand;
				stats.tileUsMaxPrerender = false;
			}
		}
		return allBandsClean;
	}

	QPointer<QScrollArea> area;
	QPointer<QWidget> viewport;
	QPointer<QWidget> content;
	QPointer<QScroller> scroller;
	QPointer<ScrollCacheOverlay> overlay;
	QPointer<QScrollBar> connectedVBar;
	QPointer<QScrollBar> connectedHBar;
	QVector<QMetaObject::Connection> vbarConns;
	QVector<QMetaObject::Connection> hbarConns;
	FastScrollBarState vbarFastState;
	FastScrollBarState hbarFastState;
	QTimer stationaryCheckTimer;
	QHash<int, QImage> tiles;
	QHash<int, quint64> tileFingerprints;
	QVector<QImage> tilePool;
	QHash<QObject *, WatchedEntry> watchedWidgets;
	QSet<int> invalidatedBandsDuringRender;
	QSet<int> pendingOnscreenDirtyBands;
	QSize cachedVpSize;
	QSize cachedContentSize;
	qreal cachedDpr = 1.0;
	quint64 cacheEpoch = 0;
	qint64 emaSingleBandUs = kInitialBandEmaUs;
	qint64 lastPaintOverlayStartNs = 0;
	int deferredPrerenderBand = -1;
	qreal deferredPrerenderDpr = 1.0;
	quint64 deferredPrerenderEpoch = 0;
	int lastScrollY = -1;
	int scrollDirection = 1;
	bool active = false;
	bool activating = false;
	bool renderingBand = false;
	bool samplingScrollBar = false;
	bool fingerprinting = false;
	bool deferredUpdateScheduled = false;
	bool deferredPrerenderScheduled = false;
	bool eligibilityChecked = false;
	bool eligibleContent = false;
	Stats stats;
};

void ScrollCacheOverlay::paintEvent(QPaintEvent *event)
{
	if (!controller)
		return;
	QPainter painter(this);
	controller->paintOverlay(painter, event ? event->region() : QRegion(rect()));
}

} // namespace

void obsAndroidAttachScrollCache(QAbstractScrollArea *area, QScroller *scroller)
{
	auto *scrollArea = qobject_cast<QScrollArea *>(area);
	if (!scrollArea || !scroller || !scrollArea->viewport())
		return;
	// Safe fallback for complex/plugin property views that dynamically rebuild their form.
	if (scrollArea->inherits("OBSPropertiesView"))
		return;
	if (scrollArea->property(kScrollCacheProp).toBool())
		return;
	scrollArea->setProperty(kScrollCacheProp, true);
	new AndroidScrollCacheController(scrollArea, scroller);
}

void obsAndroidScheduleScrollCacheWarmup(QScrollArea *area)
{
	if (!area || area->inherits("OBSPropertiesView") || !area->viewport())
		return;
	auto *dlg = qobject_cast<QDialog *>(area->window());
	if (!dlg || dlg->property(kScrollWarmupDoneProp).toBool() || area->property(kScrollWarmupPendingProp).toBool())
		return;
	area->setProperty(kScrollWarmupPendingProp, true);

	QPointer<QScrollArea> safeArea(area);
	QPointer<QDialog> safeDlg(dlg);
	QTimer::singleShot(kWarmupDelayMs, area, [safeArea, safeDlg]() {
		if (safeArea)
			safeArea->setProperty(kScrollWarmupPendingProp, false);
		if (!safeArea || !safeDlg || safeDlg->property(kScrollWarmupDoneProp).toBool())
			return;
		if (!safeArea->isVisible() || !safeDlg->isVisible())
			return;
		if (QGuiApplication::applicationState() != Qt::ApplicationActive)
			return;
		QWidget *vp = safeArea->viewport();
		QWidget *content = safeArea->widget();
		if (!vp || !vp->isVisible() || !content || !content->isVisible() || !content->updatesEnabled())
			return;
		if (QScroller::hasScroller(vp)) {
			if (const QScroller *sc = QScroller::scroller(vp); sc && sc->state() != QScroller::Inactive)
				return;
		}
		if (hasUnsupportedDynamicDescendant(content))
			return;
		QImage tiny(1, 1, QImage::Format_ARGB32_Premultiplied);
		if (tiny.isNull())
			return;
		safeDlg->setProperty(kScrollWarmupDoneProp, true);
		const qint64 t0 = scrollCacheDiagEnabled() ? monotonicNs() : 0;
		content->render(&tiny, QPoint(0, 0), QRegion(0, 0, 1, 1), QWidget::DrawWindowBackground);
		if (scrollCacheDiagEnabled()) {
			__android_log_print(ANDROID_LOG_INFO, "OBS-scroll-cache", "ScrollCache warmup: done (%lld us)",
					    static_cast<long long>((monotonicNs() - t0) / 1000LL));
		}
	});
}

#endif
