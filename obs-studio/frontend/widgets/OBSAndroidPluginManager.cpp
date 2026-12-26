/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "OBSAndroidPluginManager.hpp"

#ifdef __ANDROID__

#include <OBSApp.hpp>
#include <components/InfoChip.hpp>
#include <obs-android-plugin-abi.h>
#include <obs-defs.h>
#include <util/base.h>
#include <utility/AndroidJniContext.hpp>
#include <utility/OBSAndroidPluginStore.hpp>
#include <utility/OBSAndroidPluginValidator.hpp>

#include <Idian/InlineButton.hpp>
#include <Idian/ListHeader.hpp>
#include <Idian/Row.hpp>
#include <Idian/RowList.hpp>
#include <Idian/Utils.hpp>

#include <QApplication>
#include <QDialog>
#include <QDialogButtonBox>
#include <QElapsedTimer>
#include <QFile>
#include <QFileDialog>
#include <QHBoxLayout>
#include <QIcon>
#include <QJniObject>
#include <QLabel>
#include <QMessageBox>
#include <QPointer>
#include <QPushButton>
#include <QStyle>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>
#include <QtCore/private/qjnihelpers_p.h>

#include <dlfcn.h>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <sstream>
#include <sys/stat.h>

extern bool restart;

namespace {

constexpr const char *kInstallerClass = "com/obsproject/studio/ObsPluginInstaller";
namespace fs = std::filesystem;

std::mutex g_openIntentMutex;
bool g_importInProgress = false;
QString g_lastIntentUri;
QElapsedTimer g_lastIntentTimer;

std::string hostQtVersionString()
{
	return OBSAndroidPlugin::formatQtVersion(static_cast<uint32_t>(QT_VERSION));
}

const OBSAndroidPlugin::HostSymbolManifest &loadHostSymbolManifestOnce()
{
	static std::once_flag once;
	static OBSAndroidPlugin::HostSymbolManifest manifest;
	std::call_once(once, []() {
		QFile f(QStringLiteral("assets:/obs-plugin-host-symbols.txt"));
		if (f.open(QIODevice::ReadOnly)) {
			const QByteArray data = f.readAll();
			if (OBSAndroidPlugin::parseHostSymbolManifest(std::string(data.constData(), data.size()),
								      manifest)) {
				blog(LOG_INFO, "[android-plugins] Loaded host symbol manifest (%zu libs, qt=%s)",
				     manifest.libraries.size(), manifest.qt_version.c_str());
			} else {
				blog(LOG_WARNING, "[android-plugins] Failed to parse host symbol manifest asset");
			}
		} else {
			blog(LOG_WARNING, "[android-plugins] Host symbol manifest asset missing; falling back to dlsym");
		}
	});
	return manifest;
}

std::string buildRevisionSeal(const OBSAndroidPlugin::UserPluginRecord &rec)
{
	return "v1\ncontent=" + rec.content_sha256 + "\nbinary=" + rec.binary_sha256 + "\n";
}

bool readFileAll(const fs::path &path, std::string &out)
{
	std::ifstream ifs(path, std::ios::binary);
	if (!ifs.is_open())
		return false;
	std::ostringstream oss;
	oss << ifs.rdbuf();
	out = oss.str();
	return true;
}

bool writeFileAll(const fs::path &path, const std::string &content)
{
	std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
	if (!ofs.is_open())
		return false;
	ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
	ofs.flush();
	return ofs.good();
}

bool copyTreeRecursive(const fs::path &src, const fs::path &dst, std::string &errOut)
{
	std::error_code ec;
	if (!fs::is_directory(src, ec)) {
		errOut = "源目录不存在";
		return false;
	}
	fs::create_directories(dst, ec);
	if (ec) {
		errOut = "创建目标目录失败：" + ec.message();
		return false;
	}
	for (const auto &entry : fs::recursive_directory_iterator(src, ec)) {
		if (ec) {
			errOut = "遍历源目录失败：" + ec.message();
			return false;
		}
		const fs::path rel = fs::relative(entry.path(), src, ec);
		const fs::path target = dst / rel;
		if (entry.is_directory(ec)) {
			fs::create_directories(target, ec);
		} else if (entry.is_regular_file(ec)) {
			fs::create_directories(target.parent_path(), ec);
			fs::copy_file(entry.path(), target, fs::copy_options::overwrite_existing, ec);
		}
		if (ec) {
			errOut = "复制文件失败：" + ec.message();
			return false;
		}
	}
	return true;
}

bool commitStagedRevision(const OBSAndroidPlugin::Store &store, const OBSAndroidPlugin::StagedPluginValidation &val,
			  std::string &errOut)
{
	const auto &rec = val.record;
	const fs::path finalRevDir = store.revisionDir(rec.module, rec.revision);
	const fs::path tempRevDir = store.rootDir() / "store" / rec.module / (".tmp-" + rec.revision);
	const fs::path finalBinFile = store.binaryFile(rec.module, rec.revision);
	const fs::path finalManifestFile = store.dataDir(rec.module, rec.revision) / "manifest.json";
	const fs::path finalSealFile = store.revisionSealFile(rec.module, rec.revision);
	const std::string expectedSeal = buildRevisionSeal(rec);

	std::error_code ec;
	/* Reuse an existing immutable revision directory ONLY when the seal proves both
	 * binary_sha256 AND full content_sha256 (manifest + all data files) match. */
	if (fs::is_regular_file(finalBinFile, ec) && fs::is_regular_file(finalManifestFile, ec)) {
		std::string existingSeal;
		std::string existingBinSha;
		if (readFileAll(finalSealFile, existingSeal) && existingSeal == expectedSeal &&
		    OBSAndroidPlugin::computeFileSha256(finalBinFile, existingBinSha) &&
		    existingBinSha == rec.binary_sha256) {
			return store.registerInstalledRevision(rec);
		}
	}

	fs::remove_all(tempRevDir, ec);
	const fs::path tmpBinDir = tempRevDir / "bin" / "arm64-v8a";
	const fs::path tmpDataDir = tempRevDir / "data";
	fs::create_directories(tmpBinDir, ec);
	if (ec) {
		errOut = "创建插件临时目录失败：" + ec.message();
		return false;
	}

	const fs::path tmpBinFile = tmpBinDir / (rec.module + ".so");
	fs::copy_file(val.staged_binary, tmpBinFile, fs::copy_options::overwrite_existing, ec);
	if (ec) {
		fs::remove_all(tempRevDir, ec);
		errOut = "复制插件二进制失败：" + ec.message();
		return false;
	}

	if (!copyTreeRecursive(val.staged_data_dir, tmpDataDir, errOut)) {
		fs::remove_all(tempRevDir, ec);
		return false;
	}

	if (!writeFileAll(tempRevDir / ".revision-seal", expectedSeal)) {
		fs::remove_all(tempRevDir, ec);
		errOut = "写入插件版本校验标记失败";
		return false;
	}

	/* Enforce read-only permissions on the native binary per Android DCL best practices. */
	::chmod(tmpBinFile.c_str(), 0444);
	const QJniObject jBin = QJniObject::fromString(QString::fromStdString(tmpBinFile.string()));
	QJniObject::callStaticMethod<jboolean>(kInstallerClass, "setReadOnlyBinary", "(Ljava/lang/String;)Z",
					       jBin.object<jstring>());

	if (fs::exists(finalRevDir, ec)) {
		fs::remove_all(finalRevDir, ec);
	}
	fs::rename(tempRevDir, finalRevDir, ec);
	if (ec) {
		fs::remove_all(tempRevDir, ec);
		errOut = "发布插件版本目录失败：" + ec.message();
		return false;
	}

	::chmod(finalBinFile.c_str(), 0444);

	if (!store.registerInstalledRevision(rec)) {
		errOut = "写入插件索引 index.json 失败";
		return false;
	}
	return true;
}

bool showInstallConfirmDialog(QWidget *parent, const OBSAndroidPlugin::StagedPluginValidation &val,
			      const QString & /*fileName*/, bool isUpgrade, const QString &oldVersion,
			      const QString &oldId)
{
	const auto &rec = val.record;
	const bool idMismatch = isUpgrade && !oldId.isEmpty() && oldId != QString::fromStdString(rec.id);

	QDialog dlg(parent);
	dlg.setWindowTitle(isUpgrade ? QStringLiteral("升级插件") : QStringLiteral("安装插件"));
	dlg.setMinimumWidth(460);

	auto *layout = new QVBoxLayout(&dlg);
	layout->setSpacing(10);

	auto *title = new QLabel(
		QStringLiteral("<b>%1</b>").arg(QString::fromStdString(rec.display_name).toHtmlEscaped()), &dlg);
	title->setWordWrap(true);
	layout->addWidget(title);

	QString details;
	if (isUpgrade) {
		details += QStringLiteral("版本：%1 → %2\n")
				   .arg(oldVersion.isEmpty() ? QStringLiteral("未知") : oldVersion,
					QString::fromStdString(rec.version));
	} else {
		details += QStringLiteral("版本：%1\n").arg(QString::fromStdString(rec.version));
	}
	if (!rec.author.empty())
		details += QStringLiteral("作者：%1\n").arg(QString::fromStdString(rec.author));
	if (!rec.repository_url.empty())
		details += QStringLiteral("来源：%1\n").arg(QString::fromStdString(rec.repository_url));
	details += QStringLiteral("SHA-256：%1").arg(QString::fromStdString(rec.package_sha256));

	auto *infoLabel = new QLabel(details, &dlg);
	infoLabel->setWordWrap(true);
	infoLabel->setTextInteractionFlags(Qt::TextSelectableByMouse);
	layout->addWidget(infoLabel);

	if (idMismatch) {
		auto *idWarn = new QLabel(
			QStringLiteral("<b>警告：</b>插件 ID 与已安装版本不一致，请确认来源可信。"), &dlg);
		idWarn->setWordWrap(true);
		idWarn->setStyleSheet(QStringLiteral("padding: 8px; border: 2px solid #dc2626; border-radius: 4px;"));
		layout->addWidget(idWarn);
	}

	auto *warnLabel = new QLabel(
		QStringLiteral("第三方插件将在 OBS 进程中运行，仅安装可信来源。安装后需重启生效。"), &dlg);
	warnLabel->setWordWrap(true);
	warnLabel->setStyleSheet(QStringLiteral("padding: 8px; border: 1px solid #d97706; border-radius: 4px;"));
	layout->addWidget(warnLabel);

	auto *buttons = new QDialogButtonBox(QDialogButtonBox::Cancel, &dlg);
	QPushButton *installBtn =
		buttons->addButton(isUpgrade ? QStringLiteral("升级") : QStringLiteral("安装"),
				   QDialogButtonBox::AcceptRole);
	QObject::connect(installBtn, &QPushButton::clicked, &dlg, &QDialog::accept);
	QObject::connect(buttons, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
	layout->addWidget(buttons);

	return dlg.exec() == QDialog::Accepted;
}

void triggerPendingUriImportOnUiThread(QPointer<QWidget> guard, const QString &uri)
{
	if (!guard || uri.isEmpty())
		return;

	{
		std::lock_guard<std::mutex> lk(g_openIntentMutex);
		if (g_importInProgress) {
			blog(LOG_INFO, "[android-plugins] Ignoring concurrent plugin open intent while import dialog is open");
			return;
		}
		if (g_lastIntentTimer.isValid() && g_lastIntentTimer.elapsed() < 1500 && g_lastIntentUri == uri) {
			blog(LOG_INFO, "[android-plugins] Deduplicated repeated plugin open intent");
			return;
		}
		g_importInProgress = true;
		g_lastIntentUri = uri;
		g_lastIntentTimer.start();
	}

	const bool installed = obsAndroidPluginImportInteractive(guard, uri);

	{
		std::lock_guard<std::mutex> lk(g_openIntentMutex);
		g_importInProgress = false;
	}

	if (installed && guard) {
		const QMessageBox::StandardButton btn =
			QMessageBox::question(guard, QStringLiteral("插件已安装"),
					      QStringLiteral("插件已安装，是否立即重启 OBS？"));
		if (btn == QMessageBox::Yes) {
			restart = true;
			guard->close();
		}
	}
}

class ObsPluginNewIntentListener : public QtAndroidPrivate::NewIntentListener {
public:
	explicit ObsPluginNewIntentListener(QPointer<QWidget> mainWindow) : mainWindow_(std::move(mainWindow)) {}

	bool handleNewIntent(JNIEnv *, jobject intent) override
	{
		if (!intent || !mainWindow_)
			return false;
		const QJniObject ctx = obsAndroidAppContext();
		if (!ctx.isValid())
			return false;
		const QJniObject uriObj = QJniObject::callStaticObjectMethod(
			kInstallerClass, "extractOpenPluginUriFromIntent",
			"(Landroid/content/Context;Landroid/content/Intent;)Ljava/lang/String;",
			ctx.object<jobject>(), intent);
		const QString uri = uriObj.isValid() ? uriObj.toString().trimmed() : QString();
		if (uri.isEmpty())
			return false;

		QPointer<QWidget> guard = mainWindow_;
		QMetaObject::invokeMethod(
			guard, [guard, uri]() { triggerPendingUriImportOnUiThread(guard, uri); },
			Qt::QueuedConnection);
		return true;
	}

private:
	QPointer<QWidget> mainWindow_;
};

} // namespace

bool obsAndroidPluginImportInteractive(QWidget *parent, const QString &preselectedUri)
{
	QString picked = preselectedUri.trimmed();
	if (picked.isEmpty()) {
		const QUrl pickedUrl = QFileDialog::getOpenFileUrl(
			parent, QStringLiteral("选择插件包"), QUrl(),
			QStringLiteral("OBS 插件 (*.obsplugin *.zip);;所有文件 (*.*)"));
		if (pickedUrl.isEmpty())
			return false;
		picked = pickedUrl.isLocalFile() ? pickedUrl.toLocalFile() : pickedUrl.toString(QUrl::FullyEncoded);
		if (picked.isEmpty())
			return false;
	}

	const fs::path storeRoot = OBSAndroidPlugin::Store::defaultRootFromEnv();
	if (storeRoot.empty()) {
		QMessageBox::warning(parent, QStringLiteral("导入插件失败"),
				     QStringLiteral("OBS_ROOT_PATH 未初始化，无法访问插件存储目录。"));
		return false;
	}

	OBSAndroidPlugin::Store store(storeRoot);
	if (!store.ensureLayout()) {
		QMessageBox::warning(parent, QStringLiteral("导入插件失败"),
				     QStringLiteral("无法创建用户插件存储目录。"));
		return false;
	}

	const fs::path stagingParent = storeRoot / ".staging";
	const QJniObject srcObj = QJniObject::fromString(picked);
	const QJniObject dstObj = QJniObject::fromString(QString::fromStdString(stagingParent.string()));
	const QJniObject resObj = QJniObject::callStaticObjectMethod(
		kInstallerClass, "extractPackageToStaging",
		"(Landroid/content/Context;Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;",
		obsAndroidAppContext().object<jobject>(), srcObj.object<jstring>(), dstObj.object<jstring>());

	const QString res = resObj.isValid() ? resObj.toString() : QStringLiteral("ERR:JNI 调用失败");
	if (!res.startsWith(QLatin1String("OK:"))) {
		QMessageBox::warning(parent, QStringLiteral("导入插件失败"),
				     QStringLiteral("无法解包插件归档：\n%1").arg(res.mid(4)));
		return false;
	}

	const QStringList parts = res.mid(3).split(QLatin1Char('|'));
	if (parts.size() < 3) {
		QMessageBox::warning(parent, QStringLiteral("导入插件失败"), QStringLiteral("解包结果格式异常。"));
		return false;
	}

	const QString stagingDir = parts.at(0);
	const QString packageSha256 = parts.at(1);
	const QString displayFileName = parts.at(2);

	auto discardStage = [&stagingDir]() {
		const QJniObject sObj = QJniObject::fromString(stagingDir);
		QJniObject::callStaticMethod<void>(kInstallerClass, "discardStaging", "(Ljava/lang/String;)V",
						   sObj.object<jstring>());
	};

	OBSAndroidPlugin::ValidationOptions opts;
	opts.host_abi_version = obs_android_host_plugin_abi_version();
	opts.host_ndk_major = OBS_ANDROID_PLUGIN_NDK_MAJOR;
	opts.host_min_sdk = OBS_ANDROID_PLUGIN_MIN_SDK;
	opts.host_libobs_api_ver = LIBOBS_API_VER;
	opts.host_qt_version = static_cast<uint32_t>(QT_VERSION);
	const auto &hostManifest = loadHostSymbolManifestOnce();
	if (!hostManifest.empty())
		opts.host_symbols = &hostManifest;
	opts.host_symbol_exists = [](const std::string &sym) { return dlsym(RTLD_DEFAULT, sym.c_str()) != nullptr; };

	OBSAndroidPlugin::StagedPluginValidation validation;
	try {
		validation = OBSAndroidPlugin::validateStagedPackage(
			fs::path(stagingDir.toStdString()), packageSha256.toStdString(), opts);
	} catch (const std::exception &e) {
		validation.ok = false;
		validation.error = std::string("插件校验异常：") + e.what();
	}

	if (!validation.ok) {
		discardStage();
		QMessageBox::warning(parent, QStringLiteral("插件校验未通过"),
				     QStringLiteral("无法安装该插件：\n\n%1")
					     .arg(QString::fromStdString(validation.error)));
		return false;
	}

	const OBSAndroidPlugin::PluginIndex currentIdx = store.loadActiveIndex();
	const auto itExisting = currentIdx.plugins.find(validation.record.module);
	const bool isUpgrade = (itExisting != currentIdx.plugins.end());
	const QString oldVersion = isUpgrade ? QString::fromStdString(itExisting->second.version) : QString();
	const QString oldId = isUpgrade ? QString::fromStdString(itExisting->second.id) : QString();

	if (!showInstallConfirmDialog(parent, validation, displayFileName, isUpgrade, oldVersion, oldId)) {
		discardStage();
		return false;
	}

	std::string commitErr;
	const bool committed = commitStagedRevision(store, validation, commitErr);
	discardStage();

	if (!committed) {
		QMessageBox::warning(parent, QStringLiteral("安装插件失败"),
				     QStringLiteral("校验已通过，但写入插件目录失败：\n%1")
					     .arg(QString::fromStdString(commitErr)));
		return false;
	}

	blog(LOG_INFO, "[android-plugins] Installed user plugin '%s' version='%s' rev='%s' abi=%u",
	     validation.record.module.c_str(), validation.record.version.c_str(), validation.record.revision.c_str(),
	     validation.record.abi_version);
	return true;
}

void obsAndroidPluginAttachBootHealthMonitor(QWidget *mainWindow)
{
	if (!mainWindow)
		return;

	QPointer<QWidget> guard(mainWindow);

	/* Register warm onNewIntent listener so opening a .obsplugin while OBS is
	 * already running immediately launches the install confirmation flow. */
	auto intentListener = std::make_shared<ObsPluginNewIntentListener>(guard);
	QtAndroidPrivate::registerNewIntentListener(intentListener.get());
	QObject::connect(mainWindow, &QObject::destroyed, mainWindow, [intentListener]() {
		QtAndroidPrivate::unregisterNewIntentListener(intentListener.get());
	});

	/* Reusable foreground health promotion timer: pauses if a permission dialog or
	 * background switch interrupts startup, and automatically re-arms on return to
	 * Qt::ApplicationActive so boot-state never stalls in scene_init. */
	if (OBSAndroidPlugin::isAndroidPluginBootActive()) {
		auto *healthTimer = new QTimer(mainWindow);
		healthTimer->setSingleShot(true);
		healthTimer->setInterval(6000);

		QObject::connect(healthTimer, &QTimer::timeout, mainWindow, [guard, healthTimer]() {
			if (!guard || !OBSAndroidPlugin::isAndroidPluginBootActive())
				return;
			if (qApp->applicationState() == Qt::ApplicationActive) {
				OBSAndroidPlugin::markAndroidPluginBootHealthy();
				healthTimer->stop();
			} else {
				OBSAndroidPlugin::markAndroidPluginAppBackgrounded();
			}
		});

		QObject::connect(qApp, &QGuiApplication::applicationStateChanged, mainWindow,
				 [healthTimer](Qt::ApplicationState state) {
					 if (!OBSAndroidPlugin::isAndroidPluginBootActive())
						 return;
					 if (state == Qt::ApplicationActive) {
						 OBSAndroidPlugin::markAndroidPluginAppForegrounded();
						 if (!healthTimer->isActive())
							 healthTimer->start();
					 } else {
						 healthTimer->stop();
						 OBSAndroidPlugin::markAndroidPluginAppBackgrounded();
					 }
				 });

		if (qApp->applicationState() == Qt::ApplicationActive) {
			healthTimer->start();
		} else {
			OBSAndroidPlugin::markAndroidPluginAppBackgrounded();
		}
	}

	/* Surface any crash-recovery notice and cold-launch .obsplugin intent after expose. */
	QTimer::singleShot(900, mainWindow, [guard] {
		if (!guard)
			return;
		const std::string notice = OBSAndroidPlugin::consumeAndroidPluginRecoveryNotice();
		if (!notice.empty()) {
			QMessageBox::warning(guard, QStringLiteral("插件启动恢复"),
					     QString::fromStdString(notice));
		}

		const QJniObject act = obsAndroidActivity();
		if (!act.isValid())
			return;
		const QJniObject uriObj = QJniObject::callStaticObjectMethod(
			kInstallerClass, "consumePendingOpenPluginUri",
			"(Landroid/app/Activity;)Ljava/lang/String;", act.object<jobject>());
		const QString pendingUri = uriObj.isValid() ? uriObj.toString().trimmed() : QString();
		if (!pendingUri.isEmpty()) {
			triggerPendingUriImportOnUiThread(guard, pendingUri);
		}
	});
}

void obsAndroidPluginAttachManagerUi(QDialog *dialog, QWidget *modulesList, std::function<void()> onStoreMutated)
{
	if (!dialog || !modulesList)
		return;
	auto *outerLayout = qobject_cast<QVBoxLayout *>(modulesList->layout());
	if (!outerLayout)
		return;

	auto *userPluginList = new idian::RowList(modulesList);
	auto *header = new idian::ListHeader(userPluginList, QStringLiteral("第三方插件"),
					     QStringLiteral("管理已导入的第三方插件"));
	auto *importBtn = new QPushButton(QStringLiteral("导入插件"), header);
	importBtn->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Fixed);
	if (auto *headerLayout = qobject_cast<QHBoxLayout *>(header->layout())) {
		headerLayout->addWidget(importBtn, 0, Qt::AlignRight | Qt::AlignVCenter);
	}
	userPluginList->addHeader(header);

	auto rebuildList = std::make_shared<std::function<void()>>();
	*rebuildList = [dialog, userPluginList, header, onStoreMutated, rebuildList]() {
		userPluginList->clear();

		const fs::path root = OBSAndroidPlugin::Store::defaultRootFromEnv();
		if (root.empty()) {
			header->setDescription(QStringLiteral("尚未安装第三方插件"));
			return;
		}
		OBSAndroidPlugin::Store store(root);
		const auto plugins = store.listInstalledPlugins();
		if (plugins.empty()) {
			header->setDescription(QStringLiteral("尚未安装第三方插件"));
			return;
		}
		header->setDescription(QStringLiteral("管理已导入的第三方插件"));

		const uint32_t hostAbi = obs_android_host_plugin_abi_version();
		const std::string hostQt = hostQtVersionString();
		static const QIcon trashIcon(QStringLiteral(":/res/images/trash.svg"));

		for (const auto &rec : plugins) {
			auto *row = new idian::Row(userPluginList);
			row->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Preferred);

			auto *moduleText = new QWidget(row);
			moduleText->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Preferred);
			auto *infoLayout = new QVBoxLayout(moduleText);
			infoLayout->setContentsMargins(0, 0, 0, 0);

			auto *headerRow = new QHBoxLayout();
			headerRow->setContentsMargins(0, 0, 0, 0);
			headerRow->setAlignment(Qt::AlignLeft);
			infoLayout->addLayout(headerRow);

			std::string incompatReason;
			const bool compatible =
				OBSAndroidPlugin::isRecordCompatibleWithHost(rec, hostAbi, hostQt, &incompatReason);

			const QString dispName = !rec.display_name.empty() ? QString::fromStdString(rec.display_name)
									   : QString::fromStdString(rec.module);
			auto *nameLabel = new QLabel(dispName, moduleText);
			nameLabel->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Minimum);
			nameLabel->setIndent(0);
			idian::Utils::addClass(nameLabel, "title");
			if (!rec.enabled || !compatible)
				idian::Utils::addClass(nameLabel, "text-muted");
			headerRow->addWidget(nameLabel);

			if (!rec.version.empty()) {
				auto *versionLabel = new QLabel(QString::fromStdString(rec.version), moduleText);
				versionLabel->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Minimum);
				idian::Utils::addClass(versionLabel, "description");
				headerRow->addWidget(versionLabel);
			}

			if (!compatible) {
				auto *compatChip = new InfoChip(QString::fromStdString(incompatReason), moduleText);
				idian::Utils::addClass(compatChip, "bg-warning");
				idian::Utils::addClass(compatChip, "text-warning");
				headerRow->addWidget(compatChip);
			} else if (!rec.enabled) {
				auto *statusChip = new InfoChip(QStringLiteral("已禁用"), moduleText);
				idian::Utils::addClass(statusChip, "bg-info");
				idian::Utils::addClass(statusChip, "text-muted");
				headerRow->addWidget(statusChip);
			}

			row->layout()->addWidget(moduleText, 1);

			if (const auto rollbackTarget = store.rollbackTargetFor(rec.module, hostAbi, hostQt);
			    rollbackTarget.has_value()) {
				const QString rbLabel = rollbackTarget->version.empty()
								? QStringLiteral("回滚")
								: QStringLiteral("回滚至 %1")
									  .arg(QString::fromStdString(rollbackTarget->version));
				auto *rollbackBtn = new QPushButton(rbLabel, row);
				rollbackBtn->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Fixed);
				const std::string modName = rec.module;
				QObject::connect(rollbackBtn, &QPushButton::clicked, dialog,
						 [dialog, modName, hostAbi, hostQt, onStoreMutated, rebuildList]() {
							 OBSAndroidPlugin::Store st(
								 OBSAndroidPlugin::Store::defaultRootFromEnv());
							 if (st.rollbackPluginToLkg(modName, hostAbi, hostQt)) {
								 if (onStoreMutated)
									 onStoreMutated();
								 (*rebuildList)();
								 QMessageBox::information(
									 dialog, QStringLiteral("已安排回滚"),
									 QStringLiteral("已回滚至上一版本，保存并重启后生效。"));
							 }
						 });
				row->addWidget(rollbackBtn);
			}

			auto *removeBtn = new idian::InlineButton(row);
			removeBtn->setAccessibleName(QStringLiteral("卸载"));
			removeBtn->setToolTip(QStringLiteral("卸载"));
			removeBtn->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Maximum);
			removeBtn->setIcon(trashIcon);
			idian::Utils::addClass(removeBtn, "icon-trash");

			const std::string modName = rec.module;
			QObject::connect(removeBtn, &QAbstractButton::clicked, dialog,
					 [dialog, modName, dispName, onStoreMutated, rebuildList]() {
						 const auto ans = QMessageBox::question(
							 dialog, QStringLiteral("卸载插件"),
							 QStringLiteral("确定卸载 \"%1\"？重启后生效。").arg(dispName));
						 if (ans != QMessageBox::Yes)
							 return;
						 OBSAndroidPlugin::Store st(
							 OBSAndroidPlugin::Store::defaultRootFromEnv());
						 if (st.uninstallPlugin(modName)) {
							 if (onStoreMutated)
								 onStoreMutated();
							 (*rebuildList)();
						 }
					 });
			row->addWidget(removeBtn);

			userPluginList->addRow(row);
		}

		userPluginList->style()->polish(userPluginList);
		QEvent styleEv(QEvent::StyleChange);
		QApplication::sendEvent(userPluginList, &styleEv);
	};

	QObject::connect(importBtn, &QPushButton::clicked, dialog, [dialog, onStoreMutated, rebuildList]() {
		if (obsAndroidPluginImportInteractive(dialog)) {
			if (onStoreMutated)
				onStoreMutated();
			(*rebuildList)();
		}
	});

	(*rebuildList)();
	outerLayout->insertWidget(0, userPluginList);
}

void obsAndroidPluginSyncEnabledStates(const std::vector<std::pair<std::string, bool>> &states)
{
	const fs::path root = OBSAndroidPlugin::Store::defaultRootFromEnv();
	if (root.empty())
		return;
	OBSAndroidPlugin::Store store(root);
	for (const auto &[mod, enabled] : states)
		store.setPluginEnabled(mod, enabled);
}

#endif
