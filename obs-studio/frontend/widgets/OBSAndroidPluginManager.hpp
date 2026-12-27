/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#ifdef __ANDROID__

#include <QString>

#include <functional>
#include <string>
#include <utility>
#include <vector>

class QDialog;
class QWidget;

/* Attach startup boot-health monitoring, LKG promotion, crash-recovery notice,
 * and pending .obsplugin open-intent handling to the main window. */
void obsAndroidPluginAttachBootHealthMonitor(QWidget *mainWindow);

/* Launch interactive .obsplugin import flow (optional preselected content:// URI).
 * Returns true if a plugin revision was installed/upgraded in index.json. */
bool obsAndroidPluginImportInteractive(QWidget *parent, const QString &preselectedUri = QString());

/* Attach Android third-party plugin management controls (Import / Rollback / Uninstall)
 * inside PluginManagerWindow without bloating upstream UI code. */
void obsAndroidPluginAttachManagerUi(QDialog *dialog, QWidget *modulesList, std::function<void()> onStoreMutated);

/* Synchronize enable/disable toggles from PluginManager into user-plugins/index.json. */
void obsAndroidPluginSyncEnabledStates(const std::vector<std::pair<std::string, bool>> &states);

/* Returns true if third-party plugin index on disk differs from the frozen boot snapshot
 * (install/upgrade/rollback/uninstall/toggle pending restart). */
bool obsAndroidPluginHasPendingStoreChanges();

#endif
