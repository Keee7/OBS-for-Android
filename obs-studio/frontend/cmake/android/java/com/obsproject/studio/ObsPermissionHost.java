/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Runtime permission request host.
 *
 * Requests RECORD_AUDIO (AAudio capture), POST_NOTIFICATIONS (API 33+ keep-alive notification),
 * and CAMERA (Camera2 capture). Camera permission can also be requested on demand from the camera
 * source properties dialog via requestCamera().
 *
 * Because QtActivity's internal delegate handles onRequestPermissionsResult, this host only
 * triggers the system dialog; callers query current grant status via checkSelfPermission().
 * requestPermissions() is dispatched to the Activity UI thread without blocking.
 */
package com.obsproject.studio;

import android.app.Activity;
import android.content.Context;
import android.content.pm.PackageManager;
import android.os.Build;
import android.util.Log;

import java.util.ArrayList;
import java.util.List;

public final class ObsPermissionHost {
    private static final String TAG = "OBS-perm";

    private static final String PERM_RECORD = "android.permission.RECORD_AUDIO";
    private static final String PERM_NOTIFY = "android.permission.POST_NOTIFICATIONS";
    private static final String PERM_CAMERA = "android.permission.CAMERA";

    private static final int REQUEST_CODE = 0x0B52;

    private static volatile int requestCount = 0;
    private static volatile int lastMissing = -1;
    private static volatile String lastAction = "<none>";
    private static volatile String lastError = "<none>";
    /** 是否已经向用户要过 CAMERA（首启那一次批量申请也算），只服务于上面那段"永久拒绝"判断。 */
    private static volatile boolean cameraAsked = false;

    private ObsPermissionHost() {}

    /** 起一次申请：把缺的都并进一个系统弹窗。返回 true = 已经在跑（或本来就全给齐了）。 */
    public static synchronized boolean requestStartup(final Activity act) {
        if (act == null) {
            lastError = "requestStartup 失败：QtNative.activity() 返回 null";
            Log.e(TAG, lastError);
            return false;
        }
        final String[] missing = missingStartupPermissions(act);
        lastMissing = missing.length;
        for (int i = 0; i < missing.length; i++) {
            if (PERM_CAMERA.equals(missing[i]))
                cameraAsked = true; // 首启这一发也要记账，否则 requestCamera 的"问过一次"判据会漏
        }
        if (missing.length == 0) {
            lastAction = "启动所需权限已全部授予，无需重复申请";
            Log.i(TAG, lastAction);
            return true;
        }
        requestCount++;
        act.runOnUiThread(new Runnable() {
            @Override
            public void run() {
                try {
                    act.requestPermissions(missing, REQUEST_CODE);
                    lastAction = "已请求系统权限：" + join(missing);
                    Log.i(TAG, lastAction);
                } catch (Throwable t) {
                    lastError = "requestPermissions 抛异常: " + t;
                    Log.e(TAG, lastError, t);
                }
            }
        });
        return true;
    }

    public static synchronized boolean hasRecordPermission(Context ctx) {
        return ctx != null && ctx.checkSelfPermission(PERM_RECORD) == PackageManager.PERMISSION_GRANTED;
    }

    public static synchronized boolean hasCameraPermission(Context ctx) {
        return ctx != null && ctx.checkSelfPermission(PERM_CAMERA) == PackageManager.PERMISSION_GRANTED;
    }

    /**
     * 单独申请 CAMERA —— 给相机采集源的属性页用（libobs 总线 obs_android_camera_request_permission）。
     * 返回 0=本来就有，1=已发起申请（结果异步，调用方下次现读），-1=拿不到 Activity 或被永久拒绝。
     *
     * 为什么要自己判"永久拒绝"：同一个权限被拒两次之后，系统记住了"别再问"，requestPermissions
     * 会**直接回调拒绝而一个框都不弹**。这时还报"已弹出授权框"就是骗调用方，所以这里用
     * shouldShowRequestPermissionRationale 判一下 —— 它只在"拒过但还能再问"时才是 true，
     * 于是「我问过一次 + 现在它是 false」= 这一发不会有框，只能去系统设置里手动开。
     * 第一个条件不可省：从没问过的时候 rationale 同样是 false，但那一次申请是会正常弹框的。
     * cameraAsked 由这里和 requestStartup（CAMERA 进了那一批时）两处置位，首启那一次也算问过。
     */
    public static synchronized int requestCamera(final Activity act) {
        if (act == null) {
            lastError = "requestCamera 失败：QtNative.activity() 返回 null";
            Log.e(TAG, lastError);
            return -1;
        }
        if (act.checkSelfPermission(PERM_CAMERA) == PackageManager.PERMISSION_GRANTED) {
            lastAction = "已拥有 CAMERA 权限，无需申请";
            Log.i(TAG, lastAction);
            return 0;
        }
        final boolean dead = cameraAsked && !act.shouldShowRequestPermissionRationale(PERM_CAMERA);
        cameraAsked = true;
        if (dead) {
            lastAction = "CAMERA 权限已被永久拒绝，请在系统设置 > 应用 > OBS Studio > 权限中手动开启";
            Log.w(TAG, lastAction);
            return -1;
        }
        requestCount++;
        act.runOnUiThread(new Runnable() {
            @Override
            public void run() {
                try {
                    act.requestPermissions(new String[] {PERM_CAMERA}, REQUEST_CODE);
                    lastAction = "已请求系统权限：android.permission.CAMERA";
                    Log.i(TAG, lastAction);
                } catch (Throwable t) {
                    lastError = "requestPermissions(CAMERA) 抛异常: " + t;
                    Log.e(TAG, lastError, t);
                }
            }
        });
        return 1;
    }

    /** API 33 以下没有这个权限（通知默认开），一律报 true，免得调用方再分版本。 */
    public static synchronized boolean hasNotificationPermission(Context ctx) {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.TIRAMISU)
            return true;
        return ctx != null && ctx.checkSelfPermission(PERM_NOTIFY) == PackageManager.PERMISSION_GRANTED;
    }

    public static synchronized String describe(Context ctx) {
        return "录音=" + granted(ctx, PERM_RECORD) + " 通知=" + granted(ctx, PERM_NOTIFY)
               + " 相机=" + granted(ctx, PERM_CAMERA) + (cameraAsked ? "(问过)" : "(没问过)")
               + " 请求次数=" + requestCount + " 待申请=" + lastMissing
               + " 动作=" + lastAction + " 错误=" + lastError;
    }

    /* ===================== 内部 ===================== */

    private static String[] missingStartupPermissions(Context ctx) {
        List<String> out = new ArrayList<String>();
        if (!hasRecordPermission(ctx))
            out.add(PERM_RECORD);
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU && !hasNotificationPermission(ctx))
            out.add(PERM_NOTIFY);
        if (!hasCameraPermission(ctx))
            out.add(PERM_CAMERA);
        return out.toArray(new String[out.size()]);
    }

    private static String granted(Context ctx, String perm) {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.M)
            return "n/a";
        return ctx != null && ctx.checkSelfPermission(perm) == PackageManager.PERMISSION_GRANTED ? "已授予"
                                                                                                  : "未授予";
    }

    private static String join(String[] a) {
        StringBuilder sb = new StringBuilder();
        for (int i = 0; i < a.length; i++) {
            if (i > 0)
                sb.append(',');
            sb.append(a[i]);
        }
        return sb.toString();
    }
}
