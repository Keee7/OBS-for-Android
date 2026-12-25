#include "OBSBasicControls.hpp"
#include "OBSBasic.hpp"
#include "qt-wrappers.hpp"

#ifdef __ANDROID__
#include <QGridLayout> // Two-column control button layout
#include <QTimer> // Defer submenu exec() to the next event loop turn
#include <QPainter> // Draw the hamburger menu icon manually
#include <QPixmap>
#include <QScrollArea>
#include "OBSAndroidDisplay.hpp" // Display diagnostic log (logcat tag OBS-display)
#include <functional>
#endif

#include "moc_OBSBasicControls.cpp"

OBSBasicControls::OBSBasicControls(OBSBasic *main) : QFrame(nullptr), ui(new Ui::OBSBasicControls)
{
	/* Create UI elements */
	ui->setupUi(this);

	streamButtonMenu.reset(new QMenu());
	startStreamAction = streamButtonMenu->addAction(QTStr("Basic.Main.StartStreaming"));
	stopStreamAction = streamButtonMenu->addAction(QTStr("Basic.Main.StopStreaming"));
	QAction *forceStopStreamAction = streamButtonMenu->addAction(QTStr("Basic.Main.ForceStopStreaming"));

	/* Transfer buttons signals as OBSBasicControls signals */
	connect(
		ui->streamButton, &QPushButton::clicked, this, [this]() { emit this->StreamButtonClicked(); },
		Qt::DirectConnection);
	connect(
		ui->broadcastButton, &QPushButton::clicked, this, [this]() { emit this->BroadcastButtonClicked(); },
		Qt::DirectConnection);
	connect(
		ui->recordButton, &QPushButton::clicked, this, [this]() { emit this->RecordButtonClicked(); },
		Qt::DirectConnection);
	connect(
		ui->pauseRecordButton, &QPushButton::clicked, this, [this]() { emit this->PauseRecordButtonClicked(); },
		Qt::DirectConnection);
	connect(
		ui->replayBufferButton, &QPushButton::clicked, this,
		[this]() { emit this->ReplayBufferButtonClicked(); }, Qt::DirectConnection);
	connect(
		ui->saveReplayButton, &QPushButton::clicked, this,
		[this]() { emit this->SaveReplayBufferButtonClicked(); }, Qt::DirectConnection);
	connect(
		ui->virtualCamButton, &QPushButton::clicked, this, [this]() { emit this->VirtualCamButtonClicked(); },
		Qt::DirectConnection);
	connect(
		ui->virtualCamConfigButton, &QPushButton::clicked, this,
		[this]() { emit this->VirtualCamConfigButtonClicked(); }, Qt::DirectConnection);
	connect(
		ui->modeSwitch, &QPushButton::clicked, this, [this]() { emit this->StudioModeButtonClicked(); },
		Qt::DirectConnection);
	connect(
		ui->settingsButton, &QPushButton::clicked, this, [this]() { emit this->SettingsButtonClicked(); },
		Qt::DirectConnection);

#ifdef __ANDROID__
	/* QMenuBar is not rendered on Android, making File/Edit/View/Help actions unreachable.
	 * Add a hamburger button that exposes existing menu bar submenus via a popup menu
	 * without reparenting them out of the QMenuBar. Open submenus via singleShot(0)
	 * after the outer popup closes to avoid nested event loops. */
	auto *menuButton = new QPushButton(this);
	menuButton->setObjectName("androidMenuButton");

	/* Device fonts lack U+2630; draw the hamburger icon manually using ButtonText color.
	 * Re-render via singleShot(0) and StyleChanged so theme palette updates apply. */
	auto rebuildIcon = [menuButton] {
		menuButton->ensurePolished();
		QColor ink = menuButton->palette().color(QPalette::ButtonText);
		if (!ink.isValid())
			ink = App()->palette(menuButton).color(QPalette::ButtonText);
		if (!ink.isValid())
			ink = QColor(0xcc, 0xcc, 0xcc);
		QPixmap pm(48, 48);
		pm.fill(Qt::transparent);
		QPainter p(&pm);
		p.setPen(QPen(ink, 5, Qt::SolidLine, Qt::FlatCap));
		for (int i = 0; i < 3; ++i) {
			const int y = 12 + i * 12;
			p.drawLine(10, y, 38, y);
		}
		p.end();
		menuButton->setIcon(QIcon(pm));
		menuButton->setIconSize(QSize(24, 24));
	};
	rebuildIcon();
	QTimer::singleShot(0, menuButton, rebuildIcon);
	connect(App(), &OBSApp::StyleChanged, menuButton, [menuButton, rebuildIcon] {
		rebuildIcon();
		QTimer::singleShot(0, menuButton, rebuildIcon);
	});

	QMenu *androidMenu = new QMenu(menuButton);
	const auto barActions = main->menuBar()->actions();
	for (QAction *act : barActions) {
		QMenu *sub = act->menu();
		if (!sub || !sub->menuAction()->isVisible())
			continue;
		QAction *item = androidMenu->addAction(sub->menuAction()->text());
		connect(
			item, &QAction::triggered, menuButton,
			[sub, menuButton] {
				const QPoint at = menuButton->mapToGlobal(QPoint(0, menuButton->height()));
				QTimer::singleShot(0, menuButton, [sub, at] {
					blog(LOG_DEBUG, "OBSBasicControls: 展开子菜单 '%s'（%d 项）@(%d,%d)",
					     sub->title().toUtf8().constData(), int(sub->actions().size()), at.x(),
					     at.y());
					sub->exec(at);
				});
			});
	}
	menuButton->setMenu(androidMenu);
	ui->buttonsVLayout->insertWidget(0, menuButton);
	blog(LOG_INFO, "OBSBasicControls: 菜单入口初始化完成（菜单栏 %d 项 -> 子菜单 %d 项）",
	     int(barActions.size()), int(androidMenu->actions().size()));

	/* Reflow the vertical control button stack into two-button rows using per-row
	 * QHBoxLayout instances with QSizePolicy::Ignored horizontally so columns share
	 * width equally (QGridLayout enforces text-width sizeHints and can clip column 2)
	 * while leaving the preview area more vertical space. */
	{
		QList<QWidget *> order;
		std::function<void(QLayout *)> harvest = [&](QLayout *l) {
			while (QLayoutItem *it = l->takeAt(0)) {
				if (QWidget *w = it->widget())
					order.append(w);
				else if (QLayout *sub = it->layout())
					harvest(sub);
				delete it;
			}
		};
		harvest(ui->buttonsVLayout);

		/* Pair idle-visible buttons together so the idle control column compacts
		 * from four rows to three; conditionally visible buttons follow in later rows. */
		const QList<QWidget *> preference = {menuButton,
						     ui->settingsButton,
						     ui->streamButton,
						     ui->recordButton,
						     ui->modeSwitch,
						     ui->broadcastButton,
						     ui->pauseRecordButton,
						     ui->replayBufferButton,
						     ui->saveReplayButton,
						     ui->virtualCamButton,
						     ui->virtualCamConfigButton};
		QList<QWidget *> paired;
		for (QWidget *w : preference) {
			if (order.removeAll(w))
				paired.append(w);
		}
		paired.append(order); // .ui 里多出来的、没列进偏好表的控件照旧排在尾部
		order = paired;

		for (QWidget *w : order) {
			w->setMinimumWidth(0);
			w->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
		}
		androidControlButtons = order;
		setAndroidColumnCount(2);

		// A tall column of buttons must remain usable without setting the
		// minimum height of the entire Android window.
		auto *scroll = new QScrollArea(this);
		scroll->setFrameShape(QFrame::NoFrame);
		scroll->setWidgetResizable(true);
		scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
		ui->verticalLayout_9->removeWidget(ui->controlsFrame);
		scroll->setWidget(ui->controlsFrame);
		ui->verticalLayout_9->addWidget(scroll);
		obsAndroidDisplayLog("3-4 校形：控制按钮 %d 个控件 → %d 行两列", int(order.size()),
				     (int(order.size()) + 1) / 2);
	}
#endif

	/* Transfer menu actions signals as OBSBasicControls signals */
	connect(
		startStreamAction.get(), &QAction::triggered, this,
		[this]() { emit this->StartStreamMenuActionClicked(); }, Qt::DirectConnection);
	connect(
		stopStreamAction.get(), &QAction::triggered, this,
		[this]() { emit this->StopStreamMenuActionClicked(); }, Qt::DirectConnection);
	connect(
		forceStopStreamAction, &QAction::triggered, this,
		[this]() { emit this->ForceStopStreamMenuActionClicked(); }, Qt::DirectConnection);

	/* Set up default visibility */
	ui->broadcastButton->setVisible(false);
	ui->pauseRecordButton->setVisible(false);
	ui->replayBufferButton->setVisible(false);
	ui->saveReplayButton->setVisible(false);
	ui->virtualCamButton->setVisible(false);
	ui->virtualCamConfigButton->setVisible(false);

	/* Set up state update connections */
	connect(main, &OBSBasic::StreamingPreparing, this, &OBSBasicControls::StreamingPreparing);
	connect(main, &OBSBasic::StreamingStarting, this, &OBSBasicControls::StreamingStarting);
	connect(main, &OBSBasic::StreamingStarted, this, &OBSBasicControls::StreamingStarted);
	connect(main, &OBSBasic::StreamingStopping, this, &OBSBasicControls::StreamingStopping);
	connect(main, &OBSBasic::StreamingStopped, this, &OBSBasicControls::StreamingStopped);

	connect(main, &OBSBasic::BroadcastStreamReady, this, &OBSBasicControls::BroadcastStreamReady);
	connect(main, &OBSBasic::BroadcastStreamActive, this, &OBSBasicControls::BroadcastStreamActive);
	connect(main, &OBSBasic::BroadcastStreamStarted, this, &OBSBasicControls::BroadcastStreamStarted);

	connect(main, &OBSBasic::RecordingStarted, this, &OBSBasicControls::RecordingStarted);
	connect(main, &OBSBasic::RecordingPaused, this, &OBSBasicControls::RecordingPaused);
	connect(main, &OBSBasic::RecordingUnpaused, this, &OBSBasicControls::RecordingUnpaused);
	connect(main, &OBSBasic::RecordingStopping, this, &OBSBasicControls::RecordingStopping);
	connect(main, &OBSBasic::RecordingStopped, this, &OBSBasicControls::RecordingStopped);

	connect(main, &OBSBasic::ReplayBufStarted, this, &OBSBasicControls::ReplayBufferStarted);
	connect(main, &OBSBasic::ReplayBufStopping, this, &OBSBasicControls::ReplayBufferStopping);
	connect(main, &OBSBasic::ReplayBufStopped, this, &OBSBasicControls::ReplayBufferStopped);

	connect(main, &OBSBasic::VirtualCamStarted, this, &OBSBasicControls::VirtualCamStarted);
	connect(main, &OBSBasic::VirtualCamStopped, this, &OBSBasicControls::VirtualCamStopped);

	connect(main, &OBSBasic::PreviewProgramModeChanged, this, &OBSBasicControls::UpdateStudioModeState);

	/* Set up enablement connection */
	connect(main, &OBSBasic::BroadcastFlowEnabled, this, &OBSBasicControls::EnableBroadcastFlow);
	connect(main, &OBSBasic::ReplayBufEnabled, this, &OBSBasicControls::EnableReplayBufferButtons);
	connect(main, &OBSBasic::VirtualCamEnabled, this, &OBSBasicControls::EnableVirtualCamButtons);
}

void OBSBasicControls::StreamingPreparing()
{
	ui->streamButton->setEnabled(false);
	ui->streamButton->setText(QTStr("Basic.Main.PreparingStream"));
}

void OBSBasicControls::StreamingStarting(bool broadcastAutoStart)
{
	ui->streamButton->setText(QTStr("Basic.Main.Connecting"));

	if (!broadcastAutoStart) {
		// well, we need to disable button while stream is not active
		ui->broadcastButton->setEnabled(false);

		ui->broadcastButton->setText(QTStr("Basic.Main.StartBroadcast"));

		ui->broadcastButton->setProperty("broadcastState", "ready");
		ui->broadcastButton->style()->unpolish(ui->broadcastButton);
		ui->broadcastButton->style()->polish(ui->broadcastButton);
	}
}

void OBSBasicControls::StreamingStarted(bool withDelay)
{
	ui->streamButton->setEnabled(true);
	setClasses(ui->streamButton, "state-active");
	ui->streamButton->setText(QTStr("Basic.Main.StopStreaming"));

	if (withDelay) {
		ui->streamButton->setMenu(streamButtonMenu.get());
		startStreamAction->setVisible(false);
		stopStreamAction->setVisible(true);
	}
}

void OBSBasicControls::StreamingStopping()
{
	ui->streamButton->setText(QTStr("Basic.Main.StoppingStreaming"));
}

void OBSBasicControls::StreamingStopped(bool withDelay)
{
	ui->streamButton->setEnabled(true);
	setClasses(ui->streamButton, "");
	ui->streamButton->setText(QTStr("Basic.Main.StartStreaming"));

	if (withDelay) {
		if (!ui->streamButton->menu()) {
			ui->streamButton->setMenu(streamButtonMenu.get());
		}

		startStreamAction->setVisible(true);
		stopStreamAction->setVisible(false);
	} else {
		ui->streamButton->setMenu(nullptr);
	}
}

void OBSBasicControls::BroadcastStreamReady(bool ready)
{
	setClasses(ui->broadcastButton, ready ? "state-active" : "");
}

void OBSBasicControls::BroadcastStreamActive()
{
	ui->broadcastButton->setEnabled(true);
}

void OBSBasicControls::BroadcastStreamStarted(bool autoStop)
{
	ui->broadcastButton->setText(QTStr(autoStop ? "Basic.Main.AutoStopEnabled" : "Basic.Main.StopBroadcast"));
	if (autoStop) {
		ui->broadcastButton->setEnabled(false);
	}

	ui->broadcastButton->setProperty("broadcastState", "active");
	ui->broadcastButton->style()->unpolish(ui->broadcastButton);
	ui->broadcastButton->style()->polish(ui->broadcastButton);
}

void OBSBasicControls::RecordingStarted(bool pausable)
{
	setClasses(ui->recordButton, "state-active");
	ui->recordButton->setText(QTStr("Basic.Main.StopRecording"));

	if (pausable) {
		ui->pauseRecordButton->setVisible(pausable);
		RecordingUnpaused();
	}
}

void OBSBasicControls::RecordingPaused()
{
	QString text = QTStr("Basic.Main.UnpauseRecording");

	setClasses(ui->pauseRecordButton, "icon-media-pause state-active");
	ui->pauseRecordButton->setAccessibleName(text);
	ui->pauseRecordButton->setToolTip(text);

	ui->saveReplayButton->setEnabled(false);
}

void OBSBasicControls::RecordingUnpaused()
{
	QString text = QTStr("Basic.Main.PauseRecording");

	setClasses(ui->pauseRecordButton, "icon-media-pause");
	ui->pauseRecordButton->setAccessibleName(text);
	ui->pauseRecordButton->setToolTip(text);

	ui->saveReplayButton->setEnabled(true);
}

void OBSBasicControls::RecordingStopping()
{
	ui->recordButton->setText(QTStr("Basic.Main.StoppingRecording"));
}

void OBSBasicControls::RecordingStopped()
{
	setClasses(ui->recordButton, "");
	ui->recordButton->setText(QTStr("Basic.Main.StartRecording"));

	ui->pauseRecordButton->setVisible(false);
}

void OBSBasicControls::ReplayBufferStarted()
{
	setClasses(ui->replayBufferButton, "state-active");
	ui->replayBufferButton->setText(QTStr("Basic.Main.StopReplayBuffer"));

	ui->saveReplayButton->setVisible(true);
}

void OBSBasicControls::ReplayBufferStopping()
{
	ui->replayBufferButton->setText(QTStr("Basic.Main.StoppingReplayBuffer"));
}

void OBSBasicControls::ReplayBufferStopped()
{
	setClasses(ui->replayBufferButton, "");
	ui->replayBufferButton->setText(QTStr("Basic.Main.StartReplayBuffer"));

	ui->saveReplayButton->setVisible(false);
}

void OBSBasicControls::VirtualCamStarted()
{
	setClasses(ui->virtualCamButton, "state-active");
	ui->virtualCamButton->setText(QTStr("Basic.Main.StopVirtualCam"));
}

void OBSBasicControls::VirtualCamStopped()
{
	setClasses(ui->virtualCamButton, "");
	ui->virtualCamButton->setText(QTStr("Basic.Main.StartVirtualCam"));
}

void OBSBasicControls::UpdateStudioModeState(bool enabled)
{
	setClasses(ui->modeSwitch, enabled ? "state-active" : "");
}

void OBSBasicControls::EnableBroadcastFlow(bool enabled)
{
	ui->broadcastButton->setVisible(enabled);
	ui->broadcastButton->setEnabled(enabled);

	ui->broadcastButton->setText(QTStr("Basic.Main.SetupBroadcast"));

	ui->broadcastButton->setProperty("broadcastState", "idle");
	ui->broadcastButton->style()->unpolish(ui->broadcastButton);
	ui->broadcastButton->style()->polish(ui->broadcastButton);
}

void OBSBasicControls::EnableReplayBufferButtons(bool enabled)
{
	ui->replayBufferButton->setVisible(enabled);
}

void OBSBasicControls::EnableVirtualCamButtons()
{
	ui->virtualCamButton->setVisible(true);
	ui->virtualCamConfigButton->setVisible(true);
}

#ifdef __ANDROID__
void OBSBasicControls::setAndroidColumnCount(int columns)
{
	columns = (columns <= 1) ? 1 : 2;
	if (androidColumnCount == columns || androidControlButtons.isEmpty())
		return;
	androidColumnCount = columns;

	// A nested layout is itself the item. Deleting it removes its items
	// while the buttons remain owned by the controls widget.
	while (QLayoutItem *it = ui->buttonsVLayout->takeAt(0))
		delete it;

	for (int i = 0; i < androidControlButtons.size(); i += columns) {
		auto *row = new QHBoxLayout;
		row->setContentsMargins(0, 0, 0, 0);
		row->setSpacing(2);
		for (int c = 0; c < columns && i + c < androidControlButtons.size(); ++c)
			row->addWidget(androidControlButtons[i + c], 1);
		ui->buttonsVLayout->addLayout(row);
	}
	ui->buttonsVLayout->addStretch(1);
}
#endif
