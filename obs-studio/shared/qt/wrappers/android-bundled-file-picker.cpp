/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "android-bundled-file-picker.hpp"

#ifdef __ANDROID__

#include <QAbstractItemView>
#include <QDialog>
#include <QDir>
#include <QDirIterator>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QPushButton>
#include <QRegularExpression>
#include <QUrl>
#include <QVBoxLayout>

#include <algorithm>
#include <cstdlib>

namespace {

QList<QRegularExpression> parseQtExtensionFilters(const QString &extensions)
{
	QList<QRegularExpression> patterns;
	if (extensions.trimmed().isEmpty())
		return patterns;

	static const QRegularExpression parenRe(QStringLiteral(R"(\(([^)]*)\))"));
	auto it = parenRe.globalMatch(extensions);
	while (it.hasNext()) {
		const QString inside = it.next().captured(1);
		const QStringList tokens = inside.split(QRegularExpression(QStringLiteral(R"([\s;]+)")), Qt::SkipEmptyParts);
		for (const QString &tok : tokens) {
			if (tok == QLatin1String("*") || tok == QLatin1String("*.*"))
				continue;
			patterns.append(QRegularExpression(
				QRegularExpression::wildcardToRegularExpression(tok),
				QRegularExpression::CaseInsensitiveOption));
		}
	}
	return patterns;
}

bool matchesAnyFilter(const QString &fileName, const QList<QRegularExpression> &filters)
{
	if (filters.isEmpty())
		return true;
	for (const QRegularExpression &re : filters) {
		if (re.match(fileName).hasMatch())
			return true;
	}
	return false;
}

struct PrivateAssetTarget {
	QString logicalDir;
	QString displaySubpath;
	QString preselectedLogicalFile;
};

bool resolvePrivateAssetTarget(const QString &rawPath, PrivateAssetTarget &out)
{
	const char *envRoot = std::getenv("OBS_ROOT_PATH");
	if (!envRoot || !*envRoot)
		return false;

	QString trimmed = rawPath.trimmed();
	if (trimmed.isEmpty() || trimmed.startsWith(QLatin1String("content://")))
		return false;
	if (trimmed.startsWith(QLatin1String("file://")))
		trimmed = QUrl(trimmed).toLocalFile();
	if (trimmed.isEmpty())
		return false;

	const QString canonicalRoot = QDir(QString::fromUtf8(envRoot)).canonicalPath();
	if (canonicalRoot.isEmpty())
		return false;
	const QString cleanRoot = QDir::cleanPath(QString::fromUtf8(envRoot));

	QFileInfo fi(trimmed);
	QString logicalDir;
	if (fi.isFile()) {
		logicalDir = QDir::cleanPath(fi.absolutePath());
		out.preselectedLogicalFile = QDir::cleanPath(fi.absoluteFilePath());
	} else if (fi.isDir()) {
		logicalDir = QDir::cleanPath(fi.absoluteFilePath());
	} else {
		return false;
	}

	const QString canonicalDir = QDir(logicalDir).canonicalPath();
	if (canonicalDir.isEmpty())
		return false;

	const QString rootPrefix = canonicalRoot.endsWith(QLatin1Char('/')) ? canonicalRoot : (canonicalRoot + QLatin1Char('/'));
	if (canonicalDir != canonicalRoot && !canonicalDir.startsWith(rootPrefix))
		return false;

	out.logicalDir = logicalDir;
	if (logicalDir.startsWith(cleanRoot + QLatin1Char('/')))
		out.displaySubpath = logicalDir.mid(cleanRoot.size() + 1);
	else if (canonicalDir.startsWith(rootPrefix))
		out.displaySubpath = canonicalDir.mid(rootPrefix.size());
	else
		out.displaySubpath = QFileInfo(logicalDir).fileName();
	return true;
}

} // namespace

AndroidPrivatePickResult androidPickPrivateAssetFiles(QWidget *parent, const QString &title, const QString &path,
						      const QString &extensions, bool multiSelect,
						      QStringList &selectedOut)
{
	selectedOut.clear();

	PrivateAssetTarget target;
	if (!resolvePrivateAssetTarget(path, target))
		return AndroidPrivatePickResult::NotApplicable;

	const QList<QRegularExpression> filters = parseQtExtensionFilters(extensions);
	struct FileEntry {
		QString relPath;
		QString fullPath;
	};
	QList<FileEntry> entries;

	const QString basePrefix =
		target.logicalDir.endsWith(QLatin1Char('/')) ? target.logicalDir : (target.logicalDir + QLatin1Char('/'));
	QDirIterator it(target.logicalDir, QDir::Files | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
	constexpr int kMaxEntries = 5000;
	while (it.hasNext() && entries.size() < kMaxEntries) {
		const QString full = QDir::cleanPath(it.next());
		const QString fileName = QFileInfo(full).fileName();
		if (!matchesAnyFilter(fileName, filters))
			continue;
		const QString rel = full.startsWith(basePrefix) ? full.mid(basePrefix.size()) : fileName;
		entries.append({rel, full});
	}

	if (entries.isEmpty())
		return AndroidPrivatePickResult::NotApplicable;

	std::sort(entries.begin(), entries.end(), [](const FileEntry &a, const FileEntry &b) {
		return QString::compare(a.relPath, b.relPath, Qt::CaseInsensitive) < 0;
	});

	QDialog dlg(parent);
	dlg.setWindowTitle(title.isEmpty() ? QStringLiteral("选择内置 / 插件文件") : title);
	dlg.resize(760, 560);

	auto *layout = new QVBoxLayout(&dlg);
	auto *subLabel = new QLabel(
		QStringLiteral("内置 / 插件目录：%1（共 %2 个文件）")
			.arg(target.displaySubpath)
			.arg(entries.size()),
		&dlg);
	subLabel->setWordWrap(true);
	layout->addWidget(subLabel);

	auto *searchEdit = new QLineEdit(&dlg);
	searchEdit->setPlaceholderText(QStringLiteral("输入关键字快速筛选文件名…"));
	searchEdit->setClearButtonEnabled(true);
	searchEdit->setMinimumHeight(40);
	layout->addWidget(searchEdit);

	auto *list = new QListWidget(&dlg);
	list->setSelectionMode(multiSelect ? QAbstractItemView::ExtendedSelection : QAbstractItemView::SingleSelection);
	list->setUniformItemSizes(true);
	layout->addWidget(list, 1);

	auto *btnRow = new QHBoxLayout();
	auto *externalBtn = new QPushButton(QStringLiteral("从手机存储选择…"), &dlg);
	auto *cancelBtn = new QPushButton(QStringLiteral("取消"), &dlg);
	auto *okBtn = new QPushButton(QStringLiteral("确定"), &dlg);
	okBtn->setEnabled(false);
	okBtn->setDefault(true);
	btnRow->addWidget(externalBtn);
	btnRow->addStretch(1);
	btnRow->addWidget(cancelBtn);
	btnRow->addWidget(okBtn);
	layout->addLayout(btnRow);

	auto populate = [list, &entries, &target, okBtn](const QString &query) {
		list->clear();
		const QString q = query.trimmed();
		QListWidgetItem *preselect = nullptr;
		for (const FileEntry &e : entries) {
			if (!q.isEmpty() && !e.relPath.contains(q, Qt::CaseInsensitive))
				continue;
			auto *item = new QListWidgetItem(e.relPath, list);
			item->setData(Qt::UserRole, e.fullPath);
			item->setSizeHint(QSize(0, 44));
			if (!target.preselectedLogicalFile.isEmpty() && e.fullPath == target.preselectedLogicalFile)
				preselect = item;
		}
		if (preselect) {
			list->setCurrentItem(preselect);
			list->scrollToItem(preselect, QAbstractItemView::PositionAtCenter);
		}
		okBtn->setEnabled(!list->selectedItems().isEmpty());
	};
	populate(QString());

	AndroidPrivatePickResult result = AndroidPrivatePickResult::Cancelled;

	QObject::connect(searchEdit, &QLineEdit::textChanged, &dlg, populate);
	QObject::connect(list, &QListWidget::itemSelectionChanged, &dlg,
			 [list, okBtn]() { okBtn->setEnabled(!list->selectedItems().isEmpty()); });
	QObject::connect(list, &QListWidget::itemDoubleClicked, &dlg, [&dlg, &result, multiSelect](QListWidgetItem *) {
		if (!multiSelect) {
			result = AndroidPrivatePickResult::Selected;
			dlg.accept();
		}
	});
	QObject::connect(okBtn, &QPushButton::clicked, &dlg, [&dlg, &result]() {
		result = AndroidPrivatePickResult::Selected;
		dlg.accept();
	});
	QObject::connect(externalBtn, &QPushButton::clicked, &dlg, [&dlg, &result]() {
		result = AndroidPrivatePickResult::FallbackToExternal;
		dlg.reject();
	});
	QObject::connect(cancelBtn, &QPushButton::clicked, &dlg, [&dlg, &result]() {
		result = AndroidPrivatePickResult::Cancelled;
		dlg.reject();
	});

	dlg.exec();

	if (result == AndroidPrivatePickResult::Selected) {
		for (QListWidgetItem *item : list->selectedItems()) {
			const QString full = item->data(Qt::UserRole).toString();
			if (!full.isEmpty())
				selectedOut.append(full);
		}
		if (selectedOut.isEmpty())
			return AndroidPrivatePickResult::Cancelled;
	}
	return result;
}

QString androidSafOpenFileFilter(const QString &extensions)
{
	const QString trimmed = extensions.trimmed();
	if (trimmed.isEmpty())
		return {};

	const int sep = trimmed.indexOf(QLatin1String(";;"));
	const QString firstFilter = (sep >= 0) ? trimmed.left(sep) : trimmed;

	static const QRegularExpression parenRe(QStringLiteral(R"(\(([^)]*)\))"));
	auto it = parenRe.globalMatch(firstFilter);
	bool sawToken = false;
	while (it.hasNext()) {
		const QString inside = it.next().captured(1);
		const QStringList tokens =
			inside.split(QRegularExpression(QStringLiteral(R"([\s;]+)")), Qt::SkipEmptyParts);
		for (const QString &tok : tokens) {
			sawToken = true;
			if (tok == QLatin1String("*") || tok == QLatin1String("*.*"))
				return {};
			if (!tok.startsWith(QLatin1String("*.")))
				return {};
			const QString ext = tok.mid(2).toLower();
			static const QStringList kReliableAndroidSafExts = {
				QStringLiteral("bmp"),  QStringLiteral("gif"),  QStringLiteral("jpeg"),
				QStringLiteral("jpg"),  QStringLiteral("png"),  QStringLiteral("webp"),
				QStringLiteral("3gp"),  QStringLiteral("avi"),  QStringLiteral("m4v"),
				QStringLiteral("mkv"),  QStringLiteral("mov"),  QStringLiteral("mp4"),
				QStringLiteral("webm"), QStringLiteral("aac"),  QStringLiteral("flac"),
				QStringLiteral("m4a"),  QStringLiteral("mp3"),  QStringLiteral("ogg"),
				QStringLiteral("wav"),  QStringLiteral("pdf"),
			};
			if (!kReliableAndroidSafExts.contains(ext))
				return {};
		}
	}

	return sawToken ? extensions : QString();
}

#endif
