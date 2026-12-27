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
#include <QDateTime>
#include <QDesktopServices>
#include <QDialog>
#include <QDialogButtonBox>
#include <QElapsedTimer>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFrame>
#include <QHBoxLayout>
#include <QIcon>
#include <QJniObject>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QListWidget>
#include <QMessageBox>
#include <QPointer>
#include <QPushButton>
#include <QScrollArea>
#include <QSet>
#include <QStyle>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>
#include <QtCore/private/qjnihelpers_p.h>

#include <algorithm>
#include <cstring>
#include <dlfcn.h>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <sys/stat.h>
#include <thread>

extern bool restart;

namespace {

constexpr const char *kInstallerClass = "com/obsproject/studio/ObsPluginInstaller";
constexpr const char *kPluginDirectoryBaseUrl = "https://keee7.github.io/OBS-for-Android-Plugins/";
constexpr const char *kPluginRegistryUrl = "https://keee7.github.io/OBS-for-Android-Plugins/registry.json";
namespace fs = std::filesystem;

bool isAndroidUiChinese()
{
	const char *locale = App() ? App()->GetLocale() : nullptr;
	return locale && (std::strncmp(locale, "zh", 2) == 0 || std::strncmp(locale, "ZH", 2) == 0);
}

QString androidPluginDirectoryUrl(const QString &subPath = QString())
{
	QString url = QString::fromLatin1(kPluginDirectoryBaseUrl);
	if (!subPath.isEmpty())
		url += subPath;
	url += isAndroidUiChinese() ? QStringLiteral("?lang=zh") : QStringLiteral("?lang=en");
	return url;
}

void openAndroidExternalUrl(const QString &url)
{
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

void openAndroidPluginDirectory()
{
	openAndroidExternalUrl(androidPluginDirectoryUrl());
}

struct RemotePluginItem {
	QString module;
	QString id;
	QString name;
	QString upstreamAuthor;
	QString porter;
	QString summary;
	QString changelog;
	QString verificationStatus;
	QString version;
	QStringList downloadUrls;
	QString packageSha256;
	qint64 fileSize = 0;
	bool compatible = false;
	bool suspended = false;
	bool hasValidSha256 = false;
};

struct RemotePackageExpectation {
	QString module;
	QString id;
	QString version;
	QString packageSha256;
	QString author;
	QString porter;
};

enum class PluginUpdateKind {
	None,
	NewVersion,
	NewBuild,
};

bool isValidSha256Hex(const QString &value)
{
	if (value.size() != 64)
		return false;
	for (const QChar c : value) {
		const ushort u = c.unicode();
		const bool isHex = (u >= '0' && u <= '9') || (u >= 'a' && u <= 'f') || (u >= 'A' && u <= 'F');
		if (!isHex)
			return false;
	}
	return true;
}

QString getAndroidHostAppVersion()
{
	QString version;
	const QJniObject ctx = obsAndroidAppContext();
	if (ctx.isValid()) {
		const QJniObject verObj = QJniObject::callStaticObjectMethod(
			"com/obsproject/studio/ObsUpdateHost", "installedVersionName",
			"(Landroid/content/Context;)Ljava/lang/String;", ctx.object<jobject>());
		if (verObj.isValid())
			version = verObj.toString().trimmed();
	}
	if (version.isEmpty())
		version = QString::fromUtf8(OBS_ANDROID_VERSION_NAME);
	return version;
}

QString formatNetworkErrorUi(const QString &raw)
{
	const QString trimmed = raw.trimmed();
	if (trimmed.contains(QLatin1String("Missing or invalid expected SHA-256"), Qt::CaseInsensitive))
		return QTStr("PluginManager.Android.NetErr.MissingSha");
	if (trimmed.contains(QLatin1String("Package SHA-256 mismatch"), Qt::CaseInsensitive))
		return QTStr("PluginManager.Android.NetErr.ShaMismatch");
	if (trimmed.contains(QLatin1String("timed out"), Qt::CaseInsensitive) ||
	    trimmed.contains(QLatin1String("Timeout"), Qt::CaseInsensitive))
		return QTStr("PluginManager.Android.NetErr.Timeout");
	if (trimmed.contains(QLatin1String("Unable to resolve host"), Qt::CaseInsensitive) ||
	    trimmed.contains(QLatin1String("UnknownHost"), Qt::CaseInsensitive))
		return QTStr("PluginManager.Android.NetErr.DnsFailed");
	if (trimmed.contains(QLatin1String("Failed to connect"), Qt::CaseInsensitive) ||
	    trimmed.contains(QLatin1String("ConnectException"), Qt::CaseInsensitive) ||
	    trimmed.contains(QLatin1String("Network is unreachable"), Qt::CaseInsensitive) ||
	    trimmed.contains(QLatin1String("Connection reset"), Qt::CaseInsensitive) ||
	    trimmed.contains(QLatin1String("ECONNREFUSED"), Qt::CaseInsensitive))
		return QTStr("PluginManager.Android.NetErr.ConnectFailed");
	if (trimmed.contains(QLatin1String("SSL"), Qt::CaseInsensitive) ||
	    trimmed.contains(QLatin1String("TLS"), Qt::CaseInsensitive) ||
	    trimmed.contains(QLatin1String("Handshake"), Qt::CaseInsensitive) ||
	    trimmed.contains(QLatin1String("Certificate"), Qt::CaseInsensitive))
		return QTStr("PluginManager.Android.NetErr.SslFailed");
	return trimmed;
}

int compareVersionToken(const QString &a, const QString &b)
{
	bool aOk = false;
	bool bOk = false;
	const qulonglong aNum = a.toULongLong(&aOk);
	const qulonglong bNum = b.toULongLong(&bOk);
	if (aOk && bOk) {
		if (aNum < bNum)
			return -1;
		if (aNum > bNum)
			return 1;
		return 0;
	}
	return QString::compare(a, b, Qt::CaseInsensitive);
}

int comparePluginVersions(const QString &lhsRaw, const QString &rhsRaw)
{
	auto normalize = [](QString v) {
		v = v.trimmed();
		if (v.startsWith(QLatin1Char('v'), Qt::CaseInsensitive) && v.size() > 1 && v.at(1).isDigit())
			v.remove(0, 1);
		const qsizetype plusIdx = v.indexOf(QLatin1Char('+'));
		if (plusIdx >= 0)
			v.truncate(plusIdx);
		return v;
	};

	const QString lhs = normalize(lhsRaw);
	const QString rhs = normalize(rhsRaw);
	if (lhs == rhs)
		return 0;

	const qsizetype lDash = lhs.indexOf(QLatin1Char('-'));
	const qsizetype rDash = rhs.indexOf(QLatin1Char('-'));
	const QString lCore = lDash >= 0 ? lhs.left(lDash) : lhs;
	const QString rCore = rDash >= 0 ? rhs.left(rDash) : rhs;
	const QString lPre = lDash >= 0 ? lhs.mid(lDash + 1) : QString();
	const QString rPre = rDash >= 0 ? rhs.mid(rDash + 1) : QString();

	const QStringList lParts = lCore.split(QLatin1Char('.'), Qt::SkipEmptyParts);
	const QStringList rParts = rCore.split(QLatin1Char('.'), Qt::SkipEmptyParts);
	const qsizetype maxLen = std::max(lParts.size(), rParts.size());
	for (qsizetype i = 0; i < maxLen; ++i) {
		const QString lp = i < lParts.size() ? lParts.at(i) : QStringLiteral("0");
		const QString rp = i < rParts.size() ? rParts.at(i) : QStringLiteral("0");
		const int cmp = compareVersionToken(lp, rp);
		if (cmp != 0)
			return cmp;
	}

	if (lPre.isEmpty() && rPre.isEmpty())
		return 0;
	if (lPre.isEmpty())
		return 1;
	if (rPre.isEmpty())
		return -1;

	const QStringList lPreParts = lPre.split(QLatin1Char('.'), Qt::SkipEmptyParts);
	const QStringList rPreParts = rPre.split(QLatin1Char('.'), Qt::SkipEmptyParts);
	const qsizetype preLen = std::max(lPreParts.size(), rPreParts.size());
	for (qsizetype i = 0; i < preLen; ++i) {
		if (i >= lPreParts.size())
			return -1;
		if (i >= rPreParts.size())
			return 1;
		const int cmp = compareVersionToken(lPreParts.at(i), rPreParts.at(i));
		if (cmp != 0)
			return cmp;
	}
	return 0;
}

PluginUpdateKind detectPluginUpdate(const OBSAndroidPlugin::UserPluginRecord &installed, const RemotePluginItem &remote)
{
	if (!remote.compatible || remote.suspended || !remote.hasValidSha256 || remote.downloadUrls.isEmpty() ||
	    remote.version.isEmpty())
		return PluginUpdateKind::None;

	const QString installedVer = QString::fromStdString(installed.version).trimmed();
	if (installedVer.isEmpty())
		return PluginUpdateKind::NewVersion;

	const int cmp = comparePluginVersions(remote.version, installedVer);
	if (cmp > 0)
		return PluginUpdateKind::NewVersion;
	if (cmp == 0 && !remote.packageSha256.isEmpty() && !installed.package_sha256.empty() &&
	    QString::compare(remote.packageSha256, QString::fromStdString(installed.package_sha256),
			     Qt::CaseInsensitive) != 0) {
		return PluginUpdateKind::NewBuild;
	}
	return PluginUpdateKind::None;
}

QString pickLocalizedJsonField(const QJsonObject &obj, const QString &key)
{
	const QJsonValue v = obj.value(key);
	if (v.isString())
		return v.toString();
	if (!v.isObject())
		return QString();
	const QJsonObject lo = v.toObject();
	const bool zh = isAndroidUiChinese();
	const QString primary = lo.value(zh ? QStringLiteral("zh") : QStringLiteral("en")).toString();
	if (!primary.isEmpty())
		return primary;
	const QString fallback = lo.value(zh ? QStringLiteral("en") : QStringLiteral("zh")).toString();
	return fallback;
}

QString formatPluginSizeShort(qint64 bytes)
{
	if (bytes <= 0)
		return QString();
	if (bytes < 1024)
		return QStringLiteral("%1 B").arg(bytes);
	if (bytes < 1024 * 1024)
		return QStringLiteral("%1 KB").arg(QString::number(static_cast<double>(bytes) / 1024.0, 'f', 1));
	return QStringLiteral("%1 MB").arg(QString::number(static_cast<double>(bytes) / (1024.0 * 1024.0), 'f', 2));
}

bool isRemoteReleaseCompatible(const QJsonObject &rel, uint32_t hostAbi, uint32_t hostQtEncoded,
			       const QString &hostAppVersion, const QSet<QString> &knownHosts)
{
	const QString arch = rel.value(QStringLiteral("arch")).toString(QStringLiteral("arm64-v8a"));
	if (arch != QLatin1String("arm64-v8a"))
		return false;
	const uint32_t abi = static_cast<uint32_t>(rel.value(QStringLiteral("abi_version")).toInt(0));
	const uint32_t ndk = static_cast<uint32_t>(rel.value(QStringLiteral("ndk_major")).toInt(0));
	const uint32_t minSdk = static_cast<uint32_t>(rel.value(QStringLiteral("min_sdk")).toInt(0));
	if (abi != hostAbi || ndk != OBS_ANDROID_PLUGIN_NDK_MAJOR || minSdk == 0 ||
	    minSdk > OBS_ANDROID_PLUGIN_MIN_SDK)
		return false;

	const QString tier = rel.value(QStringLiteral("tier")).toString(QStringLiteral("pure-c"));
	if (tier == QLatin1String("qt-ui")) {
		uint32_t relQt = 0;
		const std::string qtStr = rel.value(QStringLiteral("qt_version")).toString().toStdString();
		if (!OBSAndroidPlugin::parseQtVersionString(qtStr, relQt) ||
		    !OBSAndroidPlugin::isQtVersionCompatible(relQt, hostQtEncoded))
			return false;
	}

	if (!hostAppVersion.isEmpty()) {
		const QJsonValue incompatVal = rel.value(QStringLiteral("incompatibilities"));
		if (incompatVal.isObject() && incompatVal.toObject().contains(hostAppVersion))
			return false;

		const QJsonValue compatHostsVal = rel.value(QStringLiteral("compatible_hosts"));
		if (compatHostsVal.isArray() && (knownHosts.isEmpty() || knownHosts.contains(hostAppVersion))) {
			bool hostListed = false;
			for (const QJsonValue hv : compatHostsVal.toArray()) {
				if (hv.toString().trimmed() == hostAppVersion) {
					hostListed = true;
					break;
				}
			}
			if (!hostListed)
				return false;
		}
	}
	return true;
}

bool parsePluginRegistryJson(const QByteArray &jsonBytes, std::vector<RemotePluginItem> &outItems, QString &errOut)
{
	QJsonParseError pe;
	const QJsonDocument doc = QJsonDocument::fromJson(jsonBytes, &pe);
	if (pe.error != QJsonParseError::NoError || !doc.isObject()) {
		errOut = pe.errorString();
		return false;
	}
	const QJsonObject root = doc.object();
	const QJsonArray plugins = root.value(QStringLiteral("plugins")).toArray();
	const uint32_t hostAbi = obs_android_host_plugin_abi_version();
	const uint32_t hostQt = static_cast<uint32_t>(QT_VERSION);
	const QString hostAppVersion = getAndroidHostAppVersion();

	QSet<QString> knownHosts;
	for (const QJsonValue hv : root.value(QStringLiteral("hosts")).toArray()) {
		if (!hv.isObject())
			continue;
		const QString ver = hv.toObject().value(QStringLiteral("version")).toString().trimmed();
		if (!ver.isEmpty())
			knownHosts.insert(ver);
	}

	outItems.clear();
	outItems.reserve(static_cast<size_t>(plugins.size()));
	for (const QJsonValue pv : plugins) {
		if (!pv.isObject())
			continue;
		const QJsonObject po = pv.toObject();
		if (po.value(QStringLiteral("example")).toBool(false))
			continue;
		RemotePluginItem item;
		item.module = po.value(QStringLiteral("module")).toString().trimmed();
		if (item.module.isEmpty())
			continue;
		item.id = po.value(QStringLiteral("id")).toString().trimmed();
		const QJsonValue nameVal = po.value(QStringLiteral("name"));
		if (nameVal.isObject()) {
			item.name = nameVal.toObject().value(QStringLiteral("en")).toString().trimmed();
		} else if (nameVal.isString()) {
			item.name = nameVal.toString().trimmed();
		}
		if (item.name.isEmpty())
			item.name = item.module;
		item.summary = pickLocalizedJsonField(po, QStringLiteral("summary"));
		const QJsonValue authorVal = po.value(QStringLiteral("author"));
		if (authorVal.isObject()) {
			const QJsonObject ao = authorVal.toObject();
			item.upstreamAuthor = ao.value(QStringLiteral("upstream")).toString().trimmed();
			item.porter = ao.value(QStringLiteral("porter")).toString().trimmed();
		} else if (authorVal.isString()) {
			item.upstreamAuthor = authorVal.toString().trimmed();
		}
		item.verificationStatus =
			po.value(QStringLiteral("verification")).toObject().value(QStringLiteral("status")).toString();

		const QJsonArray releases = po.value(QStringLiteral("releases")).toArray();
		QJsonObject chosen;
		bool chosenCompatible = false;
		bool chosenSuspended = false;
		for (const QJsonValue rv : releases) {
			if (!rv.isObject())
				continue;
			const QJsonObject ro = rv.toObject();
			const bool relSuspended = ro.value(QStringLiteral("suspended")).toBool(false);
			const bool relCompatible =
				isRemoteReleaseCompatible(ro, hostAbi, hostQt, hostAppVersion, knownHosts);
			if (chosen.isEmpty()) {
				chosen = ro;
				chosenCompatible = relCompatible;
				chosenSuspended = relSuspended;
			}
			if (!relSuspended && relCompatible) {
				chosen = ro;
				chosenCompatible = true;
				chosenSuspended = false;
				break;
			}
		}
		if (!chosen.isEmpty()) {
			item.version = chosen.value(QStringLiteral("version")).toString().trimmed();
			item.changelog = pickLocalizedJsonField(chosen, QStringLiteral("changelog"));
			item.fileSize = chosen.value(QStringLiteral("file_size")).toInteger(0);
			item.packageSha256 = chosen.value(QStringLiteral("package_sha256")).toString().trimmed();
			item.hasValidSha256 = isValidSha256Hex(item.packageSha256);
			item.suspended = chosenSuspended;
			item.compatible = chosenCompatible;
			for (const QJsonValue uv : chosen.value(QStringLiteral("download_urls")).toArray()) {
				const QString u = uv.toString().trimmed();
				if (u.startsWith(QLatin1String("https://")))
					item.downloadUrls.push_back(u);
			}
		}
		outItems.push_back(std::move(item));
	}
	return true;
}

fs::path registryCacheFilePath()
{
	const fs::path root = OBSAndroidPlugin::Store::defaultRootFromEnv();
	if (root.empty())
		return {};
	return root / "registry-cache.json";
}

bool loadRegistryCacheFromDisk(QByteArray &outBytes, QDateTime *outMtime = nullptr)
{
	const fs::path path = registryCacheFilePath();
	if (path.empty())
		return false;
	const QString qPath = QString::fromStdString(path.string());
	QFile f(qPath);
	if (!f.open(QIODevice::ReadOnly))
		return false;
	outBytes = f.readAll();
	if (outBytes.isEmpty())
		return false;
	if (outMtime)
		*outMtime = QFileInfo(qPath).lastModified();
	return true;
}

void saveRegistryCacheToDisk(const QByteArray &bytes)
{
	const fs::path path = registryCacheFilePath();
	if (path.empty() || bytes.isEmpty())
		return;
	std::error_code ec;
	fs::create_directories(path.parent_path(), ec);
	const fs::path tmpPath = path.string() + ".tmp";
	QFile f(QString::fromStdString(tmpPath.string()));
	if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate))
		return;
	f.write(bytes);
	f.flush();
	f.close();
	fs::rename(tmpPath, path, ec);
	if (ec)
		fs::remove(tmpPath, ec);
}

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

bool copyTreeRecursive(const fs::path &src, const fs::path &dst, QString &errOut)
{
	std::error_code ec;
	if (!fs::is_directory(src, ec)) {
		errOut = QTStr("PluginManager.Android.CommitErr.SourceMissing");
		return false;
	}
	fs::create_directories(dst, ec);
	if (ec) {
		errOut = QTStr("PluginManager.Android.CommitErr.CreateDirFailed").arg(QString::fromStdString(ec.message()));
		return false;
	}
	for (const auto &entry : fs::recursive_directory_iterator(src, ec)) {
		if (ec) {
			errOut = QTStr("PluginManager.Android.CommitErr.TraverseFailed")
					 .arg(QString::fromStdString(ec.message()));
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
			errOut = QTStr("PluginManager.Android.CommitErr.CopyFileFailed")
					 .arg(QString::fromStdString(ec.message()));
			return false;
		}
	}
	return true;
}

QString formatExtractErrorUi(const QString &raw)
{
	static const struct {
		const char *exact;
		const char *key;
	} kExactMap[] = {
		{"Invalid source or staging directory", "PluginManager.Android.ExtractErr.InvalidSource"},
		{"Failed to create staging parent directory", "PluginManager.Android.ExtractErr.CreateStagingFailed"},
		{"Failed to create staging directory", "PluginManager.Android.ExtractErr.CreateStagingFailed"},
		{"Cannot open selected plugin package", "PluginManager.Android.ExtractErr.OpenFailed"},
		{"Selected file is not a valid .obsplugin ZIP archive",
		 "PluginManager.Android.ExtractErr.InvalidZip"},
		{"Plugin archive contains an empty entry name", "PluginManager.Android.ExtractErr.EmptyEntry"},
		{"Plugin archive exceeds uncompressed size limit (128 MB)",
		 "PluginManager.Android.ExtractErr.UncompressedLimit"},
		{"Plugin archive exceeds maximum size (64 MB)", "PluginManager.Android.ExtractErr.ArchiveLimit"},
		{"JNI call failed", "PluginManager.Android.ExtractErr.JniFailed"},
	};
	for (const auto &item : kExactMap) {
		if (raw == QLatin1String(item.exact))
			return QTStr(item.key);
	}
	if (raw.startsWith(QLatin1String("Plugin archive contains too many entries")))
		return QTStr("PluginManager.Android.ExtractErr.TooManyEntries");
	if (raw.startsWith(QLatin1String("Path traversal detected")) ||
	    raw.startsWith(QLatin1String("Zip-Slip path escape detected")) ||
	    raw.startsWith(QLatin1String("Invalid path in plugin archive"))) {
		return QTStr("PluginManager.Android.ExtractErr.UnsafePath").arg(raw);
	}
	return raw;
}

QString formatValidationErrorUi(const std::string &rawStd)
{
	const QString raw = QString::fromStdString(rawStd);
	static const struct {
		const char *exact;
		const char *key;
	} kExactMap[] = {
		{"Plugin packages must not contain symbolic links", "PluginManager.Android.ValErr.SymlinkForbidden"},
		{"No arm64-v8a .so binary found (expected bin/arm64-v8a/<module>.so)",
		 "PluginManager.Android.ValErr.NoBinary"},
		{"Missing required data/manifest.json metadata file", "PluginManager.Android.ValErr.MissingManifest"},
		{"Not a valid ELF binary", "PluginManager.Android.ValErr.InvalidElf"},
		{"Binary must be 64-bit little-endian ELF (ELF64 LSB)", "PluginManager.Android.ValErr.InvalidElf"},
		{"Missing .note.obs.android.abi section (rebuild using OBS_DECLARE_ANDROID_PLUGIN_ABI() "
		 "from the OBS for Android Plugin SDK)",
		 "PluginManager.Android.ValErr.MissingAbiNote"},
		{"Plugin requires a newer LIBOBS_API_VER than this OBS build",
		 "PluginManager.Android.ValErr.LibobsTooNew"},
	};
	for (const auto &item : kExactMap) {
		if (raw == QLatin1String(item.exact))
			return QTStr(item.key);
	}
	if (raw.startsWith(QLatin1String("Extra private .so libraries are not allowed")))
		return QTStr("PluginManager.Android.ValErr.ExtraSo");
	if (raw.startsWith(QLatin1String("Plugin is not 16 KB page-aligned")))
		return QTStr("PluginManager.Android.ValErr.Not16kAligned");
	if (raw.startsWith(QLatin1String("CPU architecture mismatch")) ||
	    raw.startsWith(QLatin1String("Unsupported CPU architecture")))
		return QTStr("PluginManager.Android.ValErr.UnsupportedArch");
	if (raw.startsWith(QLatin1String("Plugin ABI mismatch")) ||
	    raw.startsWith(QLatin1String("ELF ABI version mismatch")))
		return QTStr("PluginManager.Android.Compat.AbiMismatch");
	if (raw.startsWith(QLatin1String("Plugin NDK major mismatch")) ||
	    raw.startsWith(QLatin1String("ELF NDK major mismatch")))
		return QTStr("PluginManager.Android.ValErr.NdkMismatch");
	if (raw.startsWith(QLatin1String("Qt major.minor version mismatch")) ||
	    raw.startsWith(QLatin1String("ELF Qt version mismatch")))
		return QTStr("PluginManager.Android.ValErr.QtMismatch").arg(raw);
	if (raw.startsWith(QLatin1String("Disallowed shared library dependency")))
		return QTStr("PluginManager.Android.ValErr.DisallowedDep").arg(raw);
	constexpr QLatin1String kDisallowedFePrefix("Plugin calls disallowed obs-frontend-api symbol: ");
	if (raw.startsWith(kDisallowedFePrefix))
		return QTStr("PluginManager.Android.ValErr.DisallowedFrontendSym").arg(raw.mid(kDisallowedFePrefix.size()));
	if (raw.startsWith(QLatin1String("Plugin references forbidden Qt private symbol: ")) ||
	    raw.startsWith(QLatin1String("Disallowed Qt private API symbol version: ")))
		return QTStr("PluginManager.Android.ValErr.QtPrivateApi").arg(raw);
	constexpr QLatin1String kMissingHostSymPrefix("Host APK does not export required symbol: ");
	if (raw.startsWith(kMissingHostSymPrefix))
		return QTStr("PluginManager.Android.ValErr.MissingHostSym").arg(raw.mid(kMissingHostSymPrefix.size()));
	return raw;
}

QString formatRecoveryNotice(const std::string &raw)
{
	constexpr std::string_view kRollbackMod = "@rollback_module:";
	constexpr std::string_view kDisableMod = "@disable_module:";
	if (raw.rfind(kRollbackMod, 0) == 0) {
		return QTStr("PluginManager.Android.Recovery.RolledBackModule")
			.arg(QString::fromStdString(raw.substr(kRollbackMod.size())));
	}
	if (raw.rfind(kDisableMod, 0) == 0) {
		return QTStr("PluginManager.Android.Recovery.DisabledModule")
			.arg(QString::fromStdString(raw.substr(kDisableMod.size())));
	}
	if (raw == "@rollback_lkg")
		return QTStr("PluginManager.Android.Recovery.RolledBackLkg");
	if (raw == "@safe_mode")
		return QTStr("PluginManager.Android.Recovery.SafeMode");
	return QString::fromStdString(raw);
}

QString formatIncompatReasonUi(const OBSAndroidPlugin::UserPluginRecord &rec, uint32_t hostAbi,
			       std::string_view hostQtVersion, const std::string &fallbackReason)
{
	if (rec.abi_version != hostAbi)
		return QTStr("PluginManager.Android.Compat.AbiMismatch");
	if (rec.tier == "qt-ui") {
		uint32_t pluginQt = 0;
		uint32_t hostQt = 0;
		if (!OBSAndroidPlugin::parseQtVersionString(hostQtVersion, hostQt) ||
		    !OBSAndroidPlugin::parseQtVersionString(rec.qt_version, pluginQt) ||
		    !OBSAndroidPlugin::isQtVersionCompatible(pluginQt, hostQt)) {
			if (rec.qt_version.empty())
				return QTStr("PluginManager.Android.Compat.QtMissing");
			if (pluginQt != 0) {
				const uint32_t maj = (pluginQt >> 16) & 0xFFu;
				const uint32_t min = (pluginQt >> 8) & 0xFFu;
				return QTStr("PluginManager.Android.Compat.QtSeries")
					.arg(maj)
					.arg(min)
					.arg(QString::fromStdString(rec.qt_version));
			}
			return QTStr("PluginManager.Android.Compat.QtVersion")
				.arg(QString::fromStdString(rec.qt_version));
		}
	}
	if (rec.tier != "pure-c" && rec.tier != "qt-ui")
		return QTStr("PluginManager.Android.Compat.UnsupportedTier");
	return QString::fromStdString(fallbackReason);
}

bool commitStagedRevision(const OBSAndroidPlugin::Store &store, const OBSAndroidPlugin::StagedPluginValidation &val,
			  QString &errOut)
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
		errOut = QTStr("PluginManager.Android.CommitErr.CreateTmpDirFailed")
				 .arg(QString::fromStdString(ec.message()));
		return false;
	}

	const fs::path tmpBinFile = tmpBinDir / (rec.module + ".so");
	fs::copy_file(val.staged_binary, tmpBinFile, fs::copy_options::overwrite_existing, ec);
	if (ec) {
		fs::remove_all(tempRevDir, ec);
		errOut = QTStr("PluginManager.Android.CommitErr.CopyBinaryFailed")
				 .arg(QString::fromStdString(ec.message()));
		return false;
	}

	if (!copyTreeRecursive(val.staged_data_dir, tmpDataDir, errOut)) {
		fs::remove_all(tempRevDir, ec);
		return false;
	}

	if (!writeFileAll(tempRevDir / ".revision-seal", expectedSeal)) {
		fs::remove_all(tempRevDir, ec);
		errOut = QTStr("PluginManager.Android.CommitErr.WriteSealFailed");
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
		errOut = QTStr("PluginManager.Android.CommitErr.PublishFailed")
				 .arg(QString::fromStdString(ec.message()));
		return false;
	}

	::chmod(finalBinFile.c_str(), 0444);

	if (!store.registerInstalledRevision(rec)) {
		errOut = QTStr("PluginManager.Android.CommitErr.UpdateIndexFailed");
		return false;
	}
	return true;
}

enum class InstallConfirmMode {
	Install,
	Upgrade,
	Reinstall,
};

bool showInstallConfirmDialog(QWidget *parent, const OBSAndroidPlugin::StagedPluginValidation &val,
			      const QString & /*fileName*/, InstallConfirmMode mode, const QString &oldVersion,
			      const QString &oldId, bool fromOfficialDirectory)
{
	const auto &rec = val.record;
	const bool isExisting = (mode != InstallConfirmMode::Install);
	const bool idMismatch = isExisting && !oldId.isEmpty() && oldId != QString::fromStdString(rec.id);

	const char *titleKey = "PluginManager.Android.Install.Title";
	const char *btnKey = "PluginManager.Android.Install.Button";
	if (mode == InstallConfirmMode::Upgrade) {
		titleKey = "PluginManager.Android.Upgrade.Title";
		btnKey = "PluginManager.Android.Upgrade.Button";
	} else if (mode == InstallConfirmMode::Reinstall) {
		titleKey = "PluginManager.Android.Reinstall.Title";
		btnKey = "PluginManager.Android.Discover.ReinstallButton";
	}

	QDialog dlg(parent);
	dlg.setWindowTitle(QTStr(titleKey));
	dlg.setMinimumWidth(460);

	auto *layout = new QVBoxLayout(&dlg);
	layout->setSpacing(10);

	auto *title = new QLabel(
		QStringLiteral("<b>%1</b>").arg(QString::fromStdString(rec.display_name).toHtmlEscaped()), &dlg);
	title->setWordWrap(true);
	layout->addWidget(title);

	QString details;
	const QString newVersion = QString::fromStdString(rec.version);
	if (mode == InstallConfirmMode::Upgrade && oldVersion != newVersion) {
		details += QTStr("PluginManager.Android.Install.VersionUpgrade")
				   .arg(oldVersion.isEmpty() ? QTStr("PluginManager.Android.Install.UnknownVersion")
							     : oldVersion,
					newVersion) +
			   QLatin1Char('\n');
	} else if (mode == InstallConfirmMode::Upgrade) {
		details += QTStr("PluginManager.Android.Install.Version").arg(newVersion) + QStringLiteral(" (") +
			   QTStr("PluginManager.Android.Updates.NewBuildBadge") + QStringLiteral(")\n");
	} else {
		details += QTStr("PluginManager.Android.Install.Version").arg(newVersion) + QLatin1Char('\n');
	}
	if (!rec.author.empty())
		details += QTStr("PluginManager.Android.Install.Author").arg(QString::fromStdString(rec.author)) +
			   QLatin1Char('\n');
	const QString porterDisplay = !rec.porter.empty() ? QString::fromStdString(rec.porter)
							  : QTStr("PluginManager.Android.Install.UnknownPorter");
	details += QTStr("PluginManager.Android.Install.Porter").arg(porterDisplay) + QLatin1Char('\n');
	if (!rec.repository_url.empty())
		details += QTStr("PluginManager.Android.Install.Source")
				   .arg(QString::fromStdString(rec.repository_url)) +
			   QLatin1Char('\n');
	details += QTStr("PluginManager.Android.Install.Sha256").arg(QString::fromStdString(rec.package_sha256));

	auto *infoLabel = new QLabel(details, &dlg);
	infoLabel->setWordWrap(true);
	infoLabel->setTextInteractionFlags(Qt::TextSelectableByMouse);
	layout->addWidget(infoLabel);

	if (!fromOfficialDirectory) {
		auto *unofficialWarn = new QLabel(QTStr("PluginManager.Android.Install.UnofficialSourceWarning"), &dlg);
		unofficialWarn->setWordWrap(true);
		unofficialWarn->setStyleSheet(
			QStringLiteral("padding: 8px; border: 2px solid #dc2626; border-radius: 4px;"));
		layout->addWidget(unofficialWarn);
	}

	if (idMismatch) {
		auto *idWarn = new QLabel(QTStr("PluginManager.Android.Install.IdMismatchWarning"), &dlg);
		idWarn->setWordWrap(true);
		idWarn->setStyleSheet(QStringLiteral("padding: 8px; border: 2px solid #dc2626; border-radius: 4px;"));
		layout->addWidget(idWarn);
	}

	auto *warnLabel = new QLabel(QTStr("PluginManager.Android.Install.SecurityWarning"), &dlg);
	warnLabel->setWordWrap(true);
	warnLabel->setStyleSheet(QStringLiteral("padding: 8px; border: 1px solid #d97706; border-radius: 4px;"));
	layout->addWidget(warnLabel);

	auto *buttons = new QDialogButtonBox(QDialogButtonBox::Cancel, &dlg);
	QPushButton *installBtn = buttons->addButton(QTStr(btnKey), QDialogButtonBox::AcceptRole);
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
			QMessageBox::question(guard, QTStr("PluginManager.Android.Install.DoneTitle"),
					      QTStr("PluginManager.Android.Install.DonePrompt"));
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

bool obsAndroidPluginImportInteractiveImpl(QWidget *parent, const QString &preselectedUri,
					   const std::optional<RemotePackageExpectation> &expectedRemote)
{
	QString picked = preselectedUri.trimmed();
	if (picked.isEmpty()) {
		const QUrl pickedUrl = QFileDialog::getOpenFileUrl(
			parent, QTStr("PluginManager.Android.Install.FileDialogTitle"), QUrl(),
			QTStr("PluginManager.Android.Install.FileDialogFilter"));
		if (pickedUrl.isEmpty())
			return false;
		picked = pickedUrl.isLocalFile() ? pickedUrl.toLocalFile() : pickedUrl.toString(QUrl::FullyEncoded);
		if (picked.isEmpty())
			return false;
	}

	const fs::path storeRoot = OBSAndroidPlugin::Store::defaultRootFromEnv();
	if (storeRoot.empty()) {
		QMessageBox::warning(parent, QTStr("PluginManager.Android.Error.ImportTitle"),
				     QTStr("PluginManager.Android.Error.RootMissing"));
		return false;
	}

	OBSAndroidPlugin::Store store(storeRoot);
	if (!store.ensureLayout()) {
		QMessageBox::warning(parent, QTStr("PluginManager.Android.Error.ImportTitle"),
				     QTStr("PluginManager.Android.Error.CreateStoreFailed"));
		return false;
	}

	const fs::path stagingParent = storeRoot / ".staging";
	const QJniObject srcObj = QJniObject::fromString(picked);
	const QJniObject dstObj = QJniObject::fromString(QString::fromStdString(stagingParent.string()));
	const QJniObject resObj = QJniObject::callStaticObjectMethod(
		kInstallerClass, "extractPackageToStaging",
		"(Landroid/content/Context;Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;",
		obsAndroidAppContext().object<jobject>(), srcObj.object<jstring>(), dstObj.object<jstring>());

	const QString res = resObj.isValid() ? resObj.toString() : QStringLiteral("ERR:JNI call failed");
	if (!res.startsWith(QLatin1String("OK:"))) {
		QMessageBox::warning(parent, QTStr("PluginManager.Android.Error.ImportTitle"),
				     QTStr("PluginManager.Android.Error.ExtractFailed")
					     .arg(formatExtractErrorUi(res.mid(4))));
		return false;
	}

	const QStringList parts = res.mid(3).split(QLatin1Char('|'));
	if (parts.size() < 3) {
		QMessageBox::warning(parent, QTStr("PluginManager.Android.Error.ImportTitle"),
				     QTStr("PluginManager.Android.Error.ExtractFormat"));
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
		validation.error = std::string("Exception while validating plugin: ") + e.what();
	}

	if (!validation.ok) {
		discardStage();
		QMessageBox::warning(parent, QTStr("PluginManager.Android.Error.ValidationTitle"),
				     QTStr("PluginManager.Android.Error.ValidationBody")
					     .arg(formatValidationErrorUi(validation.error)));
		return false;
	}

	if (expectedRemote.has_value()) {
		QString mismatchReason;
		const QString actualModule = QString::fromStdString(validation.record.module);
		const QString actualId = QString::fromStdString(validation.record.id);
		const QString actualVersion = QString::fromStdString(validation.record.version);

		if (!isValidSha256Hex(expectedRemote->packageSha256) ||
		    QString::compare(packageSha256, expectedRemote->packageSha256, Qt::CaseInsensitive) != 0) {
			mismatchReason = QTStr("PluginManager.Android.NetErr.ShaMismatch");
		} else if (actualModule != expectedRemote->module) {
			mismatchReason = QTStr("PluginManager.Android.Error.RemoteMismatchModule")
						 .arg(expectedRemote->module, actualModule);
		} else if (expectedRemote->id.isEmpty() || actualId != expectedRemote->id) {
			mismatchReason =
				QTStr("PluginManager.Android.Error.RemoteMismatchId").arg(expectedRemote->id, actualId);
		} else if (actualVersion != expectedRemote->version) {
			mismatchReason = QTStr("PluginManager.Android.Error.RemoteMismatchVersion")
						 .arg(expectedRemote->version, actualVersion);
		} else if (!validation.record.porter.empty() && !expectedRemote->porter.isEmpty() &&
			   QString::fromStdString(validation.record.porter) != expectedRemote->porter) {
			mismatchReason = QTStr("PluginManager.Android.Error.RemoteMismatchPorter")
						 .arg(expectedRemote->porter,
						      QString::fromStdString(validation.record.porter));
		}

		if (!mismatchReason.isEmpty()) {
			discardStage();
			QMessageBox::warning(parent, QTStr("PluginManager.Android.Error.ValidationTitle"),
					     QTStr("PluginManager.Android.Error.RemoteMismatch").arg(mismatchReason));
			return false;
		}

		if (validation.record.author.empty() && !expectedRemote->author.isEmpty())
			validation.record.author = expectedRemote->author.toStdString();
		if (validation.record.porter.empty() && !expectedRemote->porter.isEmpty())
			validation.record.porter = expectedRemote->porter.toStdString();
		validation.record.source_label = "directory";
	}

	const OBSAndroidPlugin::PluginIndex currentIdx = store.loadActiveIndex();
	const auto itExisting = currentIdx.plugins.find(validation.record.module);
	InstallConfirmMode confirmMode = InstallConfirmMode::Install;
	QString oldVersion;
	QString oldId;
	if (itExisting != currentIdx.plugins.end()) {
		oldVersion = QString::fromStdString(itExisting->second.version);
		oldId = QString::fromStdString(itExisting->second.id);
		const bool isIdenticalContent = (itExisting->second.revision == validation.record.revision &&
						 itExisting->second.binary_sha256 == validation.record.binary_sha256 &&
						 itExisting->second.content_sha256 == validation.record.content_sha256 &&
						 itExisting->second.version == validation.record.version);
		confirmMode = isIdenticalContent ? InstallConfirmMode::Reinstall : InstallConfirmMode::Upgrade;
	}

	if (!showInstallConfirmDialog(parent, validation, displayFileName, confirmMode, oldVersion, oldId,
				      expectedRemote.has_value())) {
		discardStage();
		return false;
	}

	QString commitErr;
	const bool committed = commitStagedRevision(store, validation, commitErr);
	discardStage();

	if (!committed) {
		QMessageBox::warning(parent, QTStr("PluginManager.Android.Error.CommitTitle"),
				     QTStr("PluginManager.Android.Error.CommitBody").arg(commitErr));
		return false;
	}

	blog(LOG_INFO, "[android-plugins] Installed user plugin '%s' version='%s' rev='%s' abi=%u",
	     validation.record.module.c_str(), validation.record.version.c_str(), validation.record.revision.c_str(),
	     validation.record.abi_version);
	return true;
}

} // namespace

bool obsAndroidPluginImportInteractive(QWidget *parent, const QString &preselectedUri)
{
	return obsAndroidPluginImportInteractiveImpl(parent, preselectedUri, std::nullopt);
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
			QMessageBox::warning(guard, QTStr("PluginManager.Android.Recovery.Title"),
					     formatRecoveryNotice(notice));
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
	auto *header = new idian::ListHeader(userPluginList, QTStr("PluginManager.Android.ThirdParty.Title"),
					     QTStr("PluginManager.Android.ThirdParty.Description"));
	auto *headerActions = new QWidget(header);
	headerActions->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Fixed);
	auto *actionsLayout = new QHBoxLayout(headerActions);
	actionsLayout->setContentsMargins(0, 0, 0, 0);
	actionsLayout->setSpacing(8);

	auto *directoryBtn = new QPushButton(QTStr("PluginManager.Android.ThirdParty.Directory"), headerActions);
	directoryBtn->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Fixed);
	auto *importBtn = new QPushButton(QTStr("PluginManager.Android.ThirdParty.Import"), headerActions);
	importBtn->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Fixed);
	actionsLayout->addWidget(directoryBtn);
	actionsLayout->addWidget(importBtn);

	if (auto *headerLayout = qobject_cast<QHBoxLayout *>(header->layout())) {
		headerLayout->setStretch(0, 1);
		headerLayout->addWidget(headerActions, 0, Qt::AlignRight | Qt::AlignVCenter);
	}
	userPluginList->addHeader(header);

	/* Use clear Confirm ("OK") / Cancel button labels on Android so users are not
	 * misled into thinking "Discard" undoes already-confirmed package installs/removals. */
	if (auto *buttonBox = dialog->findChild<QDialogButtonBox *>(QStringLiteral("buttonBox"))) {
		if (QPushButton *okBtn = buttonBox->button(QDialogButtonBox::Save))
			okBtn->setText(QTStr("OK"));
		if (QPushButton *cancelBtn = buttonBox->button(QDialogButtonBox::Discard))
			cancelBtn->setText(QTStr("Cancel"));
	}

	auto rebuildList = std::make_shared<std::function<void()>>();
	auto renderDiscover = std::make_shared<std::function<void()>>();
	auto renderUpdates = std::make_shared<std::function<void()>>();
	auto fetchDiscover = std::make_shared<std::function<void(bool)>>();

	auto refreshAllViews = [rebuildList, renderDiscover, renderUpdates]() {
		if (*rebuildList)
			(*rebuildList)();
		if (*renderDiscover)
			(*renderDiscover)();
		if (*renderUpdates)
			(*renderUpdates)();
	};

	std::weak_ptr<std::function<void()>> weakRebuild = rebuildList;
	*rebuildList = [dialog, userPluginList, header, onStoreMutated, weakRebuild,
			weakDiscover = std::weak_ptr<std::function<void()>>(renderDiscover),
			weakUpdates = std::weak_ptr<std::function<void()>>(renderUpdates)]() {
		userPluginList->clear();
		auto relayoutUserList = [userPluginList]() {
			userPluginList->updateGeometry();
			if (QWidget *p = userPluginList->parentWidget(); p && p->layout()) {
				p->layout()->invalidate();
				p->layout()->activate();
			}
		};

		const fs::path root = OBSAndroidPlugin::Store::defaultRootFromEnv();
		if (root.empty()) {
			header->setDescription(QTStr("PluginManager.Android.ThirdParty.Empty"));
			relayoutUserList();
			return;
		}
		OBSAndroidPlugin::Store store(root);
		const auto plugins = store.listInstalledPlugins();
		const OBSAndroidPlugin::PluginIndex frozenBoot = OBSAndroidPlugin::getAndroidFrozenBootIndex();

		std::vector<OBSAndroidPlugin::UserPluginRecord> pendingUninstalls;
		{
			std::set<std::string> activeModules;
			for (const auto &r : plugins)
				activeModules.insert(r.module);
			for (const auto &[mod, frozenRec] : frozenBoot.plugins) {
				if (activeModules.count(mod) == 0)
					pendingUninstalls.push_back(frozenRec);
			}
		}

		if (plugins.empty() && pendingUninstalls.empty()) {
			header->setDescription(QTStr("PluginManager.Android.ThirdParty.Empty"));
			relayoutUserList();
			return;
		}
		header->setDescription(QTStr("PluginManager.Android.ThirdParty.Description"));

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

			const auto frozenIt = frozenBoot.plugins.find(rec.module);
			const bool isNewlyInstalled = (frozenIt == frozenBoot.plugins.end());
			const bool isRevisionChanged = !isNewlyInstalled && (frozenIt->second.revision != rec.revision);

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
				QString verText = QString::fromStdString(rec.version);
				if (isRevisionChanged && !frozenIt->second.version.empty() &&
				    frozenIt->second.version != rec.version) {
					verText = QTStr("PluginManager.Android.Updates.VersionChange")
							  .arg(QString::fromStdString(frozenIt->second.version),
							       QString::fromStdString(rec.version));
				}
				auto *versionLabel = new QLabel(verText, moduleText);
				versionLabel->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Minimum);
				idian::Utils::addClass(versionLabel, "description");
				headerRow->addWidget(versionLabel);
			}

			if (!compatible) {
				auto *compatChip = new InfoChip(
					formatIncompatReasonUi(rec, hostAbi, hostQt, incompatReason), moduleText);
				idian::Utils::addClass(compatChip, "bg-warning");
				idian::Utils::addClass(compatChip, "text-warning");
				headerRow->addWidget(compatChip);
			} else if (!rec.enabled) {
				auto *statusChip = new InfoChip(QTStr("PluginManager.Status.Disabled"), moduleText);
				idian::Utils::addClass(statusChip, "bg-info");
				idian::Utils::addClass(statusChip, "text-muted");
				headerRow->addWidget(statusChip);
			}

			if (isNewlyInstalled || isRevisionChanged) {
				auto *pendingChip =
					new InfoChip(QTStr("PluginManager.Android.Status.PendingRestart"), moduleText);
				idian::Utils::addClass(pendingChip, "bg-info");
				headerRow->addWidget(pendingChip);
			}

			row->layout()->addWidget(moduleText, 1);

			if (const auto rollbackTarget = store.rollbackTargetFor(rec.module, hostAbi, hostQt);
			    rollbackTarget.has_value()) {
				const QString rbLabel =
					rollbackTarget->version.empty()
						? QTStr("PluginManager.Android.Rollback.Button")
						: QTStr("PluginManager.Android.Rollback.ButtonVersion")
							  .arg(QString::fromStdString(rollbackTarget->version));
				auto *rollbackBtn = new QPushButton(rbLabel, row);
				rollbackBtn->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Fixed);
				const std::string modName = rec.module;
				QObject::connect(rollbackBtn, &QPushButton::clicked, dialog,
						 [dialog, modName, hostAbi, hostQt, onStoreMutated, weakRebuild,
						  weakDiscover, weakUpdates]() {
							 OBSAndroidPlugin::Store st(
								 OBSAndroidPlugin::Store::defaultRootFromEnv());
							 if (st.rollbackPluginToLkg(modName, hostAbi, hostQt)) {
								 if (onStoreMutated)
									 onStoreMutated();
								 if (auto fn = weakRebuild.lock())
									 (*fn)();
								 if (auto fn = weakDiscover.lock())
									 (*fn)();
								 if (auto fn = weakUpdates.lock())
									 (*fn)();
								 QMessageBox::information(
									 dialog,
									 QTStr("PluginManager.Android.Rollback.ScheduledTitle"),
									 QTStr("PluginManager.Android.Rollback.ScheduledBody"));
							 }
						 });
				row->addWidget(rollbackBtn);
			}

			auto *removeBtn = new idian::InlineButton(row);
			removeBtn->setAccessibleName(QTStr("PluginManager.Android.Uninstall.Button"));
			removeBtn->setToolTip(QTStr("PluginManager.Android.Uninstall.Button"));
			removeBtn->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Maximum);
			removeBtn->setIcon(trashIcon);
			idian::Utils::addClass(removeBtn, "icon-trash");

			const std::string modName = rec.module;
			QObject::connect(removeBtn, &QAbstractButton::clicked, dialog,
					 [dialog, modName, dispName, onStoreMutated, weakRebuild, weakDiscover,
					  weakUpdates]() {
						 const auto ans = QMessageBox::question(
							 dialog, QTStr("PluginManager.Android.Uninstall.Title"),
							 QTStr("PluginManager.Android.Uninstall.Prompt").arg(dispName));
						 if (ans != QMessageBox::Yes)
							 return;
						 OBSAndroidPlugin::Store st(
							 OBSAndroidPlugin::Store::defaultRootFromEnv());
						 if (st.uninstallPlugin(modName)) {
							 if (onStoreMutated)
								 onStoreMutated();
							 if (auto fn = weakRebuild.lock())
								 (*fn)();
							 if (auto fn = weakDiscover.lock())
								 (*fn)();
							 if (auto fn = weakUpdates.lock())
								 (*fn)();
						 }
					 });
			row->addWidget(removeBtn);

			userPluginList->addRow(row);
		}

		for (const auto &rec : pendingUninstalls) {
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

			const QString dispName = !rec.display_name.empty() ? QString::fromStdString(rec.display_name)
									   : QString::fromStdString(rec.module);
			auto *nameLabel = new QLabel(dispName, moduleText);
			nameLabel->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Minimum);
			nameLabel->setIndent(0);
			idian::Utils::addClass(nameLabel, "title");
			idian::Utils::addClass(nameLabel, "text-muted");
			headerRow->addWidget(nameLabel);

			if (!rec.version.empty()) {
				auto *versionLabel = new QLabel(QString::fromStdString(rec.version), moduleText);
				versionLabel->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Minimum);
				idian::Utils::addClass(versionLabel, "description");
				headerRow->addWidget(versionLabel);
			}

			auto *pendingChip =
				new InfoChip(QTStr("PluginManager.Android.Status.PendingUninstall"), moduleText);
			idian::Utils::addClass(pendingChip, "bg-warning");
			idian::Utils::addClass(pendingChip, "text-warning");
			headerRow->addWidget(pendingChip);

			row->layout()->addWidget(moduleText, 1);
			userPluginList->addRow(row);
		}

		userPluginList->style()->polish(userPluginList);
		QEvent styleEv(QEvent::StyleChange);
		QApplication::sendEvent(userPluginList, &styleEv);
	};

	/* Enable both Discover (row 0) and Updates (row 2) sidebar tabs, sharing live
	 * registry.json data with local disk caching + async background refresh. */
	auto *sectionList = dialog->findChild<QListWidget *>(QStringLiteral("sectionList"));
	if (sectionList) {
		if (QListWidgetItem *browseItem = sectionList->item(0)) {
			browseItem->setFlags(browseItem->flags() | Qt::ItemIsEnabled | Qt::ItemIsSelectable);
			browseItem->setToolTip(QString());
		}
		if (QListWidgetItem *updatesItem = sectionList->item(2)) {
			updatesItem->setFlags(updatesItem->flags() | Qt::ItemIsEnabled | Qt::ItemIsSelectable);
			updatesItem->setToolTip(QString());
		}
	}

	struct DiscoverState {
		std::vector<RemotePluginItem> items;
		bool hasLoaded = false;
		bool fetchInFlight = false;
		bool lastFetchFailed = false;
		bool downloadInFlight = false;
		QString downloadingModule;
		QString lastError;
		QDateTime lastSyncedAt;
	};
	auto discoverState = std::make_shared<DiscoverState>();

	QPointer<QDialog> dialogGuard(dialog);
	QPointer<QListWidget> sectionListGuard(sectionList);
	QPointer<QPushButton> discoverRefreshBtnGuard;
	QPointer<QPushButton> updatesCheckBtnGuard;

	auto startRemoteDownload = std::make_shared<std::function<void(const RemotePluginItem &)>>();
	std::weak_ptr<std::function<void(const RemotePluginItem &)>> weakStartDownload = startRemoteDownload;
	*startRemoteDownload = [dialogGuard, discoverState, onStoreMutated, rebuildList, weakStartDownload,
				weakDiscover = std::weak_ptr<std::function<void()>>(renderDiscover),
				weakUpdates = std::weak_ptr<std::function<void()>>(renderUpdates)](
				       const RemotePluginItem &captured) {
		if (!dialogGuard || discoverState->downloadInFlight)
			return;
		if (!captured.hasValidSha256) {
			QMessageBox::warning(dialogGuard, QTStr("PluginManager.Android.Discover.DownloadFailedTitle"),
					     QTStr("PluginManager.Android.NetErr.MissingSha"));
			return;
		}
		if (captured.downloadUrls.isEmpty()) {
			QMessageBox::warning(dialogGuard, QTStr("PluginManager.Android.Discover.DownloadFailedTitle"),
					     QTStr("PluginManager.Android.Discover.DownloadFailedBody")
						     .arg(QStringLiteral("No HTTPS download URL available")));
			return;
		}
		const fs::path storeRoot = OBSAndroidPlugin::Store::defaultRootFromEnv();
		if (storeRoot.empty())
			return;

		discoverState->downloadInFlight = true;
		discoverState->downloadingModule = captured.module;
		if (auto fn = weakDiscover.lock())
			(*fn)();
		if (auto fn = weakUpdates.lock())
			(*fn)();

		const QStringList dlUrls = captured.downloadUrls;
		const QString dlSha = captured.packageSha256;
		const QString dlDir = QString::fromStdString((storeRoot / ".staging" / "dl").string());
		const RemotePackageExpectation expected{
			captured.module,        captured.id,     captured.version,
			captured.packageSha256, captured.upstreamAuthor, captured.porter,
		};

		std::thread([dialogGuard, captured, expected, dlUrls, dlDir, dlSha, discoverState, onStoreMutated,
			     rebuildList, weakStartDownload, weakDiscover, weakUpdates]() {
			QString res = QStringLiteral("ERR:No HTTPS download URL available");
			const QJniObject jDir = QJniObject::fromString(dlDir);
			const QJniObject jSha = QJniObject::fromString(dlSha);
			for (const QString &dlUrl : dlUrls) {
				const QJniObject jUrl = QJniObject::fromString(dlUrl);
				const QJniObject resObj = QJniObject::callStaticObjectMethod(
					kInstallerClass, "downloadPackageToTemp",
					"(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;",
					jUrl.object<jstring>(), jDir.object<jstring>(), jSha.object<jstring>());
				res = resObj.isValid() ? resObj.toString() : QStringLiteral("ERR:JNI call failed");
				if (res.startsWith(QLatin1String("OK:")))
					break;
				/* Stop immediately on digest mismatch/missing SHA instead of retrying bad metadata. */
				if (res.contains(QLatin1String("SHA-256"), Qt::CaseInsensitive))
					break;
			}

			QMetaObject::invokeMethod(
				qApp,
				[dialogGuard, captured, expected, res, discoverState, onStoreMutated, rebuildList,
				 weakStartDownload, weakDiscover, weakUpdates]() {
					discoverState->downloadInFlight = false;
					discoverState->downloadingModule.clear();
					if (!dialogGuard) {
						if (res.startsWith(QLatin1String("OK:"))) {
							std::error_code ec;
							fs::remove(res.mid(3).toStdString(), ec);
						}
						return;
					}
					if (!res.startsWith(QLatin1String("OK:"))) {
						const QString errText = formatNetworkErrorUi(res.mid(4));
						const bool allowRetry = !res.contains(QLatin1String("SHA-256"),
										      Qt::CaseInsensitive);
						if (allowRetry) {
							QMessageBox box(
								QMessageBox::Warning,
								QTStr("PluginManager.Android.Discover.DownloadFailedTitle"),
								QTStr("PluginManager.Android.Discover.DownloadFailedBody")
									.arg(errText),
								QMessageBox::Cancel, dialogGuard);
							QPushButton *retryBtn = box.addButton(
								QTStr("PluginManager.Android.Discover.RetryButton"),
								QMessageBox::AcceptRole);
							box.exec();
							if (box.clickedButton() == retryBtn) {
								if (auto startFn = weakStartDownload.lock()) {
									(*startFn)(captured);
									return;
								}
							}
						} else {
							QMessageBox::warning(
								dialogGuard,
								QTStr("PluginManager.Android.Discover.DownloadFailedTitle"),
								QTStr("PluginManager.Android.Discover.DownloadFailedBody")
									.arg(errText));
						}
						if (auto fn = weakDiscover.lock())
							(*fn)();
						if (auto fn = weakUpdates.lock())
							(*fn)();
						return;
					}

					const QString localFile = res.mid(3);
					const bool installed = obsAndroidPluginImportInteractiveImpl(
						dialogGuard, localFile, expected);
					std::error_code ec;
					fs::remove(localFile.toStdString(), ec);

					if (installed) {
						if (onStoreMutated)
							onStoreMutated();
						if (*rebuildList)
							(*rebuildList)();
					}
					if (auto fn = weakDiscover.lock())
						(*fn)();
					if (auto fn = weakUpdates.lock())
						(*fn)();
				},
				Qt::QueuedConnection);
		}).detach();
	};

	if (auto *browsePage = dialog->findChild<QWidget *>(QStringLiteral("browsePage"))) {
		if (auto *browseLayout = qobject_cast<QVBoxLayout *>(browsePage->layout())) {
			while (QLayoutItem *item = browseLayout->takeAt(0)) {
				if (QWidget *w = item->widget())
					w->deleteLater();
				delete item;
			}
			browseLayout->setContentsMargins(0, 0, 0, 0);
			browseLayout->setSpacing(0);

			auto *scroll = new QScrollArea(browsePage);
			scroll->setFrameShape(QFrame::NoFrame);
			scroll->setWidgetResizable(true);
			scroll->viewport()->setAutoFillBackground(false);

			auto *scrollInner = new QWidget(scroll);
			scrollInner->setAutoFillBackground(false);
			auto *innerLayout = new QVBoxLayout(scrollInner);
			innerLayout->setContentsMargins(16, 16, 16, 16);
			innerLayout->setAlignment(Qt::AlignTop);

			auto *discoverList = new idian::RowList(scrollInner);
			auto *discoverHeader =
				new idian::ListHeader(discoverList, QTStr("PluginManager.Android.Discover.Title"),
						      QTStr("PluginManager.Android.Discover.Description"));

			auto *discoverActions = new QWidget(discoverHeader);
			discoverActions->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Fixed);
			auto *discoverActionsLayout = new QHBoxLayout(discoverActions);
			discoverActionsLayout->setContentsMargins(0, 0, 0, 0);
			discoverActionsLayout->setSpacing(8);

			auto *refreshBtn =
				new QPushButton(QTStr("PluginManager.Android.Discover.RefreshButton"), discoverActions);
			refreshBtn->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Fixed);
			auto *webBtn =
				new QPushButton(QTStr("PluginManager.Android.Discover.OpenButton"), discoverActions);
			webBtn->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Fixed);
			discoverActionsLayout->addWidget(refreshBtn);
			discoverActionsLayout->addWidget(webBtn);
			if (auto *hl = qobject_cast<QHBoxLayout *>(discoverHeader->layout())) {
				hl->setStretch(0, 1);
				hl->addWidget(discoverActions, 0, Qt::AlignRight | Qt::AlignVCenter);
			}
			discoverList->addHeader(discoverHeader);

			innerLayout->addWidget(discoverList);
			scroll->setWidget(scrollInner);
			browseLayout->addWidget(scroll);

			discoverRefreshBtnGuard = refreshBtn;

			*renderDiscover = [dialogGuard, discoverList, discoverHeader, discoverState,
					   startRemoteDownload]() {
				if (!dialogGuard)
					return;
				discoverList->clear();
				auto relayoutDiscover = [discoverList]() {
					discoverList->updateGeometry();
					if (QWidget *p = discoverList->parentWidget(); p && p->layout()) {
						p->layout()->invalidate();
						p->layout()->activate();
					}
				};

				if (discoverState->items.empty()) {
					if (discoverState->fetchInFlight) {
						discoverHeader->setDescription(
							QTStr("PluginManager.Android.Discover.Loading"));
					} else if (!discoverState->lastError.isEmpty()) {
						discoverHeader->setDescription(
							QTStr("PluginManager.Android.Discover.LoadFailed")
								.arg(discoverState->lastError));
					} else {
						discoverHeader->setDescription(
							QTStr("PluginManager.Android.Discover.Empty"));
					}
					relayoutDiscover();
					return;
				}

				QString desc;
				if (discoverState->lastFetchFailed && !discoverState->lastError.isEmpty()) {
					desc = QTStr("PluginManager.Android.Discover.CountCachedFailed")
						       .arg(static_cast<int>(discoverState->items.size()))
						       .arg(discoverState->lastError);
				} else {
					desc = QTStr("PluginManager.Android.Discover.Count")
						       .arg(static_cast<int>(discoverState->items.size()));
					if (discoverState->fetchInFlight)
						desc += QStringLiteral(" · ") +
							QTStr("PluginManager.Android.Discover.Updating");
				}
				discoverHeader->setDescription(desc);

				std::map<std::string, OBSAndroidPlugin::UserPluginRecord> installedMap;
				const fs::path root = OBSAndroidPlugin::Store::defaultRootFromEnv();
				if (!root.empty()) {
					OBSAndroidPlugin::Store st(root);
					for (const auto &r : st.listInstalledPlugins())
						installedMap[r.module] = r;
				}

				for (const auto &item : discoverState->items) {
					auto *row = new idian::Row(discoverList);
					row->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Preferred);

					auto *textBox = new QWidget(row);
					textBox->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Preferred);
					auto *textLayout = new QVBoxLayout(textBox);
					textLayout->setContentsMargins(0, 0, 0, 0);
					textLayout->setSpacing(4);

					auto *topLine = new QHBoxLayout();
					topLine->setContentsMargins(0, 0, 0, 0);
					topLine->setAlignment(Qt::AlignLeft);

					auto *nameLbl = new QLabel(item.name, textBox);
					nameLbl->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Minimum);
					nameLbl->setIndent(0);
					idian::Utils::addClass(nameLbl, "title");
					topLine->addWidget(nameLbl);

					if (!item.version.isEmpty()) {
						auto *verLbl = new QLabel(item.version, textBox);
						verLbl->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Minimum);
						idian::Utils::addClass(verLbl, "description");
						topLine->addWidget(verLbl);
					}

					const QString sizeStr = formatPluginSizeShort(item.fileSize);
					if (!sizeStr.isEmpty()) {
						auto *szLbl = new QLabel(sizeStr, textBox);
						szLbl->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Minimum);
						idian::Utils::addClass(szLbl, "description");
						topLine->addWidget(szLbl);
					}

					const auto instIt = installedMap.find(item.module.toStdString());
					const bool isInstalled = (instIt != installedMap.end());
					const PluginUpdateKind updateKind =
						isInstalled ? detectPluginUpdate(instIt->second, item)
							    : PluginUpdateKind::None;
					const bool hasUpdate = (updateKind != PluginUpdateKind::None);

					if (hasUpdate) {
						auto *chip = new InfoChip(
							QTStr("PluginManager.Android.Discover.UpdateAvailable"),
							textBox);
						idian::Utils::addClass(chip, "bg-info");
						topLine->addWidget(chip);
					} else if (isInstalled) {
						auto *chip = new InfoChip(
							QTStr("PluginManager.Android.Discover.InstalledBadge"),
							textBox);
						idian::Utils::addClass(chip, "bg-info");
						topLine->addWidget(chip);
					}

					if (item.suspended) {
						auto *chip = new InfoChip(
							QTStr("PluginManager.Android.Discover.SuspendedBadge"),
							textBox);
						idian::Utils::addClass(chip, "bg-warning");
						idian::Utils::addClass(chip, "text-warning");
						topLine->addWidget(chip);
					} else if (!item.compatible) {
						auto *chip = new InfoChip(
							QTStr("PluginManager.Android.Discover.Incompatible"), textBox);
						idian::Utils::addClass(chip, "bg-warning");
						idian::Utils::addClass(chip, "text-warning");
						topLine->addWidget(chip);
					} else if (!item.hasValidSha256) {
						auto *chip = new InfoChip(
							QTStr("PluginManager.Android.Discover.MissingShaBadge"),
							textBox);
						idian::Utils::addClass(chip, "bg-warning");
						idian::Utils::addClass(chip, "text-warning");
						topLine->addWidget(chip);
					} else if (item.verificationStatus == QLatin1String("verified_device")) {
						auto *chip = new InfoChip(
							QTStr("PluginManager.Android.Discover.VerifiedBadge"), textBox);
						idian::Utils::addClass(chip, "bg-info");
						topLine->addWidget(chip);
					}

					textLayout->addLayout(topLine);

					if (!item.summary.isEmpty()) {
						auto *sumLbl = new QLabel(item.summary, textBox);
						sumLbl->setWordWrap(true);
						sumLbl->setIndent(0);
						idian::Utils::addClass(sumLbl, "description");
						textLayout->addWidget(sumLbl);
					}

					row->layout()->addWidget(textBox, 1);

					auto *detailsBtn =
						new QPushButton(QTStr("PluginManager.Android.Discover.DetailsButton"), row);
					detailsBtn->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Fixed);
					const QString modForDetails = item.module;
					QObject::connect(detailsBtn, &QPushButton::clicked, dialogGuard, [modForDetails]() {
						openAndroidExternalUrl(
							androidPluginDirectoryUrl(QStringLiteral("plugins/") + modForDetails));
					});
					row->addWidget(detailsBtn);

					const bool isDownloadingThis = discoverState->downloadInFlight &&
								       discoverState->downloadingModule == item.module;
					const QString actionLabel =
						isDownloadingThis
							? QTStr("PluginManager.Android.Discover.Downloading")
							: (hasUpdate
								   ? QTStr("PluginManager.Android.Upgrade.Button")
								   : (isInstalled
									      ? QTStr("PluginManager.Android.Discover.ReinstallButton")
									      : QTStr("PluginManager.Android.Discover.InstallButton")));
					auto *installBtn = new QPushButton(actionLabel, row);
					installBtn->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Fixed);
					installBtn->setEnabled(item.compatible && !item.suspended &&
							       item.hasValidSha256 && !item.downloadUrls.isEmpty() &&
							       !discoverState->downloadInFlight);

					const RemotePluginItem captured = item;
					QObject::connect(installBtn, &QPushButton::clicked, dialogGuard,
							 [startRemoteDownload, captured]() {
								 (*startRemoteDownload)(captured);
							 });
					row->addWidget(installBtn);

					discoverList->addRow(row);
				}

				discoverList->style()->polish(discoverList);
				QEvent styleEv(QEvent::StyleChange);
				QApplication::sendEvent(discoverList, &styleEv);
			};

			QObject::connect(webBtn, &QPushButton::clicked, dialog, []() { openAndroidPluginDirectory(); });
			QObject::connect(refreshBtn, &QPushButton::clicked, dialog,
					 [fetchDiscover]() { (*fetchDiscover)(true); });
		}
	}

	if (auto *updatesPage = dialog->findChild<QWidget *>(QStringLiteral("updatesPage"))) {
		if (auto *updatesLayout = qobject_cast<QVBoxLayout *>(updatesPage->layout())) {
			while (QLayoutItem *item = updatesLayout->takeAt(0)) {
				if (QWidget *w = item->widget())
					w->deleteLater();
				delete item;
			}
			updatesLayout->setContentsMargins(0, 0, 0, 0);
			updatesLayout->setSpacing(0);

			auto *scroll = new QScrollArea(updatesPage);
			scroll->setFrameShape(QFrame::NoFrame);
			scroll->setWidgetResizable(true);
			scroll->viewport()->setAutoFillBackground(false);

			auto *scrollInner = new QWidget(scroll);
			scrollInner->setAutoFillBackground(false);
			auto *innerLayout = new QVBoxLayout(scrollInner);
			innerLayout->setContentsMargins(16, 16, 16, 16);
			innerLayout->setAlignment(Qt::AlignTop);

			auto *updatesList = new idian::RowList(scrollInner);
			auto *updatesHeader =
				new idian::ListHeader(updatesList, QTStr("PluginManager.Android.Updates.Title"),
						      QTStr("PluginManager.Android.Updates.UpToDate"));

			auto *updatesActions = new QWidget(updatesHeader);
			updatesActions->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Fixed);
			auto *updatesActionsLayout = new QHBoxLayout(updatesActions);
			updatesActionsLayout->setContentsMargins(0, 0, 0, 0);
			updatesActionsLayout->setSpacing(8);

			auto *checkBtn =
				new QPushButton(QTStr("PluginManager.Android.Updates.CheckButton"), updatesActions);
			checkBtn->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Fixed);
			updatesActionsLayout->addWidget(checkBtn);
			if (auto *hl = qobject_cast<QHBoxLayout *>(updatesHeader->layout())) {
				hl->setStretch(0, 1);
				hl->addWidget(updatesActions, 0, Qt::AlignRight | Qt::AlignVCenter);
			}
			updatesList->addHeader(updatesHeader);

			innerLayout->addWidget(updatesList);
			scroll->setWidget(scrollInner);
			updatesLayout->addWidget(scroll);

			updatesCheckBtnGuard = checkBtn;

			*renderUpdates = [dialogGuard, sectionListGuard, updatesList, updatesHeader, discoverState,
					  startRemoteDownload]() {
				if (!dialogGuard)
					return;
				updatesList->clear();
				auto relayoutUpdates = [updatesList]() {
					updatesList->updateGeometry();
					if (QWidget *p = updatesList->parentWidget(); p && p->layout()) {
						p->layout()->invalidate();
						p->layout()->activate();
					}
				};

				std::map<std::string, OBSAndroidPlugin::UserPluginRecord> installedMap;
				const fs::path root = OBSAndroidPlugin::Store::defaultRootFromEnv();
				if (!root.empty()) {
					OBSAndroidPlugin::Store st(root);
					for (const auto &r : st.listInstalledPlugins())
						installedMap[r.module] = r;
				}

				struct PendingUpdate {
					OBSAndroidPlugin::UserPluginRecord installed;
					RemotePluginItem remote;
					PluginUpdateKind kind = PluginUpdateKind::None;
				};
				std::vector<PendingUpdate> updates;
				if (!installedMap.empty() && !discoverState->items.empty()) {
					for (const auto &remote : discoverState->items) {
						const auto it = installedMap.find(remote.module.toStdString());
						if (it == installedMap.end())
							continue;
						const PluginUpdateKind kind = detectPluginUpdate(it->second, remote);
						if (kind != PluginUpdateKind::None)
							updates.push_back(PendingUpdate{it->second, remote, kind});
					}
				}

				if (sectionListGuard) {
					if (QListWidgetItem *updatesItem = sectionListGuard->item(2)) {
						const QString baseLabel = QTStr("PluginManager.Section.Updates");
						updatesItem->setText(
							updates.empty()
								? baseLabel
								: QStringLiteral("%1 (%2)").arg(
									  baseLabel, QString::number(updates.size())));
					}
				}

				if (installedMap.empty()) {
					updatesHeader->setDescription(
						QTStr("PluginManager.Android.Updates.NoInstalled"));
					relayoutUpdates();
					return;
				}

				if (discoverState->items.empty()) {
					if (discoverState->fetchInFlight) {
						updatesHeader->setDescription(
							QTStr("PluginManager.Android.Updates.Checking"));
					} else if (discoverState->lastFetchFailed && !discoverState->lastError.isEmpty()) {
						updatesHeader->setDescription(
							QTStr("PluginManager.Android.Updates.CheckFailed")
								.arg(discoverState->lastError));
					} else {
						updatesHeader->setDescription(
							QTStr("PluginManager.Android.Updates.UpToDate"));
					}
					relayoutUpdates();
					return;
				}

				const QString syncTimeStr =
					discoverState->lastSyncedAt.isValid()
						? discoverState->lastSyncedAt.toString(QStringLiteral("MM-dd HH:mm"))
						: QString();

				if (updates.empty()) {
					QString desc;
					if (discoverState->fetchInFlight) {
						desc = QTStr("PluginManager.Android.Updates.Checking");
					} else if (discoverState->lastFetchFailed && !discoverState->lastError.isEmpty()) {
						desc = syncTimeStr.isEmpty()
							       ? QTStr("PluginManager.Android.Updates.CheckFailed")
									 .arg(discoverState->lastError)
							       : QTStr("PluginManager.Android.Updates.CheckFailedCached")
									 .arg(discoverState->lastError, syncTimeStr);
					} else {
						desc = QTStr("PluginManager.Android.Updates.UpToDate");
					}
					updatesHeader->setDescription(desc);
					relayoutUpdates();
					return;
				}

				QString desc;
				if (discoverState->lastFetchFailed && !discoverState->lastError.isEmpty()) {
					desc = QTStr("PluginManager.Android.Updates.CountCachedFailed")
						       .arg(static_cast<int>(updates.size()))
						       .arg(discoverState->lastError);
				} else {
					desc = QTStr("PluginManager.Android.Updates.Count")
						       .arg(static_cast<int>(updates.size()));
					if (discoverState->fetchInFlight)
						desc += QStringLiteral(" · ") +
							QTStr("PluginManager.Android.Discover.Updating");
				}
				updatesHeader->setDescription(desc);

				for (const auto &upd : updates) {
					const auto &item = upd.remote;
					auto *row = new idian::Row(updatesList);
					row->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Preferred);

					auto *textBox = new QWidget(row);
					textBox->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Preferred);
					auto *textLayout = new QVBoxLayout(textBox);
					textLayout->setContentsMargins(0, 0, 0, 0);
					textLayout->setSpacing(4);

					auto *topLine = new QHBoxLayout();
					topLine->setContentsMargins(0, 0, 0, 0);
					topLine->setAlignment(Qt::AlignLeft);

					auto *nameLbl = new QLabel(item.name, textBox);
					nameLbl->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Minimum);
					nameLbl->setIndent(0);
					idian::Utils::addClass(nameLbl, "title");
					topLine->addWidget(nameLbl);

					const QString curVer =
						upd.installed.version.empty()
							? QTStr("PluginManager.Android.Install.UnknownVersion")
							: QString::fromStdString(upd.installed.version);
					if (upd.kind == PluginUpdateKind::NewVersion) {
						auto *verLbl = new QLabel(
							QTStr("PluginManager.Android.Updates.VersionChange")
								.arg(curVer, item.version),
							textBox);
						verLbl->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Minimum);
						idian::Utils::addClass(verLbl, "description");
						topLine->addWidget(verLbl);
					} else {
						auto *verLbl = new QLabel(item.version, textBox);
						verLbl->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Minimum);
						idian::Utils::addClass(verLbl, "description");
						topLine->addWidget(verLbl);

						auto *buildChip = new InfoChip(
							QTStr("PluginManager.Android.Updates.NewBuildBadge"), textBox);
						idian::Utils::addClass(buildChip, "bg-info");
						topLine->addWidget(buildChip);
					}

					const QString sizeStr = formatPluginSizeShort(item.fileSize);
					if (!sizeStr.isEmpty()) {
						auto *szLbl = new QLabel(sizeStr, textBox);
						szLbl->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Minimum);
						idian::Utils::addClass(szLbl, "description");
						topLine->addWidget(szLbl);
					}

					if (item.verificationStatus == QLatin1String("verified_device")) {
						auto *chip = new InfoChip(
							QTStr("PluginManager.Android.Discover.VerifiedBadge"), textBox);
						idian::Utils::addClass(chip, "bg-info");
						topLine->addWidget(chip);
					}

					textLayout->addLayout(topLine);

					const QString noteText = !item.changelog.isEmpty() ? item.changelog
											   : item.summary;
					if (!noteText.isEmpty()) {
						auto *noteLbl = new QLabel(noteText, textBox);
						noteLbl->setWordWrap(true);
						noteLbl->setIndent(0);
						idian::Utils::addClass(noteLbl, "description");
						textLayout->addWidget(noteLbl);
					}

					row->layout()->addWidget(textBox, 1);

					auto *detailsBtn =
						new QPushButton(QTStr("PluginManager.Android.Discover.DetailsButton"), row);
					detailsBtn->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Fixed);
					const QString modForDetails = item.module;
					QObject::connect(detailsBtn, &QPushButton::clicked, dialogGuard, [modForDetails]() {
						openAndroidExternalUrl(
							androidPluginDirectoryUrl(QStringLiteral("plugins/") + modForDetails));
					});
					row->addWidget(detailsBtn);

					const bool isDownloadingThis = discoverState->downloadInFlight &&
								       discoverState->downloadingModule == item.module;
					auto *upgradeBtn = new QPushButton(
						isDownloadingThis
							? QTStr("PluginManager.Android.Discover.Downloading")
							: QTStr("PluginManager.Android.Upgrade.Button"),
						row);
					upgradeBtn->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Fixed);
					upgradeBtn->setEnabled(!discoverState->downloadInFlight);

					const RemotePluginItem captured = item;
					QObject::connect(upgradeBtn, &QPushButton::clicked, dialogGuard,
							 [startRemoteDownload, captured]() {
								 (*startRemoteDownload)(captured);
							 });
					row->addWidget(upgradeBtn);

					updatesList->addRow(row);
				}

				updatesList->style()->polish(updatesList);
				QEvent styleEv(QEvent::StyleChange);
				QApplication::sendEvent(updatesList, &styleEv);
			};

			QObject::connect(checkBtn, &QPushButton::clicked, dialog,
					 [fetchDiscover]() { (*fetchDiscover)(true); });
		}
	}

	*fetchDiscover = [dialogGuard, discoverRefreshBtnGuard, updatesCheckBtnGuard, discoverState,
			  weakDiscover = std::weak_ptr<std::function<void()>>(renderDiscover),
			  weakUpdates = std::weak_ptr<std::function<void()>>(renderUpdates)](bool forceNetwork) {
		if (!dialogGuard || discoverState->fetchInFlight)
			return;
		if (!forceNetwork && discoverState->hasLoaded)
			return;

		if (discoverState->items.empty()) {
			QByteArray cached;
			QDateTime cachedAt;
			QString parseErr;
			if (loadRegistryCacheFromDisk(cached, &cachedAt) &&
			    parsePluginRegistryJson(cached, discoverState->items, parseErr)) {
				discoverState->lastSyncedAt = cachedAt;
				if (auto fn = weakDiscover.lock())
					(*fn)();
				if (auto fn = weakUpdates.lock())
					(*fn)();
			}
		}

		discoverState->fetchInFlight = true;
		discoverState->lastFetchFailed = false;
		discoverState->lastError.clear();
		if (discoverRefreshBtnGuard)
			discoverRefreshBtnGuard->setEnabled(false);
		if (updatesCheckBtnGuard)
			updatesCheckBtnGuard->setEnabled(false);
		if (auto fn = weakDiscover.lock())
			(*fn)();
		if (auto fn = weakUpdates.lock())
			(*fn)();

		std::thread([dialogGuard, discoverRefreshBtnGuard, updatesCheckBtnGuard, discoverState, weakDiscover,
			     weakUpdates]() {
			const QJniObject jUrl = QJniObject::fromString(QString::fromLatin1(kPluginRegistryUrl));
			const QJniObject resObj = QJniObject::callStaticObjectMethod(
				kInstallerClass, "fetchRegistryJson", "(Ljava/lang/String;)Ljava/lang/String;",
				jUrl.object<jstring>());
			const QString res = resObj.isValid() ? resObj.toString()
							     : QStringLiteral("ERR:JNI call failed");

			QMetaObject::invokeMethod(
				qApp,
				[dialogGuard, discoverRefreshBtnGuard, updatesCheckBtnGuard, res, discoverState,
				 weakDiscover, weakUpdates]() {
					discoverState->fetchInFlight = false;
					if (discoverRefreshBtnGuard)
						discoverRefreshBtnGuard->setEnabled(true);
					if (updatesCheckBtnGuard)
						updatesCheckBtnGuard->setEnabled(true);
					if (!dialogGuard)
						return;

					if (res.startsWith(QLatin1String("OK:"))) {
						const QByteArray payload = res.mid(3).toUtf8();
						std::vector<RemotePluginItem> parsed;
						QString parseErr;
						if (parsePluginRegistryJson(payload, parsed, parseErr)) {
							discoverState->items = std::move(parsed);
							discoverState->hasLoaded = true;
							discoverState->lastFetchFailed = false;
							discoverState->lastError.clear();
							discoverState->lastSyncedAt = QDateTime::currentDateTime();
							saveRegistryCacheToDisk(payload);
						} else {
							discoverState->lastFetchFailed = true;
							discoverState->lastError = parseErr;
						}
					} else {
						discoverState->lastFetchFailed = true;
						discoverState->lastError = formatNetworkErrorUi(res.mid(4));
					}

					if (auto fn = weakDiscover.lock())
						(*fn)();
					if (auto fn = weakUpdates.lock())
						(*fn)();
				},
				Qt::QueuedConnection);
		}).detach();
	};

	if (sectionList) {
		QObject::connect(sectionList, &QListWidget::currentRowChanged, dialog,
				 [fetchDiscover, renderDiscover, renderUpdates](int row) {
					 if (row == 0) {
						 if (*renderDiscover)
							 (*renderDiscover)();
						 if (*fetchDiscover)
							 (*fetchDiscover)(false);
					 } else if (row == 2) {
						 if (*renderUpdates)
							 (*renderUpdates)();
						 if (*fetchDiscover)
							 (*fetchDiscover)(false);
					 }
				 });
	}

	/* Hydrate disk cache immediately so the Updates sidebar badge appears without delay,
	 * and trigger a background update check whenever third-party plugins are installed. */
	{
		QByteArray cached;
		QDateTime cachedAt;
		QString parseErr;
		if (loadRegistryCacheFromDisk(cached, &cachedAt) &&
		    parsePluginRegistryJson(cached, discoverState->items, parseErr)) {
			discoverState->lastSyncedAt = cachedAt;
		}

		const fs::path root = OBSAndroidPlugin::Store::defaultRootFromEnv();
		bool hasInstalledThirdParty = false;
		if (!root.empty()) {
			OBSAndroidPlugin::Store st(root);
			hasInstalledThirdParty = !st.listInstalledPlugins().empty();
		}
		if (*renderUpdates)
			(*renderUpdates)();
		if (hasInstalledThirdParty && *fetchDiscover)
			(*fetchDiscover)(false);
	}

	QObject::connect(directoryBtn, &QPushButton::clicked, dialog, [sectionList]() {
		if (sectionList) {
			sectionList->setCurrentRow(0);
		} else {
			openAndroidPluginDirectory();
		}
	});

	QObject::connect(importBtn, &QPushButton::clicked, dialog, [dialog, onStoreMutated, refreshAllViews]() {
		if (obsAndroidPluginImportInteractive(dialog)) {
			if (onStoreMutated)
				onStoreMutated();
			refreshAllViews();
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

bool obsAndroidPluginHasPendingStoreChanges()
{
	const fs::path root = OBSAndroidPlugin::Store::defaultRootFromEnv();
	if (root.empty())
		return false;
	OBSAndroidPlugin::Store store(root);
	const auto active = store.loadActiveIndex().plugins;
	const auto frozen = OBSAndroidPlugin::getAndroidFrozenBootIndex().plugins;
	if (active.size() != frozen.size())
		return true;
	for (const auto &[mod, a] : active) {
		const auto it = frozen.find(mod);
		if (it == frozen.end())
			return true;
		const auto &f = it->second;
		/* Compare only runtime-effective state; ignore installed_at / source_label so
		 * reinstalling an identical revision does not trigger an unnecessary restart. */
		if (a.revision != f.revision || a.enabled != f.enabled || a.binary_sha256 != f.binary_sha256 ||
		    a.content_sha256 != f.content_sha256 || a.version != f.version) {
			return true;
		}
	}
	return false;
}

#endif
