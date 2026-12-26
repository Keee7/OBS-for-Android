/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Safe .obsplugin / .zip archive staging and permission helper for Android.
 *
 * Reads user-selected packages via SAF (content://) or local paths, enforces
 * zip-slip, file-count, and size limits, computes package SHA-256, and stages
 * extracted files for native static ELF/ABI validation before installation.
 * Zero native code is loaded or executed by this class.
 */
package com.obsproject.studio;

import android.app.Activity;
import android.content.Context;
import android.content.Intent;
import android.database.Cursor;
import android.net.Uri;
import android.provider.OpenableColumns;
import android.util.Log;

import java.io.BufferedInputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.security.DigestInputStream;
import java.security.MessageDigest;
import java.util.Locale;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;

public final class ObsPluginInstaller {
    private static final String TAG = "OBS-PluginInstaller";
    private static final long MAX_ARCHIVE_BYTES = 64L * 1024L * 1024L;
    private static final long MAX_UNCOMPRESSED_BYTES = 128L * 1024L * 1024L;
    private static final int MAX_ENTRY_COUNT = 1024;

    private ObsPluginInstaller() {}

    /**
     * Extract a .obsplugin / .zip package into a fresh staging directory under
     * stagingParentPath. Returns "OK:<stagingDir>|<packageSha256>|<displayName>"
     * or "ERR:<reason>".
     */
    public static String extractPackageToStaging(Context ctx, String sourceUriOrPath, String stagingParentPath) {
        if (sourceUriOrPath == null || sourceUriOrPath.isEmpty()
                || stagingParentPath == null || stagingParentPath.isEmpty()) {
            return "ERR:Invalid source or staging directory";
        }

        File parent = new File(stagingParentPath);
        if (!parent.exists() && !parent.mkdirs()) {
            return "ERR:Failed to create staging parent directory";
        }

        File stagingDir = new File(parent, "stage-" + System.currentTimeMillis() + "-" + System.nanoTime());
        if (!stagingDir.mkdirs()) {
            return "ERR:Failed to create staging directory";
        }

        try {
            final String displayName = resolveDisplayName(ctx, sourceUriOrPath);
            final String stagingCanonical = stagingDir.getCanonicalPath() + File.separator;

            MessageDigest sha256 = MessageDigest.getInstance("SHA-256");
            long totalArchiveRead = 0;
            long totalUncompressed = 0;
            int entryCount = 0;

            try (InputStream raw = openSourceStream(ctx, sourceUriOrPath)) {
                if (raw == null) {
                    deleteRecursively(stagingDir);
                    return "ERR:Cannot open selected plugin package";
                }

                CountingInputStream counting = new CountingInputStream(raw, MAX_ARCHIVE_BYTES);
                DigestInputStream digestStream = new DigestInputStream(counting, sha256);
                try (ZipInputStream zis = new ZipInputStream(new BufferedInputStream(digestStream, 65536))) {
                    byte[] buf = new byte[32768];
                    ZipEntry entry;
                    while ((entry = zis.getNextEntry()) != null) {
                        ++entryCount;
                        if (entryCount > MAX_ENTRY_COUNT) {
                            throw new IOException("Plugin archive contains too many entries (limit " + MAX_ENTRY_COUNT + ")");
                        }

                        String rawName = entry.getName();
                        if (rawName == null || rawName.isEmpty()) {
                            throw new IOException("Plugin archive contains an empty entry name");
                        }
                        if (rawName.contains("\\") || rawName.startsWith("/") || rawName.contains("\0")) {
                            throw new IOException("Invalid path in plugin archive: " + rawName);
                        }
                        for (String seg : rawName.split("/")) {
                            if (seg.equals("..")) {
                                throw new IOException("Path traversal detected in plugin archive: " + rawName);
                            }
                        }

                        File outFile = new File(stagingDir, rawName);
                        String outCanonical = outFile.getCanonicalPath();
                        if (!outCanonical.startsWith(stagingCanonical)) {
                            throw new IOException("Zip-Slip path escape detected: " + rawName);
                        }

                        if (entry.isDirectory()) {
                            if (!outFile.exists() && !outFile.mkdirs()) {
                                throw new IOException("Failed to create directory: " + rawName);
                            }
                        } else {
                            File outParent = outFile.getParentFile();
                            if (outParent != null && !outParent.exists() && !outParent.mkdirs()) {
                                throw new IOException("Failed to create parent directory for: " + rawName);
                            }
                            try (FileOutputStream fos = new FileOutputStream(outFile)) {
                                int n;
                                while ((n = zis.read(buf)) > 0) {
                                    totalUncompressed += n;
                                    if (totalUncompressed > MAX_UNCOMPRESSED_BYTES) {
                                        throw new IOException("Plugin archive exceeds uncompressed size limit (128 MB)");
                                    }
                                    fos.write(buf, 0, n);
                                }
                            }
                        }
                        zis.closeEntry();
                    }
                    // Drain any trailing ZIP bytes so SHA-256 covers the full archive.
                    while (digestStream.read(buf) >= 0) {
                        // counting enforces MAX_ARCHIVE_BYTES
                    }
                    totalArchiveRead = counting.bytesRead;
                }
            }

            if (entryCount == 0 || totalArchiveRead < 22) {
                deleteRecursively(stagingDir);
                return "ERR:Selected file is not a valid .obsplugin ZIP archive";
            }

            String hexHash = toHex(sha256.digest());
            String safeDisplay = displayName.replace('|', '_').replace('\n', ' ').replace('\r', ' ');
            Log.i(TAG, "Staged plugin package " + safeDisplay + " (" + totalArchiveRead
                    + " B, entries=" + entryCount + ", sha256=" + hexHash + ")");
            return "OK:" + stagingDir.getAbsolutePath() + "|" + hexHash + "|" + safeDisplay;
        } catch (Throwable t) {
            deleteRecursively(stagingDir);
            String msg = t.getMessage() != null ? t.getMessage() : t.getClass().getSimpleName();
            Log.w(TAG, "extractPackageToStaging failed: " + msg);
            return "ERR:" + msg;
        }
    }

    public static void discardStaging(String stagingDirPath) {
        if (stagingDirPath == null || stagingDirPath.isEmpty()) {
            return;
        }
        deleteRecursively(new File(stagingDirPath));
    }

    public static boolean setReadOnlyBinary(String filePath) {
        if (filePath == null || filePath.isEmpty()) {
            return false;
        }
        File f = new File(filePath);
        if (!f.isFile()) {
            return false;
        }
        boolean ok = f.setWritable(false, false);
        ok = f.setReadable(true, false) && ok;
        f.setExecutable(false, false);
        return ok;
    }

    /**
     * Checks whether the current Activity launch Intent points to a .obsplugin
     * package (ACTION_VIEW / ACTION_SEND) and consumes it once.
     */
    public static String consumePendingOpenPluginUri(Activity activity) {
        if (activity == null) {
            return "";
        }
        return extractOpenPluginUriFromIntent(activity, activity.getIntent());
    }

    /**
     * Extracts a .obsplugin URI from any Intent (cold launch or warm onNewIntent)
     * and clears it from the Intent so it is not re-triggered.
     */
    public static String extractOpenPluginUriFromIntent(Context ctx, Intent intent) {
        if (ctx == null || intent == null) {
            return "";
        }
        String action = intent.getAction();
        Uri uri = null;
        if (Intent.ACTION_VIEW.equals(action)) {
            uri = intent.getData();
        } else if (Intent.ACTION_SEND.equals(action)) {
            uri = intent.getParcelableExtra(Intent.EXTRA_STREAM);
        }
        if (uri == null) {
            return "";
        }
        String uriStr = uri.toString();
        String name = resolveDisplayName(ctx, uriStr).toLowerCase(Locale.ROOT);
        if (!name.endsWith(".obsplugin") && !uriStr.toLowerCase(Locale.ROOT).endsWith(".obsplugin")) {
            return "";
        }
        intent.setData(null);
        intent.removeExtra(Intent.EXTRA_STREAM);
        return uriStr;
    }

    private static InputStream openSourceStream(Context ctx, String sourceUriOrPath) throws IOException {
        if (sourceUriOrPath.startsWith("content://") || sourceUriOrPath.startsWith("file://")) {
            if (ctx == null) {
                throw new IOException("Android Context not initialized");
            }
            Uri resolved = sourceUriOrPath.startsWith("content://")
                    ? ObsStorageHost.resolveContentUri(ctx, sourceUriOrPath, false)
                    : Uri.parse(sourceUriOrPath);
            return ctx.getContentResolver().openInputStream(resolved);
        }
        return new FileInputStream(new File(sourceUriOrPath));
    }

    private static String resolveDisplayName(Context ctx, String sourceUriOrPath) {
        if (ctx != null && sourceUriOrPath.startsWith("content://")) {
            try {
                Uri uri = ObsStorageHost.resolveContentUri(ctx, sourceUriOrPath, false);
                try (Cursor cursor = ctx.getContentResolver().query(
                        uri, new String[]{OpenableColumns.DISPLAY_NAME}, null, null, null)) {
                    if (cursor != null && cursor.moveToFirst()) {
                        String name = cursor.getString(0);
                        if (name != null && !name.isEmpty()) {
                            return name;
                        }
                    }
                }
            } catch (Throwable ignored) {
                // Fall back to URI last segment below.
            }
        }
        int slash = sourceUriOrPath.lastIndexOf('/');
        return slash >= 0 && slash + 1 < sourceUriOrPath.length()
                ? sourceUriOrPath.substring(slash + 1)
                : sourceUriOrPath;
    }

    private static void deleteRecursively(File target) {
        if (target == null || !target.exists()) {
            return;
        }
        if (target.isDirectory()) {
            File[] children = target.listFiles();
            if (children != null) {
                for (File child : children) {
                    deleteRecursively(child);
                }
            }
        }
        target.setWritable(true, false);
        target.delete();
    }

    private static String toHex(byte[] bytes) {
        StringBuilder sb = new StringBuilder(bytes.length * 2);
        for (byte b : bytes) {
            sb.append(String.format(Locale.ROOT, "%02x", b & 0xff));
        }
        return sb.toString();
    }

    private static final class CountingInputStream extends InputStream {
        private final InputStream delegate;
        private final long maxBytes;
        long bytesRead = 0;

        CountingInputStream(InputStream delegate, long maxBytes) {
            this.delegate = delegate;
            this.maxBytes = maxBytes;
        }

        private void account(long n) throws IOException {
            if (n > 0) {
                bytesRead += n;
                if (bytesRead > maxBytes) {
                    throw new IOException("Plugin archive exceeds maximum size (64 MB)");
                }
            }
        }

        @Override
        public int read() throws IOException {
            int b = delegate.read();
            if (b >= 0) {
                account(1);
            }
            return b;
        }

        @Override
        public int read(byte[] b, int off, int len) throws IOException {
            int n = delegate.read(b, off, len);
            account(n);
            return n;
        }

        @Override
        public void close() throws IOException {
            delegate.close();
        }
    }
}
