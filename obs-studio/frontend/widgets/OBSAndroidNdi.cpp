/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "OBSAndroidNdi.hpp"

#ifdef __ANDROID__

#include <OBSApp.hpp>
#include <obs.h>
#include <util/config-file.h>

#include <QAction>
#include <QByteArray>
#include <QCheckBox>
#include <QDesktopServices>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QJniObject>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMessageBox>
#include <QPushButton>
#include <QStandardPaths>
#include <QStringList>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>
#include <utility/AndroidJniContext.hpp>

#include <cstdlib>
#include <cstring>
#include <dlfcn.h>

static const char kNdiInstallerClass[] = "com/obsproject/studio/ObsNdiRuntimeInstaller";

static obs_output_t *g_ndiMainOutput = nullptr;
static bool g_ndiMainEnabled = false;

static void stopNdiMainOutput()
{
	if (!g_ndiMainOutput)
		return;
	if (obs_output_active(g_ndiMainOutput))
		obs_output_stop(g_ndiMainOutput);
	obs_output_release(g_ndiMainOutput);
	g_ndiMainOutput = nullptr;
	g_ndiMainEnabled = false;
}

static bool applyNdiMainOutput(bool enable, const QString &name, const QString &groups, QString *errOut)
{
	stopNdiMainOutput();
	if (!enable)
		return true;

	obs_data_t *settings = obs_data_create();
	const QString cleanName = name.trimmed().isEmpty() ? QStringLiteral("OBS for Android") : name.trimmed();
	obs_data_set_string(settings, "ndi_name", cleanName.toUtf8().constData());
	obs_data_set_string(settings, "ndi_groups", groups.trimmed().toUtf8().constData());

	obs_output_t *out = obs_output_create("android_ndi_output", "android_ndi_main_output", settings, nullptr);
	obs_data_release(settings);
	if (!out) {
		if (errOut)
			*errOut = QTStr("Android.Ndi.Error.OutputPluginMissing");
		return false;
	}

	if (!obs_output_start(out)) {
		obs_output_release(out);
		if (errOut)
			*errOut = QTStr("Android.Ndi.Error.OutputStartFailed");
		return false;
	}

	g_ndiMainOutput = out;
	g_ndiMainEnabled = true;
	return true;
}

static QString ndiUserRuntimeDir()
{
	const char *root = std::getenv("OBS_ROOT_PATH");
	if (root && root[0])
		return QString::fromUtf8(root) + QStringLiteral("/ndi");
	const QString appData = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
	return appData.isEmpty() ? QString() : (appData + QStringLiteral("/obsroot/ndi"));
}

static bool ndiIsSupportedVersion(const char *version)
{
	if (!version)
		return false;
	const char *p = version;
	while (*p) {
		if (*p >= '0' && *p <= '9') {
			char *end = nullptr;
			const long major = std::strtol(p, &end, 10);
			if (end != p && (*end == '.' || *end == '\0'))
				return major == 5 || major == 6;
			p = end;
		} else {
			p++;
		}
	}
	return false;
}

static QString probeNdiRuntimeVersion(const QString &soPath, QString *errOut = nullptr)
{
	if (!QFileInfo::exists(soPath)) {
		if (errOut)
			*errOut = QTStr("Android.Ndi.Error.FileNotFound");
		return QString();
	}
	void *h = dlopen(soPath.toUtf8().constData(), RTLD_NOW | RTLD_LOCAL);
	if (!h) {
		const char *de = dlerror();
		if (errOut)
			*errOut = QTStr("Android.Ndi.Error.DlopenFailed")
					  .arg(de ? QString::fromUtf8(de) : QStringLiteral("unknown"));
		return QString();
	}
	static const char *const kRequiredSyms[] = {
		"NDIlib_initialize",
		"NDIlib_destroy",
		"NDIlib_version",
		"NDIlib_find_create_v2",
		"NDIlib_find_destroy",
		"NDIlib_find_get_current_sources",
		"NDIlib_find_wait_for_sources",
		"NDIlib_recv_create_v3",
		"NDIlib_recv_destroy",
		"NDIlib_recv_connect",
		"NDIlib_recv_capture_v3",
		"NDIlib_recv_free_video_v2",
		"NDIlib_recv_free_audio_v3",
		"NDIlib_recv_free_metadata",
	};
	for (const char *sym : kRequiredSyms) {
		if (!dlsym(h, sym)) {
			if (errOut)
				*errOut = QTStr("Android.Ndi.Error.MissingSymbol").arg(QString::fromUtf8(sym));
			dlclose(h);
			return QString();
		}
	}
	using version_fn = const char *(*)();
	auto fn = reinterpret_cast<version_fn>(dlsym(h, "NDIlib_version"));
	const char *rawVer = fn ? fn() : nullptr;
	if (!ndiIsSupportedVersion(rawVer)) {
		if (errOut)
			*errOut = QTStr("Android.Ndi.Error.UnsupportedVersion")
					  .arg(rawVer ? QString::fromUtf8(rawVer) : QStringLiteral("unknown"));
		dlclose(h);
		return QString();
	}
	QString ver = QString::fromUtf8(rawVer);
	dlclose(h);
	return ver;
}

static void openNdiSdkDownloadPage()
{
	const QString url = QStringLiteral("https://downloads.ndi.tv/SDK/NDI_SDK_Android/Install_NDI_SDK_v6_Android.tar.gz");
	const QJniObject activity = obsAndroidActivity();
	if (activity.isValid()) {
		const QJniObject urlObj = QJniObject::fromString(url);
		if (QJniObject::callStaticMethod<jboolean>(
			    "com/obsproject/studio/ObsUpdateHost", "openUrl",
			    "(Landroid/content/Context;Ljava/lang/String;)Z", activity.object(),
			    urlObj.object<jstring>()) == JNI_TRUE)
			return;
	}
	QDesktopServices::openUrl(QUrl(url));
}

static void showNdiOutputSettingsDialog(QWidget *parent)
{
	config_t *cfg = App()->GetUserConfig();
	const bool curEnabled = g_ndiMainEnabled ||
				(cfg && config_get_bool(cfg, "AndroidNdiOutput", "EnableMainOutput"));
	const char *savedName = cfg ? config_get_string(cfg, "AndroidNdiOutput", "MainOutputName") : nullptr;
	const char *savedGroups = cfg ? config_get_string(cfg, "AndroidNdiOutput", "MainOutputGroups") : nullptr;

	QDialog dlg(parent);
	dlg.setWindowTitle(QTStr("Android.Ndi.SettingsTitle"));
	dlg.setMinimumWidth(480);

	auto *layout = new QVBoxLayout(&dlg);

	/* --- Section 1: BYOR Official NDI Runtime Management --- */
	auto *rtGroup = new QGroupBox(QTStr("Android.Ndi.Runtime.GroupTitle"), &dlg);
	auto *rtLayout = new QVBoxLayout(rtGroup);
	auto *rtStatus = new QLabel(&dlg);
	rtStatus->setWordWrap(true);
	rtLayout->addWidget(rtStatus);

	auto *rtBtns = new QHBoxLayout();
	auto *importBtn = new QPushButton(QTStr("Android.Ndi.Runtime.ImportButton"), rtGroup);
	auto *downloadBtn = new QPushButton(QTStr("Android.Ndi.Runtime.DownloadButton"), rtGroup);
	auto *removeBtn = new QPushButton(QTStr("Android.Ndi.Runtime.RemoveButton"), rtGroup);
	rtBtns->addWidget(importBtn);
	rtBtns->addWidget(downloadBtn);
	rtBtns->addWidget(removeBtn);
	rtLayout->addLayout(rtBtns);
	layout->addWidget(rtGroup);

	const QString userDir = ndiUserRuntimeDir();
	const QString userSo = userDir.isEmpty() ? QString() : (userDir + QStringLiteral("/libndi.so"));

	auto refreshRuntimeStatus = [rtStatus, removeBtn, userSo]() {
		const bool hasUser = !userSo.isEmpty() && QFileInfo::exists(userSo);
		removeBtn->setEnabled(hasUser);
		if (hasUser) {
			const QString ver = probeNdiRuntimeVersion(userSo);
			if (!ver.isEmpty()) {
				rtStatus->setText(QTStr("Android.Ndi.Runtime.StatusUserReady").arg(ver));
			} else {
				rtStatus->setText(QTStr("Android.Ndi.Runtime.StatusUserInvalid"));
			}
			return;
		}
		const QJniObject ctx = obsAndroidAppContext();
		const QJniObject info = ctx.isValid()
			? ctx.callObjectMethod("getApplicationInfo", "()Landroid/content/pm/ApplicationInfo;")
			: QJniObject{};
		const QString nativeDir = info.isValid()
			? info.getObjectField<jstring>("nativeLibraryDir").toString()
			: QString{};
		if (!nativeDir.isEmpty()) {
			const QString bundledSo = nativeDir + QStringLiteral("/libndi.so");
			const QString ver = probeNdiRuntimeVersion(bundledSo);
			if (!ver.isEmpty()) {
				rtStatus->setText(QTStr("Android.Ndi.Runtime.StatusBundledReady").arg(ver));
				return;
			}
		}
		rtStatus->setText(QTStr("Android.Ndi.Runtime.StatusMissing"));
	};
	refreshRuntimeStatus();

	QObject::connect(downloadBtn, &QPushButton::clicked, &dlg, [] { openNdiSdkDownloadPage(); });

	QObject::connect(importBtn, &QPushButton::clicked, &dlg, [&dlg, userDir, refreshRuntimeStatus]() {
		const QUrl pickedUrl = QFileDialog::getOpenFileUrl(
			&dlg, QTStr("Android.Ndi.Runtime.FileDialogTitle"), QUrl(),
			QStringLiteral("NDI SDK / Runtime (*.*)"));
		if (pickedUrl.isEmpty())
			return;
		const QString picked =
			pickedUrl.isLocalFile() ? pickedUrl.toLocalFile() : pickedUrl.toString(QUrl::FullyEncoded);
		if (picked.isEmpty())
			return;

		const QJniObject srcObj = QJniObject::fromString(picked);
		const QJniObject dstObj = QJniObject::fromString(userDir);
		const QJniObject resObj = QJniObject::callStaticObjectMethod(
			kNdiInstallerClass, "importRuntimeToStaging",
			"(Landroid/content/Context;Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;",
			obsAndroidAppContext().object<jobject>(), srcObj.object<jstring>(), dstObj.object<jstring>());
		const QString res = resObj.isValid() ? resObj.toString() : QStringLiteral("ERR:JNI call failed");
		if (!res.startsWith(QLatin1String("OK:"))) {
			QMessageBox::warning(&dlg, QTStr("Android.Ndi.Runtime.ImportFailedTitle"),
					     QTStr("Android.Ndi.Runtime.ImportFailedBody").arg(res.mid(4)));
			return;
		}
		const QStringList parts = res.mid(3).split(QLatin1Char('|'));
		const QString stageSo = parts.isEmpty() ? QString() : parts.at(0);
		QString probeErr;
		const QString ver = probeNdiRuntimeVersion(stageSo, &probeErr);
		if (ver.isEmpty()) {
			QJniObject::callStaticMethod<void>(kNdiInstallerClass, "discardRuntimeStaging",
							   "(Ljava/lang/String;)V", dstObj.object<jstring>());
			QMessageBox::warning(&dlg, QTStr("Android.Ndi.Runtime.VerifyFailedTitle"),
					     QTStr("Android.Ndi.Runtime.VerifyFailedBody").arg(probeErr));
			return;
		}
		const jboolean committed = QJniObject::callStaticMethod<jboolean>(
			kNdiInstallerClass, "commitRuntimeStaging", "(Ljava/lang/String;)Z", dstObj.object<jstring>());
		refreshRuntimeStatus();
		if (committed == JNI_FALSE) {
			QMessageBox::warning(&dlg, QTStr("Android.Ndi.Runtime.ImportFailedTitle"),
					     QTStr("Android.Ndi.Runtime.ReplaceFailedBody"));
			return;
		}
		QMessageBox::information(&dlg, QTStr("Android.Ndi.Runtime.ImportSuccessTitle"),
					 QTStr("Android.Ndi.Runtime.ImportSuccessBody").arg(ver));
	});

	QObject::connect(removeBtn, &QPushButton::clicked, &dlg, [&dlg, userDir, refreshRuntimeStatus]() {
		stopNdiMainOutput();
		const QJniObject dstObj = QJniObject::fromString(userDir);
		QJniObject::callStaticMethod<jboolean>(kNdiInstallerClass, "removeRuntime", "(Ljava/lang/String;)Z",
						       dstObj.object<jstring>());
		refreshRuntimeStatus();
	});

	/* --- Section 2: NDI Program Output --- */
	auto *outGroup = new QGroupBox(QTStr("Android.Ndi.Output.GroupTitle"), &dlg);
	auto *outLayout = new QVBoxLayout(outGroup);

	auto *enableBox = new QCheckBox(QTStr("Android.Ndi.Output.Enable"), outGroup);
	enableBox->setChecked(curEnabled);
	outLayout->addWidget(enableBox);

	auto *form = new QFormLayout();
	auto *nameEdit = new QLineEdit(
		(savedName && savedName[0]) ? QString::fromUtf8(savedName) : QStringLiteral("OBS for Android"),
		outGroup);
	auto *groupsEdit = new QLineEdit(savedGroups ? QString::fromUtf8(savedGroups) : QString(), outGroup);
	groupsEdit->setPlaceholderText(QTStr("Android.Ndi.Output.GroupsPlaceholder"));
	form->addRow(QTStr("Android.Ndi.Output.NameLabel"), nameEdit);
	form->addRow(QTStr("Android.Ndi.Output.GroupsLabel"), groupsEdit);
	outLayout->addLayout(form);

	QString statusText = QTStr("Android.Ndi.Output.StatusStopped");
	if (g_ndiMainOutput && obs_output_active(g_ndiMainOutput)) {
		const uint64_t bytes = obs_output_get_total_bytes(g_ndiMainOutput);
		statusText = QTStr("Android.Ndi.Output.StatusRunning")
				     .arg(double(bytes) / (1024.0 * 1024.0), 0, 'f', 1);
	}
	auto *statusLabel = new QLabel(statusText, outGroup);
	statusLabel->setWordWrap(true);
	outLayout->addWidget(statusLabel);
	layout->addWidget(outGroup);

	/* --- Section 3: Trademark & License Attribution --- */
	auto *tmLabel = new QLabel(QTStr("Android.Ndi.TrademarkNotice"), &dlg);
	tmLabel->setWordWrap(true);
	layout->addWidget(tmLabel);

	auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dlg);
	QObject::connect(buttons, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
	QObject::connect(buttons, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
	layout->addWidget(buttons);

	if (dlg.exec() != QDialog::Accepted)
		return;

	const bool wantEnable = enableBox->isChecked();
	const QString wantName = nameEdit->text().trimmed().isEmpty() ? QStringLiteral("OBS for Android")
								      : nameEdit->text().trimmed();
	const QString wantGroups = groupsEdit->text().trimmed();

	QString err;
	if (!applyNdiMainOutput(wantEnable, wantName, wantGroups, &err)) {
		QMessageBox::warning(parent, QTStr("Android.Ndi.SettingsTitle"), err);
		if (cfg) {
			config_set_bool(cfg, "AndroidNdiOutput", "EnableMainOutput", false);
			config_save_safe(cfg, "tmp", nullptr);
		}
		return;
	}

	if (cfg) {
		config_set_bool(cfg, "AndroidNdiOutput", "EnableMainOutput", wantEnable);
		config_set_string(cfg, "AndroidNdiOutput", "MainOutputName", wantName.toUtf8().constData());
		config_set_string(cfg, "AndroidNdiOutput", "MainOutputGroups", wantGroups.toUtf8().constData());
		config_save_safe(cfg, "tmp", nullptr);
	}
}

void obsAndroidNdiInitOutputMenu(QWidget *parent, QMenu *toolsMenu)
{
	if (!toolsMenu)
		return;
	QAction *act = toolsMenu->addAction(QTStr("Android.Ndi.MenuAction"));
	QObject::connect(act, &QAction::triggered, parent, [parent] { showNdiOutputSettingsDialog(parent); });

	/* Restore NDI Program Output after plugins finish loading if previously enabled. */
	QTimer::singleShot(1500, parent, [] {
		config_t *cfg = App()->GetUserConfig();
		if (!cfg || !config_get_bool(cfg, "AndroidNdiOutput", "EnableMainOutput"))
			return;
		const char *savedName = config_get_string(cfg, "AndroidNdiOutput", "MainOutputName");
		const char *savedGroups = config_get_string(cfg, "AndroidNdiOutput", "MainOutputGroups");
		QString err;
		if (!applyNdiMainOutput(true,
					(savedName && savedName[0]) ? QString::fromUtf8(savedName)
								    : QStringLiteral("OBS for Android"),
					savedGroups ? QString::fromUtf8(savedGroups) : QString(), &err)) {
			blog(LOG_WARNING, "OBSAndroidNdi: auto-start NDI output failed: %s",
			     err.toUtf8().constData());
		}
	});
}

void obsAndroidNdiShutdownOutput()
{
	stopNdiMainOutput();
}

#endif
