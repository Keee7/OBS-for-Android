/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Transparent singleInstance proxy Activity for Android App Shortcuts (Issue #60).
 *
 * Why a separate proxy Activity with taskAffinity=""?
 *   - Static launcher shortcuts implicitly attach FLAG_ACTIVITY_NEW_TASK |
 *     FLAG_ACTIVITY_CLEAR_TASK. Targeting QtActivity directly would tear down
 *     and recreate an active OBS streaming/recording session.
 *   - Isolating the proxy in its own empty-affinity task absorbs CLEAR_TASK
 *     harmlessly, then brings the existing QtActivity task forward using only
 *     REORDER_TO_FRONT | SINGLE_TOP (never CLEAR_TASK).
 *
 * Security invariants:
 *   - Launcher shortcuts require exported="true", so this entry point is treated
 *     as UNTRUSTED external input:
 *       1) Only an explicit action allowlist is accepted.
 *       2) Always brings OBS to the foreground so a malicious app can never
 *          trigger silent background streaming or recording.
 *       3) Stream shortcut always routes through OBSBasic's confirmation path
 *          and respects QuickLaunchAutoStream / WarnBeforeStartingStream.
 */
package com.obsproject.studio;

import android.app.Activity;
import android.content.Intent;
import android.os.Bundle;
import android.util.Log;

public final class ObsShortcutDispatchActivity extends Activity {
    private static final String TAG = "OBS-shortcut";

    public static final String ACTION_SHORTCUT_RECORD = "com.obsproject.studio.shortcut.RECORD";
    public static final String ACTION_SHORTCUT_STREAM = "com.obsproject.studio.shortcut.STREAM";

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        dispatchShortcutIntent(getIntent());
        finish();
    }

    @Override
    protected void onNewIntent(Intent intent) {
        super.onNewIntent(intent);
        dispatchShortcutIntent(intent);
        finish();
    }

    private void dispatchShortcutIntent(Intent intent) {
        final String action = intent != null ? intent.getAction() : null;
        final int actionCode;
        if (ACTION_SHORTCUT_RECORD.equals(action)) {
            actionCode = ObsForegroundService.ACTION_SHORTCUT_RECORD;
        } else if (ACTION_SHORTCUT_STREAM.equals(action)) {
            actionCode = ObsForegroundService.ACTION_SHORTCUT_STREAM;
        } else {
            Log.w(TAG, "忽略未知快捷方式 action=" + action);
            return;
        }

        final int lifecycle = ObsForegroundService.getLifecycleState();
        if (lifecycle == ObsForegroundService.LIFECYCLE_SHUTTING_DOWN) {
            Log.i(TAG, "OBS 正在退出，忽略快捷方式 action=" + action);
            return;
        }

        // Untrusted external entry: always bring OBS UI to the foreground so actions are visible.
        ObsForegroundService.bringAppToFrontForce(this);

        if (lifecycle == ObsForegroundService.LIFECYCLE_READY) {
            ObsForegroundService.dispatchQuickAction(actionCode);
        } else {
            // NOT_STARTED or INITIALIZING: queue in-process (never via external QtActivity extras).
            ObsForegroundService.queuePendingQuickAction(actionCode, false);
        }
    }
}
