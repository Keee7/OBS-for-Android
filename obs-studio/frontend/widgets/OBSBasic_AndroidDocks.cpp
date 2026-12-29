/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "OBSBasic.hpp"

#include <qt-wrappers.hpp>
#include "AudioMixer.hpp"
#include "OBSAndroidDisplay.hpp"
#include "OBSBasicControls.hpp"
#include <utility/OBSAndroidUpdateCoalescer.hpp>
#include <utility/android-layout-policy.hpp>
#include <utility/android-window-fit.hpp>
#include <QApplication>
#include <QDockWidget>
#include <QInputMethod>
#include <QMouseEvent>
#include <QResizeEvent>
#include <QRubberBand>
#include <QScreen>
#include <QTimer>
#include <QToolBar>
#include <QToolButton>
#include <QWindow>
#include <memory>

void OBSBasic::ConnectAndroidScreenSignals(QScreen *scr)
{
	if (!scr || scr == androidObservedScreen)
		return;
	QObject::disconnect(androidScreenGeoConn);
	QObject::disconnect(androidScreenOrientConn);
	androidObservedScreen = scr;
	androidScreenGeoConn =
		connect(scr, &QScreen::availableGeometryChanged, this, [this](const QRect &geometry) {
			if (androidLayoutResizeTimer && (!isVisible() || geometry.size() != androidDockViewport))
				androidLayoutResizeTimer->start();
		});
	androidScreenOrientConn = connect(scr, &QScreen::orientationChanged, this, [this] {
		UpdateAndroidSafeAreaMargins();
		if (androidLayoutResizeTimer)
			androidLayoutResizeTimer->start();
	});
}

void OBSBasic::ConnectAndroidWindowSignals()
{
	if (QWindow *wh = windowHandle(); wh && wh != androidObservedWindow) {
		if (androidObservedWindow)
			androidObservedWindow->removeEventFilter(this);
		androidObservedWindow = wh;
		wh->installEventFilter(this);
		connect(wh, &QWindow::safeAreaMarginsChanged, this, [this] {
			if (UpdateAndroidSafeAreaMargins() && androidLayoutResizeTimer)
				androidLayoutResizeTimer->start();
		});
		connect(wh, &QWindow::visibleChanged, this, [this](bool visible) {
			if (!visible)
				return;
			ScheduleAndroidWindowRefresh();
			if (androidLayoutResizeTimer)
				androidLayoutResizeTimer->start();
		});
		connect(wh, &QWindow::screenChanged, this, [this](QScreen *scr) {
			ConnectAndroidScreenSignals(scr);
			UpdateAndroidSafeAreaMargins();
			if (androidLayoutResizeTimer)
				androidLayoutResizeTimer->start();
		});
	}
}

void OBSBasic::ScheduleAndroidWindowRefresh()
{
	if (androidWindowRefreshPending)
		return;
	androidWindowRefreshPending = true;
	QMetaObject::invokeMethod(
		this,
		[this] {
			androidWindowRefreshPending = false;
			if (isVisible()) {
				UpdateAndroidSafeAreaMargins();
				update();
			}
		},
		Qt::QueuedConnection);
}

bool OBSBasic::UpdateAndroidSafeAreaMargins()
{
	ConnectAndroidWindowSignals();
	// Wait until the native QtWindow exists so ObsWindowInsetsHost subtracts the
	// QtWindow's own offset inside DecorView instead of applying raw root insets twice.
	QWindow *wh = windowHandle();
	if (!wh || !wh->handle())
		return false;
	const QMargins insets = obsAndroidWindowSafeMargins(this);
	if (contentsMargins() != insets) {
		setContentsMargins(insets);
		obsAndroidDisplayLog("Android safe area margins: l=%d t=%d r=%d b=%d", insets.left(), insets.top(),
				     insets.right(), insets.bottom());
		return true;
	}
	return false;
}

void OBSBasic::InitAndroidResponsiveLayout()
{
	setDockOptions(dockOptions() & ~(QMainWindow::AnimatedDocks | QMainWindow::GroupedDragging));
	setTabPosition(Qt::AllDockWidgetAreas, QTabWidget::South);
	setStyleSheet(styleSheet() + QStringLiteral("\nOBSBasic::separator { width: 10px; height: 10px; }"));
	androidLayoutResizeTimer = new QTimer(this);
	androidLayoutResizeTimer->setSingleShot(true);
	androidLayoutResizeTimer->setInterval(120);
	connect(androidLayoutResizeTimer, &QTimer::timeout, this, [this] {
		if (ResizeAndroidDocks() && isVisible())
			update();
	});
	androidDockIndicatorCoalescer = new OBSAndroidUpdateCoalescer(
		OBSAndroidUpdateCoalescer::Policy::FrameAligned, 0,
		[this]() {
			if (!androidDraggedDock)
				return;
			if (androidDockDropIndicatorPendingVisible) {
				if (!androidDockDropIndicator)
					androidDockDropIndicator = new QRubberBand(QRubberBand::Rectangle, this);
				if (androidDockDropIndicator->geometry() != androidDockDropIndicatorPendingRect)
					androidDockDropIndicator->setGeometry(androidDockDropIndicatorPendingRect);
				if (androidDockDropIndicator->isHidden()) {
					androidDockDropIndicator->show();
					androidDockDropIndicator->raise();
				}
			} else if (androidDockDropIndicator && !androidDockDropIndicator->isHidden()) {
				androidDockDropIndicator->hide();
			}
		},
		this);
	androidDockIndicatorCoalescer->setTarget(this);
	ConnectAndroidScreenSignals(screen());
	androidMainDocks = {ui->scenesDock, ui->sourcesDock, ui->mixerDock, ui->transitionsDock, controlsDock};
	for (QDockWidget *dock : androidMainDocks) {
		dock->setMinimumSize(0, 0);
		if (dock->isFloating())
			dock->setFloating(false);
		dock->installEventFilter(this);
	}
	if (statsDock) {
		statsDock->setMinimumSize(0, 0);
		if (statsDock->isFloating())
			statsDock->setFloating(false);
		statsDock->setVisible(false);
		statsDock->installEventFilter(this);
	}
	connect(controlsDock, &QDockWidget::dockLocationChanged, this, [this] {
		androidLayoutResizeTimer->start();
	});
	connect(QGuiApplication::inputMethod(), &QInputMethod::visibleChanged, this, [this] {
		if (!QGuiApplication::inputMethod()->isVisible())
			androidLayoutResizeTimer->start();
	});
	auto *sessionSaveTimer = new QTimer(this);
	sessionSaveTimer->setSingleShot(true);
	sessionSaveTimer->setInterval(2000);
	connect(sessionSaveTimer, &QTimer::timeout, this, [this] { SaveAndroidSessionState(); });
	auto wasSuspended = std::make_shared<bool>(false);
	connect(qApp, &QGuiApplication::applicationStateChanged, this,
		[this, sessionSaveTimer, wasSuspended](Qt::ApplicationState state) {
			if (state == Qt::ApplicationSuspended || state == Qt::ApplicationHidden) {
				*wasSuspended = true;
				sessionSaveTimer->stop();
				SyncAndroidKeepAlive();
				SaveAndroidSessionState();
				return;
			}
			if (state == Qt::ApplicationInactive) {
				// Sync keep-alive right away in case a third-party obs_output started
				// while primary streaming/capture was idle.
				SyncAndroidKeepAlive();
				// Debounce save so brief focus switches with floating windows do not
				// stall the GUI thread with synchronous JSON/INI disk writes.
				if (!sessionSaveTimer->isActive())
					sessionSaveTimer->start();
				return;
			}
			if (state == Qt::ApplicationActive) {
				sessionSaveTimer->stop();
				if (*wasSuspended && isVisible())
					ScheduleAndroidWindowRefresh();
				*wasSuspended = false;
			}
		});
	ensurePolished();
	UpdateAndroidSafeAreaMargins();
}

void OBSBasic::RestoreAndroidInitialDockLayout()
{
	const auto *display = screen();
	const QSize available = display ? display->availableGeometry().size() : size();
	if (!available.isEmpty() && size() != available)
		resize(available);

	const bool phone =
		!available.isEmpty() && OBSAndroidLayout::phoneLandscape(available.width(), available.height(), false);
	const char *dockStateStr = config_get_string(App()->GetUserConfig(), "BasicWindow", "DockState");
	if (phone) {
		if (dockStateStr && *dockStateStr) {
			androidRegularDockLayout = QByteArray::fromBase64(QByteArray(dockStateStr));
		} else {
			androidRegularDockLayout = startingDockLayout;
			for (QDockWidget *dock : androidMainDocks)
				dock->setVisible(true);
		}
		SetAndroidPhoneDockLayout(true);
	} else {
		if (!dockStateStr) {
			on_resetDocks_triggered(true);
		} else {
			const QByteArray dockState = QByteArray::fromBase64(QByteArray(dockStateStr));
			const bool restored = restoreState(dockState);
			androidRestoredDockState = restored;
			if (!restored)
				on_resetDocks_triggered(true);
		}
		on_lockDocks_toggled(ui->lockDocks->isChecked());
	}
	androidLayoutInitialized = true;
}

void OBSBasic::SaveAndroidDockState(config_t *userCfg)
{
	if (!userCfg)
		return;

	const bool phone = !androidRegularDockLayout.isEmpty();
	const QByteArray currentState = saveState();
	if (phone) {
		if (OBSAndroidLayout::phoneLandscape(width(), height(), false)) {
			config_set_string(userCfg, "BasicWindow", "AndroidPhoneDockState",
					  currentState.toBase64().constData());
			if (!androidDockViewport.isEmpty()) {
				config_set_int(userCfg, "BasicWindow", "AndroidPhoneDockViewportW",
					       androidDockViewport.width());
				config_set_int(userCfg, "BasicWindow", "AndroidPhoneDockViewportH",
					       androidDockViewport.height());
			}
		}
		config_set_string(userCfg, "BasicWindow", "DockState",
				  androidRegularDockLayout.toBase64().constData());
	} else {
		config_set_string(userCfg, "BasicWindow", "DockState", currentState.toBase64().constData());
		if (!androidDockViewport.isEmpty()) {
			config_set_int(userCfg, "BasicWindow", "AndroidDockViewportW", androidDockViewport.width());
			config_set_int(userCfg, "BasicWindow", "AndroidDockViewportH", androidDockViewport.height());
		}
	}
}

void OBSBasic::SaveAndroidSessionState()
{
	if (!androidLayoutInitialized || !loaded || isClosing())
		return;

	SaveProjectNow();

	config_t *userCfg = App()->GetUserConfig();
	if (!userCfg)
		return;

	if (isVisible()) {
		config_set_string(userCfg, "BasicWindow", "geometry", saveGeometry().toBase64().constData());
	}

	SaveAndroidDockState(userCfg);

	config_set_bool(userCfg, "BasicWindow", "PreviewEnabled", previewEnabled);
	config_set_bool(userCfg, "BasicWindow", "AlwaysOnTop", ui->actionAlwaysOnTop->isChecked());
	config_set_bool(userCfg, "BasicWindow", "SceneDuplicationMode", sceneDuplicationMode);
	config_set_bool(userCfg, "BasicWindow", "SwapScenesMode", swapScenesMode);
	config_set_bool(userCfg, "BasicWindow", "EditPropertiesMode", editPropertiesMode);
	config_set_bool(userCfg, "BasicWindow", "PreviewProgramMode", IsPreviewProgramMode());
	config_set_bool(userCfg, "BasicWindow", "DocksLocked", ui->lockDocks->isChecked());
	config_set_bool(userCfg, "BasicWindow", "SideDocks", ui->sideDocks->isChecked());
	config_save_safe(userCfg, "tmp", nullptr);

	if (config_t *appCfg = App()->GetAppConfig()) {
		config_set_int(appCfg, "General", "LastVersion", LIBOBS_API_VER);
		config_save_safe(appCfg, "tmp", nullptr);
	}
	if (activeConfiguration)
		config_save_safe(activeConfiguration, "tmp", nullptr);
	obsAndroidDisplayLog("Android session state saved (phone=%d, viewport=%dx%d)",
			     int(!androidRegularDockLayout.isEmpty()), androidDockViewport.width(),
			     androidDockViewport.height());
}

void OBSBasic::resizeEvent(QResizeEvent *event)
{
	OBSMainWindow::resizeEvent(event);
	// Coalesce live freeform resizing. Nothing runs periodically or per frame.
	if (androidLayoutResizeTimer)
		androidLayoutResizeTimer->start();
}

void OBSBasic::SetAndroidPhoneDockLayout(bool phone)
{
	struct RestoreGuard {
		bool &flag;
		bool prev;
		explicit RestoreGuard(bool &f) : flag(f), prev(f) { flag = true; }
		~RestoreGuard() { flag = prev; }
	} restoreGuard(androidRestoringDockLayout);

	CancelAndroidDockDrag();
	// Dismiss any open popup menu before switching between phone and tablet dock
	// layouts so popups never linger at stale anchor coordinates or get buried
	// behind the main window while restoreState() updates focus.
	while (QWidget *popup = QApplication::activePopupWidget()) {
		popup->close();
		if (QApplication::activePopupWidget() == popup)
			popup->hide();
		if (QApplication::activePopupWidget() == popup)
			break;
	}
	// Trim vertical padding to leave room for the mixer and status bar.
	const QString compactInputs = phone ? QStringLiteral(
		"QPushButton, QComboBox, QSpinBox { padding-top: 2px; padding-bottom: 2px; }") : QString();
	ui->transitionsFrame->setStyleSheet(compactInputs);
	controlsDock->widget()->setStyleSheet(compactInputs);
	ui->statusbar->SetAndroidPhoneLayout(phone);
	// The source name can shrink on phones while its action buttons remain reachable.
	ui->contextSourceLabel->setMinimumWidth(phone ? 48 : ui->contextSourceLabel->maximumWidth());
	// Put the transition and its duration on one row to keep the mixer meter visible.
	if (phone) {
		ui->verticalLayout_8->removeWidget(ui->transitions);
		ui->horizontalLayout_3->insertWidget(0, ui->transitions, 1);
	} else {
		ui->horizontalLayout_3->removeWidget(ui->transitions);
		ui->verticalLayout_8->insertWidget(0, ui->transitions);
	}

	if (auto *mixer = qobject_cast<AudioMixer *>(ui->mixerDock->widget()))
		mixer->setPhoneLayout(phone);

	if (!phone) {
		// Never overwrite the saved phone-landscape dock state after the window has
		// already been resized to a transient portrait or non-phone viewport.
		if (OBSAndroidLayout::phoneLandscape(width(), height(), false)) {
			if (config_t *userCfg = App()->GetUserConfig()) {
				config_set_string(userCfg, "BasicWindow", "AndroidPhoneDockState",
						  saveState().toBase64().constData());
			}
		}
		restoreState(androidRegularDockLayout);
		androidRegularDockLayout.clear();
		on_lockDocks_toggled(ui->lockDocks->isChecked());
		return;
	}

	if (androidRegularDockLayout.isEmpty())
		androidRegularDockLayout = saveState();
	setTabPosition(Qt::AllDockWidgetAreas, QTabWidget::South);
	const char *phoneStateStr =
		config_get_string(App()->GetUserConfig(), "BasicWindow", "AndroidPhoneDockState");
	if (phoneStateStr && *phoneStateStr) {
		const QByteArray phoneState = QByteArray::fromBase64(QByteArray(phoneStateStr));
		if (restoreState(phoneState)) {
			for (QDockWidget *dock : androidMainDocks) {
				if (dock->isFloating())
					dock->setFloating(false);
			}
			if (statsDock) {
				if (statsDock->isFloating())
					statsDock->setFloating(false);
				statsDock->setVisible(false);
			}
			for (const auto &extra : extraDocks) {
				if (!extra)
					continue;
				if (extra->isFloating())
					extra->setFloating(false);
				extra->setMinimumSize(0, 0);
				const Qt::DockWidgetArea a = dockWidgetArea(extra.get());
				if (ui->mixerDock && (a == Qt::BottomDockWidgetArea || a == Qt::TopDockWidgetArea ||
						      a == Qt::NoDockWidgetArea)) {
					tabifyDockWidget(ui->mixerDock, extra.get());
				}
			}
			if (ui->mixerDock && !ui->mixerDock->isHidden())
				ui->mixerDock->raise();
			androidRestoredPhoneDockState = true;
			on_lockDocks_toggled(ui->lockDocks->isChecked());
			return;
		}
	}
	androidRestoredPhoneDockState = false;
	ApplyDefaultAndroidPhoneDockLayout();
	on_lockDocks_toggled(ui->lockDocks->isChecked());
}

void OBSBasic::ConfigureAndroidExtraDock(QDockWidget *dock)
{
	if (!dock)
		return;
	dock->setMinimumSize(0, 0);
	if (QWidget *content = dock->widget()) {
		content->setMinimumWidth(0);
		QSizePolicy sp = content->sizePolicy();
		if (sp.horizontalPolicy() == QSizePolicy::Fixed || sp.horizontalPolicy() == QSizePolicy::Minimum) {
			sp.setHorizontalPolicy(QSizePolicy::Preferred);
			content->setSizePolicy(sp);
		}
	}
	if (dock->isFloating())
		dock->setFloating(false);
	dock->installEventFilter(this);

	/* Safety net: never allow third-party plugin code to detach a dock into a separate
	 * native Android window (which destroys the EGL surface and crashes QRhiGles2). */
	connect(dock, &QDockWidget::topLevelChanged, this, [dock](bool floating) {
		if (floating) {
			blog(LOG_WARNING, "[android-docks] Blocked floating state on extra dock '%s'",
			     QT_TO_UTF8(dock->objectName()));
			dock->setFloating(false);
		}
	});
	connect(dock, &QDockWidget::visibilityChanged, this, [this, dock](bool visible) {
		if (visible) {
			if (dock->isFloating())
				dock->setFloating(false);
			const Qt::DockWidgetArea a = dockWidgetArea(dock);
			if (!androidRegularDockLayout.isEmpty() && ui->mixerDock &&
			    (a == Qt::BottomDockWidgetArea || a == Qt::TopDockWidgetArea ||
			     a == Qt::NoDockWidgetArea)) {
				tabifyDockWidget(ui->mixerDock, dock);
			}
			dock->raise();
			if (androidLayoutResizeTimer)
				androidLayoutResizeTimer->start();
		}
	});

	if (ui->mixerDock) {
		tabifyDockWidget(ui->mixerDock, dock);
		if (!ui->mixerDock->isHidden())
			ui->mixerDock->raise();
	}
}

void OBSBasic::ApplyDefaultAndroidPhoneDockLayout()
{
	QList<bool> shown;
	for (QDockWidget *dock : androidMainDocks) {
		shown.append(!dock->isHidden());
		removeDockWidget(dock);
	}
	if (!androidLayoutInitialized || !shown.contains(true))
		shown.fill(true);

	setTabPosition(Qt::AllDockWidgetAreas, QTabWidget::South);

	addDockWidget(Qt::LeftDockWidgetArea, androidMainDocks[0]);
	splitDockWidget(androidMainDocks[0], androidMainDocks[1], Qt::Vertical);
	addDockWidget(Qt::RightDockWidgetArea, androidMainDocks[2]);
	splitDockWidget(androidMainDocks[2], androidMainDocks[4], Qt::Vertical);
	tabifyDockWidget(androidMainDocks[2], androidMainDocks[3]);
	for (const auto &extra : extraDocks) {
		if (!extra)
			continue;
		if (extra->isFloating())
			extra->setFloating(false);
		extra->setMinimumSize(0, 0);
		tabifyDockWidget(androidMainDocks[2], extra.get());
	}

	for (qsizetype i = 0; i < androidMainDocks.size(); ++i)
		androidMainDocks[i]->setVisible(shown[i]);
	if (!androidMainDocks[2]->isHidden())
		androidMainDocks[2]->raise();
}

void OBSBasic::CancelAndroidDockDrag()
{
	if (androidDockIndicatorCoalescer)
		androidDockIndicatorCoalescer->cancel();
	androidDockDropIndicatorPendingVisible = false;
	androidDockDropIndicatorPendingRect = QRect();
	androidDraggedDock.clear();
	if (androidDockDropIndicator)
		androidDockDropIndicator->hide();
}

void OBSBasic::UpdateAndroidControlColumns(bool phone)
{
	const Qt::DockWidgetArea area = dockWidgetArea(controlsDock);
	const bool side = area == Qt::LeftDockWidgetArea || area == Qt::RightDockWidgetArea;
	if (auto *controls = qobject_cast<OBSBasicControls *>(controlsDock->widget()))
		controls->setAndroidColumnCount(phone || !side ? 2 : 1);
}

bool OBSBasic::eventFilter(QObject *watched, QEvent *event)
{
	const auto type = event->type();
	if (androidObservedWindow && watched == androidObservedWindow) {
		if (type == QEvent::Expose && androidObservedWindow->isExposed()) {
			ScheduleAndroidWindowRefresh();
		} else if (type == QEvent::DevicePixelRatioChange) {
			ScheduleAndroidWindowRefresh();
			if (androidLayoutResizeTimer)
				androidLayoutResizeTimer->start();
		}
		return OBSMainWindow::eventFilter(watched, event);
	}
	if (androidDraggedDock && watched == androidDraggedDock &&
	    (type == QEvent::Hide || type == QEvent::UngrabMouse))
		CancelAndroidDockDrag();
	if (ui->lockDocks->isChecked() ||
	    (type != QEvent::MouseButtonPress && type != QEvent::MouseMove && type != QEvent::MouseButtonRelease))
		return OBSMainWindow::eventFilter(watched, event);

	auto isDraggableDock = [this](QDockWidget *candidate) {
		if (!candidate)
			return false;
		if (androidMainDocks.contains(candidate) || candidate == statsDock)
			return true;
		for (const auto &extra : extraDocks) {
			if (extra.get() == candidate)
				return true;
		}
		return false;
	};

	auto *dock = qobject_cast<QDockWidget *>(watched);
	const auto *mouse = static_cast<QMouseEvent *>(event);
	const QPoint screenPoint = mouse->globalPosition().toPoint();
	if (type == QEvent::MouseButtonPress) {
		if (mouse->button() == Qt::LeftButton && isDraggableDock(dock) && !dock->isFloating() &&
		    dock->widget() &&
		    mouse->position().y() < dock->widget()->geometry().top()) {
			androidDraggedDock = dock;
			androidDockDragStart = screenPoint;
			return true;
		}
		return OBSMainWindow::eventFilter(watched, event);
	}
	if (!androidDraggedDock || dock != androidDraggedDock)
		return OBSMainWindow::eventFilter(watched, event);

	enum class DropMode { None, Tabify, SplitLeft, SplitRight, SplitTop, SplitBottom, EdgeArea };
	DropMode dropMode = DropMode::None;
	QDockWidget *target = nullptr;
	const bool phone = !androidRegularDockLayout.isEmpty();
	const QRect viewport = contentsRect();
	const QPoint point = mapFromGlobal(screenPoint);
	const bool moved = (screenPoint - androidDockDragStart).manhattanLength() >= QApplication::startDragDistance();
	if (moved) {
		QList<QDockWidget *> candidates = androidMainDocks;
		if (statsDock)
			candidates.append(statsDock);
		for (const auto &extra : extraDocks) {
			if (extra)
				candidates.append(extra.get());
		}
		for (auto *candidate : candidates) {
			if (candidate != dock && candidate->isVisible() && !candidate->isFloating() &&
			    !candidate->visibleRegion().isEmpty() &&
			    candidate->geometry().contains(point) && dock->isAreaAllowed(dockWidgetArea(candidate))) {
				target = candidate;
				break;
			}
		}
	}

	auto area = target ? dockWidgetArea(target) : Qt::NoDockWidgetArea;
	if (target) {
		const QRect r = target->geometry();
		const int edgeX = qBound(18, r.width() / 4, 48);
		const int edgeY = qBound(18, r.height() / 4, 48);
		const int dLeft = point.x() - r.left();
		const int dRight = r.right() - point.x();
		const int dTop = point.y() - r.top();
		const int dBottom = r.bottom() - point.y();
		if (dLeft >= edgeX && dRight >= edgeX && dTop >= edgeY && dBottom >= edgeY) {
			dropMode = DropMode::Tabify;
		} else {
			const int minX = qMin(dLeft, dRight);
			const int minY = qMin(dTop, dBottom);
			if (minX < minY)
				dropMode = (dLeft <= dRight) ? DropMode::SplitLeft : DropMode::SplitRight;
			else
				dropMode = (dTop <= dBottom) ? DropMode::SplitTop : DropMode::SplitBottom;
		}
	} else if (moved && viewport.contains(point)) {
		// Keep empty dock areas reachable. Show the insertion edge without
		// opening a floating window over the canvas.
		constexpr int edge = 28;
		if (point.x() - viewport.left() < edge)
			area = Qt::LeftDockWidgetArea;
		else if (viewport.right() - point.x() < edge)
			area = Qt::RightDockWidgetArea;
		else if (point.y() - viewport.top() < edge)
			area = Qt::TopDockWidgetArea;
		else if (viewport.bottom() - point.y() < edge)
			area = Qt::BottomDockWidgetArea;
		if (area == dockWidgetArea(dock) || !dock->isAreaAllowed(area))
			area = Qt::NoDockWidgetArea;
		if (area != Qt::NoDockWidgetArea)
			dropMode = DropMode::EdgeArea;
	}

	if (type == QEvent::MouseMove) {
		QRect indicator;
		if (dropMode != DropMode::None) {
			indicator = target ? target->geometry() : viewport;
			switch (dropMode) {
			case DropMode::Tabify:
				// Highlight the full target dock to indicate merging into a tab group.
				break;
			case DropMode::SplitLeft:
				indicator.setWidth(6);
				break;
			case DropMode::SplitRight:
				indicator.setLeft(indicator.right() - 5);
				break;
			case DropMode::SplitTop:
				indicator.setHeight(6);
				break;
			case DropMode::SplitBottom:
				indicator.setTop(indicator.bottom() - 5);
				break;
			case DropMode::EdgeArea:
				switch (area) {
				case Qt::LeftDockWidgetArea:
					indicator.setWidth(6);
					break;
				case Qt::RightDockWidgetArea:
					indicator.setLeft(indicator.right() - 5);
					break;
				case Qt::TopDockWidgetArea:
					indicator.setHeight(6);
					break;
				case Qt::BottomDockWidgetArea:
					indicator.setTop(indicator.bottom() - 5);
					break;
				default:
					break;
				}
				break;
			case DropMode::None:
				break;
			}
		}
		const bool wantVisible = (dropMode != DropMode::None);
		const bool currentlyVisible = androidDockDropIndicator && !androidDockDropIndicator->isHidden();
		const bool alreadyMatches = wantVisible
						    ? (currentlyVisible &&
						       androidDockDropIndicator->geometry() == indicator)
						    : !currentlyVisible;
		androidDockDropIndicatorPendingVisible = wantVisible;
		if (wantVisible)
			androidDockDropIndicatorPendingRect = indicator;
		if (androidDockIndicatorCoalescer) {
			if (!alreadyMatches || androidDockIndicatorCoalescer->isPending())
				androidDockIndicatorCoalescer->request();
		} else if (!alreadyMatches) {
			if (wantVisible) {
				if (!androidDockDropIndicator)
					androidDockDropIndicator = new QRubberBand(QRubberBand::Rectangle, this);
				if (androidDockDropIndicator->geometry() != indicator)
					androidDockDropIndicator->setGeometry(indicator);
				if (androidDockDropIndicator->isHidden()) {
					androidDockDropIndicator->show();
					androidDockDropIndicator->raise();
				}
			} else if (androidDockDropIndicator && !androidDockDropIndicator->isHidden()) {
				androidDockDropIndicator->hide();
			}
		}
		return true;
	}
	if (mouse->button() != Qt::LeftButton)
		return false;

	CancelAndroidDockDrag();
	if (dropMode == DropMode::None)
		return true;

	const QByteArray previousLayout = saveState();
	removeDockWidget(dock);
	if (dropMode == DropMode::Tabify && target) {
		setTabPosition(Qt::AllDockWidgetAreas, QTabWidget::South);
		tabifyDockWidget(target, dock);
		dock->show();
		dock->raise();
	} else if (target) {
		const Qt::Orientation direction =
			(dropMode == DropMode::SplitLeft || dropMode == DropMode::SplitRight) ? Qt::Horizontal
											      : Qt::Vertical;
		const bool beforeTarget = (dropMode == DropMode::SplitLeft || dropMode == DropMode::SplitTop);
		const QList<QDockWidget *> targetTabs =
			beforeTarget ? tabifiedDockWidgets(target) : QList<QDockWidget *>{};
		splitDockWidget(target, dock, direction);
		dock->show();
		if (beforeTarget && targetTabs.isEmpty()) {
			removeDockWidget(target);
			splitDockWidget(dock, target, direction);
			target->show();
		}
	} else {
		const Qt::Orientation direction =
			(area == Qt::LeftDockWidgetArea || area == Qt::RightDockWidgetArea) ? Qt::Vertical
											    : Qt::Horizontal;
		addDockWidget(area, dock, direction);
		dock->show();
	}
	UpdateAndroidControlColumns(phone);
	const QSize minimum = layout()->minimumSize();
	if (minimum.width() > viewport.width() || minimum.height() > viewport.height()) {
		restoreState(previousLayout);
		UpdateAndroidControlColumns(phone);
	}
	return true;
}

bool OBSBasic::ResizeAndroidDocks()
{
	if (QGuiApplication::inputMethod()->isVisible())
		return false;

	// Qt Android reports the Activity's root layout through availableGeometry.
	// QWidget::size() can change when a dock is dragged or its minimum size grows.
	const auto *display = screen();
	const QSize available = display ? display->availableGeometry().size() : size();
	if (available.isEmpty() || androidMainDocks.isEmpty())
		return false;
	bool changed = false;
	if (size() != available) {
		resize(available);
		changed = true;
	}
	if (UpdateAndroidSafeAreaMargins())
		changed = true;
	const QSize contentSize = contentsRect().size().isEmpty() ? available : contentsRect().size();
	const bool wasPhone = !androidRegularDockLayout.isEmpty();
	const bool phone = OBSAndroidLayout::phoneLandscape(available.width(), available.height(), wasPhone);
	if (phone != wasPhone) {
		if (!isVisible())
			return changed;
		SetAndroidPhoneDockLayout(phone);
		if (IsPreviewProgramMode())
			ResetUI();
		changed = true;
	}

	UpdateAndroidControlColumns(phone);

	// Preserve user-set divider positions and dock arrangements when only transient
	// system-bar insets change (e.g. pulling down the status bar or entering Recents).
	// Re-proportion docks when the Activity's available geometry changes, or if a
	// rotation transition crushed a toolbar-bearing phone dock narrower than its toolbar.
	auto isToolbarDockClipped = [this](int minW) {
		for (QDockWidget *dock : {ui->scenesDock, ui->sourcesDock}) {
			if (!dock || dock->isHidden() || dock->isFloating())
				continue;
			const Qt::DockWidgetArea area = dockWidgetArea(dock);
			if (area != Qt::LeftDockWidgetArea && area != Qt::RightDockWidgetArea)
				continue;
			if (dock->width() > 0 && dock->width() < minW)
				return true;
		}
		return false;
	};
	if (isVisible()) {
		const int currentToolbarW =
			qMax(ui->scenesToolbar->sizeHint().width(), ui->sourcesToolbar->sizeHint().width());
		if (available == androidDockViewport && !(phone && isToolbarDockClipped(currentToolbarW)))
			return changed;
		androidDockViewport = available;
		androidDockMargins = contentsMargins();
	}

	const QVariant previousMode = property("androidCompactLayout");
	const bool compact = OBSAndroidLayout::compact(available.width(), available.height(), previousMode.toBool());
	if (!previousMode.isValid() || compact != previousMode.toBool()) {
		changed = true;
		setProperty("androidCompactLayout", compact);
		ui->scenes->setProperty("androidCompactLayout", compact);
		ui->sources->setProperty("androidCompactLayout", compact);
		const int rowHeight = OBSAndroidLayout::touchRowHeight(compact);
		if (!ui->scenes->GetGridMode())
			ui->scenes->setStyleSheet(QStringLiteral("QListView::item { min-height: %1px; padding-top: 0px; padding-bottom: 0px; }")
						 .arg(rowHeight));
		ui->scenes->doItemsLayout();
		ui->sources->doItemsLayout();

		const QSize buttonSize = compact ? QSize(36, 36) : QSize(48, 48);
		const QSize iconSize = compact ? QSize(16, 16) : QSize(24, 24);
		const QSize transitionBtnSize = compact ? QSize(36, 36) : QSize(40, 40);
		for (QPushButton *btn : {ui->transitionAdd, ui->transitionRemove, ui->transitionProps}) {
			if (!btn)
				continue;
			btn->setFixedSize(transitionBtnSize);
		}
		for (QToolBar *bar : {ui->scenesToolbar, ui->sourcesToolbar}) {
			bar->setIconSize(iconSize);
			for (QAction *action : bar->actions()) {
				if (!action->isSeparator()) {
					if (auto *button = qobject_cast<QToolButton *>(bar->widgetForAction(action)))
						button->setProperty("androidTouchAction", true);
				}
			}
			bar->setStyleSheet(QStringLiteral(
				"QToolBar { min-height: %1px; max-height: %1px; padding: 1px; }"
				"QToolButton[androidTouchAction=\"true\"] { min-width: %2px; max-width: %2px;"
				" min-height: %3px; max-height: %3px; padding: 0px; margin: 0px; border: none; }")
				.arg(buttonSize.height() + 2).arg(buttonSize.width()).arg(buttonSize.height()));
		}
		UpdateContextBar(true);
		obsAndroidDisplayLog("Android responsive mode: compact=%d viewport=%dx%d row=%d", int(compact),
				     contentSize.width(), contentSize.height(), rowHeight);
	}
	/* Keep all five panels visible. Reserve room for the complete touch
	 * toolbars, then share the remaining width between the bottom panels. */
	const int toolbarWidth = qMax(ui->scenesToolbar->sizeHint().width(), ui->sourcesToolbar->sizeHint().width());

	bool &restoredFlag = phone ? androidRestoredPhoneDockState : androidRestoredDockState;
	if (restoredFlag) {
		const char *wKey = phone ? "AndroidPhoneDockViewportW" : "AndroidDockViewportW";
		const char *hKey = phone ? "AndroidPhoneDockViewportH" : "AndroidDockViewportH";
		const int savedW = (int)config_get_int(App()->GetUserConfig(), "BasicWindow", wKey);
		const int savedH = (int)config_get_int(App()->GetUserConfig(), "BasicWindow", hKey);
		if (savedW > 0 && savedH > 0) {
			if (!isVisible())
				return changed;
			if (qAbs(available.width() - savedW) <= 4 && qAbs(available.height() - savedH) <= 4 &&
			    !(phone && isToolbarDockClipped(toolbarWidth))) {
				restoredFlag = false;
				obsAndroidDisplayLog("Android layout: preserved restored %s dock sizes for available=%dx%d",
						     phone ? "phone" : "regular", available.width(),
						     available.height());
				return changed;
			}
		}
		if (isVisible())
			restoredFlag = false;
	}

	const QSize win = contentsRect().size();

	QList<QDockWidget *> allDocks = {ui->scenesDock, ui->sourcesDock, ui->mixerDock, ui->transitionsDock,
					 controlsDock.data()};
	if (statsDock)
		allDocks.append(statsDock.data());
	QList<QDockWidget *> leftDocks, rightDocks, topDocks, bottomDocks;
	for (QDockWidget *dock : allDocks) {
		if (!dock || dock->isHidden() || dock->isFloating())
			continue;
		switch (dockWidgetArea(dock)) {
		case Qt::LeftDockWidgetArea:
			leftDocks.append(dock);
			break;
		case Qt::RightDockWidgetArea:
			rightDocks.append(dock);
			break;
		case Qt::TopDockWidgetArea:
			topDocks.append(dock);
			break;
		case Qt::BottomDockWidgetArea:
			bottomDocks.append(dock);
			break;
		default:
			break;
		}
	}

	const bool leftHasToolbar = leftDocks.contains(ui->scenesDock) || leftDocks.contains(ui->sourcesDock);
	const bool rightHasToolbar = rightDocks.contains(ui->scenesDock) || rightDocks.contains(ui->sourcesDock);
	int leftW = 0;
	int rightW = 0;

	if (phone) {
		const int minToolbarColumn = toolbarWidth + 8;
		if (!leftDocks.isEmpty())
			leftW = qMax(leftHasToolbar ? minToolbarColumn : 0, win.width() * 25 / 100);
		if (!rightDocks.isEmpty())
			rightW = qMax(rightHasToolbar ? minToolbarColumn : 0, win.width() * 30 / 100);
	} else if (!leftDocks.isEmpty() && !rightDocks.isEmpty()) {
		leftW = qMax(leftHasToolbar ? toolbarWidth + 8 : 0, qMin(win.width() * 26 / 100, 260));
		rightW = qMax(rightHasToolbar ? toolbarWidth + 8 : 0, qMin(win.width() * 24 / 100, 240));
		const int maxTotalSide = qMax(2, win.width() * 52 / 100);
		if (leftW + rightW > maxTotalSide) {
			if (leftHasToolbar && !rightHasToolbar) {
				leftW = qMin(leftW, maxTotalSide);
				rightW = qMax(140, maxTotalSide - leftW);
			} else if (rightHasToolbar && !leftHasToolbar) {
				rightW = qMin(rightW, maxTotalSide);
				leftW = qMax(140, maxTotalSide - rightW);
			} else {
				leftW = maxTotalSide / 2;
				rightW = maxTotalSide - leftW;
			}
		}
	} else if (!leftDocks.isEmpty()) {
		leftW = qMax(leftHasToolbar ? toolbarWidth + 8 : 0, qMin(win.width() * 28 / 100, 280));
	} else if (!rightDocks.isEmpty()) {
		rightW = qMax(rightHasToolbar ? toolbarWidth + 8 : 0, qMin(win.width() * 28 / 100, 280));
	}

	if (!leftDocks.isEmpty()) {
		QList<int> widths(leftDocks.size(), leftW);
		resizeDocks(leftDocks, widths, Qt::Horizontal);
	}
	if (!rightDocks.isEmpty()) {
		QList<int> widths(rightDocks.size(), rightW);
		resizeDocks(rightDocks, widths, Qt::Horizontal);
	}
	if (phone) {
		const int statusHeight = ui->statusbar->isHidden() ? 0 : ui->statusbar->sizeHint().height();
		const int availableHeight = qMax(1, win.height() - statusHeight);
		auto sizePhoneColumnVertically = [&](const QList<QDockWidget *> &docks) {
			if (docks.size() < 2)
				return;
			QList<QDockWidget *> groups;
			for (QDockWidget *d : docks) {
				bool inExisting = false;
				for (QDockWidget *g : groups) {
					if (tabifiedDockWidgets(g).contains(d)) {
						inExisting = true;
						break;
					}
				}
				if (!inExisting)
					groups.append(d);
			}
			if (groups.size() < 2)
				return;
			QList<int> heights;
			heights.reserve(groups.size());
			if (groups.size() == 2 && (groups[1] == controlsDock || tabifiedDockWidgets(groups[1]).contains(controlsDock))) {
				const int controlsH = availableHeight * 43 / 100;
				heights = {availableHeight - controlsH, controlsH};
			} else {
				const int perGroup = qMax(1, availableHeight / int(groups.size()));
				int assigned = 0;
				for (qsizetype i = 0; i < groups.size(); ++i) {
					const int h = (i + 1 == groups.size()) ? qMax(1, availableHeight - assigned) : perGroup;
					heights.append(h);
					assigned += h;
				}
			}
			resizeDocks(groups, heights, Qt::Vertical);
		};
		sizePhoneColumnVertically(leftDocks);
		sizePhoneColumnVertically(rightDocks);
	}

	const int restW = qMax(1, win.width() - leftW - rightW);
	const bool haveTop = !topDocks.isEmpty();
	const bool haveBottom = !bottomDocks.isEmpty();
	const int maxAreaH =
		(haveTop && haveBottom) ? qMax(96, win.height() * 26 / 100) : qMax(120, win.height() * 36 / 100);

	auto sizeHorizontalArea = [&](const QList<QDockWidget *> &docks) -> int {
		if (docks.isEmpty())
			return 0;
		QList<QDockWidget *> groups;
		for (QDockWidget *d : docks) {
			bool inExisting = false;
			for (QDockWidget *g : groups) {
				if (tabifiedDockWidgets(g).contains(d)) {
					inExisting = true;
					break;
				}
			}
			if (!inExisting)
				groups.append(d);
		}
		int totalWeight = 0;
		QList<int> weights;
		weights.reserve(groups.size());
		for (QDockWidget *d : groups) {
			int w = 30;
			if (d == ui->mixerDock)
				w = 35;
			else if (d == ui->transitionsDock)
				w = 25;
			else if (d == controlsDock)
				w = 40;
			weights.append(w);
			totalWeight += w;
		}
		QList<int> horizSizes;
		horizSizes.reserve(groups.size());
		int assigned = 0;
		for (qsizetype i = 0; i < groups.size(); ++i) {
			const int s = (i + 1 == groups.size()) ? qMax(1, restW - assigned)
							       : qMax(1, restW * weights[i] / qMax(1, totalWeight));
			horizSizes.append(s);
			assigned += s;
		}
		resizeDocks(groups, horizSizes, Qt::Horizontal);

		int desiredH = 0;
		for (QDockWidget *d : docks) {
			const auto hint = d == controlsDock ? d->sizeHint() : d->minimumSizeHint();
			desiredH = qMax(desiredH, hint.height());
		}
		const int rowH = qBound(80, desiredH, maxAreaH);
		QList<int> vertSizes(docks.size(), rowH);
		resizeDocks(docks, vertSizes, Qt::Vertical);
		return rowH;
	};

	const int topH = sizeHorizontalArea(topDocks);
	const int bottomH = sizeHorizontalArea(bottomDocks);
	obsAndroidDisplayLog("Android layout: win=%dx%d left=%d right=%d top=%d bottom=%d preview=%dx%d", win.width(),
			     win.height(), leftW, rightW, topH, bottomH, ui->preview->width(), ui->preview->height());
	return true;
}
