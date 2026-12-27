package ch.plum.re7recomp;

import android.app.PendingIntent;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.pm.PackageInfo;
import android.content.pm.PackageInstaller;
import android.content.pm.PackageManager;
import android.content.pm.Signature;
import android.content.pm.SigningInfo;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;

import org.json.JSONArray;
import org.json.JSONObject;

import java.io.BufferedInputStream;
import java.io.BufferedReader;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.InputStreamReader;
import java.io.OutputStream;
import java.net.HttpURLConnection;
import java.net.URL;
import java.nio.charset.StandardCharsets;
import java.security.MessageDigest;
import java.util.HashSet;
import java.util.Locale;
import java.util.Set;
import java.util.UUID;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

/**
 * In-app updater for Biohazard 7 (public GitHub Releases only).
 *
 * Flow: check the public repo's latest release, and only on an
 * explicit user tap download the APK into cacheDir/updates/,
 * verify it (size + SHA-256 digest when GitHub provides one,
 * package name, versionCode newer than the installed app, and
 * signing certificate(s) identical to the installed app), then
 * install over the top via PackageInstaller. Installing over the
 * top keeps all app data (saves, imported game data, caches);
 * nothing is uninstalled here.
 *
 * The version is taken from the asset file name
 * (project-biohazard-vX.Y.Z-bCODE-hash.apk), never from the
 * release tag alone: public tags are free-form (e.g. "Re7att").
 * An asset whose name carries no parseable versionCode is never
 * offered for install.
 *
 * Threading: all network/file/installer work runs on a single
 * background executor; every callback is posted to the main
 * thread. Only the application Context is retained, so no
 * Activity leaks. The PackageInstaller status receiver is
 * registered dynamically on the application Context for the
 * lifetime of one install session and unregistered on its
 * terminal status: it survives Activity rotation/backgrounding
 * (unlike an Activity-registered receiver) without needing a
 * manifest receiver that would wake the process for a custom
 * action. If the process dies while the system confirmation
 * prompt is up, the install itself still proceeds through the
 * system UI; only the success/failure callback is lost.
 *
 * Foreground gate: the launcher holds installs while it is not
 * resumed (game running, backgrounded, settings/prompt up) via
 * {@link #holdInstall()} and releases them on its foreground
 * onResume via {@link #releaseInstall()}. A download that
 * finishes verifying while held is deferred -- never committed
 * -- until the release, so no install or system prompt can
 * land on top of the running game. The commit decision and
 * the hold are serialized on one lock (commit itself happens
 * inside it), so PLAY either defers the commit or observes
 * {@link #isInstallCommitted()} and waits for the prompt.
 */
public final class AppUpdater {
    private static final String TAG = "RE7Recomp";
    private static final String LATEST_RELEASE_URL =
            "https://api.github.com/repos/lucasfrasco104-rgb/Biohazard-7-Android/releases/latest";
    private static final String ACTION_INSTALL_STATUS =
            "ch.plum.re7recomp.action.INSTALL_STATUS";
    private static final String EXTRA_INSTALL_TOKEN =
            "ch.plum.re7recomp.extra.INSTALL_TOKEN";
    // AOT variant assets carry the variant suffix of versionName
    // (project-biohazard-aot-v1.0.19-aot.1-b10091-<hash>.apk), so an
    // optional -aot.<n> between version and -bCODE must parse too;
    // main assets (project-biohazard-v1.0.19-b91-<hash>.apk) match
    // with the group absent. Comparison is by versionCode.
    private static final Pattern ASSET_VERSION =
            Pattern.compile("-v(\\d+\\.\\d+\\.\\d+)(?:-aot\\.\\d+)?-b(\\d+)");
    private static final long MAX_APK_BYTES = 2L * 1024L * 1024L * 1024L;
    private static final int MAX_RESPONSE_BYTES = 1024 * 1024;

    public enum ErrorKind {
        NETWORK, RATE_LIMIT, NOT_FOUND, HTTP, NO_APK,
        NO_APK_FOR_VARIANT, NO_VERSION,
        BAD_RESPONSE, DOWNLOAD, DIGEST_MISMATCH, SIZE_MISMATCH,
        INVALID_APK, PACKAGE_MISMATCH, VERSION_NOT_NEWER,
        SIGNATURE_MISMATCH, PERMISSION, INSTALL, CANCELLED, IO
    }

    public static final class UpdateException extends Exception {
        public final ErrorKind kind;
        public final int httpCode;

        UpdateException(ErrorKind kind, String message) {
            this(kind, 0, message);
        }

        UpdateException(ErrorKind kind, int httpCode, String message) {
            super(message);
            this.kind = kind;
            this.httpCode = httpCode;
        }
    }

    /** One downloadable release asset, parsed from the GitHub API. */
    public static final class UpdateInfo {
        public final String versionName;
        public final long versionCode;
        public final String assetName;
        public final String downloadUrl;
        public final long size;
        /** Lowercase hex SHA-256 from the asset digest, or null. */
        public final String sha256;
        public final String tagName;
        public final String releaseName;

        UpdateInfo(String versionName, long versionCode, String assetName,
                   String downloadUrl, long size, String sha256,
                   String tagName, String releaseName) {
            this.versionName = versionName;
            this.versionCode = versionCode;
            this.assetName = assetName;
            this.downloadUrl = downloadUrl;
            this.size = size;
            this.sha256 = sha256;
            this.tagName = tagName;
            this.releaseName = releaseName;
        }
    }

    public static final class CheckResult {
        /** Latest published asset, whether newer than us or not. */
        public final UpdateInfo latest;
        public final boolean updateAvailable;

        CheckResult(UpdateInfo latest, boolean updateAvailable) {
            this.latest = latest;
            this.updateAvailable = updateAvailable;
        }
    }

    public interface CheckCallback {
        void onResult(CheckResult result);
        void onError(UpdateException error);
    }

    public interface InstallCallback {
        void onDownloadProgress(long doneBytes, long totalBytes);
        void onVerifying();
        /** Downloaded+verified, but the launcher is not in the
         *  foreground (game/background): commit is deferred
         *  until releaseInstall() on the next foreground resume. */
        void onInstallDeferred();
        void onInstalling();
        /** REQUEST_INSTALL_PACKAGES not granted yet; guide the user. */
        void onPermissionNeeded();
        /** System confirmation prompt was launched. */
        void onPendingUserAction();
        void onSuccess();
        void onError(UpdateException error);
    }

    private final Context appContext;
    private final Handler main = new Handler(Looper.getMainLooper());
    private final ExecutorService executor = Executors.newSingleThreadExecutor(r -> {
        Thread t = new Thread(r, "app-updater");
        t.setDaemon(true);
        return t;
    });

    private volatile boolean detached;
    private volatile boolean cancelRequested;
    private volatile HttpURLConnection activeConnection;
    private volatile InstallCallback installCallback;
    private volatile String installToken;
    private BroadcastReceiver installReceiver;

    // Foreground gate (see class doc). installAllowed and the
    // deferred-install slot are guarded by installGate; the
    // session commit also runs inside that lock so a hold from
    // the main thread (PLAY tap / onPause) can never slip
    // between the gate check and the commit.
    private final Object installGate = new Object();
    private boolean installAllowed = true;
    private File deferredApk;
    private UpdateInfo deferredInfo;
    private InstallCallback deferredCallback;
    /** Session committed, terminal status not yet received:
     *  the system prompt is up or imminent, so PLAY must wait
     *  instead of starting the game under a pending install. */
    private volatile boolean installCommitted;
    private volatile int installSessionId = -1;

    public AppUpdater(Context context) {
        this.appContext = context.getApplicationContext();
    }

    /**
     * Drops callbacks (Activity going away). An install session
     * already committed keeps its receiver until the terminal
     * status so the system confirmation prompt can still launch;
     * only UI callbacks are suppressed.
     */
    public void detach() {
        detached = true;
        installCallback = null;
        // This instance is discarded by the Activity; do not keep
        // its worker thread alive forever. Already-running work
        // still finishes/cancels, and a committed install session
        // keeps its receiver (independent of the executor).
        executor.shutdown();
    }

    /**
     * Cancels an in-flight check/download, if any, and drops a
     * deferred (downloaded+verified, awaiting foreground)
     * install. A session already committed cannot be cancelled
     * here; the system prompt is the user's cancel there.
     */
    public void cancel() {
        cancelRequested = true;
        HttpURLConnection conn = activeConnection;
        if (conn != null) conn.disconnect();
        InstallCallback deferred;
        synchronized (installGate) {
            deferred = deferredCallback;
            deferredApk = null;
            deferredInfo = null;
            deferredCallback = null;
        }
        if (deferred != null) {
            UpdateException err = new UpdateException(
                    ErrorKind.CANCELLED, "Deferred install cancelled");
            post(() -> deferred.onError(err));
        }
    }

    /**
     * PLAY tap: cancel a download/check still in flight, but
     * keep an already downloaded+verified deferred install
     * deferred (it commits on the foreground return). Always
     * holds the gate. Serialized with the defer store and
     * the commit on installGate, so the outcome is exactly
     * one of cancelled / deferred / already-committed (see
     * {@link #isInstallCommitted()} checked after this call).
     */
    public void cancelForGameStart() {
        boolean hasDeferred;
        synchronized (installGate) {
            installAllowed = false;
            hasDeferred = deferredCallback != null;
            if (!hasDeferred) cancelRequested = true;
        }
        if (!hasDeferred) {
            HttpURLConnection conn = activeConnection;
            if (conn != null) conn.disconnect();
        }
    }

    /**
     * Holds installs: a verified APK is deferred instead of
     * committed until {@link #releaseInstall()}. Called by the
     * launcher when it leaves the foreground (onPause, PLAY).
     * Blocks only for the duration of an in-flight commit IPC.
     */
    public void holdInstall() {
        synchronized (installGate) {
            installAllowed = false;
        }
    }

    /**
     * Releases the foreground gate (launcher resumed in the
     * foreground, not launching the game) and runs a deferred
     * install, if one is waiting. The verified APK is reused;
     * nothing re-downloads.
     */
    public void releaseInstall() {
        File apk;
        UpdateInfo info;
        InstallCallback callback;
        synchronized (installGate) {
            installAllowed = true;
            apk = deferredApk;
            info = deferredInfo;
            callback = deferredCallback;
            deferredApk = null;
            deferredInfo = null;
            deferredCallback = null;
        }
        if (apk == null || callback == null) return;
        Log.i(TAG, "[updater] foreground again; running deferred install");
        try {
            executor.execute(() -> installTail(apk, info, callback));
        } catch (RuntimeException e) {
            // Executor shut down (detach raced the resume): the
            // cached APK stays, the next tap retries from it.
            UpdateException err = new UpdateException(
                    ErrorKind.CANCELLED, "Updater detached");
            post(() -> callback.onError(err));
        }
    }

    /** True between session commit and its terminal status. */
    public boolean isInstallCommitted() {
        return installCommitted;
    }

    public boolean canInstallPackages() {
        return appContext.getPackageManager().canRequestPackageInstalls();
    }

    // ---------------------------------------------------------------- check

    public void checkForUpdate(CheckCallback callback) {
        // Reset at submission (calling thread), not inside the
        // task: a cancel landing after submission but before
        // the task runs must not be erased when it starts.
        cancelRequested = false;
        executor.execute(() -> {
            try {
                CheckResult result = doCheck();
                post(() -> callback.onResult(result));
            } catch (UpdateException e) {
                post(() -> callback.onError(e));
            } catch (Exception e) {
                post(() -> callback.onError(new UpdateException(
                        ErrorKind.BAD_RESPONSE, String.valueOf(e.getMessage()))));
            }
        });
    }

    private CheckResult doCheck() throws UpdateException {
        HttpURLConnection conn = null;
        try {
            conn = openGet(LATEST_RELEASE_URL, 15000, 30000);
            activeConnection = conn;
            int code = conn.getResponseCode();
            if (code == 404) {
                throw new UpdateException(ErrorKind.NOT_FOUND, code,
                        "No published release found (HTTP 404)");
            }
            if (code == 403 || code == 429) {
                // Unauthenticated GitHub API: 403/429 here is the
                // 60 req/h/IP rate limit in practice.
                throw new UpdateException(ErrorKind.RATE_LIMIT, code,
                        "GitHub API rate limit (HTTP " + code + ")");
            }
            if (code != HttpURLConnection.HTTP_OK) {
                throw new UpdateException(ErrorKind.HTTP, code,
                        "GitHub API HTTP " + code);
            }
            String body = readBody(conn.getInputStream());
            return parseRelease(body);
        } catch (UpdateException e) {
            throw e;
        } catch (IOException e) {
            if (cancelRequested) {
                throw new UpdateException(ErrorKind.CANCELLED, "Check cancelled");
            }
            throw new UpdateException(ErrorKind.NETWORK,
                    String.valueOf(e.getMessage()));
        } finally {
            activeConnection = null;
            if (conn != null) conn.disconnect();
        }
    }

    private CheckResult parseRelease(String body) throws UpdateException {
        try {
            JSONObject root = new JSONObject(body);
            String tag = root.optString("tag_name", "");
            String name = root.optString("name", "");
            JSONArray assets = root.optJSONArray("assets");
            if (assets == null || assets.length() == 0) {
                throw new UpdateException(ErrorKind.NO_APK,
                        "Latest release has no assets");
            }
            UpdateInfo best = null;
            boolean sawApk = false;
            boolean sawOtherVariantApk = false;
            for (int i = 0; i < assets.length(); i++) {
                JSONObject a = assets.optJSONObject(i);
                if (a == null) continue;
                String assetName = a.optString("name", "");
                // Variant separation (owner order 2026-12-19):
                // the main app and the AOT/test variant have
                // DIFFERENT fixed signing keys and different
                // packages (ch.plum.re7recomp vs
                // ch.plum.re7recomp.aot). The main updater only
                // ever offers main assets
                // (project-biohazard-vX.Y.Z-bCODE-hash.apk) and
                // the AOT updater only ever offers AOT assets
                // (project-biohazard-aot-v...); neither crosses
                // over, even if both are attached to one
                // release. Package + certificate checks below
                // remain the hard gate.
                boolean ownIsAot = appContext.getPackageName()
                        .endsWith(".aot");
                boolean assetIsAot = assetName
                        .startsWith("project-biohazard-aot-v");
                boolean assetIsMain = assetName
                        .startsWith("project-biohazard-v")
                        && !assetName.contains("-aot-");
                if ((ownIsAot ? !assetIsAot : !assetIsMain)
                        || !assetName.toLowerCase(Locale.ROOT)
                                .endsWith(".apk")) {
                    // 10107 (audit H5): remember an APK exists for
                    // the OTHER variant so the manual check can say
                    // "no update for this variant" instead of the
                    // misleading generic "no APK" (the public
                    // release may carry only the main asset while
                    // this is the AOT variant, or vice versa).
                    if ((assetIsAot || assetIsMain)
                            && assetName.toLowerCase(Locale.ROOT)
                                    .endsWith(".apk")) {
                        sawOtherVariantApk = true;
                    }
                    continue;
                }
                sawApk = true;
                Matcher m = ASSET_VERSION.matcher(assetName);
                if (!m.find()) continue;
                String url = a.optString("browser_download_url", "");
                long size = a.optLong("size", -1);
                String digest = a.optString("digest", "");
                String sha256 = null;
                if (digest.toLowerCase(Locale.ROOT).startsWith("sha256:")) {
                    sha256 = digest.substring("sha256:".length())
                            .trim().toLowerCase(Locale.ROOT);
                    if (!sha256.matches("[0-9a-f]{64}")) sha256 = null;
                }
                UpdateInfo info = new UpdateInfo(
                        m.group(1), Long.parseLong(m.group(2)), assetName,
                        url, size, sha256, tag, name);
                // Highest versionCode wins if several matching
                // APKs are attached to the release.
                if (best == null || info.versionCode > best.versionCode) {
                    best = info;
                }
            }
            if (!sawApk) {
                if (sawOtherVariantApk) {
                    throw new UpdateException(
                            ErrorKind.NO_APK_FOR_VARIANT,
                            "Latest release has no APK for this variant");
                }
                throw new UpdateException(ErrorKind.NO_APK,
                        "Latest release has no APK asset");
            }
            if (best == null) {
                // APK exists but its name carries no versionCode:
                // never offer a blind install.
                throw new UpdateException(ErrorKind.NO_VERSION,
                        "APK asset name has no parseable version/code");
            }
            if (best.size <= 0 || best.size > MAX_APK_BYTES) {
                throw new UpdateException(ErrorKind.BAD_RESPONSE,
                        "APK asset size is implausible: " + best.size);
            }
            validateDownloadUrl(best.downloadUrl);
            boolean available = best.versionCode > BuildConfig.VERSION_CODE;
            Log.i(TAG, "[updater] latest=" + best.versionName
                    + " code=" + best.versionCode
                    + " installed=" + BuildConfig.VERSION_NAME
                    + " code=" + BuildConfig.VERSION_CODE
                    + " updateAvailable=" + available);
            return new CheckResult(best, available);
        } catch (UpdateException e) {
            throw e;
        } catch (Exception e) {
            throw new UpdateException(ErrorKind.BAD_RESPONSE,
                    String.valueOf(e.getMessage()));
        }
    }

    private static void validateDownloadUrl(String url) throws UpdateException {
        try {
            URL u = new URL(url);
            if (!"https".equalsIgnoreCase(u.getProtocol())
                    || !"github.com".equalsIgnoreCase(u.getHost())) {
                throw new UpdateException(ErrorKind.BAD_RESPONSE,
                        "Unexpected download URL host/protocol");
            }
        } catch (UpdateException e) {
            throw e;
        } catch (Exception e) {
            throw new UpdateException(ErrorKind.BAD_RESPONSE,
                    "Invalid download URL");
        }
    }

    // ------------------------------------------------- download + install

    /**
     * Downloads (or reuses a verified cached copy), verifies the
     * APK against the installed app, then installs over the top.
     * Only call this from an explicit user action.
     */
    public void downloadAndInstall(UpdateInfo info, InstallCallback callback) {
        installCallback = callback;
        // Reset at submission (calling thread), not inside the
        // task: a cancel landing after submission but before
        // the task runs must not be erased when it starts.
        cancelRequested = false;
        executor.execute(() -> {
            File apk = null;
            try {
                apk = download(info, callback);
                post(callback::onVerifying);
                verifyArchive(apk, info);
                installTail(apk, info, callback);
            } catch (UpdateException e) {
                // A cached APK that fails archive verification will
                // fail identically on every retry (and, with no
                // GitHub digest, isIntact() would keep reusing it
                // by size alone): drop it so the next tap really
                // re-downloads.
                if (apk != null
                        && (e.kind == ErrorKind.INVALID_APK
                            || e.kind == ErrorKind.PACKAGE_MISMATCH
                            || e.kind == ErrorKind.VERSION_NOT_NEWER
                            || e.kind == ErrorKind.SIGNATURE_MISMATCH)) {
                    apk.delete();
                }
                post(() -> callback.onError(e));
            } catch (Exception e) {
                post(() -> callback.onError(new UpdateException(
                        ErrorKind.IO, String.valueOf(e.getMessage()))));
            }
        });
    }

    /**
     * Post-verify tail, on the executor: foreground gate, then
     * install-permission check, then session commit. Runs
     * either straight after verification or from
     * {@link #releaseInstall()} for a deferred install (the
     * APK was already verified; the permission check and the
     * pre-commit gate check in {@link #install} still re-run,
     * so a hold or cancel landing in between is honored).
     * Errors are reported through the callback, never thrown.
     */
    private void installTail(File apk, UpdateInfo info,
                             InstallCallback callback) {
        try {
            // Cancel (button at the tail of the download, PLAY
            // during download, or Activity destroyed) during
            // verify must not fall through into an install
            // nobody is waiting for.
            if (cancelRequested) {
                throw new UpdateException(ErrorKind.CANCELLED,
                        "Install cancelled before commit");
            }
            // Foreground gate: game running / launcher
            // backgrounded. Defer the whole tail (permission
            // dialog included) until the foreground resume;
            // never commit or prompt over the game.
            synchronized (installGate) {
                if (!installAllowed) {
                    deferredApk = apk;
                    deferredInfo = info;
                    deferredCallback = callback;
                    Log.i(TAG, "[updater] install deferred until "
                            + "launcher foreground");
                    post(callback::onInstallDeferred);
                    return;
                }
            }
            if (!canInstallPackages()) {
                post(callback::onPermissionNeeded);
                return;
            }
            post(callback::onInstalling);
            install(apk, info, callback);
        } catch (UpdateException e) {
            post(() -> callback.onError(e));
        } catch (Exception e) {
            post(() -> callback.onError(new UpdateException(
                    ErrorKind.IO, String.valueOf(e.getMessage()))));
        }
    }

    private File updatesDir() throws UpdateException {
        File dir = new File(appContext.getCacheDir(), "updates");
        if (!dir.isDirectory() && !dir.mkdirs()) {
            throw new UpdateException(ErrorKind.IO,
                    "Cannot create updates cache dir");
        }
        return dir;
    }

    private static String safeFileName(String assetName) {
        String base = new File(assetName).getName();
        return base.replaceAll("[^A-Za-z0-9._-]", "_");
    }

    private File download(UpdateInfo info, InstallCallback callback)
            throws UpdateException {
        File dir = updatesDir();
        File dest = new File(dir, safeFileName(info.assetName));
        File part = new File(dir, safeFileName(info.assetName) + ".part");
        // Drop stale downloads from older releases so the cache
        // does not accumulate several-hundred-MB APKs.
        File[] stale = dir.listFiles();
        if (stale != null) {
            for (File f : stale) {
                if (!f.equals(dest) && !f.equals(part)) f.delete();
            }
        }
        if (dest.isFile() && isIntact(dest, info)) {
            Log.i(TAG, "[updater] reusing verified cached APK " + dest.getName());
            post(() -> callback.onDownloadProgress(info.size, info.size));
            return dest;
        }
        if (dest.exists()) dest.delete();

        HttpURLConnection conn = null;
        try {
            conn = openGet(info.downloadUrl, 15000, 60000);
            activeConnection = conn;
            int code = conn.getResponseCode();
            if (code == 404) {
                throw new UpdateException(ErrorKind.NOT_FOUND, code,
                        "APK download not found (HTTP 404)");
            }
            if (code == 403 || code == 429) {
                throw new UpdateException(ErrorKind.RATE_LIMIT, code,
                        "Download rate limited (HTTP " + code + ")");
            }
            if (code != HttpURLConnection.HTTP_OK) {
                throw new UpdateException(ErrorKind.HTTP, code,
                        "APK download HTTP " + code);
            }
            MessageDigest digest = MessageDigest.getInstance("SHA-256");
            long done = 0;
            long lastReportMs = 0;
            try (InputStream in = new BufferedInputStream(conn.getInputStream());
                 FileOutputStream out = new FileOutputStream(part)) {
                byte[] buf = new byte[64 * 1024];
                int n;
                while ((n = in.read(buf)) != -1) {
                    if (cancelRequested) {
                        throw new UpdateException(ErrorKind.CANCELLED,
                                "Download cancelled");
                    }
                    out.write(buf, 0, n);
                    digest.update(buf, 0, n);
                    done += n;
                    if (done > MAX_APK_BYTES) {
                        throw new UpdateException(ErrorKind.SIZE_MISMATCH,
                                "Download exceeds size cap");
                    }
                    long now = System.currentTimeMillis();
                    if (now - lastReportMs >= 200 || done == info.size) {
                        lastReportMs = now;
                        final long d = done;
                        post(() -> callback.onDownloadProgress(d, info.size));
                    }
                }
                out.flush();
                out.getFD().sync();
            }
            if (done != info.size) {
                throw new UpdateException(ErrorKind.SIZE_MISMATCH,
                        "Downloaded " + done + " of " + info.size + " bytes");
            }
            if (info.sha256 != null
                    && !info.sha256.equals(toHex(digest.digest()))) {
                throw new UpdateException(ErrorKind.DIGEST_MISMATCH,
                        "SHA-256 digest mismatch");
            }
            if (!part.renameTo(dest)) {
                throw new UpdateException(ErrorKind.IO,
                        "Cannot finalize downloaded APK");
            }
            post(() -> callback.onDownloadProgress(info.size, info.size));
            return dest;
        } catch (UpdateException e) {
            part.delete();
            throw e;
        } catch (IOException e) {
            part.delete();
            if (cancelRequested) {
                throw new UpdateException(ErrorKind.CANCELLED,
                        "Download cancelled");
            }
            throw new UpdateException(ErrorKind.DOWNLOAD,
                    String.valueOf(e.getMessage()));
        } catch (Exception e) {
            part.delete();
            throw new UpdateException(ErrorKind.DOWNLOAD,
                    String.valueOf(e.getMessage()));
        } finally {
            activeConnection = null;
            if (conn != null) conn.disconnect();
        }
    }

    /** Size + digest (when known) check for an already-cached APK. */
    private boolean isIntact(File apk, UpdateInfo info) {
        try {
            if (apk.length() != info.size) return false;
            if (info.sha256 == null) return true;
            MessageDigest digest = MessageDigest.getInstance("SHA-256");
            try (InputStream in = new BufferedInputStream(new FileInputStream(apk))) {
                byte[] buf = new byte[64 * 1024];
                int n;
                while ((n = in.read(buf)) != -1) digest.update(buf, 0, n);
            }
            return info.sha256.equals(toHex(digest.digest()));
        } catch (Exception e) {
            return false;
        }
    }

    /**
     * Refuses anything that is not a newer build of this exact
     * app signed with the exact same certificate(s) as the
     * installed copy. This is what makes a signing-key change
     * (or a wrong/tampered APK) fail closed with a clear message
     * instead of a cryptic system error. Note: exact set
     * equality means v3 key rotation is intentionally not
     * supported; the release key is fixed by design.
     */
    private void verifyArchive(File apk, UpdateInfo info) throws UpdateException {
        PackageManager pm = appContext.getPackageManager();
        PackageInfo archive = pm.getPackageArchiveInfo(
                apk.getAbsolutePath(), PackageManager.GET_SIGNING_CERTIFICATES);
        if (archive == null) {
            throw new UpdateException(ErrorKind.INVALID_APK,
                    "Downloaded file is not a readable APK");
        }
        if (!appContext.getPackageName().equals(archive.packageName)) {
            throw new UpdateException(ErrorKind.PACKAGE_MISMATCH,
                    "APK package " + archive.packageName + " != "
                            + appContext.getPackageName());
        }
        if (archive.getLongVersionCode() <= BuildConfig.VERSION_CODE) {
            throw new UpdateException(ErrorKind.VERSION_NOT_NEWER,
                    "APK versionCode " + archive.getLongVersionCode()
                            + " <= installed " + BuildConfig.VERSION_CODE);
        }
        if (archive.getLongVersionCode() != info.versionCode) {
            throw new UpdateException(ErrorKind.INVALID_APK,
                    "APK versionCode " + archive.getLongVersionCode()
                            + " != asset name code " + info.versionCode);
        }
        try {
            PackageInfo installed = pm.getPackageInfo(
                    appContext.getPackageName(),
                    PackageManager.GET_SIGNING_CERTIFICATES);
            Set<String> installedCerts = certDigests(installed.signingInfo);
            Set<String> archiveCerts = certDigests(archive.signingInfo);
            if (installedCerts.isEmpty() || !installedCerts.equals(archiveCerts)) {
                throw new UpdateException(ErrorKind.SIGNATURE_MISMATCH,
                        "Signing certificate differs from the installed app");
            }
        } catch (UpdateException e) {
            throw e;
        } catch (Exception e) {
            throw new UpdateException(ErrorKind.SIGNATURE_MISMATCH,
                    String.valueOf(e.getMessage()));
        }
        Log.i(TAG, "[updater] archive verified: " + archive.packageName
                + " code=" + archive.getLongVersionCode()
                + " same signing certificate");
    }

    private static Set<String> certDigests(SigningInfo signingInfo) throws Exception {
        Set<String> out = new HashSet<>();
        if (signingInfo == null) return out;
        Signature[] sigs = signingInfo.hasMultipleSigners()
                ? signingInfo.getApkContentsSigners()
                : signingInfo.getSigningCertificateHistory();
        if (sigs == null) return out;
        MessageDigest digest = MessageDigest.getInstance("SHA-256");
        for (Signature sig : sigs) {
            out.add(toHex(digest.digest(sig.toByteArray())));
        }
        return out;
    }

    private void install(File apk, UpdateInfo info, InstallCallback callback)
            throws UpdateException {
        PackageInstaller installer =
                appContext.getPackageManager().getPackageInstaller();
        PackageInstaller.SessionParams params = new PackageInstaller.SessionParams(
                PackageInstaller.SessionParams.MODE_FULL_INSTALL);
        params.setAppPackageName(appContext.getPackageName());
        params.setSize(apk.length());
        int sessionId = -1;
        PackageInstaller.Session session = null;
        try {
            sessionId = installer.createSession(params);
            session = installer.openSession(sessionId);
            try (OutputStream out = session.openWrite(
                        safeFileName(info.assetName), 0, apk.length());
                 InputStream in = new BufferedInputStream(new FileInputStream(apk))) {
                byte[] buf = new byte[64 * 1024];
                int n;
                while ((n = in.read(buf)) != -1) out.write(buf, 0, n);
                out.flush();
                session.fsync(out);
            }
            // Random token echoed back in the status broadcast.
            // On SDK 33+ RECEIVER_NOT_EXPORTED already keeps other
            // apps out; on SDK 29-32 a dynamic receiver is exported
            // by default, so without this any app could spoof a
            // terminal status (killing the real callback) or a
            // PENDING_USER_ACTION carrying an attacker-chosen
            // confirm intent for us to launch.
            registerInstallReceiver(callback);
            // After register: unregistering a previous receiver
            // clears the previous token.
            installToken = UUID.randomUUID().toString();
            Intent statusIntent = new Intent(ACTION_INSTALL_STATUS);
            statusIntent.setPackage(appContext.getPackageName());
            statusIntent.putExtra(EXTRA_INSTALL_TOKEN, installToken);
            int flags = PendingIntent.FLAG_UPDATE_CURRENT;
            if (Build.VERSION.SDK_INT >= 31) flags |= PendingIntent.FLAG_MUTABLE;
            PendingIntent pending = PendingIntent.getBroadcast(
                    appContext, sessionId, statusIntent, flags);
            // Final gate, serialized with holdInstall(): the
            // session write above takes seconds, and PLAY (or
            // backgrounding) during it must still defer/cancel
            // instead of committing under the game. Commit runs
            // inside the lock so the hold either lands first
            // (defer here) or observes installCommitted after.
            boolean deferred = false;
            synchronized (installGate) {
                if (cancelRequested) {
                    throw new UpdateException(ErrorKind.CANCELLED,
                            "Install cancelled before commit");
                }
                if (!installAllowed) {
                    deferredApk = apk;
                    deferredInfo = info;
                    deferredCallback = callback;
                    deferred = true;
                } else {
                    installSessionId = sessionId;
                    session.commit(pending.getIntentSender());
                    installCommitted = true;
                }
            }
            if (deferred) {
                // No orphan session: abandon the staged copy;
                // releaseInstall() re-stages from the cached APK.
                unregisterInstallReceiver();
                try { installer.abandonSession(sessionId); }
                catch (RuntimeException ignored) { }
                Log.i(TAG, "[updater] install deferred at commit "
                        + "gate; session " + sessionId + " abandoned");
                post(callback::onInstallDeferred);
                return;
            }
            Log.i(TAG, "[updater] install session " + sessionId + " committed");
        } catch (UpdateException e) {
            unregisterInstallReceiver();
            if (sessionId >= 0) {
                try { installer.abandonSession(sessionId); }
                catch (RuntimeException ignored) { }
            }
            throw e;
        } catch (IOException | RuntimeException e) {
            unregisterInstallReceiver();
            installCommitted = false;
            installSessionId = -1;
            if (sessionId >= 0) {
                try { installer.abandonSession(sessionId); }
                catch (RuntimeException ignored) { }
            }
            throw new UpdateException(ErrorKind.INSTALL,
                    String.valueOf(e.getMessage()));
        } finally {
            if (session != null) session.close();
        }
    }

    private synchronized void registerInstallReceiver(InstallCallback callback) {
        unregisterInstallReceiverLocked();
        installCallback = callback;
        installReceiver = new BroadcastReceiver() {
            @Override public void onReceive(Context context, Intent intent) {
                handleInstallStatus(intent);
            }
        };
        IntentFilter filter = new IntentFilter(ACTION_INSTALL_STATUS);
        if (Build.VERSION.SDK_INT >= 33) {
            appContext.registerReceiver(installReceiver, filter,
                    Context.RECEIVER_NOT_EXPORTED);
        } else {
            appContext.registerReceiver(installReceiver, filter);
        }
    }

    private synchronized void unregisterInstallReceiver() {
        unregisterInstallReceiverLocked();
    }

    private void unregisterInstallReceiverLocked() {
        if (installReceiver != null) {
            try { appContext.unregisterReceiver(installReceiver); }
            catch (IllegalArgumentException ignored) { }
            installReceiver = null;
            installToken = null;
        }
    }

    private void handleInstallStatus(Intent intent) {
        if (Build.VERSION.SDK_INT < 33) {
            String expected = installToken;
            if (expected == null || !expected.equals(
                    intent.getStringExtra(EXTRA_INSTALL_TOKEN))) {
                Log.w(TAG, "[updater] ignoring install-status "
                        + "broadcast with bad/missing token");
                return;
            }
        }
        int status = intent.getIntExtra(PackageInstaller.EXTRA_STATUS,
                PackageInstaller.STATUS_FAILURE);
        String message = intent.getStringExtra(
                PackageInstaller.EXTRA_STATUS_MESSAGE);
        InstallCallback callback = installCallback;
        Log.i(TAG, "[updater] install status=" + status
                + (message != null ? " message=" + message : ""));
        if (status == PackageInstaller.STATUS_PENDING_USER_ACTION) {
            Intent confirm;
            if (Build.VERSION.SDK_INT >= 33) {
                confirm = intent.getParcelableExtra(
                        Intent.EXTRA_INTENT, Intent.class);
            } else {
                @SuppressWarnings("deprecation")
                Intent legacy = intent.getParcelableExtra(Intent.EXTRA_INTENT);
                confirm = legacy;
            }
            // Launching the system prompt is the only way this
            // session progresses. If there is no confirm intent
            // or launching it fails, abandon the session instead
            // of leaving an orphan committed install (and a
            // receiver) waiting for a terminal status that will
            // never come.
            String launchFailure = null;
            if (confirm == null) {
                launchFailure = "No confirmation intent from installer";
            } else {
                confirm.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
                try {
                    appContext.startActivity(confirm);
                } catch (RuntimeException e) {
                    launchFailure = String.valueOf(e.getMessage());
                }
            }
            if (launchFailure != null) {
                int sessionId = installSessionId;
                installCommitted = false;
                installSessionId = -1;
                unregisterInstallReceiver();
                installCallback = null;
                if (sessionId >= 0) {
                    try {
                        appContext.getPackageManager()
                                .getPackageInstaller()
                                .abandonSession(sessionId);
                    } catch (RuntimeException ignored) { }
                }
                Log.w(TAG, "[updater] confirmation prompt launch "
                        + "failed; session " + sessionId
                        + " abandoned: " + launchFailure);
                if (callback != null) {
                    UpdateException err = new UpdateException(
                            ErrorKind.INSTALL, launchFailure);
                    post(() -> callback.onError(err));
                }
                return;
            }
            if (callback != null) post(callback::onPendingUserAction);
            return; // terminal status still to come; keep receiver
        }
        installCommitted = false;
        installSessionId = -1;
        unregisterInstallReceiver();
        installCallback = null;
        if (callback == null) return;
        if (status == PackageInstaller.STATUS_SUCCESS) {
            post(callback::onSuccess);
        } else {
            String detail = message != null && !message.isEmpty()
                    ? message : ("status " + status);
            UpdateException err = new UpdateException(
                    ErrorKind.INSTALL, detail);
            post(() -> callback.onError(err));
        }
    }

    // ---------------------------------------------------------------- helpers

    private HttpURLConnection openGet(String url, int connectMs, int readMs)
            throws IOException {
        HttpURLConnection conn = (HttpURLConnection) new URL(url).openConnection();
        conn.setRequestMethod("GET");
        conn.setConnectTimeout(connectMs);
        conn.setReadTimeout(readMs);
        conn.setInstanceFollowRedirects(true);
        conn.setRequestProperty("Accept", "application/vnd.github+json");
        conn.setRequestProperty("User-Agent",
                "Biohazard7/" + BuildConfig.VERSION_NAME + " Android");
        return conn;
    }

    private static String readBody(InputStream in) throws IOException {
        StringBuilder sb = new StringBuilder();
        try (BufferedReader reader = new BufferedReader(
                new InputStreamReader(in, StandardCharsets.UTF_8))) {
            char[] buf = new char[8192];
            int n;
            while ((n = reader.read(buf)) != -1) {
                sb.append(buf, 0, n);
                if (sb.length() > MAX_RESPONSE_BYTES) {
                    throw new IOException("Response too large");
                }
            }
        }
        return sb.toString();
    }

    private static String toHex(byte[] bytes) {
        StringBuilder sb = new StringBuilder(bytes.length * 2);
        for (byte b : bytes) sb.append(String.format(Locale.ROOT, "%02x", b));
        return sb.toString();
    }

    private void post(Runnable r) {
        main.post(() -> {
            if (!detached) r.run();
        });
    }
}
