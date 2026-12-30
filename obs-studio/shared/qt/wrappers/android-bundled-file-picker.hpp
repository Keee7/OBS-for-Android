/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#ifdef __ANDROID__

#include <QString>
#include <QStringList>

class QWidget;

enum class AndroidPrivatePickResult {
	NotApplicable,
	Selected,
	FallbackToExternal,
	Cancelled,
};

/* If `path` resolves inside $OBS_ROOT_PATH and contains matching files, shows a
 * touch-friendly scoped picker for bundled/plugin private assets with a button
 * to switch to Android SAF external storage. Returns NotApplicable for external
 * or empty paths so standard SAF runs immediately without any extra prompt. */
AndroidPrivatePickResult androidPickPrivateAssetFiles(QWidget *parent, const QString &title, const QString &path,
						      const QString &extensions, bool multiSelect,
						      QStringList &selectedOut);

// Sanitize Qt name filters for Android SAF (ACTION_OPEN_DOCUMENT).
// Qt maps extension globs (e.g. *.lua) via QMimeDatabase to MIME types such as
// text/x-lua that Android DocumentsUI does not recognize, causing matching
// files to appear greyed out. Keep the filter only when every glob in the
// initial filter section is a standard media/document extension reliably
// recognized by Android's MimeTypeMap; otherwise return an empty filter so
// Android uses wildcard MIME matching.
QString androidSafOpenFileFilter(const QString &extensions);

#endif
