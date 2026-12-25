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

#endif
