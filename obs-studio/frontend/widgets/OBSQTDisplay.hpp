#pragma once

#include <obs.hpp>

#include <QWidget>

#ifdef __ANDROID__
#include <QList>
#include <QPointer>
#include <memory>
class OBSAndroidDisplay;
#endif

#define GREY_COLOR_BACKGROUND 0xFF4C4C4C

class OBSQTDisplay : public QWidget {
	Q_OBJECT
	Q_PROPERTY(QColor displayBackgroundColor MEMBER backgroundColor READ GetDisplayBackgroundColor WRITE
			   SetDisplayBackgroundColor)

	OBSDisplay display;
	bool destroying = false;

protected:
	virtual void paintEvent(QPaintEvent *event) override;
	virtual void moveEvent(QMoveEvent *event) override;
	virtual void resizeEvent(QResizeEvent *event) override;
	virtual bool nativeEvent(const QByteArray &eventType, void *message, qintptr *result) override;
#ifdef __ANDROID__
	void showEvent(QShowEvent *event) override;
	void changeEvent(QEvent *event) override;
	bool eventFilter(QObject *watched, QEvent *event) override;
#endif

signals:
	void DisplayCreated(OBSQTDisplay *window);
	void DisplayResized();

public:
	OBSQTDisplay(QWidget *parent = nullptr, Qt::WindowFlags flags = Qt::WindowFlags());
	~OBSQTDisplay() override;

	virtual QPaintEngine *paintEngine() const override;

	inline obs_display_t *GetDisplay() const { return display; }

	uint32_t backgroundColor = GREY_COLOR_BACKGROUND;

	QColor GetDisplayBackgroundColor() const;
	void SetDisplayBackgroundColor(const QColor &color);
	void UpdateDisplayBackgroundColor();
	void CreateDisplay();
	void DestroyDisplay();

	void OnMove();
	void OnDisplayChange();

private:
	void releaseDisplay();

#ifdef __ANDROID__
	void RefreshAndroidAncestorFilters();
	void SyncAndroidWindowGeometry();
	std::unique_ptr<OBSAndroidDisplay> androidDisplay;
	QList<QPointer<QWidget>> androidWatchedAncestors;
	bool androidSyncingGeometry = false;
#endif
};
