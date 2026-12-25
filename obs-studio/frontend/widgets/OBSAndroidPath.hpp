/* SPDX-License-Identifier: GPL-2.0-or-later */
// Android replacement for QDesktopServices::openUrl() on local paths.
// On Android, ACTION_VIEW on a content:// URI may resolve to the package installer
// and exit immediately; displaying and copying the path avoids the broken flow.
#pragma once

#include <QString>
#include <QStringList>

class QWidget;

// Shows path in a modal dialog (with title) and copies path to the clipboard.
// The modal dialog automatically triggers display occlusion and surface recreation.
void obsAndroidShowLocalPath(QWidget *parent, const QString &title, const QString &path);
void obsAndroidExportLog(QWidget *parent, const char *name);

bool obsAndroidExportProfile(const QString &tree, const QString &source, const QString &name,
			     const QStringList &files);
QString obsAndroidImportProfile(const QString &tree, const QString &destination, const QStringList &files);

// Scoped-storage destinations use a resolver-owned, seekable file descriptor.
void obsAndroidStorageInit();
QString obsAndroidStorageDefaultVideoDirectory();
bool obsAndroidStorageManaged(const QString &path);
bool obsAndroidStorageWritable(const QString &path);
QString obsAndroidStorageCreate(const QString &path, const QString &name);
void obsAndroidStorageRemove(const QString &path);
qint64 obsAndroidStorageSpace(const QString &path);
bool obsAndroidStorageDocumentInfo(const QString &uri, QString *displayName, QString *mimeType);
bool obsAndroidRecFormatSupported(const char *format);
