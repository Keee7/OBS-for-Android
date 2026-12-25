/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "OBSAndroidPluginManager.hpp"

#ifdef __ANDROID__

#include <OBSApp.hpp>
#include <obs-android-plugin-abi.h>
#include <obs-defs.h>
#include <util/base.h>
#include <utility/AndroidJniContext.hpp>
#include <utility/OBSAndroidPluginStore.hpp>
#include <utility/OBSAndroidPluginValidator.hpp>

#include <QApplication>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFileDialog>
#include <QFrame>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QJniObject>
#include <QLabel>
#include <QMessageBox>
#include <QPointer>
#include <QPushButton>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>

#include <dlfcn.h>
#include <filesystem>
#include <sys/stat.h>

extern bool restart;

namespace {

constexpr const char *kInstallerClass = "com/obsproject/studio/ObsPluginInstaller";
namespace fs = std::filesystem;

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

	std::error_code ec;
	/* If this exact immutable revision already exists with matching SHA-256, reuse it safely. */
	if (fs::is_regular_file(finalBinFile, ec)) {
		std::string existingSha;
		if (OBSAndroidPlugin::computeFileSha256(finalBinFile, existingSha) && existingSha == rec.binary_sha256) {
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
			      const QString &fileName, bool isUpgrade, const QString &oldVersion)
{
	const auto &rec = val.record;
	QDialog dlg(parent);
	dlg.setWindowTitle(isUpgrade ? QStringLiteral("确认升级第三方插件") : QStringLiteral("确认安装第三方插件"));
	dlg.setMinimumWidth(480);

	auto *layout = new QVBoxLayout(&dlg);
	auto *title = new QLabel(
		QStringLiteral("<b>%1</b> (%2)").arg(QString::fromStdString(rec.display_name).toHtmlEscaped(),
						     QString::fromStdString(rec.module).toHtmlEscaped()),
		&dlg);
	title->setWordWrap(true);
	layout->addWidget(title);

	QString details;
	details += QStringLiteral("• 安装包：%1\n").arg(fileName);
	details += QStringLiteral("• 插件 ID：%1\n").arg(QString::fromStdString(rec.id));
	if (isUpgrade) {
		details += QStringLiteral("• 版本：%1 → %2（支持一键回滚）\n")
				   .arg(oldVersion.isEmpty() ? QStringLiteral("未知") : oldVersion,
					QString::fromStdString(rec.version));
	} else {
		details += QStringLiteral("• 版本：%1\n").arg(QString::fromStdString(rec.version));
	}
	if (!rec.author.empty())
		details += QStringLiteral("• 作者：%1\n").arg(QString::fromStdString(rec.author));
	if (!rec.repository_url.empty())
		details += QStringLiteral("• 来源仓库：%1\n").arg(QString::fromStdString(rec.repository_url));
	details += QStringLiteral("• 校验通过：ARM64 · 16 KB 页对齐 · Pure-C · ABI v%1 · NDK r%2\n")
			   .arg(rec.abi_version)
			   .arg(rec.ndk_major);
	details += QStringLiteral("• 插件包 SHA-256：\n  %1\n").arg(QString::fromStdString(rec.package_sha256));
	details += QStringLiteral("• 二进制 SHA-256：\n  %1").arg(QString::fromStdString(rec.binary_sha256));

	auto *infoLabel = new QLabel(details, &dlg);
	infoLabel->setWordWrap(true);
	infoLabel->setTextInteractionFlags(Qt::TextSelectableByMouse);
	layout->addWidget(infoLabel);

	auto *warnLabel = new QLabel(
		QStringLiteral(
			"<b>安全提示：</b>第三方原生插件将在 OBS 主进程内运行，拥有与 OBS 相同的权限与数据访问能力。"
			"请核对上方 SHA-256，仅安装来自可信来源的插件。安装后需重启 OBS 生效。"),
		&dlg);
	warnLabel->setWordWrap(true);
	warnLabel->setStyleSheet(QStringLiteral("padding: 8px; border: 1px solid #d97706; border-radius: 4px;"));
	layout->addWidget(warnLabel);

	auto *buttons = new QDialogButtonBox(QDialogButtonBox::Cancel, &dlg);
	QPushButton *installBtn =
		buttons->addButton(isUpgrade ? QStringLiteral("确认升级") : QStringLiteral("确认安装"),
				   QDialogButtonBox::AcceptRole);
	QObject::connect(installBtn, &QPushButton::clicked, &dlg, &QDialog::accept);
	QObject::connect(buttons, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
	layout->addWidget(buttons);

	return dlg.exec() == QDialog::Accepted;
}

} // namespace

bool obsAndroidPluginImportInteractive(QWidget *parent, const QString &preselectedUri)
{
	QString picked = preselectedUri.trimmed();
	if (picked.isEmpty()) {
		const QUrl pickedUrl = QFileDialog::getOpenFileUrl(
			parent, QStringLiteral("选择 Android 插件包（.obsplugin / .zip）"), QUrl(),
			QStringLiteral("OBS Android 插件 (*.obsplugin *.zip);;所有文件 (*.*)"));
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
	opts.host_symbol_exists = [](const std::string &sym) { return dlsym(RTLD_DEFAULT, sym.c_str()) != nullptr; };

	const OBSAndroidPlugin::StagedPluginValidation validation = OBSAndroidPlugin::validateStagedPackage(
		fs::path(stagingDir.toStdString()), packageSha256.toStdString(), opts);

	if (!validation.ok) {
		discardStage();
		QMessageBox::warning(
			parent, QStringLiteral("插件兼容性校验未通过"),
			QStringLiteral("已拒绝安装该插件（未加载任何二进制代码）：\n\n%1")
				.arg(QString::fromStdString(validation.error)));
		return false;
	}

	const OBSAndroidPlugin::PluginIndex currentIdx = store.loadActiveIndex();
	const auto itExisting = currentIdx.plugins.find(validation.record.module);
	const bool isUpgrade = (itExisting != currentIdx.plugins.end());
	const QString oldVersion = isUpgrade ? QString::fromStdString(itExisting->second.version) : QString();

	if (!showInstallConfirmDialog(parent, validation, displayFileName, isUpgrade, oldVersion)) {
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

	/* Mark app backgrounding during startup so Android LMK / recents swipe does not
	 * falsely trigger a plugin crash rollback on next launch. */
	QObject::connect(qApp, &QGuiApplication::applicationStateChanged, mainWindow, [](Qt::ApplicationState state) {
		if (state == Qt::ApplicationSuspended || state == Qt::ApplicationHidden)
			OBSAndroidPlugin::markAndroidPluginAppBackgrounded();
	});

	/* Promote active plugin index to Last-Known-Good after a short healthy uptime window. */
	QTimer::singleShot(6000, mainWindow, [guard] {
		if (!guard)
			return;
		if (qApp->applicationState() == Qt::ApplicationActive) {
			OBSAndroidPlugin::markAndroidPluginBootHealthy();
		} else {
			/* App was backgrounded before 6s elapsed; avoid false rollback and promote when active. */
			OBSAndroidPlugin::markAndroidPluginAppBackgrounded();
		}
	});

	/* Surface any crash-recovery rollback/auto-disable notice after window expose. */
	QTimer::singleShot(900, mainWindow, [guard] {
		if (!guard)
			return;
		const std::string notice = OBSAndroidPlugin::consumeAndroidPluginRecoveryNotice();
		if (!notice.empty()) {
			QMessageBox::warning(guard, QStringLiteral("插件启动恢复"),
					     QString::fromStdString(notice));
		}

		/* Check if OBS was launched via "Open with OBS" on a .obsplugin file. */
		const QJniObject act = obsAndroidActivity();
		if (!act.isValid())
			return;
		const QJniObject uriObj = QJniObject::callStaticObjectMethod(
			kInstallerClass, "consumePendingOpenPluginUri",
			"(Landroid/app/Activity;)Ljava/lang/String;", act.object<jobject>());
		const QString pendingUri = uriObj.isValid() ? uriObj.toString().trimmed() : QString();
		if (!pendingUri.isEmpty()) {
			if (obsAndroidPluginImportInteractive(guard, pendingUri)) {
				const QMessageBox::StandardButton btn = QMessageBox::question(
					guard, QStringLiteral("插件已安装"),
					QStringLiteral("插件已安装成功，需要重启 OBS 后生效。是否立即重启？"));
				if (btn == QMessageBox::Yes) {
					restart = true;
					guard->close();
				}
			}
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

	auto *box = new QGroupBox(
		QStringLiteral("第三方原生插件（Android · Pure-C · ABI v%1）")
			.arg(obs_android_host_plugin_abi_version()),
		modulesList);
	auto *boxLayout = new QVBoxLayout(box);

	auto *topRow = new QHBoxLayout();
	auto *desc = new QLabel(
		QStringLiteral("支持导入 .obsplugin 扩展包（静态校验 16 KB 对齐、ABI 与符号白名单，异常启动自动回滚）。"),
		box);
	desc->setWordWrap(true);
	auto *importBtn = new QPushButton(QStringLiteral("导入插件 (.obsplugin)…"), box);
	topRow->addWidget(desc, 1);
	topRow->addWidget(importBtn);
	boxLayout->addLayout(topRow);

	auto *listContainer = new QWidget(box);
	auto *listLayout = new QVBoxLayout(listContainer);
	listLayout->setContentsMargins(0, 4, 0, 0);
	listLayout->setSpacing(6);
	boxLayout->addWidget(listContainer);

	auto rebuildList = std::make_shared<std::function<void()>>();
	*rebuildList = [dialog, listContainer, listLayout, onStoreMutated, rebuildList]() {
		while (QLayoutItem *item = listLayout->takeAt(0)) {
			if (QWidget *w = item->widget())
				w->deleteLater();
			delete item;
		}

		const fs::path root = OBSAndroidPlugin::Store::defaultRootFromEnv();
		if (root.empty())
			return;
		OBSAndroidPlugin::Store store(root);
		const auto plugins = store.listInstalledPlugins();
		if (plugins.empty()) {
			auto *empty = new QLabel(QStringLiteral("尚未安装任何第三方插件。"), listContainer);
			empty->setStyleSheet(QStringLiteral("color: gray;"));
			listLayout->addWidget(empty);
			return;
		}

		for (const auto &rec : plugins) {
			auto *rowFrame = new QFrame(listContainer);
			rowFrame->setFrameShape(QFrame::StyledPanel);
			auto *rowLayout = new QHBoxLayout(rowFrame);
			rowLayout->setContentsMargins(8, 6, 8, 6);

			const QString title =
				QStringLiteral("<b>%1</b>  v%2  <span style='color:gray'>[%3 · rev %4 · %5]</span>")
					.arg(QString::fromStdString(rec.display_name).toHtmlEscaped(),
					     QString::fromStdString(rec.version).toHtmlEscaped(),
					     QString::fromStdString(rec.module).toHtmlEscaped(),
					     QString::fromStdString(rec.revision.substr(0, 8)).toHtmlEscaped(),
					     rec.enabled ? QStringLiteral("已启用") : QStringLiteral("已禁用"));
			auto *label = new QLabel(title, rowFrame);
			label->setWordWrap(true);
			rowLayout->addWidget(label, 1);

			if (store.hasRollbackRevision(rec.module)) {
				auto *rollbackBtn = new QPushButton(QStringLiteral("回滚"), rowFrame);
				const std::string modName = rec.module;
				QObject::connect(rollbackBtn, &QPushButton::clicked, dialog,
						 [dialog, modName, onStoreMutated, rebuildList]() {
							 OBSAndroidPlugin::Store st(
								 OBSAndroidPlugin::Store::defaultRootFromEnv());
							 if (st.rollbackPluginToLkg(modName)) {
								 if (onStoreMutated)
									 onStoreMutated();
								 (*rebuildList)();
								 QMessageBox::information(
									 dialog, QStringLiteral("已安排回滚"),
									 QStringLiteral("插件 \"%1\" 已回滚至上一可用版本，保存并重启 OBS 后生效。")
										 .arg(QString::fromStdString(modName)));
							 }
						 });
				rowLayout->addWidget(rollbackBtn);
			}

			auto *uninstallBtn = new QPushButton(QStringLiteral("卸载"), rowFrame);
			const std::string modName = rec.module;
			const QString dispName = QString::fromStdString(rec.display_name);
			QObject::connect(uninstallBtn, &QPushButton::clicked, dialog,
					 [dialog, modName, dispName, onStoreMutated, rebuildList]() {
						 const auto ans = QMessageBox::question(
							 dialog, QStringLiteral("确认卸载插件"),
							 QStringLiteral("确定卸载第三方插件 \"%1\"（%2）？\n卸载将在重启 OBS 后生效并清理旧文件。")
								 .arg(dispName, QString::fromStdString(modName)));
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
			rowLayout->addWidget(uninstallBtn);
			listLayout->addWidget(rowFrame);
		}
	};

	QObject::connect(importBtn, &QPushButton::clicked, dialog, [dialog, onStoreMutated, rebuildList]() {
		if (obsAndroidPluginImportInteractive(dialog)) {
			if (onStoreMutated)
				onStoreMutated();
			(*rebuildList)();
		}
	});

	(*rebuildList)();
	outerLayout->insertWidget(0, box);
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
