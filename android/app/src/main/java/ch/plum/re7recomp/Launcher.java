package ch.plum.re7recomp;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.ClipData;
import android.content.ClipboardManager;
import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.LinearGradient;
import android.graphics.Paint;
import android.graphics.RectF;
import android.graphics.Shader;
import android.graphics.Typeface;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.Environment;
import android.database.Cursor;
import android.os.Handler;
import android.os.Looper;
import android.os.StatFs;
import android.provider.DocumentsContract;
import android.provider.OpenableColumns;
import android.provider.Settings;
import android.text.InputFilter;
import android.text.InputType;
import android.util.Log;
import android.util.TypedValue;
import android.view.View;
import android.view.ViewGroup;
import android.view.Window;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.view.WindowManager;
import android.graphics.drawable.GradientDrawable;
import android.view.Gravity;
import android.widget.Button;
import android.widget.EditText;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.ProgressBar;
import android.widget.ScrollView;
import android.widget.TextView;
import android.widget.Toast;
import android.window.OnBackInvokedCallback;
import android.window.OnBackInvokedDispatcher;

import java.io.BufferedInputStream;
import java.io.BufferedReader;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.FilterInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.InputStreamReader;
import java.io.OutputStream;
import java.io.PushbackInputStream;
import java.io.RandomAccessFile;
import java.net.HttpURLConnection;
import java.net.URL;
import java.util.Enumeration;
import java.util.Map;
import java.util.zip.ZipFile;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.HashSet;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Locale;
import java.util.Set;
import java.util.zip.ZipEntry;
import java.util.zip.ZipOutputStream;
import java.util.zip.ZipInputStream;

/**
 * Start screen for Project Biohazard (RE Engine 2017): locates or imports PC game data
 * (including removable SD cards via getExternalFilesDirs), manages Vulkan drivers
 * (Auto / Bundled Turnip / System / Custom .zip/.so), saves, presets, and launches the game.
 */
public class Launcher extends Activity {
    @Override protected void attachBaseContext(Context base) {
        super.attachBaseContext(AppLocale.wrap(base));
    }

    /** Null-safety for every Intent this app hands to super/SDL or
     *  reads extras from: a null Intent becomes an empty one, and
     *  an Intent without extras gains an empty extras Bundle.
     *  Semantics are unchanged (getData()/hasExtra()/get*Extra all
     *  behave exactly as for the null/no-extras original); what
     *  changes is that no framework or SDL code downstream can
     *  dereference a null extras Bundle on our account. The Xiaomi
     *  "fail in deliverResultsIfNeeded ... Bundle.getString on
     *  null" line is logged inside the framework's own result
     *  delivery, before/independent of this callback (no app code
     *  calls Bundle.getString at all), so this cannot promise to
     *  silence that logcat line -- it guarantees our side of the
     *  boundary is never the null. */
    static Intent normalizeIntent(Intent i) {
        if (i == null) return new Intent();
        try {
            if (i.getExtras() == null) i.putExtras(new Bundle());
        } catch (RuntimeException e) {
            /* Unparcelable extras (BadParcelableException from a
             * picker/framework Intent): downstream get*Extra would
             * throw the same way. replaceExtras (NOT putExtras,
             * which putAll()s over the bad Bundle and can
             * re-trigger unparcel) swaps in an empty Bundle so our
             * boundary is safe; data/action are untouched. */
            Log.w("RE7Recomp", "[npe-guard] normalizeIntent: extras unparcelable, replaced with empty: " + e);
            try { i.replaceExtras(new Bundle()); } catch (RuntimeException ignored) { }
        }
        return i;
    }

    /** Log-safe extras state: never re-throws on bad extras, and
     *  reports them as "bad" instead of masking the error. */
    static String extrasState(Intent i) {
        if (i == null) return "null-intent";
        try {
            return i.getExtras() != null ? "present" : "null";
        } catch (RuntimeException e) {
            return "bad(" + e.getClass().getSimpleName() + ")";
        }
    }

    private static final int PICK_FOLDER = 1, PICK_PACK = 2, PICK_DRIVER = 3, EXPORT_LOG = 4, PICK_CACHE = 5, EXPORT_SAVES = 6, PICK_MOD = 7;
    private static final String CACHE_ZIP_NAME = "re7_mali_cache.zip";
    // Owner-uploaded ready-made Mali cache (283 MB ZIP) on Google Drive.
    private static final String CACHE_DRIVE_FILE_ID = "1jRY9UjiZwzTXjuXEOo3lFSQ8_vh1zvay";
    private static final long CACHE_DOWNLOAD_EXPECTED_BYTES = 283L * 1024L * 1024L;
    private static final String PREF_CACHE_ZIP_ATTEMPT = "cache_zip_auto_attempt";
    // Set on any successful cache import (embedded, Download auto,
    // manual pick, Drive download). The import accepts a JIT payload
    // >64 KiB while hasUsableJitCache() demands >1 MiB, so without a
    // recorded success a small-but-valid imported cache read as "no
    // cache" and the embedded bundle re-extracted over it on every
    // resume. Clearing the JIT cache forgets it (explicit start over).
    private static final String PREF_CACHE_IMPORT_OK = "cache_import_ok";
    private static final long MAX_CACHE_ZIP_BYTES = 2L * 1024L * 1024L * 1024L;
    private static final long MAX_CACHE_EXTRACTED_BYTES = 2L * 1024L * 1024L * 1024L;
    private static final long MAX_CACHE_FILE_BYTES = 1536L * 1024L * 1024L;
    private static final int MAX_CACHE_ENTRIES = 4096; // extracted cache entries only
    // A whole app-data ZIP is accepted and its non-cache entries are skipped,
    // so the total scanned entries get their own, larger bound. Skipped
    // entries extract nothing; the compressed-size and extracted-bytes limits
    // below still bound the actual work and disk use.
    private static final int MAX_CACHE_ZIP_ENTRIES = 65536;
    static final String PREFS = "re7recomp";
    /** Shared marker (userDir, visible to both processes): pid of the
     *  running :game process, written by Re7Activity.onCreate. The
     *  launcher polls /proc/<pid> before the return-from-game backup
     *  so it never reads saves while the game is still shutting down. */
    static final String GAME_PID_FILE = ".game_pid";
    static final String PREF_RES = "res_mode";     // 360 | 540 | 720 | 900 | 1080 | native
    static final String PREF_PRESET = "gfx_preset"; // low | balanced | high
    static final String PREF_FPS = "fps_cap";      // 30 | 40 | 48 | 60 | 0=Livre (FpsCap)
    static final String PREF_TOUCH = "touch_mode"; // auto | on | off
    static final String PREF_FPS_HUD = "fps_hud";
    static final String PREF_ADRENO_TURBO = "adreno_turbo";
    static final String PREF_PERF_LOG = "perf_log"; // opt-in, default off (0.4.4); a stored value is always respected
    static final String PREF_JIT_COMPAT = "jit_compat"; // true = pre-0.4.4 JIT (full reload, no staging pack); default off
    static final String PREF_JIT_PRECOMPILE = "jit_precompile"; // default ON (0.4.6): background precompile of stale-cache manifest; forced off in JIT Compat
    static final String PREF_JIT_PRECOMPILE_ALL = "jit_precompile_all"; // opt-in .pdata sweep, resumable; default OFF (AOT variant seeds ON once, see onCreate)
    static final String PREF_JIT_PRECOMPILE_WAIT = "jit_precompile_wait"; // opt-in, default OFF: hold the loading overlay until the .pdata sweep completes (implies PREF_JIT_PRECOMPILE_ALL; AOT variant seeds ON once)
    static final String PREF_RES_IDX_FIX = "res_idx_fix"; // default ON (0.4.5): patch FullScreenDisplayMode to the render-mode index in a preserved config; off = kill-switch
    static final String PREF_CPU_CORES = "cpu_cores";         // auto | 6 | 4 | 8
    static final String PREF_TEST_PREV_CPU = "test_preset_prev_cpu";   // saved cpu_cores while the CPU4+VRAM1500 test preset is on
    static final String PREF_TEST_PREV_VRAM = "test_preset_prev_vram"; // saved vram_mb while the test preset is on
    static final String PREF_TEST_PRESET_ON = "test_preset_on";        // explicit toggle state: restore is owed while true, even if cpu/vram were changed by hand meanwhile
    static final String PREF_SHADER_THREADS = "shader_threads"; // 3 (6.0.4 default/preset) | 2 | 4
    static final String PREF_SHADER_WARMUP = "shader_warmup"; // profile-guided: preserve/inventory DXVK recorded shader combos, default on
    static final String PREF_ASPECT = "aspect_mode";          // full | 16_9 | 16_10 | 4_3
    static final String PREF_INTERLACED = "interlaced_mode";  // auto | on | off
    static final String PREF_GPU_PROF = "gpu_prof";
    static final String PREF_FRAME_QUEUE = "frame_queue";     // 1 | 2 | 3
    static final String PREF_TBDR_SAFE = "tbdr_safe";         // true | false
    static final String PREF_DXVK_VER = "dxvk_ver";           // 3.2.1 (6.0.4 default + Mali preset) | 2.6.9 (fallback) | 1.9.2 | 1.10.3-async | 2.7.1 (test) | 3.1.1 (test) | 1.7.3 (test) | 1.7.2 (test) | 1.5.5 (test) | 1.10 Mali (panDXVK test) | 3.2.0 (test) | 3.1.0 (test) | 2.7.0 (test) | 2.6.2 (test); absent pref = 3.2.1, stored choice always wins
    static final String PREF_DXVK_ASYNC = "dxvk_async";       // gpl_async | async | off
    static final String PREF_VRAM_MB = "vram_mb";             // auto | 1500 (test preset) | 1800 | 2048 | 3072 | 4096 | 6144; first-run default 1800 (validated Mali value), saved/manual value always respected
    static final String PREF_RUMBLE = "rumble_mode";          // 3=both | 1=gamepad | 2=phone | 0=off
    static final String PREF_MOUSE_SENS = "mouse_sens";       // float 0.5..2.0
    static final String PREF_THERMAL_ADAPTIVE = "thermal_adaptive"; // opt-in, default OFF (A2): lower live pacer cap at MODERATE/SEVERE thermal status; telemetry logged either way
    static final String PREF_TOPO_ADAPT = "topo_adapt"; // default ON since 1.0.0 (owner order; saved choice always wins): HP_TOPO_ADAPT worker spill onto big cores (2+6 only, nice hierarchy in native); read at game-process boot, applies next game start
    static final String PREF_TSO_FAST = "tso_fast"; // default ON since 10116 (owner order 2026-12-31, tested ON in 10115): SE64_JIT_TSO=4 (LDAPR/STLR via FEAT_LRCPC, hwcap-gated, auto-fallback to mode 3); off exports SE64_JIT_TSO=3, the proven default; read at game-process boot, applies next game start
    static final String PREF_WORKER_YIELD = "worker_yield"; // opt-in, default OFF (10111, weeks-plan item 2): HP_WORKER_YIELD=1 naps a tight worker poll loop 100 us instead of every 32nd sched_yield; off exports HP_WORKER_YIELD=0, the proven default; read at game-process boot, applies next game start
    // Owner order 2026-12-31 ("coloque um botão pra todas as novas otimizações"):
    // the seven opt-ins of the 10113/10114 wave get a launcher toggle in
    // Mais opções. Default ON since 10116 (owner order 2026-12-31: he
    // tested them ON in 10115 and said it clearly improved; the toggle
    // stays so each one can be turned OFF, which exports the same
    // explicit 0 as before). Exported by Re7Activity at game-process
    // boot (applies next game start); debug.re7recomp.env still wins
    // natively.
    static final String PREF_JIT_L1_SECPU = "jit_l1_secpu"; // HP_JIT_L1_SECPU=2 (SeCpu L1, 64B aligned) | off exports 0 (TLS L1)
    static final String PREF_JIT_L1_ONCE = "jit_l1_once"; // HP_JIT_L1_ONCE=1 (reuse ThreadL1 in the CALL lookup) | off exports 0
    static final String PREF_JIT_L1_EARLY = "jit_l1_early"; // HP_JIT_L1_EARLY=1 (A/B: load the ThreadL1 entry early in se_jit_call_nt_direct) | off exports 0
    static final String PREF_JIT_L1_PROBE = "jit_l1_probe"; // HP_JIT_L1_PROBE=1 (diagnostic only: classify the ThreadL1 misses in [sys] l1p=; miss path only) | off exports 0; default OFF
    static final String PREF_JIT_GPR32 = "jit_gpr32"; // HP_JIT_GPR32=1 (A/B: 32-bit ALU in native I32; recompiles the cache once) | off exports 0
    static final String PREF_JIT_PAUSE = "jit_pause"; // HP_JIT_PAUSE=nop (PAUSE without DMB ISH; AOT -p1- bundle or lazy) | off exports 0
    static final String PREF_JIT_FLAGS = "jit_flags"; // HP_JIT_FLAGS=live (extended dead-flag gating; AOT -f1-/-p1f1- or lazy) | off exports 0
    static final String PREF_JIT_TSO_RMW = "jit_tso_rmw"; // HP_JIT_TSO_RMW=merge (one alignment check per non-LOCK RMW; AOT -m1- or lazy) | off exports 0
    static final String PREF_YIELD_FUTEX = "yield_futex"; // HP_YIELD_FUTEX=1 (tight worker yield waits on a futex up to 200 us) | off exports 0
    static final String PREF_PRESENT_PROBE = "present_probe"; // HP_DXVK_PRESENT_PROBE=1 (DXVK 3.2.1 present timing every 150 presents; measurement only) | off exports 0
    static final String PREF_KRAID_OFF = "kraid_off"; // FRR_KRAID=0 (+ FRR_LOG=1) for FristOneRR v4.0.1: default OFF; on disables the Kraid pass in the :game process, applies next game start
    static final String PREF_SL_BATCH = "sl_batch"; // HP_SL_BATCH=1 (superlog producer batching; only matters with telemetry ON) | off exports 0; default OFF (A/B only)
    static final String PREF_XA_NO_YIELD = "xa_no_yield"; // HP_XA_SLICE_YIELD=0 (xaudio2 mixer: no sched_yield between slices; unlock/relock stays) | off exports 1 = current behaviour; default OFF (A/B only)
    static final String PREF_XA_MIXER_LOW = "xa_mixer_low"; // HP_XA_MIXER_NICE=-6 (xaudio2 mixer nice -16 -> -6, below game-main -12 and workers -8) | off exports 0; default OFF (A/B only)
    static final String PREF_CPUSET_FOLLOW = "cpuset_follow"; // HP_CPUSET_FOLLOW=1 (threads follow the system top-app cpuset; big roles stay on the SoC big cores) | off exports 0; default ON since 10118 (owner order "pode deixar ligado mais com a opção de desligar")
    static final String PREF_CPUSET_FOLLOW_LITTLE = "cpuset_follow_little"; // HP_CPUSET_FOLLOW_LITTLE=1 (follow ON only: guest workers stay little-only 0x3c even with adapt on, leaving the A76 to game-main/present-submit; closed cpuset 0xc0 unchanged) | off exports 0; default OFF (A/B only, the log decides)
    static final String PREF_CPUSET_FOLLOW_DXVK = "cpuset_follow_dxvk"; // HP_CPUSET_FOLLOW_DXVK=1 (follow ON only: DXVK plugin threads dxvk-submit/queue/cs get the worker class mask via sched_setaffinity(tid), always inside the cpuset; off nothing runs) | off exports 0; default OFF (A/B only, the log decides)
    static final String PREF_TOUCH_OPACITY = "touch_opacity"; // float 0.3..1.0
    static final String PREF_TOUCH_SCALE = "touch_scale";     // float 0.8..1.3
    static final String PREF_AUTO_BACKUP_FP = "auto_backup_fingerprint"; // fingerprint covered by newest auto backup
    static final String PREF_AUTO_BACKUP_AT = "auto_backup_at_ms";       // last auto-backup attempt (throttle); CANCELLED records nothing
    static final String PREF_AUTO_BACKUP_LAST = "auto_backup_last";      // "name|bytes" of newest auto backup (diagnostics)
    static final String PREF_MUSIC_VOLUME = "music_volume_pct"; // 100|75|50|25|0, dock button lowers it (tap cycles back to 100); default 100 = previous loudness
    static final String PREF_LOG_TAGS_FILTER = "log_tags_filter";        // sanitized saved-log tag filter (item 3, Tools)
    static final String PREF_LOG_TAGS_LAST = "log_tags_last";            // last tags typed when saving a log snapshot
    static final String PREF_UPDATE_LAST_CHECK_MS = "update_last_check_ms"; // in-app updater auto-check throttle (6h)
    // Cheats & Mods: every cheat defaults OFF; a stored choice is
    // respected and applies on the next game start (extras ->
    // HP_CHEAT_* env). Effect is NOT proven yet (no verified memory
    // profile; runtime logs writes=off) -- the tab says so plainly.
    static final String PREF_CHEAT_HEALTH = "cheat_health";
    static final String PREF_CHEAT_AMMO = "cheat_ammo";
    static final String PREF_CHEAT_NO_RELOAD = "cheat_no_reload";
    static final String PREF_CHEAT_ITEMS = "cheat_items";
    static final String PREF_CHEAT_HIGH_DAMAGE = "cheat_high_damage";
    // Read-only memory scanner for cheat-profile discovery
    // (hp_scan.c): default OFF, marks from the Quick Menu.
    static final String PREF_CHEAT_SCAN = "cheat_scan";

    private TextView status, helpView;
    private ProgressBar bar;
    private Button play, importBtn, packBtn, cancelBtn;
    private Button maliPresetBtn, presetBtn, resBtn, fpsBtn, touchBtn, drvBtn, importDrvBtn, removeDrvBtn, clearJitBtn, clearDxvkBtn, clearMesaBtn, copyLogBtn, exportLogBtn, logTagsBtn, diagZipBtn, importCacheBtn, downloadCacheBtn, summaryBtn, backupSavesBtn;
    private Button hudBtn, turboBtn, perfLogBtn, thermalBtn, topoAdaptBtn, tsoFastBtn, workerYieldBtn, jitCompatBtn, jitPrecompileBtn, jitPrecompileAllBtn, jitPrecompileWaitBtn, resIdxFixBtn, cpuBtn, testPresetBtn, shaderBtn, shaderWarmupBtn, aspectBtn, interlacedBtn, gpuProfBtn, frameQueueBtn, tbdrSafeBtn;
    private Button jitL1SecpuBtn, jitL1OnceBtn, jitL1EarlyBtn, jitL1ProbeBtn, jitPauseBtn, jitGpr32Btn, jitFlagsBtn, jitTsoRmwBtn, yieldFutexBtn, presentProbeBtn, kraidOffBtn, slBatchBtn, xaNoYieldBtn, xaMixerLowBtn, cpusetFollowBtn, cpusetFollowLittleBtn, cpusetFollowDxvkBtn;
    private long clearArmUntilMs; private int clearArmWhich; // 1=JIT 2=DXVK 3=Mesa; 2-tap confirm for cache clears
    private Button dxvkBtn, asyncBtn, vramBtn, rumbleBtn, languageBtn;
    private Button convertCutscenesBtn, cancelCutscenesBtn;
    // Cheats & Mods page (settings page 5, between Tools and Quick).
    private Button cheatHealthBtn, cheatAmmoBtn, cheatNoReloadBtn;
    private Button cheatItemsBtn, cheatHighDamageBtn, cheatScanBtn, cheatsOffAllBtn;
    private Button importModBtn, removeModsBtn;
    private TextView modsListText;
    // Static like cutsceneConverting below: the import worker
    // outlives this Activity, and recreation must not reset the
    // guard and let a second import/remove run concurrently.
    // ModManager.install/removeImported are synchronized as the
    // second line of defence; onResume re-renders the list.
    private static volatile boolean modImporting;
    // Cutscene conversion state is STATIC on purpose: the worker
    // thread outlives this Activity, which Android recreates on
    // rotation/theme/font/language change (no configChanges on
    // the Launcher). Instance fields would reset on recreation,
    // re-enabling Play/Converter mid-conversion, hiding Cancel
    // and letting a second batch delete the first one's .part.
    // The static engine keeps Cancel reachable from the new
    // instance; file/percent let it re-show progress; the weak
    // owner is whichever instance is currently alive, so
    // progress/finish callbacks land on the visible UI instead
    // of a destroyed one. CutsceneConverter's atomic guard is
    // the second line of defence for single-flight.
    private static volatile boolean cutsceneConverting;
    private static volatile CutsceneNative cutsceneEngine;
    private static volatile String cutsceneCurrentFile;
    private static volatile int cutsceneCurrentPercent;
    private static volatile java.lang.ref.WeakReference<Launcher>
            cutsceneUiOwner;
    // Isolated save profiles (SaveProfiles): state snapshot for the UI,
    // the Tools-page selection, and the busy/error gates that keep PLAY
    // and backups out of the live save folder while a switch runs.
    private SaveProfiles.State saveProfileState;
    private String selectedSaveProfileId;
    private String saveProfileError;
    private volatile boolean saveProfileBusy;
    // First async ensure() finished (success, degraded or blocking):
    // PLAY stays gated until then, because a journal left by a
    // crashed switch is only known once ensure() has looked.
    private boolean saveProfileReady;
    // Journal recovery failed: live-save owner uncertain, PLAY
    // blocked. Without a journal, an ensure()/adoption/migration
    // failure only degrades (state null, profiles disabled, PLAY
    // allowed on the untouched live saves).
    private boolean saveProfileBlocking;
    private boolean saveProfileEnsurePending;
    private boolean startupDeferredForSaveProfiles;
    private String pendingAutoBackupReason;
    private boolean pendingAutoBackupBypass;
    private volatile boolean manualBackupRunning;
    private Button heroSaveProfileBtn;
    private TextView saveProfileActiveText, saveProfileNoteText;
    private LinearLayout saveProfileListLayout;
    private Button saveProfileChangeBtn, saveProfileNewBtn;
    private Button saveProfileRenameBtn, saveProfileDeleteBtn;
    private Button heroProfileBtn, heroCacheBtn, heroMusicBtn, heroSettingsBtn, heroExportBtn;
    private Button heroFilesBtn; // 1 - files (folder), slim AAA home
    private Button[] navBtns; // 01 home .. 08 quick menu (settings sidebar)
    private final java.util.Map<Button, View> settingRowContainers =
            new java.util.HashMap<>();
    // In-app updater (AppUpdater): pill beside the repo pill,
    // silent throttled auto-check, download/install only on tap.
    // PLAY is never blocked by a check/download (PLAY cancels a
    // download, defers a verified install until the return
    // onResume; only the brief committed/prompt-pending window
    // waits, so nothing installs under the running game).
    // While updateBusy, the import/cache/picker entries that
    // share status/bar/cancelBtn are blocked (inverse guard);
    // finishUpdateUi re-enables them.
    private Button updateBtn;
    private AppUpdater appUpdater;
    private AppUpdater.UpdateInfo pendingUpdate;
    private volatile boolean updateBusy;
    private volatile boolean updateDownloading;
    // Download+verify+install phase (bar shown), vs check-only.
    private volatile boolean updateInstallPhase;
    private boolean pendingInstallAfterPermission;
    // Update status/dialog that arrived while the launcher was
    // not resumed (game/background/prompt): shown on the next
    // foreground onResume instead of being lost under refresh()
    // or shown over a paused Activity.
    private CharSequence pendingUpdateStatus;
    private static final int UPDATE_DIALOG_NONE = 0;
    private static final int UPDATE_DIALOG_PERMISSION = 1;
    private static final int UPDATE_DIALOG_SIGNATURE = 2;
    private int pendingUpdateDialog = UPDATE_DIALOG_NONE;
    private Button launchNowBtn, launchWaitBtn; // hero launch-mode segmented control (near PLAY)
    private TextView heroGpuPill, heroDriverPill, heroCachePill;
    private TextView heroConfigSummary;
    private View advancedPanel;
    private HeroBackgroundView heroBackground;
    private LauncherVideoBackgroundView videoBackground;
    private LauncherAmbientAudio ambientAudio;
    private boolean launcherResumed;
    // Game launch in flight: backdrop video/audio stay off from
    // the Play tap until the return onResume. gameLaunchPaused
    // distinguishes the brief onResume that still fires when the
    // game is launched from onCreate (autostart) from the real
    // return from the game.
    private boolean launchingGame;
    private boolean gameLaunchPaused;
    // Immersive sticky launcher (owner report 2026-12-31: the system
    // status bar was drawn over the "Sistema" tab and the gesture area
    // swallowed the bottom row). targetSdk 35 forces edge-to-edge, so
    // the window draws behind the bars and the shell receives the
    // system-bar + cutout insets as padding (background stays behind).
    private View insetShell;
    private int insetL, insetT, insetR, insetB;
    // Cache sizes measured on one background thread; the UI only reads
    // the last snapshot (no dirSize on the main thread).
    private volatile CacheSizes cacheSizes;
    private boolean cacheSizesBusy;
    private boolean cacheSizesDirty;
    private final List<Runnable> cacheSizeWaiters = new ArrayList<>();
    // Save-profile rows are rebuilt only when their content changes.
    private String saveProfileListSig;
    // Cutscene scan runs off the UI thread (onResume used to stat the
    // user folder synchronously).
    private boolean cutsceneScanBusy;
    private boolean cutsceneScanAgain;
    // Mirrors setBusy's argument so async completions never re-enable
    // a button that an import/update is holding disabled.
    private boolean uiBusy;
    // One cache-clear thread at a time (JIT/DXVK/Mesa); setBusy(true)
    // keeps PLAY and the clear buttons disabled while it deletes.
    // Process-wide (static) so a 180-degree rotation, which recreates
    // the Activity, cannot re-enable PLAY under the running delete;
    // the finishing UI work lands on the live instance via the owner.
    private static volatile boolean cacheClearRunning;
    private static volatile java.lang.ref.WeakReference<Launcher>
            cacheClearUiOwner;
    // Auto backup while the :game process is still alive: wait and retry.
    private boolean autoBackupRetryScheduled;
    private int autoBackupRetries;
    private String autoBackupRetryReason;
    private boolean autoBackupRetryBypass;
    private final Runnable autoBackupRetry = new Runnable() {
        @Override public void run() {
            autoBackupRetryScheduled = false;
            if (isFinishing() || isDestroyed()) return;
            maybeAutoBackup(autoBackupRetryReason, autoBackupRetryBypass);
        }
    };
    private static final int AUTO_BACKUP_MAX_RETRIES = 10;
    private static final long AUTO_BACKUP_RETRY_MS = 6000L;
    private static final long AUTO_BACKUP_RETURN_DELAY_MS = 5000L;
    private Button[] settingsTabBtns;
    private View[] settingsPages;
    private TextView settingsHeaderTitle, settingsHeaderSub;
    private TextView settingsPresetPill, settingsProfileName, settingsProfileSummary;
    private TextView settingsSummaryBody; // live active-config summary card body
    private boolean settingsSummaryExpanded; // summary card: compact (2 lines) until tapped
    private volatile boolean logExportRunning;
    private final List<Button> settingRowBtns = new ArrayList<>();
    private int selectedSettingsTab = 1; // K default tab: Graficos
    // ---- J/K/L shell state (criar-modelos-jkl-fita.js) ----
    private static final int SCREEN_HOME = 0, SCREEN_SETTINGS = 1,
            SCREEN_MODS = 2, SCREEN_SAVES = 3, SCREEN_UPDATES = 4,
            SCREEN_IMPORT = 5;
    private int currentScreen = SCREEN_HOME;
    private View[] jklScreens;
    private Button[] jklImportTabBtns;
    private TextView jklHeroEyebrow, jklHeroSub, jklDataSub,
            jklDriverSub, jklRailFoot, jklImportNote;
    private Button jklContinueBtn, jklBackupBtn, repoBtn;
    private final java.util.Map<Button, TextView> jklRowLabels =
            new java.util.HashMap<>();
    private final java.util.Map<Button, View> jklRowMarkers =
            new java.util.HashMap<>();
    // K row second line (value, muted) and the text column it lives
    // in, so a row added without a caption can still get the value.
    private final java.util.Map<Button, TextView> jklRowCaptions =
            new java.util.HashMap<>();
    private final java.util.Map<Button, LinearLayout> jklRowTexts =
            new java.util.HashMap<>();
    // "Jogo importado · 15 GB": measured once off the UI thread.
    private String jklGameSizeLabel;
    private boolean jklGameSizeBusy;
    private OnBackInvokedCallback backCallback;
    static final String PREF_HERO_PROFILE = "hero_profile"; // mali_low | mali_g99 (mid, proven) | mali_high | custom
    private android.os.ParcelFileDescriptor packFd;
    private GameImporter importer;
    private volatile boolean cacheImporting;
    private volatile boolean cacheImportCancel;
    private volatile boolean cacheImportEmbedded;
    private volatile HttpURLConnection cacheDownloadConnection;
    private boolean pendingAutostart;
    private volatile boolean autoBackupRunning;
    private volatile boolean diagZipRunning;
    /** PLAY cancel token of the in-flight background auto backup;
     *  null when none runs. The pre-import backup never gets one. */
    private volatile AutoBackup.Cancellation autoBackupCancellation;
    private final Runnable autoBackupTick = new Runnable() {
        @Override public void run() {
            maybeAutoBackup("periodic", false);
            ui.postDelayed(this, AUTO_BACKUP_PERIOD_MS);
        }
    };
    /** Return-from-game backup is deferred a few seconds so the
     *  launcher settles first (insets, hero, list) instead of
     *  competing with the backup's first I/O. */
    private int returnBackupPolls;
    private final Runnable delayedReturnBackup = new Runnable() {
        @Override public void run() {
            if (isFinishing() || isDestroyed()) return;
            if (launchingGame) return;
            // The :game process can outlive Re7Activity for a while
            // (native teardown, cache sync, save close). Reading the
            // saves while it is still writing could copy a half save
            // and adds FUSE contention to the game's shutdown, so the
            // backup only starts once its pid is really gone.
            if (gameStillExiting()) {
                if (returnBackupPolls < AUTO_BACKUP_MAX_POLLS) {
                    returnBackupPolls++;
                    ui.postDelayed(this, AUTO_BACKUP_POLL_MS);
                } else {
                    maybeAutoBackup("return", true);
                }
                return;
            }
            maybeAutoBackup("return", true);
        }
    };
    private static final int AUTO_BACKUP_MAX_POLLS = 55;
    private static final long AUTO_BACKUP_POLL_MS = 1000L;
    private static final long AUTO_BACKUP_PERIOD_MS = 30L * 60L * 1000L;
    private static final long AUTO_BACKUP_MIN_INTERVAL_MS = 10L * 60L * 1000L;
    private final Handler ui = new Handler(Looper.getMainLooper());

    /** All mounted app-specific game directories (internal + removable SD cards). */
    static List<File> allImportDirs(Activity a) {
        List<File> out = new ArrayList<>();
        File[] ext = a.getExternalFilesDirs(null);
        if (ext != null) {
            for (File f : ext) {
                if (f != null && Environment.MEDIA_MOUNTED.equals(Environment.getExternalStorageState(f))) {
                    out.add(new File(f, "game"));
                }
            }
        }
        if (out.isEmpty()) {
            File def = a.getExternalFilesDir(null);
            if (def != null) out.add(new File(def, "game"));
        }
        return out;
    }

    /** All mounted OBB directories (internal + removable SD cards). */
    static List<File> allObbDirs(Activity a) {
        List<File> out = new ArrayList<>();
        File[] obbs = a.getObbDirs();
        if (obbs != null) {
            for (File f : obbs) {
                if (f != null && Environment.MEDIA_MOUNTED.equals(Environment.getExternalStorageState(f))) {
                    out.add(f);
                }
            }
        }
        return out;
    }

    /** Preferred import destination: mounted volume with the most free space (prefers SD card for 23.5 GB PAK). */
    static File bestImportDir(Activity a) {
        List<File> dirs = allImportDirs(a);
        File best = dirs.get(0);
        long bestFree = GameImporter.freeBytes(best);
        for (int i = 1; i < dirs.size(); i++) {
            File cand = dirs.get(i);
            long free = GameImporter.freeBytes(cand);
            if (free > bestFree) { best = cand; bestFree = free; }
        }
        return best;
    }

    static boolean isSdCard(Activity a, File dir) {
        File[] ext = a.getExternalFilesDirs(null);
        if (ext != null && ext.length > 1) {
            String p = dir.getAbsolutePath();
            for (int i = 1; i < ext.length; i++) {
                if (ext[i] != null && p.startsWith(ext[i].getAbsolutePath())) return true;
            }
        }
        return false;
    }

    /** Locates installed game data across internal storage, removable SD card, and OBB dirs. */
    static File gameDir(Activity a) {
        for (File d : allImportDirs(a)) {
            if (GameImporter.installed(d)) return d;
        }
        for (File o : allObbDirs(a)) {
            if (GameImporter.installed(o)) return o;
        }
        File[] media = a.getExternalMediaDirs();
        if (media != null) {
            for (File m : media) {
                if (m != null) {
                    File mg = new File(m, "game");
                    if (GameImporter.installed(mg)) return mg;
                }
            }
        }
        return bestImportDir(a);
    }

    /** Accessible save directory in Android/media/<pkg>/saves with .nomedia (falls back to userDir/steam_saves). */
    @SuppressWarnings("deprecation")
    static File saveDir(Activity a) {
        File[] media = a.getExternalMediaDirs();
        if (media != null && media.length > 0 && media[0] != null
                && Environment.MEDIA_MOUNTED.equals(Environment.getExternalStorageState(media[0]))) {
            File s = new File(media[0], "saves");
            s.mkdirs();
            try { new File(media[0], ".nomedia").createNewFile(); } catch (Exception ignored) { }
            return s;
        }
        File fallback = new File(userDir(a), "steam_saves");
        fallback.mkdirs();
        return fallback;
    }

    /** Accessible automatic-backup folder in Android/media/<pkg>/backups
     *  (sibling of saves/, visible over USB; falls back to userDir/backups).
     *  AutoBackup writes re7-auto-backup-*.zip there; restore is manual. */
    @SuppressWarnings("deprecation")
    static File backupDir(Activity a) {
        File[] media = a.getExternalMediaDirs();
        if (media != null && media.length > 0 && media[0] != null
                && Environment.MEDIA_MOUNTED.equals(Environment.getExternalStorageState(media[0]))) {
            File b = new File(media[0], "backups");
            b.mkdirs();
            try { new File(media[0], ".nomedia").createNewFile(); } catch (Exception ignored) { }
            return b;
        }
        File fallback = new File(userDir(a), "backups");
        fallback.mkdirs();
        return fallback;
    }

    /** Isolated save-profile folders: sibling of the live saves dir
     *  (Android/media/<pkg>/save_profiles/<id> normally, user/save_profiles
     *  on the fallback), so profiles stay visible over USB next to the
     *  saves they isolate. The live saves dir itself never moves. */
    static File saveProfilesDir(Activity a) {
        File parent = saveDir(a).getParentFile();
        return parent != null ? new File(parent, "save_profiles")
                : new File(userDir(a), "save_profiles");
    }

    /** Accessible diagnostic-package folder in Android/media/<pkg>/diagnostics
     *  (sibling of saves/ and backups/, visible over USB so the .zip can be
     *  sent as-is; falls back to userDir/diagnostics). */
    @SuppressWarnings("deprecation")
    static File diagnosticsDir(Activity a) {
        File[] media = a.getExternalMediaDirs();
        if (media != null && media.length > 0 && media[0] != null
                && Environment.MEDIA_MOUNTED.equals(Environment.getExternalStorageState(media[0]))) {
            File d = new File(media[0], "diagnostics");
            d.mkdirs();
            try { new File(media[0], ".nomedia").createNewFile(); } catch (Exception ignored) { }
            return d;
        }
        File fallback = new File(userDir(a), "diagnostics");
        fallback.mkdirs();
        return fallback;
    }

    static File userDir(Activity a) { return new File(a.getExternalFilesDir(null), "user"); }
    static File jitCacheDir(Activity a) { return new File(userDir(a), "jit_cache"); }

    private int dp(int v) { return (int) TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_DIP, v, getResources().getDisplayMetrics()); }

    private static long dirSize(File f) {
        if (f == null || !f.exists()) return 0L;
        if (f.isFile()) return f.length();
        File[] list = f.listFiles();
        if (list == null) return 0L;
        long s = 0L;
        for (File c : list) s += dirSize(c);
        return s;
    }

    /** Last measured cache sizes. {@code valid=false} means no
     *  measurement finished yet on this Activity: callers that must
     *  decide something (overwrite prompts, pre-import guard) fall
     *  back to a direct dirSize on their own background thread; the
     *  UI only ever renders a valid snapshot (or "..." while the
     *  first measurement runs). */
    private static final class CacheSizes {
        boolean valid;
        long jit, dxvk, mesa, opt;
    }

    /** Snapshot for display; null until the first measurement lands. */
    private CacheSizes cacheSizesNow() {
        return cacheSizes != null && cacheSizes.valid ? cacheSizes : null;
    }

    /** Drops the snapshot so the next render shows "medindo..." until
     *  the fresh measurement lands (used after deleting caches). */
    private void invalidateCacheSizes() {
        cacheSizes = null;
    }

    /** Runs {@code cb} with the cache snapshot, measuring first (off
     *  the UI thread) when there is none yet. UI dialogs use this
     *  instead of calling optimizedCacheBytes directly. */
    private void withCacheSizes(final java.util.function.Consumer<CacheSizes> cb) {
        CacheSizes s = cacheSizesNow();
        if (s != null) { cb.accept(s); return; }
        refreshCacheSizes(() -> {
            CacheSizes t = cacheSizesNow();
            if (t == null) return; // measurement failed; leave the dialog closed
            cb.accept(t);
        });
    }

    /** Measures jit/dxvk/mesa/opt cache sizes off the main thread, one
     *  worker at a time. {@code then} (optional) runs on the UI thread
     *  after the snapshot is published. */
    private void refreshCacheSizes(final Runnable then) {
        if (then != null) cacheSizeWaiters.add(then);
        if (cacheSizesBusy) { cacheSizesDirty = true; return; }
        cacheSizesBusy = true;
        final File u = userDir(this);
        final File jit = jitCacheDir(this);
        final File[] dxvk = new File[] {
                new File(u, "dxvk_cache"), new File(u, "dxvk269_cache"),
                new File(u, "dxvk1103_cache"), new File(u, "dxvk321_cache"),
                new File(u, "dxvk271_cache"), new File(u, "dxvk311_cache"),
                new File(u, "dxvk173_cache"), new File(u, "dxvk172_cache"),
                new File(u, "dxvk155_cache"), new File(u, "dxvkpan_cache"),
                new File(u, "dxvk320_cache"), new File(u, "dxvk310_cache"),
                new File(u, "dxvk270_cache"), new File(u, "dxvk262_cache"),
                new File(u, "app_process64.dxvk-cache"),
                new File(u, "vk_pipeline.cache"),
                new File(u, "vk_pipeline.cache.tmp") };
        final File[] mesa = new File[] {
                new File(u, "mesa_cache"),
                new File(getCacheDir(), "mesa_cache"),
                new File(getCacheDir(), "mesa_cache_frist370"),
                new File(getCacheDir(), "adrenotools") };
        final File optDxvk = new File(u, "dxvk269_cache");
        Thread t = new Thread(() -> {
            CacheSizes s = new CacheSizes();
            try {
                s.jit = dirSize(jit);
                long d = 0L;
                for (File f : dxvk) d += dirSize(f);
                s.dxvk = d;
                long m = 0L;
                for (File f : mesa) m += dirSize(f);
                s.mesa = m;
                s.opt = s.jit + dirSize(optDxvk);
                s.valid = true;
            } catch (Throwable ignored) { }
            ui.post(() -> {
                cacheSizesBusy = false;
                if (isFinishing() || isDestroyed()) return;
                if (s.valid) cacheSizes = s;
                List<Runnable> waiters = new ArrayList<>(cacheSizeWaiters);
                cacheSizeWaiters.clear();
                renderCacheSizes();
                for (Runnable r : waiters) {
                    try { r.run(); } catch (Throwable ignored) { }
                }
                if (cacheSizesDirty) {
                    cacheSizesDirty = false;
                    refreshCacheSizes(null);
                }
            });
        }, "cache-sizes");
        t.setDaemon(true);
        t.start();
    }

    /** UI half of the cache snapshot: labels only, no I/O. */
    private void renderCacheSizes() {
        CacheSizes s = cacheSizesNow();
        String pending = getString(R.string.status_cache_measuring);
        String jitTxt = s == null ? pending : cacheSizeLabel(s.jit);
        String dxvkTxt = s == null ? pending : cacheSizeLabel(s.dxvk);
        String mesaTxt = s == null ? pending : cacheSizeLabel(s.mesa);
        if (clearJitBtn != null) {
            clearJitBtn.setText(getString(R.string.btn_clear_jit_cache, jitTxt));
            clearJitBtn.setEnabled(s != null && s.jit > 0L && !uiBusy);
        }
        if (clearDxvkBtn != null) {
            clearDxvkBtn.setText(getString(R.string.btn_clear_dxvk_cache, dxvkTxt));
            clearDxvkBtn.setEnabled(s != null && s.dxvk > 0L && !uiBusy);
        }
        if (clearMesaBtn != null) {
            clearMesaBtn.setText(getString(R.string.btn_clear_mesa_cache, mesaTxt));
            clearMesaBtn.setEnabled(s != null && s.mesa > 0L && !uiBusy);
        }
        if (heroCachePill != null) {
            heroCachePill.setText(getString(R.string.hero_cache_pill,
                    s == null ? pending : cacheSizeLabel(s.opt)));
        }
        if (jklHeroEyebrow != null && s != null) {
            jklHeroEyebrow.setText(getString(
                    s.opt > 0 ? R.string.jkl_hero_eyebrow_cache
                            : R.string.jkl_hero_eyebrow_tape,
                    BuildConfig.VERSION_NAME));
        }
        restyleSettingRows();
    }

    /** Immersive sticky mode: system bars hidden, revealed only by a
     *  swipe from the edge. Works on API 30+ via WindowInsetsController
     *  and on API 29 via the legacy flags. */
    @SuppressWarnings("deprecation")
    private void applyImmersive() {
        Window w = getWindow();
        if (w == null) return;
        try {
            if (Build.VERSION.SDK_INT >= 30) {
                w.setDecorFitsSystemWindows(false);
                WindowInsetsController c = w.getInsetsController();
                if (c != null) {
                    c.setSystemBarsBehavior(WindowInsetsController
                            .BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
                    c.hide(WindowInsets.Type.systemBars());
                }
            } else {
                View decor = w.getDecorView();
                decor.setSystemUiVisibility(
                        View.SYSTEM_UI_FLAG_LAYOUT_STABLE
                                | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION
                                | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN
                                | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                                | View.SYSTEM_UI_FLAG_FULLSCREEN
                                | View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY);
            }
        } catch (Throwable ignored) { }
    }

    /** Applies system-bar + cutout insets as padding on the shell so
     *  no control sits under a bar or the gesture area; the root
     *  background keeps drawing behind them. */
    private void applyShellInsets(WindowInsets insets) {
        if (insetShell == null) return;
        int l, t, r, b;
        if (Build.VERSION.SDK_INT >= 30) {
            android.graphics.Insets bars = insets.getInsets(
                    WindowInsets.Type.systemBars()
                            | WindowInsets.Type.displayCutout());
            l = bars.left; t = bars.top; r = bars.right; b = bars.bottom;
        } else {
            l = insets.getSystemWindowInsetLeft();
            t = insets.getSystemWindowInsetTop();
            r = insets.getSystemWindowInsetRight();
            b = insets.getSystemWindowInsetBottom();
        }
        if (l == insetL && t == insetT && r == insetR && b == insetB) return;
        insetL = l; insetT = t; insetR = r; insetB = b;
        insetShell.setPadding(l, t, r, b);
    }

    @Override public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        if (hasFocus) applyImmersive();
    }

    private static void deleteRecursive(File f) {
        if (f == null || !f.exists()) return;
        File[] list = f.listFiles();
        if (list != null) for (File c : list) deleteRecursive(c);
        f.delete();
    }

    /* Adreno detection for Auto labels only: the kgsl gpu_model node
     * exists on Qualcomm GPUs (same file appendDiagnosticHeader
     * reads); absent/empty = Mali or unknown, labels keep the old
     * Mali wording. Returns the Adreno generation digit (6/7/8...),
     * 1 for a present-but-unparseable model, 0 when not detected.
     * Cached: the GPU does not change while the process lives, and
     * driverLabel/updateHero run on every settings refresh. Mirrors
     * adrenoGeneration() in android/native/vk_gpu_classify.h. */
    private static int cachedAdrenoGen = -1;

    private int adrenoGeneration() {
        if (cachedAdrenoGen >= 0) return cachedAdrenoGen;
        int gen = 0;
        String model = readSmallFile(new File("/sys/class/kgsl/kgsl-3d0/gpu_model"));
        if (!model.isEmpty()) {
            gen = 1;
            String lower = model.toLowerCase(Locale.US);
            int pos = lower.indexOf("adreno");
            if (pos >= 0) {
                pos += "adreno".length();
                while (pos < lower.length() && !Character.isDigit(lower.charAt(pos))) pos++;
                if (pos + 1 < lower.length() && Character.isDigit(lower.charAt(pos + 1)))
                    gen = lower.charAt(pos) - '0';
            }
        }
        cachedAdrenoGen = gen;
        return gen;
    }

    private String driverLabel(SharedPreferences p) {
        String mode = p.getString(VulkanDriverManager.PREF_DRIVER_MODE, "auto");
        if (VulkanDriverManager.MODE_TURNIP_GEN8.equals(mode))
            return getString(R.string.drv_turnip_gen8);
        if (VulkanDriverManager.MODE_TURNIP27.equals(mode))
            return getString(R.string.drv_turnip27);
        if ("turnip".equals(mode)) return getString(R.string.drv_turnip);
        if (VulkanDriverManager.MODE_QUALCOMM_886.equals(mode))
            return getString(R.string.drv_qualcomm886,
                    VulkanDriverManager.findImportedQualcomm(this, mode) != null
                            ? getString(R.string.drv_imported_suffix)
                            : getString(R.string.drv_import_needed_suffix));
        if (VulkanDriverManager.MODE_QUALCOMM_891.equals(mode))
            return getString(R.string.drv_qualcomm891,
                    VulkanDriverManager.findImportedQualcomm(this, mode) != null
                            ? getString(R.string.drv_imported_suffix)
                            : getString(R.string.drv_import_needed_suffix));
        if ("system".equals(mode)) return getString(R.string.drv_system);
        if (VulkanDriverManager.MODE_BUNDLED_FRIST.equals(mode))
            return getString(R.string.drv_frist401);
        if (VulkanDriverManager.MODE_BUNDLED_FRIST370.equals(mode))
            return getString(R.string.drv_frist370);
        if (VulkanDriverManager.MODE_BUNDLED_RC17.equals(mode))
            return getString(R.string.drv_rc17);
        if (VulkanDriverManager.MODE_PANVK_JIM.equals(mode))
            return getString(R.string.drv_panvk_jim);
        if (VulkanDriverManager.MODE_MALISX2_VALKYRIE.equals(mode))
            return getString(R.string.drv_malisx2_valkyrie);
        VulkanDriverManager.CustomDriver cd = VulkanDriverManager.findSelected(this, p);
        if (cd != null) return getString(R.string.drv_custom, cd.name);
        if ("auto".equals(mode)) {
            // On Adreno the native Auto choice ignores imported
            // drivers and uses the Turnip/Gen8 chain; drv_auto_bundled
            // already says exactly that. drv_auto_custom (Mali/PanVK
            // wording) is only true on Mali/unknown.
            if (adrenoGeneration() != 0) return getString(R.string.drv_auto_bundled);
            VulkanDriverManager.CustomDriver pan = VulkanDriverManager.findPanVk(this);
            if (pan != null) return getString(R.string.drv_auto_custom, pan.name);
            java.util.List<VulkanDriverManager.CustomDriver> imported =
                    VulkanDriverManager.list(this);
            if (!imported.isEmpty()) {
                return getString(R.string.drv_auto_custom, imported.get(0).name);
            }
            // No imported driver: bundled PanVK FristOneRR v4.0.1 is
            // the Mali Auto default since 6.0.4, faux123 rc17 the
            // automatic fallback (native picks Turnip/System on Adreno).
            return getString(R.string.drv_auto_bundled);
        }
        return getString(R.string.drv_auto);
    }

    private boolean isLowRamDevice() {
        android.app.ActivityManager am = (android.app.ActivityManager) getSystemService(ACTIVITY_SERVICE);
        if (am == null) return false;
        android.app.ActivityManager.MemoryInfo mi = new android.app.ActivityManager.MemoryInfo();
        am.getMemoryInfo(mi);
        return mi.totalMem > 0L && mi.totalMem <= (9L << 30);
    }

    private String defaultPreset() { return "balanced"; }
    private int defaultFps() { return isLowRamDevice() ? 30 : 60; }
    private String defaultRes() {
        if (!isLowRamDevice()) return "720";
        android.util.DisplayMetrics dm = new android.util.DisplayMetrics();
        getWindowManager().getDefaultDisplay().getRealMetrics(dm);
        int maxDim = Math.max(dm.widthPixels, dm.heightPixels);
        if (maxDim >= 2400) return "1080";
        if (maxDim >= 1600) return "900";
        return "720";
    }

    private void updateSettingButtons() {
        SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);

        String preset = p.getString(PREF_PRESET, defaultPreset());
        int pStr = R.string.preset_low;
        if ("balanced".equals(preset)) pStr = R.string.preset_balanced;
        else if ("high".equals(preset)) pStr = R.string.preset_high;
        presetBtn.setText(getString(R.string.setting_preset, getString(pStr)));

        String res = p.getString(PREF_RES, defaultRes());
        int resStr = R.string.res_720p;
        if ("360".equals(res)) resStr = R.string.res_360p;
        else if ("540".equals(res)) resStr = R.string.res_540p;
        else if ("900".equals(res)) resStr = R.string.res_900p;
        else if ("1080".equals(res)) resStr = R.string.res_1080p;
        else if ("native".equals(res)) resStr = R.string.res_native;
        resBtn.setText(getString(R.string.setting_res, getString(resStr)));

        int fps = FpsCap.normalize(p.getInt(PREF_FPS, defaultFps()));
        int fpsStr = (fps == 0) ? R.string.fps_free : (fps == 30) ? R.string.fps_30
                : (fps == 40) ? R.string.fps_40
                : (fps == 48) ? R.string.fps_48 : R.string.fps_60;
        fpsBtn.setText(getString(R.string.setting_fps, getString(fpsStr)));

        String touch = p.getString(PREF_TOUCH, "auto");
        int tStr = R.string.touch_auto;
        if ("on".equals(touch)) tStr = R.string.touch_on;
        else if ("off".equals(touch)) tStr = R.string.touch_off;
        touchBtn.setText(getString(R.string.setting_touch, getString(tStr)));

        drvBtn.setText(getString(R.string.setting_driver, driverLabel(p)));
        VulkanDriverManager.CustomDriver selCustom = VulkanDriverManager.findSelected(this, p);
        removeDrvBtn.setVisibility(selCustom != null ? View.VISIBLE : View.GONE);

        boolean hud = p.getBoolean(PREF_FPS_HUD, false);
        hudBtn.setText(getString(R.string.setting_fps_hud, getString(hud ? R.string.opt_on : R.string.opt_off)));
        boolean turbo = p.getBoolean(PREF_ADRENO_TURBO, false);
        turboBtn.setText(getString(R.string.setting_turbo, getString(turbo ? R.string.opt_on : R.string.opt_off)));
        boolean perf = p.getBoolean(PREF_PERF_LOG, false);
        perfLogBtn.setText(getString(R.string.setting_perf_log, getString(perf ? R.string.opt_on : R.string.opt_off)));
        boolean jitCompat = p.getBoolean(PREF_JIT_COMPAT, false);
        jitCompatBtn.setText(getString(R.string.setting_jit_compat, getString(jitCompat ? R.string.opt_on : R.string.opt_off)));
        boolean jitPrecompile = p.getBoolean(PREF_JIT_PRECOMPILE, true);
        if (jitPrecompileBtn != null) jitPrecompileBtn.setText(getString(R.string.setting_jit_precompile, getString(jitPrecompile ? R.string.opt_on : R.string.opt_off)));
        boolean jitPrecompileAll = p.getBoolean(PREF_JIT_PRECOMPILE_ALL, false);
        if (jitPrecompileAllBtn != null) jitPrecompileAllBtn.setText(getString(R.string.setting_jit_precompile_all, getString(jitPrecompileAll ? R.string.opt_on : R.string.opt_off)));
        boolean jitPrecompileWait = p.getBoolean(PREF_JIT_PRECOMPILE_WAIT, false);
        if (jitPrecompileWaitBtn != null) jitPrecompileWaitBtn.setText(getString(R.string.setting_jit_precompile_wait, getString(jitPrecompileWait ? R.string.opt_on : R.string.opt_off)));
        boolean resIdxFix = p.getBoolean(PREF_RES_IDX_FIX, true);
        if (resIdxFixBtn != null) resIdxFixBtn.setText(getString(R.string.setting_res_idx_fix, getString(resIdxFix ? R.string.opt_on : R.string.opt_off)));

        String cpus = p.getString(PREF_CPU_CORES, "auto");
        cpuBtn.setText(getString(R.string.setting_cpu_cores, "auto".equals(cpus) ? "Auto" : cpus));
        if (testPresetBtn != null) {
            boolean testOn = p.getBoolean(PREF_TEST_PRESET_ON, false);
            testPresetBtn.setText(getString(R.string.setting_test_preset,
                    getString(testOn ? R.string.opt_on : R.string.opt_off)));
        }
        String sh = p.getString(PREF_SHADER_THREADS, "3");
        shaderBtn.setText(getString(R.string.setting_shader_threads, sh));
        if (shaderWarmupBtn != null) {
            boolean warm = p.getBoolean(PREF_SHADER_WARMUP, true);
            shaderWarmupBtn.setText(getString(R.string.setting_shader_warmup,
                    getString(warm ? R.string.opt_on : R.string.opt_off)));
        }
        String asp = p.getString(PREF_ASPECT, "full");
        int aspStr = R.string.aspect_full;
        if ("16_9".equals(asp)) aspStr = R.string.aspect_16_9;
        else if ("16_10".equals(asp)) aspStr = R.string.aspect_16_10;
        else if ("4_3".equals(asp)) aspStr = R.string.aspect_4_3;
        aspectBtn.setText(getString(R.string.setting_aspect, getString(aspStr)));

        String il = p.getString(PREF_INTERLACED, "auto");
        int ilStr = R.string.opt_auto;
        if ("on".equals(il)) ilStr = R.string.opt_on;
        else if ("off".equals(il)) ilStr = R.string.opt_off;
        interlacedBtn.setText(getString(R.string.setting_interlaced, getString(ilStr)));

        boolean gprof = p.getBoolean(PREF_GPU_PROF, false);
        gpuProfBtn.setText(getString(R.string.setting_gpu_prof, getString(gprof ? R.string.opt_on : R.string.opt_off)));

        int fq = p.getInt(PREF_FRAME_QUEUE, 1);
        int fqStr = (fq == 2) ? R.string.fq_2 : (fq == 3) ? R.string.fq_3 : R.string.fq_1;
        frameQueueBtn.setText(getString(R.string.setting_frame_queue, getString(fqStr)));

        boolean tbdrSafe = p.getBoolean(PREF_TBDR_SAFE, true);
        tbdrSafeBtn.setText(getString(R.string.setting_tbdr_safe, getString(tbdrSafe ? R.string.opt_on : R.string.opt_off)));
        boolean thermalAdaptive = p.getBoolean(PREF_THERMAL_ADAPTIVE, false);
        if (thermalBtn != null) thermalBtn.setText(getString(R.string.setting_thermal_adaptive, getString(thermalAdaptive ? R.string.opt_on : R.string.opt_off)));
        boolean topoAdapt = p.getBoolean(PREF_TOPO_ADAPT, true);
        if (topoAdaptBtn != null) topoAdaptBtn.setText(getString(R.string.setting_topo_adapt, getString(topoAdapt ? R.string.opt_on : R.string.opt_off)));
        boolean tsoFast = p.getBoolean(PREF_TSO_FAST, true);
        if (tsoFastBtn != null) tsoFastBtn.setText(getString(R.string.setting_tso_fast, getString(tsoFast ? R.string.opt_on : R.string.opt_off)));
        boolean workerYield = p.getBoolean(PREF_WORKER_YIELD, false);
        if (workerYieldBtn != null) workerYieldBtn.setText(getString(R.string.setting_worker_yield, getString(workerYield ? R.string.opt_on : R.string.opt_off)));
        boolean jitL1Secpu = p.getBoolean(PREF_JIT_L1_SECPU, true);
        if (jitL1SecpuBtn != null) jitL1SecpuBtn.setText(getString(R.string.setting_jit_l1_secpu, getString(jitL1Secpu ? R.string.opt_on : R.string.opt_off)));
        boolean jitL1Once = p.getBoolean(PREF_JIT_L1_ONCE, true);
        if (jitL1OnceBtn != null) jitL1OnceBtn.setText(getString(R.string.setting_jit_l1_once, getString(jitL1Once ? R.string.opt_on : R.string.opt_off)));
        boolean jitL1Early = p.getBoolean(PREF_JIT_L1_EARLY, false);
        if (jitL1EarlyBtn != null) jitL1EarlyBtn.setText(getString(R.string.setting_jit_l1_early, getString(jitL1Early ? R.string.opt_on : R.string.opt_off)));
        boolean jitL1Probe = p.getBoolean(PREF_JIT_L1_PROBE, false);
        if (jitL1ProbeBtn != null) jitL1ProbeBtn.setText(getString(R.string.setting_jit_l1_probe, getString(jitL1Probe ? R.string.opt_on : R.string.opt_off)));
        boolean jitGpr32 = p.getBoolean(PREF_JIT_GPR32, false);
        if (jitGpr32Btn != null) jitGpr32Btn.setText(getString(R.string.setting_jit_gpr32, getString(jitGpr32 ? R.string.opt_on : R.string.opt_off)));
        boolean jitPause = p.getBoolean(PREF_JIT_PAUSE, true);
        if (jitPauseBtn != null) jitPauseBtn.setText(getString(R.string.setting_jit_pause, getString(jitPause ? R.string.opt_on : R.string.opt_off)));
        boolean jitFlags = p.getBoolean(PREF_JIT_FLAGS, true);
        if (jitFlagsBtn != null) jitFlagsBtn.setText(getString(R.string.setting_jit_flags, getString(jitFlags ? R.string.opt_on : R.string.opt_off)));
        boolean jitTsoRmw = p.getBoolean(PREF_JIT_TSO_RMW, true);
        if (jitTsoRmwBtn != null) jitTsoRmwBtn.setText(getString(R.string.setting_jit_tso_rmw, getString(jitTsoRmw ? R.string.opt_on : R.string.opt_off)));
        boolean yieldFutex = p.getBoolean(PREF_YIELD_FUTEX, true);
        if (yieldFutexBtn != null) yieldFutexBtn.setText(getString(R.string.setting_yield_futex, getString(yieldFutex ? R.string.opt_on : R.string.opt_off)));
        boolean presentProbe = p.getBoolean(PREF_PRESENT_PROBE, true);
        if (presentProbeBtn != null) presentProbeBtn.setText(getString(R.string.setting_present_probe, getString(presentProbe ? R.string.opt_on : R.string.opt_off)));
        boolean kraidOff = p.getBoolean(PREF_KRAID_OFF, false);
        if (kraidOffBtn != null) kraidOffBtn.setText(getString(R.string.setting_kraid_off, getString(kraidOff ? R.string.opt_on : R.string.opt_off)));
        boolean slBatch = p.getBoolean(PREF_SL_BATCH, false);
        if (slBatchBtn != null) slBatchBtn.setText(getString(R.string.setting_sl_batch, getString(slBatch ? R.string.opt_on : R.string.opt_off)));
        boolean xaNoYield = p.getBoolean(PREF_XA_NO_YIELD, false);
        if (xaNoYieldBtn != null) xaNoYieldBtn.setText(getString(R.string.setting_xa_no_yield, getString(xaNoYield ? R.string.opt_on : R.string.opt_off)));
        boolean xaMixerLow = p.getBoolean(PREF_XA_MIXER_LOW, false);
        if (xaMixerLowBtn != null) xaMixerLowBtn.setText(getString(R.string.setting_xa_mixer_low, getString(xaMixerLow ? R.string.opt_on : R.string.opt_off)));
        boolean cpusetFollow = p.getBoolean(PREF_CPUSET_FOLLOW, true);
        if (cpusetFollowBtn != null) cpusetFollowBtn.setText(getString(R.string.setting_cpuset_follow, getString(cpusetFollow ? R.string.opt_on : R.string.opt_off)));
        boolean cpusetFollowLittle = p.getBoolean(PREF_CPUSET_FOLLOW_LITTLE, false);
        if (cpusetFollowLittleBtn != null) cpusetFollowLittleBtn.setText(getString(R.string.setting_cpuset_follow_little, getString(cpusetFollowLittle ? R.string.opt_on : R.string.opt_off)));
        boolean cpusetFollowDxvk = p.getBoolean(PREF_CPUSET_FOLLOW_DXVK, false);
        if (cpusetFollowDxvkBtn != null) cpusetFollowDxvkBtn.setText(getString(R.string.setting_cpuset_follow_dxvk, getString(cpusetFollowDxvk ? R.string.opt_on : R.string.opt_off)));

        String dxvkVer = p.getString(PREF_DXVK_VER, "3.2.1");
        int dxvkStr = R.string.dxvk_192;
        if ("2.6.9".equals(dxvkVer)) dxvkStr = R.string.dxvk_269;
        else if ("1.10.3-async".equals(dxvkVer)) dxvkStr = R.string.dxvk_1103_async;
        else if ("3.2.1".equals(dxvkVer)) dxvkStr = R.string.dxvk_321;
        else if ("2.7.1".equals(dxvkVer)) dxvkStr = R.string.dxvk_271;
        else if ("3.1.1".equals(dxvkVer)) dxvkStr = R.string.dxvk_311;
        else if ("1.7.3".equals(dxvkVer)) dxvkStr = R.string.dxvk_173;
        else if ("1.7.2".equals(dxvkVer)) dxvkStr = R.string.dxvk_172;
        else if ("1.5.5".equals(dxvkVer)) dxvkStr = R.string.dxvk_155;
        else if ("1.10 Mali".equals(dxvkVer)) dxvkStr = R.string.dxvk_pan;
        else if ("3.2.0".equals(dxvkVer)) dxvkStr = R.string.dxvk_320;
        else if ("3.1.0".equals(dxvkVer)) dxvkStr = R.string.dxvk_310;
        else if ("2.7.0".equals(dxvkVer)) dxvkStr = R.string.dxvk_270;
        else if ("2.6.2".equals(dxvkVer)) dxvkStr = R.string.dxvk_262;
        dxvkBtn.setText(getString(R.string.setting_dxvk, getString(dxvkStr)));

        String asyncMode = p.getString(PREF_DXVK_ASYNC, "gpl_async");
        int aStr = R.string.async_gpl;
        if ("async".equals(asyncMode)) aStr = R.string.async_only;
        else if ("off".equals(asyncMode)) aStr = R.string.async_off;
        asyncBtn.setText(getString(R.string.setting_async, getString(aStr)));

        String vram = p.getString(PREF_VRAM_MB, MaliPreset.VRAM_MB);
        int vStr = R.string.vram_auto;
        if ("1500".equals(vram)) vStr = R.string.vram_1500;
        else if ("1800".equals(vram)) vStr = R.string.vram_1800;
        else if ("2048".equals(vram)) vStr = R.string.vram_2g;
        else if ("3072".equals(vram)) vStr = R.string.vram_3g;
        else if ("4096".equals(vram)) vStr = R.string.vram_4g;
        else if ("6144".equals(vram)) vStr = R.string.vram_6g;
        vramBtn.setText(getString(R.string.setting_vram, getString(vStr)));

        int rumble = p.getInt(PREF_RUMBLE, 3);
        int rStr = R.string.rumble_both;
        if (rumble == 1) rStr = R.string.rumble_pad;
        else if (rumble == 2) rStr = R.string.rumble_phone;
        else if (rumble == 0) rStr = R.string.rumble_off;
        rumbleBtn.setText(getString(R.string.setting_rumble, getString(rStr)));

        if (languageBtn != null) {
            languageBtn.setText(getString(R.string.setting_language,
                    AppLocale.labelFor(AppLocale.current(this))));
        }
        if (cheatHealthBtn != null) cheatHealthBtn.setText(getString(R.string.setting_cheat_health, getString(p.getBoolean(PREF_CHEAT_HEALTH, false) ? R.string.opt_on : R.string.opt_off)));
        if (cheatAmmoBtn != null) cheatAmmoBtn.setText(getString(R.string.setting_cheat_ammo, getString(p.getBoolean(PREF_CHEAT_AMMO, false) ? R.string.opt_on : R.string.opt_off)));
        if (cheatNoReloadBtn != null) cheatNoReloadBtn.setText(getString(R.string.setting_cheat_no_reload, getString(p.getBoolean(PREF_CHEAT_NO_RELOAD, false) ? R.string.opt_on : R.string.opt_off)));
        if (cheatItemsBtn != null) cheatItemsBtn.setText(getString(R.string.setting_cheat_items, getString(p.getBoolean(PREF_CHEAT_ITEMS, false) ? R.string.opt_on : R.string.opt_off)));
        if (cheatHighDamageBtn != null) cheatHighDamageBtn.setText(getString(R.string.setting_cheat_high_damage, getString(p.getBoolean(PREF_CHEAT_HIGH_DAMAGE, false) ? R.string.opt_on : R.string.opt_off)));
        if (cheatScanBtn != null) cheatScanBtn.setText(getString(R.string.setting_cheat_scan, getString(p.getBoolean(PREF_CHEAT_SCAN, false) ? R.string.opt_on : R.string.opt_off)));
        restyleSettingRows();
        updateLaunchModeButtons(p);
        updateHero(p);
        updateSaveProfileUi();
        updateActiveConfigSummary();
        updateHeroConfigSummary(p);
        updateHeroMusicButton(p);
    }

    private static String rowText(Button btn) {
        if (btn == null) return null;
        // K rows: full "Label: value" lives in the tag (the
        // button itself shows the Trocar/Abrir pill).
        if (btn.getTag() instanceof String)
            return (String) btn.getTag();
        return btn.getText() == null ? null : btn.getText().toString();
    }

    /** Live summary of the active configuration, at the top of the
     *  settings sheet (visible on every tab). It reuses the option
     *  rows' own localized "Label: value" texts, so it always
     *  matches the options below and refreshes on every tap --
     *  every option listener, preset/profile apply, driver cycle
     *  and launch-mode switch already funnels through
     *  updateSettingButtons(). Display only: it reads no
     *  preference and writes nothing. */
    private void updateActiveConfigSummary() {
        if (settingsSummaryBody == null) return;
        settingsSummaryBody.setText(ActiveConfigSummary.format(new String[][] {
                { rowText(presetBtn), rowText(resBtn), rowText(aspectBtn),
                  rowText(interlacedBtn), rowText(fpsBtn) },
                { rowText(dxvkBtn), rowText(asyncBtn), rowText(drvBtn),
                  rowText(vramBtn), rowText(frameQueueBtn), rowText(tbdrSafeBtn) },
                { rowText(cpuBtn), rowText(shaderBtn), rowText(thermalBtn),
                  rowText(topoAdaptBtn), rowText(turboBtn), rowText(perfLogBtn),
                  rowText(gpuProfBtn) },
                { rowText(jitCompatBtn), rowText(jitPrecompileBtn),
                  rowText(jitPrecompileAllBtn), rowText(jitPrecompileWaitBtn),
                  rowText(tsoFastBtn), rowText(workerYieldBtn), rowText(resIdxFixBtn), rowText(hudBtn) },
                { rowText(touchBtn), rowText(rumbleBtn), rowText(languageBtn) },
        }));
    }

    // J/K/L palette, copied 1:1 from criar-modelos-jkl-fita.js
    // (1280x720 boards): warm amber on near-black slate, cream
    // text, sage/clay tape accents. No blue, no second accent.
    private static final int COL_CHARCOAL = 0xFF101214; // K
    private static final int COL_SIDEBAR = 0xFF101214;  // K
    private static final int COL_PANEL = 0xFF1D2226;    // P
    private static final int COL_PANEL_ALT = 0xFF272E33; // P2
    private static final int COL_MOSS = 0xFF272E33;     // P2
    private static final int COL_AMBER = 0xFFDFBD6B;    // AM
    private static final int COL_AMBER2 = 0xFFC9A959;   // AM2
    private static final int COL_AMBER_LIGHT = 0xFFDFBD6B;
    private static final int COL_TEXT = 0xFFF2EAD8;     // CR
    private static final int COL_MUTED = 0xFFA9B0AD;    // DIM
    private static final int COL_SUCCESS = 0xFFDFBD6B;
    private static final int COL_INK = 0xFF211A0D;      // INK
    private static final int COL_SAGE = 0xFF7D8B6F;
    private static final int COL_CLAY = 0xFFB87355;
    private static final int COL_LINE = 0xFF3D454B;
    private static final int COL_PILL_GLASS = 0xFF1D2226;
    private static final int COL_CARD_GLASS = 0xFF1D2226;
    private static final int COL_PILL_STROKE = 0xFF3D454B;
    private static final int COL_MOSS_STROKE = 0xFF3D454B;

    /** Flat J/K/L backdrop: board colour K with a faint amber
     *  halo and sage spores, echoing the tape scene. Drawn in
     *  code, no image asset, no animation cost. */
    private final class SlimBackgroundView extends View {
        private final Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG);
        SlimBackgroundView(Context ctx) { super(ctx); }
        @Override protected void onDraw(Canvas canvas) {
            int w = getWidth(), h = getHeight();
            if (w <= 0 || h <= 0) return;
            paint.setStyle(Paint.Style.FILL);
            paint.setColor(COL_CHARCOAL);
            canvas.drawRect(0, 0, w, h, paint);
            paint.setColor(Color.argb(18, 223, 189, 107));
            canvas.drawCircle(w * 0.82f, h * 0.16f, h * 0.34f, paint);
            paint.setColor(Color.argb(90, 125, 139, 111));
            float[][] spores = { {0.30f,0.10f,3f},{0.62f,0.86f,4f},
                    {0.90f,0.72f,3f},{0.24f,0.92f,2.5f},{0.97f,0.30f,2f} };
            for (float[] s : spores)
                canvas.drawCircle(w * s[0], h * s[1], dp(1) * s[2], paint);
        }
    }

    /** VHS tape E-001 drawn on Canvas, geometry copied from
     *  vhsScene()/tapeReel() in criar-modelos-jkl-fita.js and
     *  scaled to the view box (model box 370x240, reel 180x64).
     *  Pure decoration: no listener, no state. */
    private final class VhsTapeView extends View {
        private final boolean reelOnly;
        private final Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG);
        VhsTapeView(Context ctx, boolean reelOnly) {
            super(ctx); this.reelOnly = reelOnly;
            setImportantForAccessibility(
                    View.IMPORTANT_FOR_ACCESSIBILITY_NO);
        }
        private void circ(Canvas c, float cx, float cy, float d,
                          int fill, int stroke, float alpha) {
            if (fill != 0) {
                paint.setStyle(Paint.Style.FILL);
                paint.setColor(fill);
                paint.setAlpha((int) (255 * alpha));
                c.drawCircle(cx, cy, d / 2f, paint);
            }
            if (stroke != 0) {
                paint.setStyle(Paint.Style.STROKE);
                paint.setStrokeWidth(Math.max(1f, d * 0.035f));
                paint.setColor(stroke);
                paint.setAlpha((int) (255 * alpha));
                c.drawCircle(cx, cy, d / 2f, paint);
            }
            paint.setAlpha(255);
        }
        private void rrect(Canvas c, float x, float y, float w, float h,
                           float r, int fill, int stroke, float alpha) {
            RectF rect = new RectF(x, y, x + w, y + h);
            if (fill != 0) {
                paint.setStyle(Paint.Style.FILL);
                paint.setColor(fill);
                paint.setAlpha((int) (255 * alpha));
                c.drawRoundRect(rect, r, r, paint);
            }
            if (stroke != 0) {
                paint.setStyle(Paint.Style.STROKE);
                paint.setStrokeWidth(Math.max(1f, h * 0.012f));
                paint.setColor(stroke);
                paint.setAlpha((int) (255 * alpha));
                c.drawRoundRect(rect, r, r, paint);
            }
            paint.setAlpha(255);
        }
        private void seg(Canvas c, float x, float y, float len,
                         float deg, float thick, int color, float alpha) {
            double a = Math.toRadians(deg);
            paint.setStyle(Paint.Style.STROKE);
            paint.setStrokeCap(Paint.Cap.ROUND);
            paint.setStrokeWidth(thick);
            paint.setColor(color);
            paint.setAlpha((int) (255 * alpha));
            c.drawLine(x, y, x + (float) (Math.cos(a) * len),
                    y + (float) (Math.sin(a) * len), paint);
            paint.setAlpha(255);
        }
        @Override protected void onDraw(Canvas c) {
            int w = getWidth(), h = getHeight();
            if (w <= 0 || h <= 0) return;
            if (reelOnly) { drawReel(c, w, h); return; }
            // Model scene box: x -10..360, y -30..230 (370x260).
            float s = Math.min(w / 370f, h / 260f);
            float ox = (w - 370f * s) / 2f + 10f * s;
            float oy = (h - 260f * s) / 2f + 30f * s;
            circ(c, ox + 215 * s, oy + 65 * s, 190 * s, COL_AMBER, 0, .10f);
            float[][] spores = {{20,-6,7},{52,18,5},{330,6,6},
                    {356,42,4},{8,150,5},{348,176,7}};
            for (float[] d : spores)
                circ(c, ox + (d[0] + d[2] / 2) * s,
                        oy + (d[1] + d[2] / 2) * s, d[2] * s,
                        COL_SAGE, 0, .8f);
            float[][] tendrils = {{-6,190,150,-24},{40,214,120,-12},
                    {300,214,110,14},{336,186,120,26}};
            for (float[] tn : tendrils)
                seg(c, ox + tn[0] * s, oy + tn[1] * s, tn[2] * s,
                        tn[3], Math.max(1f, 3 * s), COL_SAGE, .55f);
            rrect(c, ox + 14 * s, oy + 18 * s, 340 * s, 196 * s,
                    16 * s, 0xFF0B0D0E, 0, .65f);
            rrect(c, ox, oy, 340 * s, 196 * s, 16 * s,
                    0xFF23282C, COL_LINE, 1f);
            rrect(c, ox, oy, 340 * s, 34 * s, 16 * s,
                    0xFF2C3338, 0, 1f);
            seg(c, ox + 18 * s, oy + 41 * s, 304 * s, 0,
                    Math.max(1f, 2 * s), COL_AMBER2, .8f);
            rrect(c, ox + 28 * s, oy + 56 * s, 284 * s, 86 * s,
                    12 * s, 0xFF14181B, COL_LINE, 1f);
            seg(c, ox + 126 * s, oy + 98 * s, 88 * s, 0,
                    Math.max(1f, 4 * s), COL_CLAY, .9f);
            for (float cx : new float[] {92f, 248f}) {
                circ(c, ox + cx * s, oy + 100 * s, 68 * s, 0, COL_AMBER, 1f);
                circ(c, ox + cx * s, oy + 100 * s, 44 * s, 0, COL_MUTED, .7f);
                circ(c, ox + cx * s, oy + 100 * s, 16 * s, COL_AMBER, 0, 1f);
                for (int a = 0; a < 3; a++) {
                    double ang = Math.toRadians(a * 120 + 15);
                    circ(c, ox + (cx + (float) Math.cos(ang) * 24) * s,
                            oy + (100 + (float) Math.sin(ang) * 24) * s,
                            12 * s, 0xFF14181B, COL_AMBER2, 1f);
                }
            }
            rrect(c, ox + 28 * s, oy + 154 * s, 190 * s, 30 * s,
                    4 * s, COL_TEXT, 0, .95f);
            paint.setStyle(Paint.Style.FILL);
            paint.setTypeface(Typeface.DEFAULT_BOLD);
            paint.setColor(COL_INK);
            paint.setTextSize(17 * s);
            c.drawText("E-001 \u00B7 MIA", ox + 42 * s, oy + 175 * s, paint);
            paint.setColor(COL_AMBER);
            paint.setTextSize(30 * s);
            c.drawText("VII", ox + 272 * s, oy + 178 * s, paint);
            float[][] screws = {{14,12},{318,12},{14,176},{318,176}};
            for (float[] d : screws)
                circ(c, ox + (d[0] + 3.5f) * s, oy + (d[1] + 3.5f) * s,
                        7 * s, COL_MUTED, 0, .8f);
            float[][] mold = {{322,178,26},{338,192,18},{306,194,14}};
            for (float[] d : mold)
                circ(c, ox + (d[0] + d[2] / 2) * s,
                        oy + (d[1] + d[2] / 2) * s, d[2] * s,
                        COL_SAGE, 0, .75f);
            seg(c, ox - 10 * s, oy + 225 * s, 370 * s, 0,
                    Math.max(1f, 2 * s), COL_AMBER2, .6f);
        }
        private void drawReel(Canvas c, int w, int h) {
            // K header motif: clay tape line into one reel.
            float d = Math.min(h, w * 0.42f);
            float cx = w - d / 2f, cy = h / 2f;
            seg(c, 0, cy, Math.max(0, cx - d / 2f), 0,
                    Math.max(1f, d * 0.045f), COL_CLAY, .85f);
            circ(c, cx, cy, d, 0, COL_AMBER2, 1f);
            circ(c, cx, cy, d * .56f, 0, COL_LINE, 1f);
            circ(c, cx, cy, d * .16f, COL_AMBER, 0, 1f);
            for (int a = 0; a < 3; a++) {
                double ang = Math.toRadians(a * 120 + 20);
                circ(c, cx + (float) Math.cos(ang) * d * .31f,
                        cy + (float) Math.sin(ang) * d * .31f,
                        d * .19f, COL_PANEL_ALT, COL_AMBER2, 1f);
            }
        }
    }

    private GradientDrawable circleBg(int fill, int stroke) {
        GradientDrawable d = new GradientDrawable();
        d.setShape(GradientDrawable.OVAL);
        d.setColor(fill);
        if (stroke != 0) d.setStroke(dp(1), stroke);
        return d;
    }

    private TextView jklText(int res, float sp, int color, boolean bold) {
        TextView t = new TextView(this);
        if (res != 0) t.setText(res);
        t.setTextColor(color);
        t.setTextSize(TypedValue.COMPLEX_UNIT_SP, sp);
        if (bold) t.setTypeface(Typeface.DEFAULT_BOLD);
        return t;
    }

    /** Rail item (J/K/L): selected = amber slab + ink text,
     *  unselected = P card + LINE stroke + amber dot. */
    private void styleRailButton(Button btn, int labelRes,
                                 boolean selected) {
        String label = getString(labelRes);
        btn.setAllCaps(false);
        btn.setSingleLine(true);
        btn.setEllipsize(android.text.TextUtils.TruncateAt.END);
        btn.setGravity(Gravity.START | Gravity.CENTER_VERTICAL);
        btn.setPadding(dp(14), 0, dp(8), 0);
        btn.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13);
        btn.setTypeface(Typeface.DEFAULT_BOLD);
        btn.setSelected(selected);
        btn.setContentDescription(label);
        if (selected) {
            btn.setBackground(heroBg(COL_AMBER, 0, 9));
            btn.setTextColor(COL_INK);
            btn.setText(label);
        } else {
            btn.setBackground(heroBg(COL_PANEL, COL_LINE, 9));
            android.text.SpannableString s =
                    new android.text.SpannableString("\u25CF  " + label);
            s.setSpan(new android.text.style.ForegroundColorSpan(
                            COL_AMBER2), 0, 1,
                    android.text.Spanned.SPAN_EXCLUSIVE_EXCLUSIVE);
            s.setSpan(new android.text.style.AbsoluteSizeSpan(
                            (int) TypedValue.applyDimension(
                                    TypedValue.COMPLEX_UNIT_SP, 8f,
                                    getResources().getDisplayMetrics())),
                    0, 1, android.text.Spanned.SPAN_EXCLUSIVE_EXCLUSIVE);
            s.setSpan(new android.text.style.ForegroundColorSpan(
                            COL_TEXT), 3, s.length(),
                    android.text.Spanned.SPAN_EXCLUSIVE_EXCLUSIVE);
            btn.setText(s);
        }
    }

    /** K/L tab: selected amber (K) or cream (L import row). */
    private void styleTabButton(Button btn, int labelRes,
                                boolean selected, boolean cream) {
        btn.setAllCaps(false);
        btn.setSingleLine(true);
        btn.setEllipsize(android.text.TextUtils.TruncateAt.END);
        btn.setGravity(Gravity.CENTER);
        btn.setPadding(dp(6), 0, dp(6), 0);
        btn.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13);
        btn.setTypeface(Typeface.DEFAULT_BOLD);
        btn.setSelected(selected);
        btn.setText(labelRes);
        if (selected) {
            btn.setBackground(heroBg(cream ? COL_TEXT : COL_AMBER, 0, 9));
            btn.setTextColor(COL_INK);
        } else {
            btn.setBackground(heroBg(COL_PANEL, COL_LINE, 9));
            btn.setTextColor(COL_TEXT);
        }
    }

    /** Pill action on a K row / import card: outline amber, or
     *  filled amber when the row value is ON (model Telemetria). */
    private void styleJklPill(Button btn, boolean filled) {
        android.graphics.drawable.StateListDrawable bg =
                new android.graphics.drawable.StateListDrawable();
        bg.addState(new int[] { -android.R.attr.state_enabled },
                heroBg(COL_PANEL_ALT, COL_LINE, 20));
        bg.addState(new int[0], filled
                ? heroBg(COL_AMBER, COL_AMBER2, 20)
                : heroBg(Color.TRANSPARENT, COL_AMBER2, 20));
        btn.setBackground(bg);
        btn.setTextColor(new android.content.res.ColorStateList(
                new int[][] { { -android.R.attr.state_enabled }, {} },
                new int[] { COL_MUTED, filled ? COL_INK : COL_AMBER }));
        btn.setAllCaps(false);
        btn.setSingleLine(true);
        btn.setEllipsize(android.text.TextUtils.TruncateAt.END);
        btn.setGravity(Gravity.CENTER);
        btn.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
        btn.setTypeface(Typeface.DEFAULT_BOLD);
        btn.setPadding(dp(18), 0, dp(18), 0);
        btn.setMinWidth(dp(88));
    }

    private void addJklSection(LinearLayout page, int labelRes) {
        TextView t = jklText(labelRes, 12, COL_AMBER, true);
        t.setLetterSpacing(0.06f);
        t.setPadding(dp(4), dp(12), dp(4), dp(2));
        page.addView(t);
    }

    /** Single shell navigation: rail stays, one screen shows.
     *  Import keeps the Inicio rail item lit, as in model L. */
    private void showScreen(int screen) {
        currentScreen = screen;
        if (jklScreens != null) {
            for (int i = 0; i < jklScreens.length; i++) {
                if (jklScreens[i] != null)
                    jklScreens[i].setVisibility(
                            i == screen ? View.VISIBLE : View.GONE);
            }
        }
        int[] railRes = new int[] { R.string.nav_home,
                R.string.jkl_rail_settings, R.string.jkl_rail_mods,
                R.string.jkl_rail_saves, R.string.jkl_rail_updates };
        int lit = screen == SCREEN_IMPORT ? SCREEN_HOME : screen;
        for (int i = 0; navBtns != null && i < navBtns.length
                && i < railRes.length; i++) {
            styleRailButton(navBtns[i], railRes[i], i == lit);
        }
        if (screen == SCREEN_IMPORT || screen == SCREEN_HOME)
            updateJklState();
        updateHeroAnimation();
    }

    private void showSettingsTab(int tab) {
        selectSettingsTab(tab);
        showScreen(SCREEN_SETTINGS);
    }

    /** State-dependent J/L bits: hero sub, data card, import
     *  note and the CONTINUAR button (back home when there is
     *  no game yet, start the game once imported). Display and
     *  enablement only; PLAY gating stays in refresh/setBusy. */
    private void updateJklState() {
        boolean installed = false;
        File gdir = gameDir(this);
        try { installed = GameImporter.installed(gdir); }
        catch (Exception ignored) { }
        if (jklHeroSub != null) jklHeroSub.setText(installed
                ? R.string.jkl_hero_sub_installed
                : R.string.jkl_hero_sub_import);
        if (jklDataSub != null) {
            if (!installed) {
                jklGameSizeLabel = null;
                jklDataSub.setText(R.string.jkl_data_sub_missing);
            } else if (jklGameSizeLabel != null) {
                jklDataSub.setText(getString(
                        R.string.jkl_data_sub_installed, jklGameSizeLabel));
            } else {
                // Size not measured yet: show the installed line
                // right away and fill the real size when it lands.
                jklDataSub.setText(R.string.jkl_hero_sub_installed);
                measureJklGameSize(gdir);
            }
        }
        if (jklImportNote != null) {
            jklImportNote.setText(installed
                    ? R.string.jkl_import_note_installed
                    : R.string.jkl_import_note);
            jklImportNote.setTextColor(installed ? COL_SAGE : COL_CLAY);
        }
        if (jklContinueBtn != null) {
            boolean busy = importer != null || cacheImporting
                    || updateBusy;
            jklContinueBtn.setEnabled(!busy
                    && (!installed || (play != null && play.isEnabled())));
            jklContinueBtn.setTag(installed);
        }
        if (jklBackupBtn != null && backupSavesBtn != null)
            jklBackupBtn.setEnabled(backupSavesBtn.isEnabled());
    }

    /** Size of the imported game folder, walked once on a worker
     *  thread (metadata only) so the data card can read
     *  "Jogo importado · 15 GB" like the board. Display only. */
    private void measureJklGameSize(final File dir) {
        if (jklGameSizeBusy || jklGameSizeLabel != null || dir == null)
            return;
        jklGameSizeBusy = true;
        new Thread(() -> {
            long total = 0L;
            java.util.ArrayDeque<File> stack = new java.util.ArrayDeque<>();
            stack.add(dir);
            while (!stack.isEmpty()) {
                File f = stack.removeLast();
                File[] kids = f.listFiles();
                if (kids == null) continue;
                for (File k : kids) {
                    if (k.isDirectory()) stack.add(k);
                    else total += k.length();
                }
            }
            final String label = total >= (1L << 30)
                    ? String.format(Locale.ROOT, "%.0f GB",
                            total / (double) (1L << 30))
                    : String.format(Locale.ROOT, "%.0f MB",
                            total / (1024.0 * 1024.0));
            runOnUiThread(() -> {
                jklGameSizeBusy = false;
                jklGameSizeLabel = label;
                if (jklDataSub != null)
                    jklDataSub.setText(getString(
                            R.string.jkl_data_sub_installed, label));
            });
        }, "jkl-game-size").start();
    }

    private GradientDrawable heroBg(int fill, int stroke, int radiusDp) {
        GradientDrawable d = new GradientDrawable();
        d.setColor(fill);
        d.setCornerRadius(dp(radiusDp));
        if (stroke != 0) d.setStroke(dp(1), stroke);
        return d;
    }

    /** One segment of the top-right status pill (Figma: a single
     *  pill with dot-separated segments, not nested pills). */
    private TextView heroPill(String text) {
        TextView t = new TextView(this);
        t.setText(text);
        t.setTextColor(COL_TEXT);
        t.setTextSize(TypedValue.COMPLEX_UNIT_SP, 11);
        t.setSingleLine(true);
        t.setEllipsize(android.text.TextUtils.TruncateAt.END);
        return t;
    }

    private TextView heroDot() {
        TextView t = new TextView(this);
        t.setText(" · ");
        t.setTextColor(COL_AMBER);
        t.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
        t.setSingleLine(true);
        return t;
    }

    private void styleHeroButton(Button btn, int fill, int stroke) {
        btn.setTextColor(COL_TEXT);
        btn.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
        btn.setAllCaps(false);
        btn.setBackground(heroBg(fill, stroke, 9));
        btn.setPadding(dp(14), dp(6), dp(14), dp(6));
    }

    /** J JOGAR / L CONTINUAR: flat amber slab, ink text. */
    private GradientDrawable playGradientBg(boolean enabled) {
        GradientDrawable d = new GradientDrawable();
        d.setColor(enabled ? COL_AMBER : 0xFF4A463E);
        d.setCornerRadius(dp(10));
        return d;
    }

    private void stylePlayButton(Button btn) {
        android.graphics.drawable.StateListDrawable bg =
                new android.graphics.drawable.StateListDrawable();
        bg.addState(new int[] { -android.R.attr.state_enabled },
                playGradientBg(false));
        bg.addState(new int[0], playGradientBg(true));
        btn.setBackground(bg);
        btn.setTextColor(new android.content.res.ColorStateList(
                new int[][] { { -android.R.attr.state_enabled }, {} },
                new int[] { COL_MUTED, COL_INK }));
        btn.setAllCaps(false);
        btn.setTypeface(Typeface.DEFAULT_BOLD);
    }

    /** L folder/ZIP pill (Abrir): outline amber on transparent. */
    private void styleFilesButton(Button btn) {
        styleJklPill(btn, false);
    }

    /** Two-line dock/profile text: bold warm first line, muted
     *  smaller second line (Figma profile card / dock labels). */
    private CharSequence twoLineText(String first, String second,
                                     float firstSp, float secondSp, int firstColor) {
        return twoLineText(first, second, firstSp, secondSp, firstColor, COL_MUTED);
    }

    private CharSequence twoLineText(String first, String second,
                                     float firstSp, float secondSp,
                                     int firstColor, int secondColor) {
        String text = second == null || second.isEmpty() ? first : first + "\n" + second;
        android.text.SpannableString s = new android.text.SpannableString(text);
        s.setSpan(new android.text.style.AbsoluteSizeSpan(
                        (int) TypedValue.applyDimension(
                                TypedValue.COMPLEX_UNIT_SP, firstSp,
                                getResources().getDisplayMetrics())),
                0, first.length(), android.text.Spanned.SPAN_EXCLUSIVE_EXCLUSIVE);
        s.setSpan(new android.text.style.StyleSpan(Typeface.BOLD),
                0, first.length(), android.text.Spanned.SPAN_EXCLUSIVE_EXCLUSIVE);
        s.setSpan(new android.text.style.ForegroundColorSpan(firstColor),
                0, first.length(), android.text.Spanned.SPAN_EXCLUSIVE_EXCLUSIVE);
        if (text.length() > first.length()) {
            s.setSpan(new android.text.style.AbsoluteSizeSpan(
                            (int) TypedValue.applyDimension(
                                    TypedValue.COMPLEX_UNIT_SP, secondSp,
                                    getResources().getDisplayMetrics())),
                    first.length() + 1, text.length(),
                    android.text.Spanned.SPAN_EXCLUSIVE_EXCLUSIVE);
            s.setSpan(new android.text.style.ForegroundColorSpan(secondColor),
                    first.length() + 1, text.length(),
                    android.text.Spanned.SPAN_EXCLUSIVE_EXCLUSIVE);
        }
        return s;
    }

    /** Preset row pill (Abrir): single-choice list with the same
     *  three values the old cycle used, so no preset is lost. Picks
     *  PREF_PRESET ("low"/"balanced"/"high") and refreshes every
     *  setting button, exactly like the cycle did. */
    private void showPresetDialog() {
        SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
        final String[] values = new String[] { "low", "balanced", "high" };
        new AlertDialog.Builder(this)
                .setTitle(R.string.jkl_preset_title)
                .setItems(new String[] {
                        getString(R.string.preset_low),
                        getString(R.string.preset_balanced),
                        getString(R.string.preset_high) }, (d, which) -> {
                    p.edit().putString(PREF_PRESET, values[which]).apply();
                    updateSettingButtons();
                })
                .setNegativeButton(android.R.string.cancel, null)
                .show();
    }

    /** K row sync, as in the boards: the existing button keeps its
     *  listener and becomes the pill on the right, the row label is
     *  the bold cream name and the value is the muted caption under
     *  it (model "Driver / Auto · PanVK FristOneRR v4.0.1"). Pills:
     *  cycle rows say Trocar (outline; filled amber when the value
     *  is ON), plain actions say Abrir, boolean rows say Ligar
     *  (filled amber) when OFF and Desligar when ON. The full
     *  "Label: value" text stays in the button tag so rowText() and
     *  the config summary still read it whole; no pref, listener or
     *  stored value is touched. */
    private void restyleSettingRows() {
        String pillChange = getString(R.string.jkl_change);
        String pillOpen = getString(R.string.jkl_open);
        String pillTurnOn = getString(R.string.jkl_turn_on);
        String pillTurnOff = getString(R.string.jkl_turn_off);
        String optOn = getString(R.string.opt_on);
        String optOff = getString(R.string.opt_off);
        SharedPreferences prefs = null;
        for (Button btn : settingRowBtns) {
            if (btn == null) continue;
            View rowBox = settingRowContainers.get(btn);
            if (rowBox != null) rowBox.setVisibility(btn.getVisibility());
            TextView label = jklRowLabels.get(btn);
            if (label == null || btn.getText() == null) continue;
            String text = btn.getText().toString();
            // Already converted and nothing rewrote the button:
            // the tag holds the full text, the pill its action.
            if ((pillChange.equals(text) || pillOpen.equals(text)
                    || pillTurnOn.equals(text) || pillTurnOff.equals(text))
                    && btn.getTag() instanceof String) {
                text = (String) btn.getTag();
            }
            btn.setTag(text);
            btn.setContentDescription(text);
            int sep = text.indexOf(": ");
            boolean hasValue = sep >= 0 && sep + 2 < text.length();
            String value = hasValue ? text.substring(sep + 2) : "";
            boolean isBool = hasValue
                    && (value.equals(optOn) || value.equals(optOff));
            boolean on = isBool && value.equals(optOn);
            // Driver row reads like the board: "Auto · PanVK ...".
            if (hasValue && btn == drvBtn) {
                if (prefs == null)
                    prefs = getSharedPreferences(PREFS, MODE_PRIVATE);
                value = getString(R.string.jkl_driver_sub,
                        driverModeLabel(prefs), shortDriverName(prefs));
            }
            // The four Graphics rows of the board: Preset and
            // Telemetria take the board names and the default DXVK
            // reads "3.2.1 · padrão definitivo".
            int labelRes = 0;
            if (btn == drvBtn) labelRes = R.string.jkl_driver_title;
            if (btn == presetBtn) {
                if (prefs == null)
                    prefs = getSharedPreferences(PREFS, MODE_PRIVATE);
                labelRes = R.string.jkl_preset_title;
                String pv = prefs.getString(PREF_PRESET, defaultPreset());
                int shortRes = "low".equals(pv) ? R.string.jkl_preset_low
                        : "high".equals(pv) ? R.string.jkl_preset_high
                        : R.string.jkl_preset_mid;
                value = getString(R.string.jkl_preset_sub,
                        getString(shortRes));
                hasValue = true;
            } else if (btn == perfLogBtn) {
                labelRes = R.string.jkl_telemetry;
                value = getString(on ? R.string.jkl_telemetry_sub_on
                        : R.string.jkl_telemetry_sub_off);
                hasValue = true;
            } else if (btn == dxvkBtn
                    && value.equals(getString(R.string.dxvk_321))) {
                value = getString(R.string.jkl_dxvk_default_sub);
            }
            label.setText(labelRes != 0 ? getString(labelRes)
                    : (hasValue && sep >= 0
                            ? text.substring(0, sep) : text));
            if (hasValue) {
                TextView caption = jklRowCaptions.get(btn);
                if (caption == null) {
                    LinearLayout texts = jklRowTexts.get(btn);
                    if (texts != null) {
                        caption = jklText(0, 10, COL_MUTED, false);
                        caption.setPadding(0, dp(2), dp(8), 0);
                        texts.addView(caption);
                        jklRowCaptions.put(btn, caption);
                    }
                }
                if (caption != null) {
                    caption.setText(value);
                    caption.setTextColor(COL_MUTED);
                    caption.setVisibility(View.VISIBLE);
                }
            }
            View marker = jklRowMarkers.get(btn);
            if (marker != null)
                marker.setBackground(circleBg(
                        btn == perfLogBtn || on ? COL_AMBER : COL_SAGE, 0));
            if (btn == presetBtn) {
                styleJklPill(btn, false);
                btn.setText(pillOpen);
            } else {
                styleJklPill(btn, isBool || on);
                btn.setText(isBool ? (on ? pillTurnOff : pillTurnOn)
                        : (hasValue ? pillChange : pillOpen));
            }
        }
    }

    /** Hero launch-mode choice (owner request): a visible segmented
     *  control right above the dock/PLAY, not buried in Settings.
     *  "Play now" only clears PREF_JIT_PRECOMPILE_WAIT: it never
     *  forces the full .pdata sweep (PREF_JIT_PRECOMPILE_ALL) on and
     *  never clears a sweep cancel file, so the sweep setting stays
     *  exactly as Settings left it. "Wait for compile" arms both
     *  ALL and WAIT (waiting implies the sweep) and clears any
     *  cancel file that would stop it. Selecting a segment only
     *  records the choice (same prefs the Settings toggles and
     *  startGame already use); PLAY launches. The selected segment
     *  is driven by WAIT alone, so the default (WAIT off) shows
     *  "Play now" selected whether or not ALL is armed. */
    private void setLaunchMode(boolean wait) {
        SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
        if (wait) {
            p.edit().putBoolean(PREF_JIT_PRECOMPILE_ALL, true)
                    .putBoolean(PREF_JIT_PRECOMPILE_WAIT, true).apply();
            try {
                File cancel = new File(jitCacheDir(this),
                        "precompile_all.cancel");
                if (cancel.exists()) cancel.delete();
            } catch (Exception ignored) { }
        } else {
            p.edit().putBoolean(PREF_JIT_PRECOMPILE_WAIT, false).apply();
        }
        status.setText(wait ? R.string.status_launch_mode_wait
                : R.string.status_launch_mode_now);
        updateSettingButtons();
    }

    private void updateLaunchModeButtons(SharedPreferences p) {
        if (launchNowBtn == null || launchWaitBtn == null) return;
        boolean wait = p.getBoolean(PREF_JIT_PRECOMPILE_WAIT, false);
        // 2 - COMPILE is the wait-for-compile choice (same prefs as
        // before); tapping it again / Jogar agora clears the wait.
        styleLaunchSegment(launchWaitBtn, wait,
                R.string.hero_compile, R.string.hero_compile_sub);
        styleLaunchSegment(launchNowBtn, !wait,
                R.string.hero_launch_now, R.string.hero_launch_now_sub);
    }

    private void styleLaunchSegment(Button btn, boolean selected,
                                    int labelRes, int subRes) {
        String label = (selected ? "\u2713 " : "") + getString(labelRes);
        btn.setContentDescription(getString(labelRes));
        btn.setSelected(selected);
        btn.setGravity(Gravity.START | Gravity.CENTER_VERTICAL);
        if (selected) {
            btn.setBackground(heroBg(COL_AMBER, 0, 10));
            btn.setText(twoLineText(label, getString(subRes),
                    13f, 10f, COL_INK, 0xFF5A4A22));
        } else {
            btn.setBackground(heroBg(COL_PANEL, COL_LINE, 10));
            btn.setText(twoLineText(label, getString(subRes),
                    13f, 10f, COL_TEXT, COL_MUTED));
        }
    }

    /** Profile actually in effect, derived from the stored values
     *  (MaliPreset), not from the stored hero_profile label: that
     *  label defaults to "mali_g99" and used to keep claiming the
     *  Mali preset on a fresh install and after any manual change
     *  (e.g. VRAM 2048). Defaults here are the same ones the
     *  setting buttons and startGame read, so the label matches
     *  what a launch would use. */
    private String effectiveHeroProfile(SharedPreferences p) {
        String gfx = p.getString(PREF_PRESET, defaultPreset());
        String res = p.getString(PREF_RES, defaultRes());
        String interlaced = p.getString(PREF_INTERLACED, "auto");
        String dxvk = p.getString(PREF_DXVK_VER, "3.2.1");
        int fps = FpsCap.normalize(p.getInt(PREF_FPS, defaultFps()));
        String shader = p.getString(PREF_SHADER_THREADS, "3");
        String vram = p.getString(PREF_VRAM_MB, MaliPreset.VRAM_MB);
        String aspect = p.getString(PREF_ASPECT, "full");
        String async = p.getString(PREF_DXVK_ASYNC, "gpl_async");
        boolean tbdr = p.getBoolean(PREF_TBDR_SAFE, true);
        boolean hud = p.getBoolean(PREF_FPS_HUD, false);
        boolean resIdx = p.getBoolean(PREF_RES_IDX_FIX, true);
        boolean thermal = p.getBoolean(PREF_THERMAL_ADAPTIVE, false);
        int frameQueue = p.getInt(PREF_FRAME_QUEUE, 1);
        String driver = p.getString(
                VulkanDriverManager.PREF_DRIVER_MODE, "auto");
        return MaliPreset.effectiveProfile(
                MaliPreset.matchesLow(gfx, res, aspect, interlaced,
                        dxvk, async, tbdr, fps, shader, vram, hud,
                        resIdx, thermal, frameQueue, driver),
                MaliPreset.matchesMali(gfx, res, aspect, interlaced,
                        dxvk, async, tbdr, fps, shader, vram, hud,
                        resIdx, thermal, frameQueue, driver),
                MaliPreset.matchesHigh(gfx, res, aspect, interlaced,
                        dxvk, async, tbdr, fps, shader, vram, hud,
                        resIdx, thermal, frameQueue, driver));
    }

    /** Profile name to display. Same as the effective profile,
     *  except the cycle's custom step: it only relabels (the
     *  high values stay in effect), so the effective profile
     *  still reads high and the tap would look like it did
     *  nothing. A stored custom label therefore displays
     *  Personalizado until the next tap applies a preset (which
     *  overwrites the label). Display only: the cycle itself
     *  keeps deciding from effectiveHeroProfile. */
    private String displayHeroProfile(SharedPreferences p) {
        if (MaliPreset.PROFILE_CUSTOM.equals(
                p.getString(PREF_HERO_PROFILE, MaliPreset.PROFILE_MALI))) {
            return MaliPreset.PROFILE_CUSTOM;
        }
        return effectiveHeroProfile(p);
    }

    private void updateHero(SharedPreferences p) {
        if (heroProfileBtn == null) return;
        String profile = displayHeroProfile(p);
        int name = MaliPreset.PROFILE_LOW.equals(profile) ? R.string.hero_profile_low
                : MaliPreset.PROFILE_HIGH.equals(profile) ? R.string.hero_profile_high
                : MaliPreset.PROFILE_CUSTOM.equals(profile) ? R.string.hero_profile_custom
                : R.string.hero_profile_mid;
        int rec = MaliPreset.PROFILE_LOW.equals(profile) ? R.string.hero_profile_rec_low
                : MaliPreset.PROFILE_HIGH.equals(profile) ? R.string.hero_profile_rec_high
                : MaliPreset.PROFILE_CUSTOM.equals(profile) ? 0
                : R.string.hero_profile_rec_mid;
        int heroFps = FpsCap.normalize(p.getInt(PREF_FPS, defaultFps()));
        String heroRes = p.getString(PREF_RES, defaultRes());
        String heroMode = "on".equals(p.getString(PREF_INTERLACED, "auto"))
                ? "Interlaced" : "Progressive";
        /* Livre is cap 0 internally; never render it as "0 FPS". */
        String summary = heroFps == 0
                ? getString(R.string.hero_profile_summary_free, heroRes, heroMode)
                : getString(R.string.hero_profile_summary, heroRes, heroMode, heroFps);
        heroProfileBtn.setText(twoLineText(getString(name),
                rec != 0 ? summary + "  ·  " + getString(rec) : summary,
                14f, 10f, COL_TEXT));
        boolean all = p.getBoolean(PREF_JIT_PRECOMPILE_ALL, false);
        updateHeroMusicButton(p);
        heroCacheBtn.setText(twoLineText(
                "◈  " + getString(R.string.hero_cache_pdata),
                getString(all ? R.string.opt_on : R.string.opt_off)
                        + " · " + getString(R.string.qcap_pdata),
                13f, 10f, COL_TEXT));
        String shortDrv = shortDriverName(p);
        if (heroDriverPill != null) {
            heroDriverPill.setText(getString(R.string.hero_driver_pill, shortDrv));
        }
        // Cache sizes come from the background snapshot only; this
        // method runs on every tap and must not touch the disk.
        CacheSizes cs = cacheSizesNow();
        if (heroCachePill != null) {
            heroCachePill.setText(getString(R.string.hero_cache_pill,
                    cs == null ? getString(R.string.status_cache_measuring)
                            : cacheSizeLabel(cs.opt)));
        }
        // J hero/card + rail footer, from the same live values.
        if (jklHeroEyebrow != null && cs != null) jklHeroEyebrow.setText(getString(
                cs.opt > 0 ? R.string.jkl_hero_eyebrow_cache
                        : R.string.jkl_hero_eyebrow_tape,
                BuildConfig.VERSION_NAME));
        if (jklDriverSub != null) jklDriverSub.setText(getString(
                R.string.jkl_driver_sub,
                driverModeLabel(p), shortDrv));
        if (jklRailFoot != null) jklRailFoot.setText(
                "Mali-G57 \u00B7 DXVK "
                        + p.getString(PREF_DXVK_VER, "3.2.1"));
        if (settingsPresetPill != null) {
            settingsPresetPill.setText(
                    getString(R.string.settings_preset_pill, getString(name)));
        }
        if (settingsProfileName != null) settingsProfileName.setText(getString(name));
        if (settingsProfileSummary != null) settingsProfileSummary.setText(summary);
    }

    /** Short driver name shown in the hero pill, the rail footer
     *  and the model subtitles ("PanVK FristOneRR v4.0.1"). Display
     *  only: same mapping the hero pill always used. */
    private String shortDriverName(SharedPreferences p) {
        String mode = p.getString(VulkanDriverManager.PREF_DRIVER_MODE, "auto");
        VulkanDriverManager.CustomDriver sel =
                VulkanDriverManager.findSelected(this, p);
        return VulkanDriverManager.MODE_TURNIP_GEN8.equals(mode) ? "Turnip Gen8 V39"
                : VulkanDriverManager.MODE_TURNIP27.equals(mode) ? "Turnip v27 R3"
                : "turnip".equals(mode) ? "Turnip v26 R8"
                : VulkanDriverManager.MODE_QUALCOMM_886.equals(mode) ? "Qualcomm v886.6"
                : VulkanDriverManager.MODE_QUALCOMM_891.equals(mode) ? "Qualcomm v891.17"
                : "system".equals(mode) ? "System"
                : VulkanDriverManager.MODE_BUNDLED_FRIST.equals(mode) ? "PanVK FristOneRR v4.0.1"
                : VulkanDriverManager.MODE_BUNDLED_FRIST370.equals(mode) ? "PanVK FristOneRR v3.7.0 teste"
                : VulkanDriverManager.MODE_BUNDLED_RC17.equals(mode) ? "PanVK rc17"
                : VulkanDriverManager.MODE_PANVK_JIM.equals(mode) ? "PanVK Jim r11"
                : VulkanDriverManager.MODE_MALISX2_VALKYRIE.equals(mode) ? "malisx2 Valkyrie"
                : "auto".equals(mode) && adrenoGeneration() == 8 ? "Turnip Gen8 V39"
                : "auto".equals(mode) && adrenoGeneration() == 6 ? "Turnip"
                : "auto".equals(mode) && adrenoGeneration() != 0 ? "Auto"
                : sel != null ? (sel.name.contains("PanVK") ? "PanVK" : sel.name)
                : VulkanDriverManager.findPanVk(this) != null ? "PanVK"
                : !VulkanDriverManager.hasImportedDriver(this) ? "PanVK FristOneRR v4.0.1" : "Auto";
    }

    /** First half of the model subtitle "Auto · PanVK ...": the
     *  driver mode family (Auto, Turnip, PanVK, ...). Display only. */
    private String driverModeLabel(SharedPreferences p) {
        String mode = p.getString(VulkanDriverManager.PREF_DRIVER_MODE, "auto");
        if ("auto".equals(mode)) return "Auto";
        if (VulkanDriverManager.MODE_TURNIP_GEN8.equals(mode)
                || VulkanDriverManager.MODE_TURNIP27.equals(mode)
                || "turnip".equals(mode)) return "Turnip";
        if (VulkanDriverManager.MODE_QUALCOMM_886.equals(mode)
                || VulkanDriverManager.MODE_QUALCOMM_891.equals(mode))
            return "Qualcomm";
        if ("system".equals(mode)) return "System";
        if (VulkanDriverManager.MODE_MALISX2_VALKYRIE.equals(mode))
            return "Valkyrie";
        if (VulkanDriverManager.MODE_BUNDLED_FRIST.equals(mode)
                || VulkanDriverManager.MODE_BUNDLED_FRIST370.equals(mode)
                || VulkanDriverManager.MODE_BUNDLED_RC17.equals(mode)
                || VulkanDriverManager.MODE_PANVK_JIM.equals(mode))
            return "PanVK";
        return getString(R.string.hero_profile_custom);
    }

    /** Stored music volume, clamped to the dock button's steps. */
    private int musicVolumePct(SharedPreferences p) {
        int pct = p.getInt(PREF_MUSIC_VOLUME, 100);
        return pct == 75 || pct == 50 || pct == 25 || pct == 0 ? pct : 100;
    }

    private void updateHeroMusicButton(SharedPreferences p) {
        if (heroMusicBtn == null) return;
        int pct = musicVolumePct(p);
        heroMusicBtn.setText(twoLineText(
                "\u266a  " + pct + "% · " + getString(R.string.hero_music),
                getString(R.string.hero_music_volume_desc, pct),
                13f, 9f, COL_TEXT));
        heroMusicBtn.setContentDescription(
                getString(R.string.hero_music_volume_desc, pct));
    }

    /** Each tap lowers the launcher music one step
     *  (100 -> 75 -> 50 -> 25 -> 0 -> 100), applies live to the
     *  piano+wind layers and persists. Background, music track
     *  and system stream volume are untouched. */
    private void cycleMusicVolume() {
        SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
        int cur = musicVolumePct(p);
        int next = cur == 100 ? 75 : cur == 75 ? 50
                : cur == 50 ? 25 : cur == 25 ? 0 : 100;
        p.edit().putInt(PREF_MUSIC_VOLUME, next).apply();
        if (ambientAudio != null) {
            ambientAudio.setUserVolumeScale(next / 100f);
        }
        updateHeroMusicButton(p);
    }

    private void cycleHeroProfile() {
        SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
        /* Cycle from the profile actually in effect:
         * low -> mid (proven G99) -> high -> custom -> low.
         * While diverged (Custom values -- fresh install or a
         * manual change) one tap applies the proven mid preset,
         * instead of landing elsewhere first because the stored
         * label still said something else. */
        String next = MaliPreset.nextProfile(effectiveHeroProfile(p),
                p.getString(PREF_HERO_PROFILE, MaliPreset.PROFILE_MALI));
        p.edit().putString(PREF_HERO_PROFILE, next).apply();
        if (MaliPreset.PROFILE_MALI.equals(next)) {
            applyMaliG99Preset();
        } else if (MaliPreset.PROFILE_LOW.equals(next)) {
            applyMaliLevelPreset(true);
        } else if (MaliPreset.PROFILE_HIGH.equals(next)) {
            applyMaliLevelPreset(false);
        } else {
            updateSettingButtons();
            if (status != null) status.setText(R.string.hero_profile_custom_hint);
        }
    }

    /** One-tap low/high Mali levels (1.0.0). Same contract as the
     *  proven mid preset: explicit tap only, writes only existing
     *  preferences, everything stays adjustable afterwards and any
     *  manual change moves the hero label to Custom. Only the
     *  Helio G99 (mid) was phone-tested; these levels carry no
     *  FPS promise. */
    private void applyMaliLevelPreset(boolean low) {
        SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
        p.edit()
            .putString(PREF_HERO_PROFILE, low
                    ? MaliPreset.PROFILE_LOW : MaliPreset.PROFILE_HIGH)
            .putString(PREF_PRESET, low
                    ? MaliPreset.L_GFX_PRESET : MaliPreset.H_GFX_PRESET)
            .putString(PREF_RES, low
                    ? MaliPreset.L_RES : MaliPreset.H_RES)
            .putString(PREF_ASPECT, low
                    ? MaliPreset.L_ASPECT : MaliPreset.H_ASPECT)
            .putString(PREF_INTERLACED, low
                    ? MaliPreset.L_INTERLACED : MaliPreset.H_INTERLACED)
            .putString(PREF_DXVK_VER, low
                    ? MaliPreset.L_DXVK_VER : MaliPreset.H_DXVK_VER)
            .putString(PREF_DXVK_ASYNC, low
                    ? MaliPreset.L_DXVK_ASYNC : MaliPreset.H_DXVK_ASYNC)
            .putBoolean(PREF_TBDR_SAFE, low
                    ? MaliPreset.L_TBDR_SAFE : MaliPreset.H_TBDR_SAFE)
            .putInt(PREF_FPS, low ? MaliPreset.L_FPS : MaliPreset.H_FPS)
            .putString(PREF_SHADER_THREADS, low
                    ? MaliPreset.L_SHADER_THREADS
                    : MaliPreset.H_SHADER_THREADS)
            .putString(PREF_VRAM_MB, low
                    ? MaliPreset.L_VRAM_MB : MaliPreset.H_VRAM_MB)
            .putBoolean(PREF_FPS_HUD, low
                    ? MaliPreset.L_FPS_HUD : MaliPreset.H_FPS_HUD)
            .putBoolean(PREF_RES_IDX_FIX, low
                    ? MaliPreset.L_RES_IDX_FIX : MaliPreset.H_RES_IDX_FIX)
            .putBoolean(PREF_THERMAL_ADAPTIVE, low
                    ? MaliPreset.L_THERMAL : MaliPreset.H_THERMAL)
            .putInt(PREF_FRAME_QUEUE, low
                    ? MaliPreset.L_FRAME_QUEUE : MaliPreset.H_FRAME_QUEUE)
            .putString(VulkanDriverManager.PREF_DRIVER_MODE, low
                    ? MaliPreset.L_DRIVER : MaliPreset.H_DRIVER)
            .apply();
        updateSettingButtons();
        if (status != null) status.setText(low
                ? R.string.hero_profile_low_applied
                : R.string.hero_profile_high_applied);
    }

    /** One-tap Mali Helio G99 preset (explicit tap only; never auto-applied,
     *  so it never overrides an explicit user choice). Writes only
     *  existing preferences (MaliPreset holds the values; the
     *  samplerAnisotropy=1 / samplerLodBias=0.00 part has no
     *  preference and comes from the native Mali block for the
     *  DXVK 3.2.1 this preset selects since 6.0.4).
     *  Everything stays adjustable afterwards in the normal
     *  setting buttons; any later manual change moves the hero
     *  label to Custom (effectiveHeroProfile). */
    private void applyMaliG99Preset() {
        SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
        p.edit()
            .putString(PREF_HERO_PROFILE, MaliPreset.PROFILE_MALI)
            .putString(PREF_PRESET, MaliPreset.GFX_PRESET)
            .putString(PREF_RES, MaliPreset.RES)
            .putString(PREF_ASPECT, MaliPreset.ASPECT)
            .putString(PREF_INTERLACED, MaliPreset.INTERLACED)
            .putString(PREF_DXVK_VER, MaliPreset.DXVK_VER)
            .putString(PREF_DXVK_ASYNC, MaliPreset.DXVK_ASYNC)
            .putBoolean(PREF_TBDR_SAFE, MaliPreset.TBDR_SAFE)
            .putInt(PREF_FPS, MaliPreset.FPS)
            .putString(PREF_SHADER_THREADS, MaliPreset.SHADER_THREADS)
            .putString(PREF_VRAM_MB, MaliPreset.VRAM_MB)
            .putBoolean(PREF_FPS_HUD, MaliPreset.FPS_HUD)
            .putBoolean(PREF_RES_IDX_FIX, MaliPreset.RES_IDX_FIX)
            .putBoolean(PREF_THERMAL_ADAPTIVE, MaliPreset.THERMAL)
            .putInt(PREF_FRAME_QUEUE, MaliPreset.FRAME_QUEUE)
            .putString(VulkanDriverManager.PREF_DRIVER_MODE,
                    MaliPreset.DRIVER)
            .apply();
        updateSettingButtons();
        if (status != null) status.setText(R.string.mali_g99_preset_applied);
    }

    private void cycleDriver() {
        SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
        List<String> modes = new ArrayList<>();
        modes.add("auto");
        // Adreno options (1.0.13, Gen8 V39 added 1.0.15): bundled
        // Turnips first, then the
        // import-only Qualcomm slots (proprietary, never bundled;
        // selecting one without a matching import falls back,
        // logged, at launch). All four are native-gated to Adreno:
        // on Mali they fall back to the FristOneRR chain.
        modes.add(VulkanDriverManager.MODE_TURNIP_GEN8);
        modes.add(VulkanDriverManager.MODE_TURNIP27);
        modes.add("turnip");
        modes.add(VulkanDriverManager.MODE_QUALCOMM_886);
        modes.add(VulkanDriverManager.MODE_QUALCOMM_891);
        modes.add("system");
        modes.add(VulkanDriverManager.MODE_BUNDLED_FRIST);
        // Test option (2026-12-27): pre-Kraid FristOneRR v3.7.0,
        // explicit only, right after the v4.0.1 default it A/Bs
        // against; Auto and the rc17 fallback are unchanged.
        modes.add(VulkanDriverManager.MODE_BUNDLED_FRIST370);
        modes.add(VulkanDriverManager.MODE_BUNDLED_RC17);
        // Mali options (1.0.15): explicit only, never the default;
        // native-gated to Mali, logged FristOneRR fallback. The
        // malisx2 entry is experimental (may draw nothing without
        // guest-address memory; see VulkanDriverManager).
        modes.add(VulkanDriverManager.MODE_PANVK_JIM);
        modes.add(VulkanDriverManager.MODE_MALISX2_VALKYRIE);
        for (VulkanDriverManager.CustomDriver d : VulkanDriverManager.list(this)) {
            modes.add("custom:" + d.id);
        }
        String cur = p.getString(VulkanDriverManager.PREF_DRIVER_MODE, "auto");
        int idx = modes.indexOf(cur);
        String next = modes.get((idx + 1) % modes.size());
        p.edit().putString(VulkanDriverManager.PREF_DRIVER_MODE, next).apply();
        updateSettingButtons();
    }

    private String cacheSizeLabel(long bytes) {
        if (bytes <= 0L) return getString(R.string.status_jit_cache_empty);
        if (bytes < 1024L) return bytes + " B";
        if (bytes < 1024L * 1024L) {
            return String.format(Locale.ROOT, "%.1f KB", bytes / 1024.0);
        }
        return String.format(Locale.ROOT, "%.1f MB", bytes / (1024.0 * 1024.0));
    }

    /** The Launcher instance currently alive, for conversion
     *  callbacks that outlive an Activity recreation. */
    private static Launcher cutsceneOwner() {
        java.lang.ref.WeakReference<Launcher> ref = cutsceneUiOwner;
        Launcher owner = ref != null ? ref.get() : null;
        return owner != null && !owner.isDestroyed() ? owner : null;
    }

    /** Re-show the converting state on this instance: Play and
     *  Converter disabled, Cancel visible (disabled once a
     *  cancel is already requested), progress in button+status.
     *  Called on create/resume/refresh/setBusy paths so leaving
     *  and returning -- or a full Activity recreation -- during
     *  a conversion can never re-enable Play or lose Cancel. */
    private void showCutsceneConvertingUi() {
        if (!cutsceneConverting || isDestroyed()) return;
        cutsceneUiOwner = new java.lang.ref.WeakReference<>(this);
        if (play != null) play.setEnabled(false);
        CutsceneNative engine = cutsceneEngine;
        boolean cancelling = engine != null && engine.cancelRequested();
        String file = cutsceneCurrentFile;
        String msg = cancelling
                ? getString(R.string.cutscene_cancelling)
                : getString(R.string.cutscene_converting,
                        file != null ? file : "",
                        Math.max(0, cutsceneCurrentPercent));
        if (convertCutscenesBtn != null) {
            convertCutscenesBtn.setEnabled(false);
            convertCutscenesBtn.setText(msg);
            restyleSettingRows();
        }
        setCutsceneCancelVisible(true);
        if (status != null) status.setText(msg);
    }

    /** Label carries the live counts: captured WMVs waiting,
     *  MP4s ready, known-missing cutscenes not captured yet.
     *  While converting it re-shows the converting state
     *  instead (recreation/resume path). */
    private void updateCutsceneButton() {
        if (cutsceneConverting) { showCutsceneConvertingUi(); return; }
        if (convertCutscenesBtn == null) return;
        // The scan lists the user folder (FUSE) and parses the
        // missing-videos list: run it on a worker thread so onResume
        // never blocks the UI behind a directory listing.
        if (cutsceneScanBusy) { cutsceneScanAgain = true; return; }
        cutsceneScanBusy = true;
        final File user = userDir(this);
        Thread t = new Thread(() -> {
            CutsceneConverter.Status st = null;
            try {
                st = CutsceneConverter.scan(user);
            } catch (Throwable ignored) { }
            final CutsceneConverter.Status res = st;
            ui.post(() -> {
                cutsceneScanBusy = false;
                if (isFinishing() || isDestroyed()) return;
                if (cutsceneConverting) {
                    showCutsceneConvertingUi();
                } else if (res != null && convertCutscenesBtn != null) {
                    convertCutscenesBtn.setText(getString(
                            R.string.btn_convert_cutscenes,
                            res.pending.size(), res.ready, res.missing));
                    convertCutscenesBtn.setEnabled(!uiBusy && !updateBusy);
                    restyleSettingRows();
                }
                if (cutsceneScanAgain) {
                    cutsceneScanAgain = false;
                    updateCutsceneButton();
                }
            });
        }, "cutscene-scan");
        t.setDaemon(true);
        t.start();
    }

    private void convertCutscenes() {
        if (cutsceneConverting) { showCutsceneConvertingUi(); return; }
        final File user = userDir(this);
        CutsceneConverter.Status st = CutsceneConverter.scan(user);
        if (st.pending.isEmpty()) {
            status.setText(R.string.cutscene_nothing_pending);
            updateCutsceneButton();
            return;
        }
        final CutsceneNative engine = new CutsceneNative();
        if (!engine.available()) {
            // Fail-loud: no engine in this build, nothing touched.
            status.setText(R.string.cutscene_engine_missing);
            updateCutsceneButton();
            return;
        }
        // Reset on the UI thread before the Cancel button can be
        // tapped, so a fast cancel is never erased by the worker.
        engine.resetCancel();
        cutsceneEngine = engine;
        cutsceneCurrentFile = st.pending.get(0).getName();
        cutsceneCurrentPercent = 0;
        cutsceneConverting = true;
        showCutsceneConvertingUi();
        new Thread(() -> {
            CutsceneConverter.Result r = CutsceneConverter.convertAll(
                    user, engine, (name, percent) -> {
                        // Static progress first: if the Activity is
                        // being recreated right now, the new
                        // instance re-shows this from onResume.
                        if (cutsceneEngine != engine) return;
                        cutsceneCurrentFile = name;
                        cutsceneCurrentPercent = percent;
                        Launcher owner = cutsceneOwner();
                        if (owner != null) owner.ui.post(
                                owner::showCutsceneConvertingUi);
                    });
            if (r.alreadyRunning) {
                // Another batch owns the static state (defence in
                // depth; the UI gate should prevent this): never
                // clear its flag/engine or hide its Cancel.
                Launcher owner = cutsceneOwner();
                if (owner != null) owner.ui.post(
                        owner::showCutsceneConvertingUi);
                return;
            }
            // Clear only our own state, before posting: a recreated
            // Activity resuming in between already sees "done" and
            // refresh() may re-enable Play legitimately.
            if (cutsceneEngine == engine) {
                cutsceneConverting = false;
                cutsceneEngine = null;
                cutsceneCurrentFile = null;
                cutsceneCurrentPercent = 0;
            }
            Launcher owner = cutsceneOwner();
            if (owner == null) return; // next instance refreshes itself
            owner.ui.post(() -> {
                // Resolve the live instance at execution time: a
                // recreation between post and run must receive the
                // finish (Play back on, Cancel hidden), not the
                // destroyed instance the post was queued through.
                Launcher target = cutsceneOwner();
                if (target == null) return;
                if (cutsceneConverting) {
                    // A new batch started meanwhile; don't clobber it.
                    target.showCutsceneConvertingUi();
                    return;
                }
                target.setCutsceneCancelVisible(false);
                String msg = r.cancelled
                        ? target.getString(R.string.cutscene_cancelled,
                                r.converted + r.alreadyReady)
                        : target.getString(R.string.cutscene_done,
                                r.converted + r.alreadyReady, r.failed);
                if (r.firstFailure != null) msg += " — " + r.firstFailure;
                target.updateCutsceneButton();
                target.refresh(); // re-enables Play (gated on install)
                target.status.setText(msg);
            });
        }, "cutscene-convert").start();
    }

    /** Cancel button row is only visible while converting. */
    private void setCutsceneCancelVisible(boolean visible) {
        if (cancelCutscenesBtn == null) return;
        cancelCutscenesBtn.setVisibility(
                visible ? View.VISIBLE : View.GONE);
        // Visible while converting, but stays disabled once a
        // cancel is already in flight (also after recreation).
        CutsceneNative engine = cutsceneEngine;
        cancelCutscenesBtn.setEnabled(visible && cutsceneConverting
                && (engine == null || !engine.cancelRequested()));
        View rowBox = settingRowContainers.get(cancelCutscenesBtn);
        if (rowBox != null) rowBox.setVisibility(
                visible ? View.VISIBLE : View.GONE);
    }

    private void cancelCutsceneConversion() {
        CutsceneNative engine = cutsceneEngine;
        if (!cutsceneConverting || engine == null) return;
        // Cooperative: the native loop/waits check the flag and
        // unwind with cleanup; the finish callback above then
        // hides this button and re-enables Play. WMV is kept and
        // the .part discarded by CutsceneConverter.
        if (cancelCutscenesBtn != null)
            cancelCutscenesBtn.setEnabled(false);
        status.setText(R.string.cutscene_cancelling);
        engine.cancel();
    }

    private void updateJitCacheButton() {
        // Sizes come from the background snapshot (refreshCacheSizes);
        // this only renders it, so no recursive dirSize ever runs on
        // the main thread (the jit cache is ~1.9 GB of FUSE files).
        renderCacheSizes();
        refreshCacheSizes(null);
    }

    private interface CacheSource {
        InputStream open() throws Exception;
        long size();
        String label();
    }

    private static final class CountingInputStream extends FilterInputStream {
        long count;
        CountingInputStream(InputStream in) { super(in); }
        @Override public int read() throws IOException {
            int n = super.read();
            if (n >= 0) count++;
            return n;
        }
        @Override public int read(byte[] b, int off, int len) throws IOException {
            int n = super.read(b, off, len);
            if (n > 0) count += n;
            return n;
        }
    }

    /** Optimized cache size (jit_cache + dxvk269_cache): the measured
     *  snapshot when there is one, otherwise a direct measure. Only
     *  call from a background thread or a waiter of
     *  refreshCacheSizes (UI dialogs use cacheSizesNow/refresh). */
    private long optimizedCacheBytes() {
        CacheSizes s = cacheSizesNow();
        if (s != null) return s.opt;
        return dirSize(jitCacheDir(this)) + dirSize(new File(userDir(this), "dxvk269_cache"));
    }

    private File findDownloadCacheZip() {
        Set<String> seen = new LinkedHashSet<>();
        List<File> candidates = new ArrayList<>();
        try {
            File pub = Environment.getExternalStoragePublicDirectory(Environment.DIRECTORY_DOWNLOADS);
            if (pub != null) candidates.add(new File(pub, CACHE_ZIP_NAME));
        } catch (Exception ignored) { }
        try {
            File root = Environment.getExternalStorageDirectory();
            if (root != null) {
                candidates.add(new File(new File(root, "Download"), CACHE_ZIP_NAME));
                candidates.add(new File(new File(root, "Downloads"), CACHE_ZIP_NAME));
            }
        } catch (Exception ignored) { }
        for (File f : candidates) {
            if (f == null || !seen.add(f.getAbsolutePath())) continue;
            try {
                if (f.isFile() && f.canRead() && f.length() > 0L) return f;
            } catch (Exception ignored) { }
        }
        return null;
    }

    /** A usable JIT cache payload: a real overlay cache file, not just
     *  sweep bookkeeping. The old "jit_cache dir is non-empty" test let
     *  a lone precompile_all.state/.progress/.cancel (or a tiny cache
     *  from a crashed first boot) block the embedded cache forever,
     *  which read as "the embedded cache does not work". */
    private boolean hasUsableJitCache() {
        File[] files = jitCacheDir(this).listFiles();
        if (files == null) return false;
        for (File f : files) {
            if (f == null || !f.isFile()) continue;
            String n = f.getName();
            if (n.startsWith("re2jit-") && n.endsWith(".bin")
                    && !n.contains("-aot-") && f.length() > 1024L * 1024L) {
                return true;
            }
        }
        return false;
    }

    /** Auto-import attempts are remembered with a timestamp so a bad
     *  bundle is not retried on every launch -- but not forever: a
     *  failure (no space then, fixed now), a user cancel (sticky: it
     *  must not restart on the next onResume), or a new app version
     *  gets a fresh attempt after 30 minutes. A recorded success
     *  ("signature|ok|timestamp") blocks that exact bundle for good:
     *  its payload may sit between the 64 KiB import threshold and
     *  the 1 MiB usable threshold, and re-extracting it every launch
     *  would never change that. Legacy values without a timestamp
     *  never block. */
    private boolean autoAttemptBlocked(String signature) {
        String prev = getSharedPreferences(PREFS, MODE_PRIVATE)
                .getString(PREF_CACHE_ZIP_ATTEMPT, "");
        if (prev == null || !prev.startsWith(signature + "|")) return false;
        String rest = prev.substring(signature.length() + 1);
        if (rest.startsWith("ok|")) return true;
        try {
            long at = Long.parseLong(rest);
            return System.currentTimeMillis() - at < 30L * 60L * 1000L;
        } catch (Exception e) {
            return false;
        }
    }

    private boolean hasRecordedCacheImportOk() {
        return getSharedPreferences(PREFS, MODE_PRIVATE)
                .getLong(PREF_CACHE_IMPORT_OK, 0L) > 0L;
    }

    private void recordCacheImportOk(String autoSignature) {
        SharedPreferences.Editor e = getSharedPreferences(PREFS, MODE_PRIVATE).edit()
                .putLong(PREF_CACHE_IMPORT_OK, System.currentTimeMillis());
        if (autoSignature != null) {
            e.putString(PREF_CACHE_ZIP_ATTEMPT,
                    autoSignature + "|ok|" + System.currentTimeMillis());
        }
        e.apply();
    }

    /** Embedded ready-made cache: when the APK carries
     *  assets/re7_mali_cache.zip (fetched by CI, never committed) and
     *  there is no usable JIT cache payload, extract it through the
     *  same staging/rollback import as a picked ZIP, so a fresh install
     *  starts with a warm cache and no external file. */
    private boolean maybeAutoImportEmbeddedCache() {
        // updateBusy: shares status/bar/cancelBtn with the
        // updater; skip silently, next onResume retries.
        if (cacheImporting || importer != null || saveProfileBusy
                || updateBusy || cacheClearRunning)
            return false;
        if (hasUsableJitCache() || hasRecordedCacheImportOk()) return false;
        long assetSize = -1L;
        try {
            String[] assets = getAssets().list("");
            boolean found = false;
            if (assets != null) {
                for (String name : assets) if (CACHE_ZIP_NAME.equals(name)) { found = true; break; }
            }
            if (!found) return false;
            try (android.content.res.AssetFileDescriptor fd = getAssets().openFd(CACHE_ZIP_NAME)) {
                assetSize = fd.getLength();
            } catch (Exception ignored) {
                // Compressed asset: length unknown, progress falls back to MB.
            }
        } catch (Exception e) {
            return false;
        }
        String signature = "embedded|v" + BuildConfig.VERSION_CODE + "|" + assetSize;
        if (autoAttemptBlocked(signature)) return false;
        final long size = assetSize;
        cacheImportEmbedded = true;
        // Overwrite is confirmed only for junk JIT: no usable payload
        // (checked above), so replacing sweep bookkeeping / a stub
        // cache loses nothing. The DXVK cache is a different story --
        // it can be warm from real gameplay while the JIT side is a
        // stub -- so the bundled dxvk269_cache never replaces a
        // non-empty existing one on this automatic path.
        startCacheImport(new CacheSource() {
            @Override public InputStream open() throws Exception { return getAssets().open(CACHE_ZIP_NAME); }
            @Override public long size() { return size; }
            @Override public String label() { return CACHE_ZIP_NAME; }
        }, true, signature, true);
        if (!cacheImporting) cacheImportEmbedded = false;
        return cacheImporting;
    }

    /** Startup fast path requested for a ready-made Mali cache: only when both
     *  cache folders are empty, so an existing cache is never replaced silently.
     *  Scoped storage may hide Download/ from a direct File check on modern
     *  Android; the manual document picker below is the reliable fallback. */
    private boolean maybeAutoImportDownloadCache() {
        if (cacheImporting || importer != null || saveProfileBusy
                || updateBusy || cacheClearRunning)
            return false;
        if (hasUsableJitCache() || hasRecordedCacheImportOk()) return false;
        // Non-recursive existence checks only (this runs on the UI
        // thread in onResume; dirSize over a warm DXVK cache walks
        // thousands of FUSE entries).
        if (dirHasEntries(new File(userDir(this), "dxvk269_cache"))) return false;
        File zip = findDownloadCacheZip();
        if (zip == null) return false;
        String signature = zip.getAbsolutePath() + "|" + zip.length() + "|" + zip.lastModified();
        if (autoAttemptBlocked(signature)) return false;
        startCacheImport(new CacheSource() {
            @Override public InputStream open() throws Exception { return new FileInputStream(zip); }
            @Override public long size() { return zip.length(); }
            @Override public String label() { return CACHE_ZIP_NAME; }
        }, dirHasEntries(jitCacheDir(this)), signature, true);
        return true;
    }

    /** True when {@code dir} (or the file itself) exists and has at
     *  least one entry. O(1)-ish: lists one directory, never recurses. */
    private static boolean dirHasEntries(File dir) {
        if (dir == null) return false;
        if (dir.isFile()) return dir.length() > 0L;
        if (!dir.isDirectory()) return false;
        String[] list = dir.list();
        return list != null && list.length > 0;
    }

    private void pickCacheZip() {
        if (blockIfUpdateBusy()) return;
        if (cacheImporting || importer != null || saveProfileBusy) return;
        Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT);
        i.addCategory(Intent.CATEGORY_OPENABLE);
        i.setType("*/*");
        i.putExtra(Intent.EXTRA_MIME_TYPES,
                new String[] { "application/zip", "application/x-zip-compressed", "application/octet-stream" });
        try {
            startActivityForResult(i, PICK_CACHE);
        } catch (Exception e) {
            status.setText(getString(R.string.status_cache_import_failed, String.valueOf(e.getMessage())));
        }
    }

    private long queryDocumentSize(Uri uri) {
        try (Cursor c = getContentResolver().query(uri,
                new String[] { OpenableColumns.SIZE }, null, null, null)) {
            if (c != null && c.moveToFirst() && !c.isNull(0)) return c.getLong(0);
        } catch (Exception ignored) { }
        return -1L;
    }

    private String queryDocumentName(Uri uri) {
        try (Cursor c = getContentResolver().query(uri,
                new String[] { OpenableColumns.DISPLAY_NAME }, null, null, null)) {
            if (c != null && c.moveToFirst() && !c.isNull(0)) {
                String name = c.getString(0);
                if (name != null && !name.isEmpty()) return name;
            }
        } catch (Exception ignored) { }
        String last = uri.getLastPathSegment();
        return last != null && !last.isEmpty() ? last : CACHE_ZIP_NAME;
    }

    private void confirmAndImportCache(Uri uri) {
        if (blockIfUpdateBusy()) return;
        if (saveProfileBusy) {
            status.setText(R.string.save_profile_busy);
            return;
        }
        CacheSource source = new CacheSource() {
            @Override public InputStream open() throws Exception {
                InputStream in = getContentResolver().openInputStream(uri);
                if (in == null) throw new IOException(getString(R.string.status_cache_import_invalid));
                return in;
            }
            @Override public long size() { return queryDocumentSize(uri); }
            @Override public String label() { return queryDocumentName(uri); }
        };
        withCacheSizes(cs -> {
            long existing = cs.opt;
            if (isFinishing() || isDestroyed()) return;
            if (existing <= 0L) {
                startCacheImport(source, false, null, false);
                return;
            }
            new AlertDialog.Builder(this)
                    .setTitle(R.string.status_cache_import_confirm_title)
                    .setMessage(getString(R.string.status_cache_import_confirm_message,
                            cacheSizeLabel(existing)))
                    .setNegativeButton(android.R.string.cancel, (d, w) ->
                            status.setText(R.string.status_cache_import_cancelled))
                    .setPositiveButton(R.string.btn_import_optimized_cache, (d, w) ->
                            startCacheImport(source, true, null, false))
                    .show();
        });
    }


    /** Download the owner-uploaded ready-made cache from Google Drive, verify
     *  the ZIP, then run it through the exact same staging/rollback import as
     *  a manually picked file. Confirmation happens up front so a 283 MB
     *  download is never wasted on a cache the user does not want replaced. */
    private void confirmAndDownloadCache() {
        if (blockIfUpdateBusy()) return;
        if (cacheImporting || importer != null || saveProfileBusy) return;
        withCacheSizes(cs -> {
            long existing = cs.opt;
            if (isFinishing() || isDestroyed()) return;
            String message = existing > 0L
                    ? getString(R.string.status_cache_download_confirm_replace,
                            cacheSizeLabel(existing))
                    : getString(R.string.status_cache_download_confirm_message);
            new AlertDialog.Builder(this)
                    .setTitle(R.string.status_cache_download_confirm_title)
                    .setMessage(message)
                    .setNegativeButton(android.R.string.cancel, (d, w) ->
                            status.setText(R.string.status_cache_import_cancelled))
                    .setPositiveButton(R.string.btn_download_optimized_cache, (d, w) ->
                            startCacheDownload(existing > 0L))
                    .show();
        });
    }

    private void startCacheDownload(boolean overwriteConfirmed) {
        if (blockIfUpdateBusy()) return;
        if (cacheImporting || importer != null || cacheClearRunning) return;
        if (saveProfileBusy) {
            status.setText(R.string.save_profile_busy);
            return;
        }
        cacheImporting = true;
        cacheImportCancel = false;
        setBusy(true);
        bar.setIndeterminate(true);
        bar.setProgress(0);
        status.setText(R.string.status_cache_download_starting);
        new Thread(() -> {
            long extracted = -1L;
            Exception failure = null;
            File tmp = new File(getCacheDir(), CACHE_ZIP_NAME + ".download");
            try {
                downloadCacheZip(tmp);
                if (cacheImportCancel) {
                    throw new IOException(getString(R.string.status_cache_import_cancelled));
                }
                ui.post(() -> {
                    if (cacheImporting) {
                        bar.setIndeterminate(true);
                        status.setText(R.string.status_cache_download_verifying);
                    }
                });
                verifyCacheArchive(tmp);
                if (cacheImportCancel) {
                    throw new IOException(getString(R.string.status_cache_import_cancelled));
                }
                final File zipFile = tmp;
                backupBeforeCacheImport();
                extracted = extractCacheZip(new CacheSource() {
                    @Override public InputStream open() throws Exception {
                        return new FileInputStream(zipFile);
                    }
                    @Override public long size() { return zipFile.length(); }
                    @Override public String label() { return CACHE_ZIP_NAME; }
                }, overwriteConfirmed, false);
            } catch (Exception e) {
                failure = e;
            } finally {
                cacheDownloadConnection = null;
                //noinspection ResultOfMethodCallIgnored
                tmp.delete();
            }
            final long doneBytes = extracted;
            final Exception error = failure;
            ui.post(() -> {
                boolean cancelled = cacheImportCancel;
                cacheImporting = false;
                if (isFinishing() || isDestroyed()) return;
                cacheImportCancel = false;
                bar.setIndeterminate(false);
                setBusy(false);
                updateJitCacheButton();
                refresh();
                ensureSaveProfilesAsync();
                runPendingAutoBackup();
                if (error == null) {
                    recordCacheImportOk(null);
                    status.setText(getString(R.string.status_cache_import_done,
                            String.format(Locale.ROOT, "%.1f", doneBytes / (1024.0 * 1024.0))));
                } else if (cancelled) {
                    status.setText(R.string.status_cache_import_cancelled);
                } else {
                    status.setText(getString(R.string.status_cache_download_failed,
                            String.valueOf(error.getMessage())));
                }
            });
        }, "cache-download").start();
    }

    /** Streams the Drive file to {@code dest}. Uses the usercontent endpoint
     *  with confirm=t (the large-file virus-scan interstitial bypass); if
     *  Drive still answers with an HTML interstitial, the confirm link/token
     *  and cookies from that page are followed once. Anything that is not a
     *  ZIP payload is rejected here with a clear error, before extraction. */
    private void downloadCacheZip(File dest) throws Exception {
        File dir = dest.getParentFile();
        if (dir != null && !dir.exists() && !dir.mkdirs()) {
            throw new IOException(getString(R.string.imp_write_failed, dir.getAbsolutePath()));
        }
        long available = new StatFs(dir.getAbsolutePath()).getAvailableBytes();
        if (available < CACHE_DOWNLOAD_EXPECTED_BYTES + 64L * 1024L * 1024L) {
            throw new IOException(getString(R.string.status_cache_import_no_space));
        }
        String url = "https://drive.usercontent.google.com/download?id="
                + CACHE_DRIVE_FILE_ID + "&export=download&confirm=t";
        String cookies = null;
        for (int attempt = 0; attempt < 5; attempt++) {
            HttpURLConnection conn = openDriveConnection(url, cookies);
            cacheDownloadConnection = conn;
            try {
                int code = conn.getResponseCode();
                String setCookies = collectCookies(conn);
                if (setCookies != null) cookies = setCookies;
                if (code >= 300 && code < 400) {
                    String location = conn.getHeaderField("Location");
                    if (location == null || !location.startsWith("https://")) {
                        throw new IOException(getString(R.string.status_cache_download_http, code));
                    }
                    url = location;
                    continue;
                }
                if (code != HttpURLConnection.HTTP_OK) {
                    throw new IOException(getString(R.string.status_cache_download_http, code));
                }
                String type = conn.getContentType();
                long length = conn.getContentLengthLong();
                if (length > MAX_CACHE_ZIP_BYTES) {
                    throw new IOException(getString(R.string.status_cache_import_too_large));
                }
                try (InputStream in = new BufferedInputStream(conn.getInputStream())) {
                    if (type != null && type.toLowerCase(Locale.ROOT).contains("text/html")) {
                        // Virus-scan / sign-in interstitial, not the file.
                        String html = readLimitedUtf8(in, 512 * 1024);
                        String next = driveConfirmUrl(html);
                        if (next == null) {
                            throw new IOException(getString(R.string.status_cache_download_not_zip));
                        }
                        url = next;
                        continue;
                    }
                    streamDownloadToFile(in, dest, length);
                    return;
                }
            } finally {
                conn.disconnect();
                if (cacheDownloadConnection == conn) cacheDownloadConnection = null;
            }
        }
        throw new IOException(getString(R.string.status_cache_download_not_zip));
    }

    private HttpURLConnection openDriveConnection(String url, String cookies) throws Exception {
        HttpURLConnection conn = (HttpURLConnection) new URL(url).openConnection();
        conn.setInstanceFollowRedirects(false); // manual: keep cookies across hops
        conn.setConnectTimeout(30_000);
        conn.setReadTimeout(60_000);
        conn.setRequestProperty("User-Agent", "Mozilla/5.0 (Linux; Android) ProjectBiohazard");
        conn.setRequestProperty("Accept", "application/zip,application/octet-stream,*/*");
        if (cookies != null && !cookies.isEmpty()) conn.setRequestProperty("Cookie", cookies);
        return conn;
    }

    private String collectCookies(HttpURLConnection conn) {
        StringBuilder sb = null;
        for (Map.Entry<String, List<String>> e : conn.getHeaderFields().entrySet()) {
            if (e.getKey() == null || !"Set-Cookie".equalsIgnoreCase(e.getKey())) continue;
            for (String v : e.getValue()) {
                if (v == null) continue;
                int semi = v.indexOf(';');
                String pair = (semi >= 0 ? v.substring(0, semi) : v).trim();
                if (pair.isEmpty()) continue;
                if (sb == null) sb = new StringBuilder();
                if (sb.length() > 0) sb.append("; ");
                sb.append(pair);
            }
        }
        return sb != null ? sb.toString() : null;
    }

    private String readLimitedUtf8(InputStream in, int maxBytes) throws IOException {
        byte[] buf = new byte[8192];
        java.io.ByteArrayOutputStream out = new java.io.ByteArrayOutputStream();
        int n;
        while (out.size() < maxBytes && (n = in.read(buf)) > 0) {
            out.write(buf, 0, Math.min(n, maxBytes - out.size()));
        }
        return new String(out.toByteArray(), StandardCharsets.UTF_8);
    }

    /** Extracts the confirm/download URL from a Drive interstitial page:
     *  either a full usercontent href or a bare confirm token. */
    private String driveConfirmUrl(String html) {
        if (html == null) return null;
        String unescaped = html.replace("&amp;", "&");
        int idx = unescaped.indexOf("drive.usercontent.google.com/download");
        if (idx >= 0) {
            int start = unescaped.lastIndexOf("https://", idx);
            int end = unescaped.indexOf('"', idx);
            if (start >= 0 && end > start) return unescaped.substring(start, end);
        }
        String token = null;
        int c = unescaped.indexOf("confirm=");
        if (c >= 0) {
            int start = c + "confirm=".length();
            int end = start;
            while (end < unescaped.length()) {
                char ch = unescaped.charAt(end);
                if (Character.isLetterOrDigit(ch) || ch == '-' || ch == '_') end++;
                else break;
            }
            if (end > start) token = unescaped.substring(start, end);
        }
        if (token == null || "t".equals(token)) return null;
        String uuid = null;
        int u = unescaped.indexOf("uuid=");
        if (u >= 0) {
            int start = u + "uuid=".length();
            int end = start;
            while (end < unescaped.length()) {
                char ch = unescaped.charAt(end);
                if (Character.isLetterOrDigit(ch) || ch == '-' || ch == '_') end++;
                else break;
            }
            if (end > start) uuid = unescaped.substring(start, end);
        }
        String url = "https://drive.usercontent.google.com/download?id="
                + CACHE_DRIVE_FILE_ID + "&export=download&confirm=" + token;
        if (uuid != null) url += "&uuid=" + uuid;
        return url;
    }

    private void streamDownloadToFile(InputStream in, File dest, long length) throws IOException {
        //noinspection ResultOfMethodCallIgnored
        dest.delete();
        long total = 0L;
        long shownTotal = length > 0L ? length : CACHE_DOWNLOAD_EXPECTED_BYTES;
        long lastProgressMs = 0L;
        byte[] buf = new byte[128 * 1024];
        boolean ok = false;
        try (OutputStream out = new FileOutputStream(dest)) {
            int n;
            while ((n = in.read(buf)) > 0) {
                if (cacheImportCancel) {
                    throw new IOException(getString(R.string.status_cache_import_cancelled));
                }
                total += n;
                if (total > MAX_CACHE_ZIP_BYTES) {
                    throw new IOException(getString(R.string.status_cache_import_too_large));
                }
                out.write(buf, 0, n);
                long now = System.currentTimeMillis();
                if (now - lastProgressMs >= 250L) {
                    lastProgressMs = now;
                    final long shown = total;
                    ui.post(() -> {
                        if (!cacheImporting) return;
                        String mb = String.format(Locale.ROOT, "%.1f", shown / (1024.0 * 1024.0));
                        int pct = (int) Math.min(99L, shown * 100L / shownTotal);
                        bar.setIndeterminate(false);
                        bar.setProgress((int) Math.min(1000L, shown * 1000L / shownTotal));
                        status.setText(getString(R.string.status_cache_download_progress, mb, pct));
                    });
                }
            }
            ok = true;
        } finally {
            if (!ok) {
                //noinspection ResultOfMethodCallIgnored
                dest.delete();
            }
        }
        if (cacheImportCancel) {
            //noinspection ResultOfMethodCallIgnored
            dest.delete();
            throw new IOException(getString(R.string.status_cache_import_cancelled));
        }
        if (total <= 0L || (length > 0L && total < length)) {
            //noinspection ResultOfMethodCallIgnored
            dest.delete();
            throw new IOException(getString(R.string.status_cache_download_incomplete));
        }
    }

    /** Pre-extraction verification of a downloaded cache archive: ZIP
     *  (PK signature, central directory readable) or TAR (the owner
     *  upload on Drive is a TAR named .zip -- CI converts it for the
     *  embedded asset, but the in-app download gets the raw file, so
     *  requiring PK here made the download button always fail).
     *  Every entry passes the same path rules the extractor enforces,
     *  and a real JIT cache payload file must be present. */
    private void verifyCacheArchive(File zip) throws IOException {
        boolean isTar;
        try (RandomAccessFile raf = new RandomAccessFile(zip, "r")) {
            if (raf.length() < 512L) {
                throw new IOException(getString(R.string.status_cache_download_not_zip));
            }
            byte[] head = new byte[512];
            raf.readFully(head);
            boolean isZip = head[0] == 'P' && head[1] == 'K' && head[2] == 3 && head[3] == 4;
            isTar = head[257] == 'u' && head[258] == 's' && head[259] == 't'
                    && head[260] == 'a' && head[261] == 'r';
            if (!isZip && !isTar) {
                throw new IOException(getString(R.string.status_cache_download_not_zip));
            }
        }
        if (isTar) {
            verifyCacheTar(zip);
            return;
        }
        int entries = 0;      // every ZIP entry scanned, skipped ones included
        int cacheEntries = 0; // entries the extractor would stage, dirs included
        int jitFiles = 0;
        boolean jitPayload = false;
        long total = 0L;
        Set<String> seenPaths = new HashSet<>();
        try (ZipFile zf = new ZipFile(zip)) {
            Enumeration<? extends ZipEntry> en = zf.entries();
            while (en.hasMoreElements()) {
                ZipEntry entry = en.nextElement();
                // Mirror extractCacheZip exactly: the whole archive gets the
                // large scanned-entries bound (a whole app-data ZIP skips
                // most entries), while only cache entries count against the
                // smaller extracted-entries bound.
                if (++entries > MAX_CACHE_ZIP_ENTRIES) {
                    throw new IOException(getString(R.string.status_cache_import_too_large));
                }
                String rel = normalizeCacheEntry(entry.getName());
                if (rel == null || "jit_cache/precompile_all.cancel".equals(rel)) continue;
                if (++cacheEntries > MAX_CACHE_ENTRIES) {
                    throw new IOException(getString(R.string.status_cache_import_too_large));
                }
                if (!seenPaths.add(rel)) {
                    throw new IOException(getString(R.string.status_cache_import_invalid));
                }
                if (entry.isDirectory() || rel.endsWith("/")) continue;
                long size = entry.getSize();
                if (size > MAX_CACHE_FILE_BYTES) {
                    throw new IOException(getString(R.string.status_cache_import_too_large));
                }
                if (size > 0L) {
                    total += size;
                    if (total > MAX_CACHE_EXTRACTED_BYTES) {
                        throw new IOException(getString(R.string.status_cache_import_too_large));
                    }
                }
                if (rel.startsWith("jit_cache/")) {
                    jitFiles++;
                    if (isJitPayloadName(rel) && size > 64L * 1024L) jitPayload = true;
                }
            }
        } catch (java.util.zip.ZipException e) {
            throw new IOException(getString(R.string.status_cache_download_not_zip));
        }
        if (entries == 0 || jitFiles == 0 || !jitPayload) {
            throw new IOException(getString(R.string.status_cache_import_invalid));
        }
    }

    private static boolean isJitPayloadName(String rel) {
        String name = rel.substring(rel.lastIndexOf('/') + 1);
        return name.startsWith("re2jit-") && name.endsWith(".bin")
                && !name.contains("-aot-");
    }

    /** TAR twin of the ZIP verification above, same bounds and rules. */
    private void verifyCacheTar(File tar) throws IOException {
        int entries = 0;
        int cacheEntries = 0;
        int jitFiles = 0;
        boolean jitPayload = false;
        long total = 0L;
        Set<String> seenPaths = new HashSet<>();
        try (InputStream in = new BufferedInputStream(new FileInputStream(tar))) {
            TarCursor cursor = new TarCursor(in);
            byte[] buf = new byte[128 * 1024];
            while (cursor.next()) {
                if (++entries > MAX_CACHE_ZIP_ENTRIES) {
                    throw new IOException(getString(R.string.status_cache_import_too_large));
                }
                String rel = normalizeCacheEntry(cursor.name());
                long size = cursor.size();
                if (rel != null && !"jit_cache/precompile_all.cancel".equals(rel)) {
                    if (++cacheEntries > MAX_CACHE_ENTRIES) {
                        throw new IOException(getString(R.string.status_cache_import_too_large));
                    }
                    if (!seenPaths.add(rel)) {
                        throw new IOException(getString(R.string.status_cache_import_invalid));
                    }
                    if (!cursor.directory() && !rel.endsWith("/")) {
                        if (size > MAX_CACHE_FILE_BYTES) {
                            throw new IOException(getString(R.string.status_cache_import_too_large));
                        }
                        total += Math.max(0L, size);
                        if (total > MAX_CACHE_EXTRACTED_BYTES) {
                            throw new IOException(getString(R.string.status_cache_import_too_large));
                        }
                        if (rel.startsWith("jit_cache/")) {
                            jitFiles++;
                            if (isJitPayloadName(rel) && size > 64L * 1024L) jitPayload = true;
                        }
                    }
                }
                long drained = 0L;
                int n;
                while ((n = cursor.read(buf)) > 0) {
                    if (cacheImportCancel) {
                        throw new IOException(getString(R.string.status_cache_import_cancelled));
                    }
                    drained += n;
                }
                if (drained != Math.max(0L, size)) {
                    throw new IOException(getString(R.string.status_cache_import_truncated));
                }
            }
            if (!cursor.cleanEnd()) {
                throw new IOException(getString(R.string.status_cache_import_truncated));
            }
        }
        if (entries == 0 || jitFiles == 0 || !jitPayload) {
            throw new IOException(getString(R.string.status_cache_import_invalid));
        }
    }

    /** One archive entry at a time, ZIP or TAR, for the extractor. */
    private interface CacheEntryCursor {
        boolean next() throws IOException;
        String name();
        long size();
        boolean directory();
        int read(byte[] buf) throws IOException;
        /** TAR only: true once the zero-block end marker was seen.
         *  EOF without it means the archive was cut short, even when
         *  every entry read so far happened to be complete. */
        default boolean cleanEnd() { return true; }
    }

    private static final class ZipCursor implements CacheEntryCursor {
        private final ZipInputStream zis;
        private ZipEntry entry;
        ZipCursor(InputStream in) { zis = new ZipInputStream(in); }
        @Override public boolean next() throws IOException {
            entry = zis.getNextEntry();
            return entry != null;
        }
        @Override public String name() { return entry.getName(); }
        @Override public long size() { return entry.getSize(); }
        @Override public boolean directory() { return entry.isDirectory(); }
        @Override public int read(byte[] buf) throws IOException { return zis.read(buf); }
    }

    /** Minimal ustar reader: 512-byte headers, octal/base-256 sizes,
     *  prefix field, GNU longname ('L') and pax path ('x'). Header
     *  checksums are verified so garbage fails closed. */
    private static final class TarCursor implements CacheEntryCursor {
        private final InputStream in;
        private long remaining;
        private long padding;
        private String name = "";
        private long size;
        private boolean directory;
        private String pendingName;
        private boolean endMarkerSeen;
        TarCursor(InputStream in) { this.in = in; }
        @Override public boolean cleanEnd() { return endMarkerSeen; }
        @Override public String name() { return name; }
        @Override public long size() { return size; }
        @Override public boolean directory() { return directory; }
        @Override public int read(byte[] buf) throws IOException {
            if (remaining <= 0) return -1;
            int n = in.read(buf, 0, (int) Math.min(buf.length, remaining));
            if (n > 0) remaining -= n;
            return n;
        }
        private void skipFully(long count) throws IOException {
            byte[] buf = new byte[8192];
            while (count > 0) {
                int n = in.read(buf, 0, (int) Math.min(buf.length, count));
                if (n < 0) throw new IOException("truncated tar");
                count -= n;
            }
        }
        private byte[] readEntryData(long count) throws IOException {
            if (count < 0 || count > 1024L * 1024L) throw new IOException("bad tar meta entry");
            byte[] data = new byte[(int) count];
            int off = 0;
            while (off < data.length) {
                int n = in.read(data, off, data.length - off);
                if (n < 0) throw new IOException("truncated tar");
                off += n;
            }
            skipFully((512 - (count % 512)) % 512);
            return data;
        }
        private static String field(byte[] h, int off, int len) {
            int end = off;
            while (end < off + len && h[end] != 0) end++;
            return new String(h, off, end - off, StandardCharsets.UTF_8).trim();
        }
        private static long number(byte[] h, int off, int len) throws IOException {
            if ((h[off] & 0x80) != 0) { // base-256
                long v = h[off] & 0x7f;
                for (int i = off + 1; i < off + len; i++) v = (v << 8) | (h[i] & 0xffL);
                return v;
            }
            String t = field(h, off, len);
            if (t.isEmpty()) return 0L;
            try {
                return Long.parseLong(t, 8);
            } catch (NumberFormatException e) {
                throw new IOException("bad tar number");
            }
        }
        @Override public boolean next() throws IOException {
            skipFully(remaining + padding);
            remaining = 0;
            padding = 0;
            byte[] h = new byte[512];
            while (true) {
                int off = 0;
                while (off < 512) {
                    int n = in.read(h, off, 512 - off);
                    if (n < 0) {
                        if (off == 0) return false;
                        throw new IOException("truncated tar header");
                    }
                    off += n;
                }
                boolean zero = true;
                for (byte b : h) if (b != 0) { zero = false; break; }
                if (zero) { endMarkerSeen = true; return false; }
                long stored = number(h, 148, 8);
                long sum = 0;
                for (int i = 0; i < 512; i++) sum += (i >= 148 && i < 156) ? ' ' : (h[i] & 0xff);
                if (sum != stored) throw new IOException("bad tar checksum");
                long entrySize = number(h, 124, 12);
                if (entrySize < 0) throw new IOException("bad tar size");
                char type = (char) h[156];
                if (type == 'L') {
                    pendingName = new String(readEntryData(entrySize),
                            StandardCharsets.UTF_8).trim();
                    continue;
                }
                if (type == 'x') {
                    String pax = new String(readEntryData(entrySize), StandardCharsets.UTF_8);
                    int idx = pax.indexOf("path=");
                    if (idx >= 0) {
                        int end = pax.indexOf('\n', idx);
                        pendingName = pax.substring(idx + 5, end > idx ? end : pax.length()).trim();
                    }
                    continue;
                }
                if (type == 'g') {
                    readEntryData(entrySize);
                    continue;
                }
                String base = field(h, 0, 100);
                String prefix = field(h, 345, 155);
                name = pendingName != null ? pendingName
                        : (prefix.isEmpty() ? base : prefix + "/" + base);
                pendingName = null;
                size = entrySize;
                directory = type == '5' || name.endsWith("/");
                remaining = entrySize;
                padding = (512 - (entrySize % 512)) % 512;
                return true;
            }
        }
    }

    private void startCacheImport(CacheSource source, boolean overwriteConfirmed,
                                  String autoSignature, boolean preserveHotDxvk) {
        // Central inverse guard (confirm dialogs can outlive
        // the tap that opened them). Auto paths pre-check
        // updateBusy silently in maybeAutoImport*, so this
        // status only reaches manual flows.
        if (blockIfUpdateBusy()) return;
        if (cacheImporting || importer != null || cacheClearRunning) return;
        // Central gate: picker/confirm dialogs can outlive the moment
        // a profile ensure/switch starts; the pre-import backup reads
        // the live saves, so it must never overlap one.
        if (saveProfileBusy) {
            status.setText(R.string.save_profile_busy);
            return;
        }
        cacheImporting = true;
        cacheImportCancel = false;
        setBusy(true);
        bar.setIndeterminate(source.size() <= 0L);
        bar.setProgress(0);
        status.setText(cacheImportEmbedded
                ? getString(R.string.status_cache_embedded_extracting)
                : getString(R.string.status_cache_import_starting, source.label()));
        new Thread(() -> {
            long extracted = -1L;
            Exception failure = null;
            try {
                backupBeforeCacheImport();
                extracted = extractCacheZip(source, overwriteConfirmed, preserveHotDxvk);
            } catch (Exception e) {
                failure = e;
            }
            final long doneBytes = extracted;
            final Exception error = failure;
            ui.post(() -> {
                boolean cancelled = cacheImportCancel;
                boolean embedded = cacheImportEmbedded;
                cacheImporting = false;
                cacheImportEmbedded = false;
                if (isFinishing() || isDestroyed()) return;
                cacheImportCancel = false;
                bar.setIndeterminate(false);
                setBusy(false);
                updateJitCacheButton();
                refresh();
                ensureSaveProfilesAsync();
                runPendingAutoBackup();
                if (error == null) {
                    recordCacheImportOk(autoSignature);
                    status.setText(getString(embedded
                                    ? R.string.status_cache_embedded_done
                                    : R.string.status_cache_import_done,
                            String.format(Locale.ROOT, "%.1f", doneBytes / (1024.0 * 1024.0))));
                    if (pendingAutostart && !saveProfileBusy
                            && GameImporter.installed(gameDir(this))) {
                        pendingAutostart = false;
                        startGame();
                    }
                } else {
                    pendingAutostart = false;
                    if (autoSignature != null) {
                        // Failure and user cancel alike: remember the
                        // attempt so the automatic import does not
                        // restart on the next onResume. Cancel is
                        // sticky for the same 30-minute window; a new
                        // version or clearing the JIT cache retries.
                        getSharedPreferences(PREFS, MODE_PRIVATE).edit()
                                .putString(PREF_CACHE_ZIP_ATTEMPT,
                                        autoSignature + "|" + System.currentTimeMillis())
                                .apply();
                    }
                    if (cancelled) status.setText(R.string.status_cache_import_cancelled);
                    else status.setText(getString(R.string.status_cache_import_failed,
                            String.valueOf(error.getMessage())));
                }
            });
        }, "cache-import").start();
    }

    /** Extracts only jit_cache/ and dxvk269_cache/ (at the ZIP root or nested
     *  at any depth, e.g. inside a whole app-data folder) into a staging
     *  folder, then swaps whole folders into files/user/. Every other entry
     *  (saves, config, logs, ...) is skipped and never extracted. A bad,
     *  oversized or traversing ZIP therefore cannot partially replace a
     *  working cache. Returns extracted bytes. */
    private long extractCacheZip(CacheSource source, boolean overwriteConfirmed,
                                 boolean preserveHotDxvk) throws Exception {
        long sourceSize = source.size();
        if (sourceSize > MAX_CACHE_ZIP_BYTES) {
            throw new IOException(getString(R.string.status_cache_import_too_large));
        }
        File user = userDir(this);
        if (!user.exists() && !user.mkdirs()) {
            throw new IOException(getString(R.string.imp_write_failed, user.getAbsolutePath()));
        }
        long available = new StatFs(user.getAbsolutePath()).getAvailableBytes();
        long reserve = 64L * 1024L * 1024L;
        if (available <= reserve) throw new IOException(getString(R.string.status_cache_import_no_space));
        long extractLimit = Math.min(MAX_CACHE_EXTRACTED_BYTES, available - reserve);

        String stamp = Long.toString(System.currentTimeMillis());
        File staging = new File(user, ".cache-import-" + stamp);
        deleteRecursive(staging);
        if (!staging.mkdirs()) {
            throw new IOException(getString(R.string.imp_write_failed, staging.getAbsolutePath()));
        }
        try {
            String stagingCanon = staging.getCanonicalPath();
            Set<String> seenPaths = new HashSet<>();
            long total = 0L;
            long jitBytes = 0L;
            int entries = 0;      // every ZIP entry scanned, skipped ones included
            int cacheEntries = 0; // entries actually extracted into staging
            int jitFiles = 0;
            boolean jitPayload = false;
            long lastProgressMs = 0L;
            byte[] buf = new byte[128 * 1024];

            InputStream raw = source.open();
            if (raw == null) throw new IOException(getString(R.string.status_cache_import_invalid));
            // Sniff ZIP vs TAR: the owner cache archive is a TAR named
            // .zip (embedded asset is CI-converted to a real ZIP, the
            // Drive download and manual picks may not be).
            PushbackInputStream pushback =
                    new PushbackInputStream(new BufferedInputStream(raw), 512);
            byte[] head = new byte[512];
            int headLen = 0;
            while (headLen < head.length) {
                int n = pushback.read(head, headLen, head.length - headLen);
                if (n < 0) break;
                headLen += n;
            }
            if (headLen > 0) pushback.unread(head, 0, headLen);
            boolean isZip = headLen >= 4 && head[0] == 'P' && head[1] == 'K'
                    && head[2] == 3 && head[3] == 4;
            boolean isTar = headLen >= 262 && head[257] == 'u' && head[258] == 's'
                    && head[259] == 't' && head[260] == 'a' && head[261] == 'r';
            if (!isZip && !isTar) {
                throw new IOException(getString(R.string.status_cache_import_invalid));
            }
            try (CountingInputStream counting = new CountingInputStream(pushback)) {
                CacheEntryCursor cursor = isZip ? new ZipCursor(counting)
                        : new TarCursor(counting);
                while (cursor.next()) {
                    if (++entries > MAX_CACHE_ZIP_ENTRIES
                            || counting.count > MAX_CACHE_ZIP_BYTES) {
                        throw new IOException(getString(R.string.status_cache_import_too_large));
                    }
                    if (cacheImportCancel) {
                        throw new IOException(getString(R.string.status_cache_import_cancelled));
                    }
                    String rel = normalizeCacheEntry(cursor.name());
                    if (rel == null || "jit_cache/precompile_all.cancel".equals(rel)) {
                        // Non-cache entry (saves/config/metadata/...), or an
                        // imported sweep-cancel marker that would disable
                        // Precompile Everything on this device: drain it
                        // in chunks so progress and cancel stay responsive
                        // even when most of the archive is data we will
                        // never extract.
                        int skipped;
                        while ((skipped = cursor.read(buf)) > 0) {
                            if (cacheImportCancel) {
                                throw new IOException(getString(R.string.status_cache_import_cancelled));
                            }
                            long now = System.currentTimeMillis();
                            if (now - lastProgressMs >= 250L) {
                                lastProgressMs = now;
                                postCacheImportProgress(total, counting.count, sourceSize);
                            }
                        }
                        continue;
                    }
                    if (++cacheEntries > MAX_CACHE_ENTRIES) {
                        throw new IOException(getString(R.string.status_cache_import_too_large));
                    }
                    if (!seenPaths.add(rel)) {
                        throw new IOException(getString(R.string.status_cache_import_invalid));
                    }
                    File dest = new File(staging, rel);
                    String destCanon = dest.getCanonicalPath();
                    if (!destCanon.equals(stagingCanon)
                            && !destCanon.startsWith(stagingCanon + File.separator)) {
                        throw new IOException(getString(R.string.status_cache_import_unsafe));
                    }
                    if (cursor.directory() || rel.endsWith("/")) {
                        if (!dest.exists() && !dest.mkdirs()) {
                            throw new IOException(getString(R.string.imp_write_failed, dest.getAbsolutePath()));
                        }
                        continue;
                    }
                    long declared = cursor.size();
                    if (declared > MAX_CACHE_FILE_BYTES || declared > extractLimit - total) {
                        throw new IOException(getString(R.string.status_cache_import_too_large));
                    }
                    File parent = dest.getParentFile();
                    if (parent != null && !parent.exists() && !parent.mkdirs()) {
                        throw new IOException(getString(R.string.imp_write_failed, parent.getAbsolutePath()));
                    }
                    long fileBytes = 0L;
                    try (OutputStream out = new FileOutputStream(dest)) {
                        int n;
                        while ((n = cursor.read(buf)) > 0) {
                            if (cacheImportCancel) {
                                throw new IOException(getString(R.string.status_cache_import_cancelled));
                            }
                            fileBytes += n;
                            total += n;
                            if (fileBytes > MAX_CACHE_FILE_BYTES || total > extractLimit) {
                                throw new IOException(getString(R.string.status_cache_import_too_large));
                            }
                            out.write(buf, 0, n);
                            long now = System.currentTimeMillis();
                            if (now - lastProgressMs >= 250L) {
                                lastProgressMs = now;
                                postCacheImportProgress(total, counting.count, sourceSize);
                            }
                        }
                    }
                    if (declared >= 0L && fileBytes != declared) {
                        // Stream ended inside the entry (truncated
                        // TAR/ZIP): never install a partial cache file
                        // as if the import had succeeded.
                        throw new IOException(getString(R.string.status_cache_import_truncated));
                    }
                    if (rel.startsWith("jit_cache/")) {
                        jitFiles++;
                        jitBytes += fileBytes;
                        if (isJitPayloadName(rel) && fileBytes > 64L * 1024L) {
                            jitPayload = true;
                        }
                    }
                }
                if (!cursor.cleanEnd()) {
                    // TAR cut after a complete entry but before its
                    // end marker: later entries (e.g. the DXVK half)
                    // may be missing, so this is not a success.
                    throw new IOException(getString(R.string.status_cache_import_truncated));
                }
                // Also bounds a source whose size was unknown up front (the
                // document picker may not report one): compressed bytes read
                // can never exceed the ZIP limit, skipped entries included.
                if (counting.count > MAX_CACHE_ZIP_BYTES) {
                    throw new IOException(getString(R.string.status_cache_import_too_large));
                }
            }
            if (entries == 0 || jitFiles == 0 || jitBytes <= 0L || !jitPayload) {
                throw new IOException(getString(R.string.status_cache_import_invalid));
            }
            long skippedBytes = installStagedCache(staging, overwriteConfirmed,
                    preserveHotDxvk, stamp);
            return total - skippedBytes;
        } finally {
            deleteRecursive(staging);
        }
    }

    private void postCacheImportProgress(long extractedTotal, long zipRead, long sourceSize) {
        ui.post(() -> {
            if (!cacheImporting) return;
            String mb = String.format(Locale.ROOT, "%.1f",
                    extractedTotal / (1024.0 * 1024.0));
            if (sourceSize > 0L) {
                int pct = (int) Math.min(100L, zipRead * 100L / sourceSize);
                bar.setIndeterminate(false);
                bar.setProgress((int) Math.min(1000L, zipRead * 1000L / sourceSize));
                status.setText(getString(cacheImportEmbedded
                        ? R.string.status_cache_embedded_progress
                        : R.string.status_cache_import_progress, mb, pct));
            } else {
                status.setText(getString(cacheImportEmbedded
                        ? R.string.status_cache_embedded_progress_unknown
                        : R.string.status_cache_import_progress_unknown, mb));
            }
        });
    }

    /** Returns a safe path under jit_cache/ or dxvk269_cache/, null for an
     *  entry that is not cache (container folders, saves, config, macOS
     *  metadata: skipped, never extracted), and throws for an unsafe name.
     *  The cache folder may sit at any depth, so a ZIP of the whole app-data
     *  folder (data/.../files/user/jit_cache/...) works as-is; everything
     *  before the first jit_cache/dxvk269_cache component is dropped. Two
     *  different prefixes mapping to the same cache path still collide in
     *  the caller's seenPaths check and reject the ZIP. */
    private String normalizeCacheEntry(String rawName) throws IOException {
        if (rawName == null) throw new IOException(getString(R.string.status_cache_import_unsafe));
        String name = rawName.replace('\\', '/').trim();
        while (name.startsWith("./")) name = name.substring(2);
        if (name.isEmpty() || ".".equals(name)) return null;
        // Absolute paths and drive/colon names stay hard errors, even on
        // entries that would otherwise be skipped: a ZIP made from a real
        // data folder never contains them, so they mark a hostile or
        // corrupt archive rather than data to silently step over.
        if (name.startsWith("/") || name.contains(":")) {
            throw new IOException(getString(R.string.status_cache_import_unsafe));
        }
        String[] parts = name.split("/");
        for (String part : parts) {
            // Same reasoning for ".." anywhere in the name, cache or not:
            // fail closed instead of guessing which entries are harmless.
            // Nothing has been installed at this point; the staging folder
            // is discarded and the existing cache is untouched.
            if ("..".equals(part)) {
                throw new IOException(getString(R.string.status_cache_import_unsafe));
            }
        }
        int offset = -1;
        for (int i = 0; i < parts.length; i++) {
            // macOS resource-fork copies (__MACOSX/.../jit_cache/._file)
            // are metadata, not the real cache.
            if ("__MACOSX".equals(parts[i])) return null;
            if ("jit_cache".equals(parts[i]) || "dxvk269_cache".equals(parts[i])) {
                offset = i;
                break;
            }
        }
        if (offset < 0) return null; // not cache: skip, never extract
        StringBuilder rel = new StringBuilder();
        for (int i = offset; i < parts.length; i++) {
            if (parts[i].isEmpty() || ".".equals(parts[i])) continue;
            if (rel.length() > 0) rel.append('/');
            rel.append(parts[i]);
        }
        if (name.endsWith("/") && rel.length() > 0) rel.append('/');
        return rel.toString();
    }

    /** Swaps staged folders in; returns staged bytes deliberately not
     *  installed (a preserved hot DXVK cache), so the reported import
     *  size stays honest. */
    private long installStagedCache(File staging, boolean overwriteConfirmed,
                                    boolean preserveHotDxvk, String stamp)
            throws IOException {
        File user = userDir(this);
        String[] tops = { "jit_cache", "dxvk269_cache" };
        List<File> installed = new ArrayList<>();
        List<File> backups = new ArrayList<>();
        long skippedBytes = 0L;
        try {
            for (String top : tops) {
                File staged = new File(staging, top);
                if (!staged.isDirectory()) continue;
                File dest = new File(user, top);
                if (preserveHotDxvk && "dxvk269_cache".equals(top)
                        && dest.isDirectory() && dirSize(dest) > 0L) {
                    // Automatic import: the on-device DXVK cache is
                    // warm from real gameplay and newer than any
                    // bundled copy. Keep it; only the JIT side (the
                    // reason this import ran) is replaced.
                    skippedBytes += dirSize(staged);
                    continue;
                }
                if (dest.exists() && dirSize(dest) > 0L && !overwriteConfirmed) {
                    throw new IOException(getString(R.string.status_cache_import_exists));
                }
                File backup = null;
                if (dest.exists()) {
                    backup = new File(user, ".cache-backup-" + top + "-" + stamp);
                    deleteRecursive(backup);
                    if (!dest.renameTo(backup)) {
                        throw new IOException(getString(R.string.imp_write_failed, dest.getAbsolutePath()));
                    }
                }
                if (!staged.renameTo(dest)) {
                    if (backup != null) backup.renameTo(dest);
                    throw new IOException(getString(R.string.imp_write_failed, dest.getAbsolutePath()));
                }
                installed.add(dest);
                backups.add(backup);
            }
            if (installed.isEmpty()) {
                throw new IOException(getString(R.string.status_cache_import_invalid));
            }
            for (File backup : backups) if (backup != null) deleteRecursive(backup);
            return skippedBytes;
        } catch (IOException | RuntimeException e) {
            // Roll back any folder already swapped if the second one failed.
            for (int i = installed.size() - 1; i >= 0; i--) {
                File dest = installed.get(i);
                File backup = backups.get(i);
                deleteRecursive(dest);
                if (backup != null && backup.exists()) backup.renameTo(dest);
            }
            throw e;
        }
    }

    private void showDriverFailureWarning() {
        File marker = new File(new File(getCacheDir(), "adrenotools"), "driver_failed.txt");
        if (!marker.isFile()) return;
        String detail = readSmallFile(marker);
        if (detail.isEmpty()) detail = marker.getAbsolutePath();
        status.setText(getString(R.string.drv_failed_warning, detail));
    }

    private String readSmallFile(File f) {
        if (!f.isFile()) return "";
        try (FileInputStream fis = new FileInputStream(f)) {
            byte[] b = new byte[(int) Math.min(f.length(), 4096)];
            int n = fis.read(b);
            return n > 0 ? new String(b, 0, n, StandardCharsets.UTF_8).trim() : "";
        } catch (Exception e) {
            return "";
        }
    }

    private void appendDiagnosticHeader(StringBuilder sb) {
        SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
        sb.append("=== Resident Evil 7: Biohazard (Project Biohazard) Diagnostic Header ===\n");
        boolean hasAot = Re7Activity.hasBundledAot(this);
        sb.append("App: v").append(BuildConfig.VERSION_NAME)
          .append(" (code ").append(BuildConfig.VERSION_CODE)
          .append(hasAot ? ", ARM64 AOT + Lazy JIT re2jit-v4" : (BuildConfig.LAZY_JIT ? ", Lazy JIT re2jit-v4" : ", AOT")).append(")\n");
        sb.append("Device: ").append(Build.MANUFACTURER).append(' ').append(Build.MODEL)
          .append(" (Android ").append(Build.VERSION.RELEASE).append(" / API ").append(Build.VERSION.SDK_INT);
        if (Build.VERSION.SDK_INT >= 31 && Build.SOC_MODEL != null && !Build.SOC_MODEL.isEmpty()) {
            sb.append(" / SoC ").append(Build.SOC_MODEL);
        }
        sb.append(")\n");
        sb.append("Launcher Settings: res=").append(p.getString(PREF_RES, defaultRes()))
          .append(" aspect=").append(p.getString(PREF_ASPECT, "full"))
          .append(" interlaced=").append(p.getString(PREF_INTERLACED, "auto"))
          .append(" gpuprof=").append(p.getBoolean(PREF_GPU_PROF, false))
          .append(" fq=").append(p.getInt(PREF_FRAME_QUEUE, 1))
          .append(" tbdrSafe=").append(p.getBoolean(PREF_TBDR_SAFE, true))
          .append(" thermalAdaptive=").append(p.getBoolean(PREF_THERMAL_ADAPTIVE, false))
          .append(" dxvk=").append(p.getString(PREF_DXVK_VER, "3.2.1"))
          .append(" async=").append(p.getString(PREF_DXVK_ASYNC, "gpl_async"))
          .append(" vram=").append(p.getString(PREF_VRAM_MB, MaliPreset.VRAM_MB))
          .append(" rumble=").append(p.getInt(PREF_RUMBLE, 3))
          .append(" preset=").append(p.getString(PREF_PRESET, defaultPreset()))
          .append(" fps=").append(FpsCap.normalize(p.getInt(PREF_FPS, defaultFps())))
          .append(" driver=").append(p.getString(VulkanDriverManager.PREF_DRIVER_MODE, "auto"))
          .append(" touch=").append(p.getString(PREF_TOUCH, "auto"))
          .append(" hud=").append(p.getBoolean(PREF_FPS_HUD, false))
          .append(" turbo=").append(p.getBoolean(PREF_ADRENO_TURBO, false))
          .append(" perf=").append(p.getBoolean(PREF_PERF_LOG, false))
          .append(" jitCompat=").append(p.getBoolean(PREF_JIT_COMPAT, false))
          .append(" jitPrecompile=").append(p.getBoolean(PREF_JIT_PRECOMPILE, true))
          .append(" jitPrecompileAll=").append(p.getBoolean(PREF_JIT_PRECOMPILE_ALL, false))
          .append(" jitPrecompileWait=").append(p.getBoolean(PREF_JIT_PRECOMPILE_WAIT, false))
          .append(" tsoFast=").append(p.getBoolean(PREF_TSO_FAST, true))
          .append(" workerYield=").append(p.getBoolean(PREF_WORKER_YIELD, false))
          .append(" jitL1Secpu=").append(p.getBoolean(PREF_JIT_L1_SECPU, true))
          .append(" jitL1Once=").append(p.getBoolean(PREF_JIT_L1_ONCE, true))
          .append(" jitL1Early=").append(p.getBoolean(PREF_JIT_L1_EARLY, false))
          .append(" jitL1Probe=").append(p.getBoolean(PREF_JIT_L1_PROBE, false))
          .append(" jitGpr32=").append(p.getBoolean(PREF_JIT_GPR32, false))
          .append(" jitPause=").append(p.getBoolean(PREF_JIT_PAUSE, true))
          .append(" jitFlags=").append(p.getBoolean(PREF_JIT_FLAGS, true))
          .append(" jitTsoRmw=").append(p.getBoolean(PREF_JIT_TSO_RMW, true))
          .append(" yieldFutex=").append(p.getBoolean(PREF_YIELD_FUTEX, true))
          .append(" presentProbe=").append(p.getBoolean(PREF_PRESENT_PROBE, true))
          .append(" kraidOff=").append(p.getBoolean(PREF_KRAID_OFF, false))
          .append(" slBatch=").append(p.getBoolean(PREF_SL_BATCH, false))
          .append(" xaNoYield=").append(p.getBoolean(PREF_XA_NO_YIELD, false))
          .append(" xaMixerLow=").append(p.getBoolean(PREF_XA_MIXER_LOW, false))
          .append(" cpusetFollow=").append(p.getBoolean(PREF_CPUSET_FOLLOW, true))
          .append(" cpusetFollowLittle=").append(p.getBoolean(PREF_CPUSET_FOLLOW_LITTLE, false))
          .append(" cpusetFollowDxvk=").append(p.getBoolean(PREF_CPUSET_FOLLOW_DXVK, false))
          .append(" resIdxFix=").append(p.getBoolean(PREF_RES_IDX_FIX, true))
          .append(" cpu=").append(p.getString(PREF_CPU_CORES, "6"))
          .append(" shaders=").append(p.getString(PREF_SHADER_THREADS, "3"))
          .append(" heroProfile=").append(effectiveHeroProfile(p))
          .append(" heroProfileStored=")
          .append(p.getString(PREF_HERO_PROFILE, MaliPreset.PROFILE_MALI))
          .append('\n');
        VulkanDriverManager.CustomDriver cd = VulkanDriverManager.findSelected(this, p);
        if (cd != null) {
            sb.append("Custom Vulkan Driver: ").append(cd.name).append(" (").append(cd.dirPath).append('/').append(cd.libName).append(")\n");
        }
        String lastDiag = readSmallFile(new File(userDir(this), "last_diag.txt"));
        if (!lastDiag.isEmpty()) {
            sb.append(lastDiag).append('\n');
        } else {
            String gpuModel = readSmallFile(new File("/sys/class/kgsl/kgsl-3d0/gpu_model"));
            if (!gpuModel.isEmpty()) sb.append("GPU: ").append(gpuModel).append('\n');
        }
        sb.append("GameDir: ").append(gameDir(this).getAbsolutePath()).append('\n');
        File jitDir = new File(userDir(this), "jit_cache");
        File[] jfs = jitDir.listFiles();
        if (jfs != null && jfs.length > 0) {
            long aotBytes = 0, ovlBytes = 0;
            for (File jf : jfs) {
                if (jf == null || !jf.isFile()) continue;
                if (jf.getName().contains("-aot-")) aotBytes += jf.length();
                else if (jf.getName().endsWith(".bin")) ovlBytes += jf.length();
            }
            sb.append("JIT Cache: AOT=").append(aotBytes / (1024 * 1024)).append(" MiB, Overlay=")
              .append(ovlBytes >= 1024 * 1024 ? (ovlBytes / (1024 * 1024)) + " MiB" : (ovlBytes / 1024) + " KiB").append('\n');
        }
        String lastBackup = p.getString(PREF_AUTO_BACKUP_LAST, "");
        if (!lastBackup.isEmpty()) {
            sb.append("Auto Backup: ").append(lastBackup)
              .append(" in ").append(backupDir(this).getAbsolutePath()).append('\n');
        }
        String preProgress = readSmallFile(new File(jitDir, "precompile_all.progress"));
        if (!preProgress.isEmpty()) sb.append("JIT Precompile All: ").append(preProgress.trim()).append('\n');
        /* B1: last-session verdict up top, so whoever reads the exported
         * log sees duration/worst frame windows/thermal/fatals before
         * the megabyte tail. Bounded tail read; marked when truncated. */
        File runtimeLog = new File(userDir(this), "runtime.log");
        if (runtimeLog.isFile() && runtimeLog.length() > 0L) {
            String one = LogSummary.parse(readLogTailText(runtimeLog, 1024L * 1024L)).oneLine();
            if (!one.isEmpty()) {
                sb.append(one);
                if (runtimeLog.length() > 1024L * 1024L) sb.append(" [log tail]");
                sb.append('\n');
            }
        }
        sb.append("=================================================\n");
    }

    /** First {@code maxBytes} of a log file, line-aligned (the last
     *  partial line is dropped). Used for driver boot lines that the
     *  tail cap of appendTailFiltered would drop. */
    private void appendHead(StringBuilder sb, File f, long maxBytes, String tag) {
        if (!f.isFile() || f.length() <= 0L) return;
        try (java.io.RandomAccessFile raf = new java.io.RandomAccessFile(f, "r")) {
            int cap = (int) Math.min(f.length(), maxBytes);
            byte[] buf = new byte[cap];
            raf.readFully(buf);
            String text = new String(buf, StandardCharsets.UTF_8);
            if (f.length() > cap) {
                int nl = text.lastIndexOf('\n');
                if (nl > 0) text = text.substring(0, nl + 1);
            }
            sb.append("[").append(tag).append("] first ").append(cap / 1024L)
              .append(" KB of ").append(f.getName()).append(":\n");
            sb.append(text);
            if (!text.endsWith("\n")) sb.append('\n');
        } catch (Exception e) {
            sb.append("[").append(tag).append("] read error (")
              .append(f.getName()).append("): ").append(e.getMessage()).append('\n');
        }
    }

    private void appendTailFiltered(StringBuilder sb, File f, long maxBytes, String tag) {
        if (!f.isFile()) { sb.append("(not present)\n"); return; }
        long len = f.length();
        if (len <= 0L) { sb.append("(empty)\n"); return; }
        try (java.io.RandomAccessFile raf = new java.io.RandomAccessFile(f, "r")) {
            int cap = (int) Math.min(len, maxBytes);
            if (len > cap) {
                raf.seek(len - cap);
                sb.append("[").append(tag).append("] truncated first ").append((len - cap) / 1024L).append(" KB of ").append(f.getName()).append('\n');
            }
            byte[] buf = new byte[cap];
            raf.readFully(buf);
            String text = new String(buf, StandardCharsets.UTF_8);
            String[] lines = text.split("\n");
            int start = len > cap && lines.length > 1 ? 1 : 0;
            int suppressed = 0;
            for (int i = start; i < lines.length; i++) {
                String line = lines[i];
                /* Collapse repetitive teardown/DXGI query spam so real errors stay visible */
                if (line.contains("Unknown interface query") || line.contains("DeleteCriticalSection")
                        || line.contains("VirtualFree") || line.startsWith("warn:  hp: fence sync")) {
                    suppressed++;
                    continue;
                }
                sb.append(line).append('\n');
            }
            if (suppressed > 0) sb.append("[").append(tag).append("] filtered ").append(suppressed).append(" noisy lines\n");
        } catch (Exception e) {
            sb.append("[").append(tag).append("] read error (").append(f.getName()).append("): ").append(e.getMessage()).append('\n');
        }
    }

    /** Bounded tail of a log file as text ("" when absent/unreadable).
     *  First partial line of a truncated tail is dropped. */
    private String readLogTailText(File f, long maxBytes) {
        if (!f.isFile() || f.length() <= 0L) return "";
        try (java.io.RandomAccessFile raf = new java.io.RandomAccessFile(f, "r")) {
            long len = f.length();
            int cap = (int) Math.min(len, maxBytes);
            if (len > cap) raf.seek(len - cap);
            byte[] buf = new byte[cap];
            raf.readFully(buf);
            String text = new String(buf, StandardCharsets.UTF_8);
            if (len > cap) {
                int nl = text.indexOf('\n');
                if (nl >= 0) text = text.substring(nl + 1);
            }
            return text;
        } catch (Exception e) {
            return "";
        }
    }

    /* B1: last-session summary dialog. Parses a bounded runtime.log tail
     * on a background thread (LogSummary, pure Java); only sections the
     * log actually recorded are shown. Read-only: no settings, caches or
     * saves are touched. */
    private void showSessionSummary() {
        File logFile = new File(userDir(this), "runtime.log");
        new Thread(() -> {
            final long tailBytes = 4L * 1024L * 1024L;
            LogSummary sum = LogSummary.parse(readLogTailText(logFile, tailBytes));
            boolean truncated = logFile.isFile() && logFile.length() > tailBytes;
            ui.post(() -> {
                if (isFinishing() || isDestroyed()) return;
                String msg;
                if (!sum.hasAnything()) {
                    msg = getString(R.string.summary_empty);
                } else {
                    StringBuilder sb = new StringBuilder();
                    if (sum.sessionMs >= 0)
                        sb.append(getString(R.string.summary_duration, sum.sessionMs / 60000.0)).append("\n\n");
                    if (!sum.diagLine.isEmpty()) sb.append(sum.diagLine).append("\n\n");
                    if (sum.presents >= 0 || sum.lastFps >= 0)
                        sb.append(getString(R.string.summary_presents, Math.max(0L, sum.presents),
                                sum.lastFps >= 0 ? String.format(Locale.US, "%.1f", sum.lastFps) : "-")).append("\n\n");
                    if (sum.stutterWindows > 0)
                        sb.append(getString(R.string.summary_stutter, sum.stutterWindows,
                                sum.worstP99Ms, sum.worstMaxMs, sum.lastP99Ms)).append("\n\n");
                    if (sum.spikes > 0)
                        sb.append(getString(R.string.summary_spikes, sum.spikes, sum.worstSpikeMs)).append("\n\n");
                    if (sum.thermalMaxStatus >= 0)
                        sb.append(getString(R.string.summary_thermal,
                                sum.thermalMaxStatus + " (" + sum.thermalMaxName + ")",
                                sum.thermalLastEffectiveCap,
                                getString(sum.thermalAdaptiveSeen ? R.string.opt_on : R.string.opt_off))).append("\n\n");
                    if (sum.memoryTrims > 0)
                        sb.append(getString(R.string.summary_memory, sum.memoryTrims, sum.memoryLowEvents)).append("\n\n");
                    if (sum.jitCachedFunctions >= 0)
                        sb.append(getString(R.string.summary_jit, sum.jitCachedFunctions)).append("\n\n");
                    if (sum.fatalMarkers > 0) {
                        sb.append(getString(R.string.summary_fatal, sum.fatalMarkers)).append('\n');
                        for (String ex : sum.fatalExamples) sb.append("• ").append(ex).append('\n');
                        sb.append('\n');
                    }
                    if (truncated) sb.append(getString(R.string.summary_tail_note));
                    msg = sb.toString().trim();
                }
                final String shown = msg;
                new AlertDialog.Builder(this)
                        .setTitle(R.string.summary_title)
                        .setMessage(shown)
                        .setPositiveButton(android.R.string.ok, null)
                        .setNeutralButton(R.string.summary_copy, (d, w) -> {
                            ClipboardManager cm = (ClipboardManager) getSystemService(CLIPBOARD_SERVICE);
                            if (cm != null) {
                                cm.setPrimaryClip(ClipData.newPlainText("re7-session-summary", shown));
                                status.setText(R.string.summary_copied);
                            }
                        })
                        .show();
            });
        }, "session-summary").start();
    }

    /* B2: one-tap save backup. Zips the flat save files the Steam shim
     * writes into saveDir (W64_SAVEDIR; see runtime/src/steam.c
     * steam_save_path -- names are flattened, no subdirectories) to a
     * user-picked document, so no storage permission is needed and the
     * backup can leave the phone (Drive/USB). In-flight atomic-write
     * ".tmp" files are skipped; ".bak" files are kept. If the fallback
     * userDir/steam_saves also holds saves (media dir was unavailable
     * on some earlier launch) they ride along under steam_saves/ so
     * nothing is silently left behind. Restore = unzip into the
     * accessible saves folder (Help shows the path). Read-only. */
    private List<File> saveFilesIn(File dir) {
        List<File> out = new ArrayList<>();
        File[] list = dir != null ? dir.listFiles() : null;
        if (list != null) {
            java.util.Arrays.sort(list, (a, b) -> a.getName().compareTo(b.getName()));
            for (File f : list) {
                if (f.isFile() && !f.getName().endsWith(".tmp")
                        && !SaveProfiles.MARKER_NAME.equals(f.getName()))
                    out.add(f);
            }
        }
        return out;
    }

    private void backupSaves() {
        if (saveProfileBusy || manualBackupRunning) {
            status.setText(R.string.save_profile_busy);
            return;
        }
        File primary = saveDir(this);
        File fallback = new File(userDir(this), "steam_saves");
        boolean sameDir;
        try { sameDir = primary.getCanonicalPath().equals(fallback.getCanonicalPath()); }
        catch (Exception e) { sameDir = primary.equals(fallback); }
        if (saveFilesIn(primary).isEmpty() && (sameDir || saveFilesIn(fallback).isEmpty())) {
            status.setText(R.string.status_saves_empty);
            return;
        }
        String ts = new java.text.SimpleDateFormat("yyyyMMdd-HHmmss", Locale.US).format(new java.util.Date());
        // Hold the gate across the picker: profile ops, PLAY and a
        // second backup stay out until the document is written or
        // the picker is cancelled (onActivityResult clears it).
        manualBackupRunning = true;
        updateSaveProfileUi();
        Intent i = new Intent(Intent.ACTION_CREATE_DOCUMENT);
        i.addCategory(Intent.CATEGORY_OPENABLE);
        i.setType("application/zip");
        i.putExtra(Intent.EXTRA_TITLE, "re7-saves-" + ts + ".zip");
        try {
            startActivityForResult(i, EXPORT_SAVES);
        } catch (Exception e) {
            manualBackupRunning = false;
            status.setText(getString(R.string.status_saves_backup_failed, String.valueOf(e.getMessage())));
        }
    }

    private void writeSavesBackup(Uri uri) {
        // Recheck on picker return: an ensure/switch may have started
        // while the picker was open in another task state.
        if (saveProfileBusy) {
            manualBackupRunning = false;
            status.setText(R.string.save_profile_busy);
            ensureSaveProfilesAsync();
            return;
        }
        manualBackupRunning = true;
        new Thread(() -> {
            try {
                File primary = saveDir(this);
                File fallback = new File(userDir(this), "steam_saves");
                boolean sameDir;
                try { sameDir = primary.getCanonicalPath().equals(fallback.getCanonicalPath()); }
                catch (Exception e) { sameDir = primary.equals(fallback); }
                List<File> main = saveFilesIn(primary);
                List<File> extra = sameDir ? new ArrayList<>() : saveFilesIn(fallback);
                long total = 0;
                for (File f : main) total += f.length();
                for (File f : extra) total += f.length();
                if (main.size() + extra.size() > 4096)
                    throw new IOException("too many save files: " + (main.size() + extra.size()));
                if (total > 1024L * 1024L * 1024L)
                    throw new IOException("saves too large: " + (total >> 20) + " MiB");
                int count = 0;
                long written = 0;
                try (OutputStream os = getContentResolver().openOutputStream(uri, "wt")) {
                    if (os == null) throw new IOException("openOutputStream returned null");
                    try (ZipOutputStream zos = new ZipOutputStream(os)) {
                        byte[] buf = new byte[65536];
                        for (int pass = 0; pass < 2; pass++) {
                            List<File> files = pass == 0 ? main : extra;
                            String prefix = pass == 0 ? "" : "steam_saves/";
                            for (File f : files) {
                                zos.putNextEntry(new ZipEntry(prefix + f.getName()));
                                try (FileInputStream fis = new FileInputStream(f)) {
                                    int n;
                                    while ((n = fis.read(buf)) > 0) { zos.write(buf, 0, n); written += n; }
                                }
                                zos.closeEntry();
                                count++;
                            }
                        }
                    }
                }
                final int c = count;
                final long kb = Math.max(1L, (written + 1023L) / 1024L);
                ui.post(() -> {
                    manualBackupRunning = false;
                    status.setText(getString(R.string.status_saves_backed_up, c, kb));
                    updateSaveProfileUi();
                    if (play != null && importer == null) refresh();
                    ensureSaveProfilesAsync();
                });
            } catch (Exception e) {
                ui.post(() -> {
                    manualBackupRunning = false;
                    status.setText(getString(R.string.status_saves_backup_failed,
                            String.valueOf(e.getMessage())));
                    updateSaveProfileUi();
                    if (play != null && importer == null) refresh();
                    ensureSaveProfilesAsync();
                });
            }
        }, "saves-backup").start();
    }

    /* Isolated save profiles (SaveProfiles): the live saves dir holds
     * the active profile's working copy; each profile's isolated copy
     * lives in saveProfilesDir. Switching snapshots the live dir into
     * the previous profile first, then loads the target (journaled in
     * the core, recovered by ensureSaveProfiles). The UI mirrors the
     * owner's Tools mockup: active card + Change Profile, manager row
     * (New Empty / Rename / Delete), available-slots list, path note;
     * the hero pill on the main screen shows the active profile.
     * Operations run on a background thread and are refused while the
     * game, an import or a backup could touch the live saves. */
    /** Async ensure: first-run adoption copies the live saves and a
     *  journal recovery can copy whole profiles, so this never runs
     *  on the main thread. saveProfileBusy gates PLAY, backups,
     *  cache import and profile ops until it finishes. Failure
     *  without a switch journal degrades (profiles disabled, PLAY
     *  allowed on the untouched live saves); only a failed journal
     *  recovery blocks PLAY. */
    private void ensureSaveProfilesAsync() {
        if (saveProfileBusy) return;
        if (cacheImporting || importer != null || autoBackupRunning
                || manualBackupRunning || launchingGame
                || gameProcessAlive()) {
            saveProfileEnsurePending = true;
            return;
        }
        saveProfileEnsurePending = false;
        saveProfileBusy = true;
        final File live = saveDir(this);
        final File root = saveProfilesDir(this);
        final File fallbackRoot = new File(userDir(this), "save_profiles");
        final String defaultName =
                getString(R.string.save_profile_default_name);
        if (play != null) play.setEnabled(false);
        updateSaveProfileUi();
        new Thread(() -> {
            SaveProfiles.State result = null;
            Exception failure = null;
            try {
                // Profiles created while the media dir was unavailable
                // live under user/save_profiles; migrate them next to
                // the accessible saves the first time media is back.
                SaveProfiles.migrateRootIfNeeded(fallbackRoot, root);
                result = SaveProfiles.ensure(live, root, defaultName);
            } catch (Exception e) {
                failure = e;
            }
            final SaveProfiles.State done = result;
            final Exception failed = failure;
            ui.post(() -> {
                saveProfileBusy = false;
                saveProfileReady = true;
                if (done != null) {
                    saveProfileState = done;
                    saveProfileError = null;
                    saveProfileBlocking = false;
                    if (selectedSaveProfileId == null
                            || done.byId(selectedSaveProfileId) == null) {
                        selectedSaveProfileId = done.activeId;
                    }
                } else {
                    saveProfileState = null;
                    saveProfileError = failed != null
                            ? String.valueOf(failed.getMessage()) : "?";
                    saveProfileBlocking = failed instanceof
                            SaveProfiles.JournalRecoveryException;
                }
                updateSaveProfileUi();
                if (isFinishing() || isDestroyed()) return;
                if (!cacheImporting && importer == null) setBusy(false);
                if (play != null && importer == null) refresh();
                if (saveProfileError != null && !saveProfileBlocking)
                    status.setText(getString(
                            R.string.save_profile_degraded,
                            saveProfileError));
                // Work that was gated by the busy flag gets its turn:
                // a queued auto backup first (PLAY below cancels it
                // cooperatively), then deferred startup (auto cache
                // import, then autostart) or the plain onResume
                // auto-import check.
                runPendingAutoBackup();
                if (startupDeferredForSaveProfiles) {
                    startupDeferredForSaveProfiles = false;
                    boolean autoCacheImport = !saveProfileBlocking
                            && (maybeAutoImportEmbeddedCache()
                                    || maybeAutoImportDownloadCache());
                    if (pendingAutostart && !autoCacheImport
                            && GameImporter.installed(gameDir(this))) {
                        pendingAutostart = false;
                        startGame();
                    }
                } else if (pendingAutostart && !cacheImporting
                        && GameImporter.installed(gameDir(this))) {
                    pendingAutostart = false;
                    startGame();
                } else if (launcherResumed) {
                    maybeAutoImportEmbeddedCache();
                }
            });
        }, "save-profile-ensure").start();
    }

    private void runPendingAutoBackup() {
        if (pendingAutoBackupReason == null || saveProfileBusy
                || cacheImporting || importer != null
                || autoBackupRunning || manualBackupRunning) return;
        String reason = pendingAutoBackupReason;
        boolean bypass = pendingAutoBackupBypass;
        pendingAutoBackupReason = null;
        pendingAutoBackupBypass = false;
        maybeAutoBackup(reason, bypass);
    }

    private boolean saveProfileOpsBlocked() {
        return saveProfileBusy || cacheImporting || importer != null
                || autoBackupRunning || manualBackupRunning
                || launchingGame || gameProcessAlive();
    }

    /** True while the :game process is alive, even backgrounded.
     *  launchingGame alone is not enough: it clears on the first
     *  onResume after a pause, but the game (singleTask, own
     *  process) can still be open behind the launcher and keeps
     *  saving into the live folder. Switching profiles then would
     *  load another profile under the running game, whose next
     *  save would contaminate it. Own processes are always visible
     *  to getRunningAppProcesses. On the normal exit path the
     *  process dies and the gate lifts by itself (ensure retries
     *  on the next onResume). */
    private boolean gameProcessAlive() {
        try {
            android.app.ActivityManager am =
                    (android.app.ActivityManager)
                            getSystemService(ACTIVITY_SERVICE);
            if (am == null) return false;
            java.util.List<android.app.ActivityManager
                    .RunningAppProcessInfo> procs =
                    am.getRunningAppProcesses();
            if (procs == null) return false;
            String gameProc = getPackageName() + ":game";
            for (android.app.ActivityManager.RunningAppProcessInfo p
                    : procs) {
                if (gameProc.equals(p.processName)) return true;
            }
        } catch (Exception ignored) { }
        return false;
    }

    /** True while the :game process is still on its way out. Looks at
     *  the pid the Re7Activity recorded when it started (a file under
     *  userDir, readable from both processes) and at the activity
     *  manager list as a fallback. A pid that is gone, or that now
     *  belongs to another process name (pid reuse), is dead. */
    private boolean gameStillExiting() {
        try {
            File f = new File(userDir(this), GAME_PID_FILE);
            if (f.isFile() && f.length() > 0 && f.length() < 32) {
                String s = readSmallFile(f).trim();
                int pid = 0;
                try { pid = Integer.parseInt(s); } catch (Exception ignored) { }
                if (pid > 0) {
                    File proc = new File("/proc/" + pid);
                    if (!proc.exists()) return false;
                    // /proc/<pid>/cmdline reports length()==0 (stat
                    // size), so readSmallFile would return "": read a
                    // fixed buffer instead.
                    String cmd = "";
                    try (FileInputStream fis = new FileInputStream(
                            new File(proc, "cmdline"))) {
                        byte[] b = new byte[256];
                        int n = fis.read(b);
                        if (n > 0) cmd = new String(b, 0, n,
                                StandardCharsets.UTF_8).trim();
                    } catch (Exception ignored) { }
                    // A different process that reused the pid: the game is gone.
                    // cmdline of the game process is "<package>:game".
                    if (!cmd.isEmpty()
                            && !cmd.contains(getPackageName() + ":game")) return false;
                    return true;
                }
            }
        } catch (Throwable ignored) { }
        return gameProcessAlive();
    }

    private interface SaveProfileOp {
        SaveProfiles.State run() throws Exception;
    }

    private void runSaveProfileOp(SaveProfileOp op, int successRes,
                                  String successArg, boolean switching) {
        if (saveProfileState == null || saveProfileError != null) {
            status.setText(getString(R.string.save_profile_failed,
                    saveProfileError != null ? saveProfileError : "?"));
            return;
        }
        if (saveProfileOpsBlocked()) {
            status.setText(R.string.save_profile_busy);
            return;
        }
        saveProfileBusy = true;
        if (play != null) play.setEnabled(false);
        if (switching) status.setText(R.string.save_profile_switching);
        updateSaveProfileUi();
        new Thread(() -> {
            SaveProfiles.State result = null;
            Exception failure = null;
            Exception recoveryFailure = null;
            try {
                result = op.run();
            } catch (Exception e) {
                failure = e;
                // A failed switch leaves its journal behind; recover
                // (redo the interrupted phase from its intact source)
                // before reporting, so the UI never shows a state the
                // folders do not match. Only a failed journal
                // recovery blocks PLAY; any other failure degrades
                // to profiles-disabled with PLAY allowed.
                try {
                    result = SaveProfiles.ensure(saveDir(this),
                            saveProfilesDir(this),
                            getString(R.string.save_profile_default_name));
                } catch (Exception rf) {
                    result = null;
                    recoveryFailure = rf;
                }
            }
            final SaveProfiles.State done = result;
            final Exception failed = failure;
            final Exception recoveryFailed = recoveryFailure;
            ui.post(() -> {
                saveProfileBusy = false;
                saveProfileReady = true;
                saveProfileEnsurePending = false;
                if (done != null) {
                    saveProfileState = done;
                    saveProfileError = null;
                    saveProfileBlocking = false;
                    if (selectedSaveProfileId == null
                            || done.byId(selectedSaveProfileId) == null) {
                        selectedSaveProfileId = done.activeId;
                    }
                    if (failed == null
                            && successRes == R.string.save_profile_created) {
                        for (SaveProfiles.Profile prof : done.profiles) {
                            if (prof.name.equals(successArg)) {
                                selectedSaveProfileId = prof.id;
                                break;
                            }
                        }
                    }
                } else {
                    saveProfileState = null;
                    saveProfileError = recoveryFailed != null
                            ? String.valueOf(recoveryFailed.getMessage())
                            : failed != null
                                    ? String.valueOf(failed.getMessage())
                                    : "?";
                    saveProfileBlocking = recoveryFailed instanceof
                            SaveProfiles.JournalRecoveryException;
                }
                updateSaveProfileUi();
                refresh();
                if (failed == null) {
                    String arg = successArg != null ? successArg
                            : done.active() != null ? done.active().name : "";
                    status.setText(getString(successRes, arg));
                } else {
                    status.setText(getString(R.string.save_profile_failed,
                            String.valueOf(failed.getMessage())));
                }
                runPendingAutoBackup();
            });
        }, "save-profile-op").start();
    }

    private SaveProfiles.Profile selectedSaveProfile() {
        return saveProfileState != null
                ? saveProfileState.byId(selectedSaveProfileId) : null;
    }

    private void showCreateSaveProfile() {
        EditText input = saveProfileNameInput("");
        new AlertDialog.Builder(this)
                .setTitle(R.string.save_profile_create_title)
                .setView(input)
                .setNegativeButton(android.R.string.cancel, null)
                .setPositiveButton(android.R.string.ok, (d, w) -> {
                    String name = input.getText().toString();
                    runSaveProfileOp(() -> SaveProfiles.create(
                                    saveDir(this), saveProfilesDir(this),
                                    getString(R.string.save_profile_default_name),
                                    name),
                            R.string.save_profile_created, name.trim(), false);
                })
                .show();
    }

    private void showRenameSaveProfile() {
        SaveProfiles.Profile sel = selectedSaveProfile();
        if (sel == null) return;
        EditText input = saveProfileNameInput(sel.name);
        new AlertDialog.Builder(this)
                .setTitle(R.string.save_profile_rename_title)
                .setView(input)
                .setNegativeButton(android.R.string.cancel, null)
                .setPositiveButton(android.R.string.ok, (d, w) -> {
                    String name = input.getText().toString();
                    runSaveProfileOp(() -> SaveProfiles.rename(
                                    saveDir(this), saveProfilesDir(this),
                                    getString(R.string.save_profile_default_name),
                                    sel.id, name),
                            R.string.save_profile_renamed, name.trim(), false);
                })
                .show();
    }

    private EditText saveProfileNameInput(String initial) {
        EditText input = new EditText(this);
        input.setSingleLine(true);
        input.setHint(R.string.save_profile_name_hint);
        input.setText(initial);
        input.setSelection(input.getText().length());
        input.setInputType(InputType.TYPE_CLASS_TEXT
                | InputType.TYPE_TEXT_FLAG_CAP_WORDS);
        input.setFilters(new InputFilter[] {
                new InputFilter.LengthFilter(SaveProfiles.MAX_NAME_CHARS) });
        int pad = dp(20);
        input.setPadding(pad, dp(12), pad, dp(12));
        return input;
    }

    private void confirmSwitchSaveProfile() {
        SaveProfiles.Profile sel = selectedSaveProfile();
        if (sel == null || saveProfileState == null
                || sel.id.equals(saveProfileState.activeId)) return;
        SaveProfiles.Profile active = saveProfileState.active();
        new AlertDialog.Builder(this)
                .setTitle(R.string.save_profile_switch_title)
                .setMessage(getString(R.string.save_profile_switch_message,
                        active != null ? active.name : "?",
                        sel.name))
                .setNegativeButton(android.R.string.cancel, null)
                .setPositiveButton(R.string.save_profile_change, (d, w) ->
                        runSaveProfileOp(() -> SaveProfiles.switchTo(
                                        saveDir(this), saveProfilesDir(this),
                                        getString(R.string.save_profile_default_name),
                                        sel.id),
                                R.string.save_profile_switched, sel.name, true))
                .show();
    }

    private void confirmDeleteSaveProfile() {
        SaveProfiles.Profile sel = selectedSaveProfile();
        if (sel == null || saveProfileState == null
                || sel.id.equals(saveProfileState.activeId)) return;
        new AlertDialog.Builder(this)
                .setTitle(R.string.save_profile_delete_title)
                .setMessage(getString(R.string.save_profile_delete_message,
                        sel.name))
                .setNegativeButton(android.R.string.cancel, null)
                .setPositiveButton(R.string.save_profile_delete, (d, w) ->
                        runSaveProfileOp(() -> SaveProfiles.delete(
                                        saveDir(this), saveProfilesDir(this),
                                        getString(R.string.save_profile_default_name),
                                        sel.id),
                                R.string.save_profile_deleted, sel.name, false))
                .show();
    }

    /** Tools-page save-profiles section, in the settings sheet's own
     *  palette/row shapes (owner mockup): section header, active card
     *  with Change Profile, manager card, available-slots card, path
     *  note. Only containers are new; background/music are untouched. */
    private void buildSaveProfilesSection(LinearLayout page) {
        LinearLayout section = new LinearLayout(this);
        section.setOrientation(LinearLayout.VERTICAL);
        LinearLayout.LayoutParams sectionLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT);
        sectionLp.topMargin = dp(16);
        page.addView(section, sectionLp);

        TextView header = new TextView(this);
        header.setText("▣  " + getString(R.string.save_profiles_title));
        header.setTextColor(COL_AMBER_LIGHT);
        header.setTextSize(TypedValue.COMPLEX_UNIT_SP, 11);
        header.setTypeface(Typeface.DEFAULT_BOLD);
        header.setLetterSpacing(0.06f);
        section.addView(header);
        TextView profilesCaption = new TextView(this);
        profilesCaption.setText(R.string.caption_save_profiles);
        profilesCaption.setTextColor(COL_MUTED);
        profilesCaption.setTextSize(TypedValue.COMPLEX_UNIT_SP, 11);
        profilesCaption.setPadding(0, dp(2), 0, dp(4));
        section.addView(profilesCaption);

        LinearLayout activeCard = saveProfileCard();
        TextView activeTitle = saveProfileCardTitle(
                R.string.save_profile_active_title);
        activeCard.addView(activeTitle);
        LinearLayout activeRow = new LinearLayout(this);
        activeRow.setOrientation(LinearLayout.HORIZONTAL);
        activeRow.setGravity(Gravity.CENTER_VERTICAL);
        LinearLayout.LayoutParams activeRowLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT);
        activeRowLp.topMargin = dp(6);
        saveProfileActiveText = new TextView(this);
        saveProfileActiveText.setTextColor(COL_TEXT);
        saveProfileActiveText.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13);
        saveProfileActiveText.setSingleLine(true);
        saveProfileActiveText.setEllipsize(
                android.text.TextUtils.TruncateAt.END);
        saveProfileActiveText.setGravity(Gravity.START | Gravity.CENTER_VERTICAL);
        saveProfileActiveText.setPadding(dp(12), dp(8), dp(12), dp(8));
        saveProfileActiveText.setBackground(
                heroBg(COL_PANEL, COL_MOSS_STROKE, 10));
        activeRow.addView(saveProfileActiveText, new LinearLayout.LayoutParams(
                0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        saveProfileChangeBtn = new Button(this);
        saveProfileChangeBtn.setText(R.string.save_profile_change);
        saveProfileChangeBtn.setOnClickListener(
                v -> confirmSwitchSaveProfile());
        stylePlayButton(saveProfileChangeBtn);
        saveProfileChangeBtn.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
        saveProfileChangeBtn.setPadding(dp(14), dp(6), dp(14), dp(6));
        LinearLayout.LayoutParams changeLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT,
                ViewGroup.LayoutParams.WRAP_CONTENT);
        changeLp.leftMargin = dp(10);
        activeRow.addView(saveProfileChangeBtn, changeLp);
        activeCard.addView(activeRow, activeRowLp);
        section.addView(activeCard);

        LinearLayout managerCard = saveProfileCard();
        LinearLayout managerRow = new LinearLayout(this);
        managerRow.setOrientation(LinearLayout.HORIZONTAL);
        managerRow.setGravity(Gravity.CENTER_VERTICAL);
        TextView managerTitle = saveProfileCardTitle(
                R.string.save_profile_manager);
        managerRow.addView(managerTitle, new LinearLayout.LayoutParams(
                0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        saveProfileNewBtn = saveProfileSmallButton(
                R.string.save_profile_new, COL_AMBER_LIGHT);
        saveProfileNewBtn.setOnClickListener(v -> showCreateSaveProfile());
        managerRow.addView(saveProfileNewBtn);
        saveProfileRenameBtn = saveProfileSmallButton(
                R.string.save_profile_rename, COL_TEXT);
        saveProfileRenameBtn.setOnClickListener(v -> showRenameSaveProfile());
        managerRow.addView(saveProfileRenameBtn);
        saveProfileDeleteBtn = saveProfileSmallButton(
                R.string.save_profile_delete, COL_AMBER_LIGHT);
        saveProfileDeleteBtn.setOnClickListener(
                v -> confirmDeleteSaveProfile());
        managerRow.addView(saveProfileDeleteBtn);
        managerCard.addView(managerRow);
        section.addView(managerCard);

        LinearLayout listCard = saveProfileCard();
        listCard.addView(saveProfileCardTitle(
                R.string.save_profile_available));
        saveProfileListLayout = new LinearLayout(this);
        saveProfileListLayout.setOrientation(LinearLayout.VERTICAL);
        listCard.addView(saveProfileListLayout);
        section.addView(listCard);

        saveProfileNoteText = new TextView(this);
        saveProfileNoteText.setTextColor(COL_MUTED);
        saveProfileNoteText.setTextSize(TypedValue.COMPLEX_UNIT_SP, 10);
        saveProfileNoteText.setPadding(dp(12), dp(8), dp(12), dp(8));
        saveProfileNoteText.setBackground(
                heroBg(COL_PANEL, COL_MOSS_STROKE, 10));
        LinearLayout.LayoutParams noteLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT);
        noteLp.topMargin = dp(6);
        section.addView(saveProfileNoteText, noteLp);
    }

    private LinearLayout saveProfileCard() {
        LinearLayout card = new LinearLayout(this);
        card.setOrientation(LinearLayout.VERTICAL);
        card.setPadding(dp(14), dp(10), dp(14), dp(10));
        card.setBackground(heroBg(COL_CARD_GLASS, COL_MOSS_STROKE, 10));
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.topMargin = dp(6);
        card.setLayoutParams(lp);
        return card;
    }

    private TextView saveProfileCardTitle(int res) {
        TextView t = new TextView(this);
        t.setText(res);
        t.setTextColor(COL_TEXT);
        t.setTextSize(TypedValue.COMPLEX_UNIT_SP, 14);
        t.setTypeface(Typeface.DEFAULT_BOLD);
        t.setSingleLine(true);
        t.setEllipsize(android.text.TextUtils.TruncateAt.END);
        return t;
    }

    private Button saveProfileSmallButton(int res, int textColor) {
        Button btn = new Button(this);
        btn.setText(res);
        btn.setAllCaps(false);
        btn.setSingleLine(true);
        btn.setTextColor(textColor);
        btn.setTextSize(TypedValue.COMPLEX_UNIT_SP, 11);
        btn.setPadding(dp(10), dp(4), dp(10), dp(4));
        btn.setBackground(heroBg(COL_PANEL, COL_MOSS_STROKE, 10));
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT,
                ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.leftMargin = dp(6);
        btn.setLayoutParams(lp);
        return btn;
    }

    /** Re-renders the hero pill and the Tools section from the last
     *  core state snapshot. Stats come from the core: the active
     *  profile reports the live folder, inactive ones their isolated
     *  folder. Safe to call before the views exist. */
    private void updateSaveProfileUi() {
        SaveProfiles.Profile active = saveProfileState != null
                ? saveProfileState.active() : null;
        if (heroSaveProfileBtn != null) {
            heroSaveProfileBtn.setText(active != null
                    ? getString(R.string.save_profile_hero, active.name)
                    : saveProfileBusy || !saveProfileReady
                            ? getString(R.string.save_profile_loading)
                            : getString(R.string.save_profile_failed,
                                    saveProfileError != null
                                            ? saveProfileError : "?"));
            heroSaveProfileBtn.setEnabled(!saveProfileBusy);
        }
        if (saveProfileActiveText == null) return;
        if (saveProfileState != null
                && (selectedSaveProfileId == null
                        || saveProfileState.byId(selectedSaveProfileId) == null)) {
            selectedSaveProfileId = saveProfileState.activeId;
        }
        saveProfileActiveText.setText(active != null
                ? getString(R.string.save_profile_active_line, active.name,
                        active.fileCount, cacheSizeLabel(active.bytes))
                : saveProfileBusy || !saveProfileReady
                        ? getString(R.string.save_profile_loading)
                        : getString(saveProfileBlocking
                                        ? R.string.save_profile_failed
                                        : R.string.save_profile_degraded,
                                saveProfileError != null
                                        ? saveProfileError : "?"));
        saveProfileNoteText.setText(getString(R.string.save_profile_note,
                saveProfilesDir(this).getAbsolutePath(),
                saveDir(this).getAbsolutePath()));
        boolean blocked = saveProfileOpsBlocked()
                || saveProfileState == null;
        SaveProfiles.Profile sel = selectedSaveProfile();
        boolean selInactive = sel != null && saveProfileState != null
                && !sel.id.equals(saveProfileState.activeId);
        saveProfileChangeBtn.setEnabled(!blocked && selInactive);
        saveProfileNewBtn.setEnabled(!blocked);
        saveProfileRenameBtn.setEnabled(!blocked && sel != null);
        saveProfileDeleteBtn.setEnabled(!blocked && selInactive
                && saveProfileState.profiles.size() > 1);
        // Rebuild the list rows only when something they show changed.
        // Every tap and every updateSettingButtons() used to remove and
        // recreate all row Buttons (each with a fresh background), which
        // churned the UI while the backup thread was busy.
        if (saveProfileState == null) {
            saveProfileListSig = null;
            saveProfileListLayout.removeAllViews();
            return;
        }
        StringBuilder sig = new StringBuilder();
        sig.append(saveProfileState.activeId).append('|')
                .append(selectedSaveProfileId).append('|')
                .append(blocked).append('|')
                .append(getString(R.string.save_profile_row_active)).append('|')
                .append(getString(R.string.save_profile_row_selected)).append('|')
                .append(getString(R.string.save_profile_row)).append('|');
        for (SaveProfiles.Profile prof : saveProfileState.profiles) {
            sig.append(prof.id).append('\u0001').append(prof.name)
                    .append('\u0001').append(prof.fileCount)
                    .append('\u0001').append(prof.bytes).append('\u0002');
        }
        String signature = sig.toString();
        if (signature.equals(saveProfileListSig)
                && saveProfileListLayout.getChildCount()
                        == saveProfileState.profiles.size()) return;
        saveProfileListSig = signature;
        saveProfileListLayout.removeAllViews();
        for (SaveProfiles.Profile prof : saveProfileState.profiles) {
            boolean isActive = prof.id.equals(saveProfileState.activeId);
            boolean isSelected = prof.id.equals(selectedSaveProfileId);
            Button row = new Button(this);
            row.setAllCaps(false);
            row.setSingleLine(true);
            row.setEllipsize(android.text.TextUtils.TruncateAt.END);
            row.setGravity(Gravity.START | Gravity.CENTER_VERTICAL);
            row.setPadding(dp(12), dp(4), dp(12), dp(4));
            row.setTextColor(isActive ? COL_SUCCESS : COL_TEXT);
            row.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
            row.setText(getString(isActive
                            ? R.string.save_profile_row_active
                            : isSelected
                                    ? R.string.save_profile_row_selected
                                    : R.string.save_profile_row,
                    prof.name, prof.fileCount,
                    cacheSizeLabel(prof.bytes)));
            row.setBackground(isActive
                    ? heroBg(COL_MOSS, COL_PILL_STROKE, 10)
                    : isSelected
                            ? heroBg(COL_PANEL_ALT, COL_MOSS_STROKE, 10)
                            : heroBg(COL_PANEL, COL_MOSS_STROKE, 10));
            row.setEnabled(!blocked);
            final String id = prof.id;
            row.setOnClickListener(v -> {
                selectedSaveProfileId = id;
                updateSaveProfileUi();
            });
            LinearLayout.LayoutParams rowLp = new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT, dp(38));
            rowLp.topMargin = dp(5);
            saveProfileListLayout.addView(row, rowLp);
        }
    }

    /* Automatic save + cache backup (AutoBackup): triggers are the
     * return to the launcher after playing, a periodic check while
     * the launcher stays open, and right before a cache import
     * replaces the cache folders. Never runs while the game is
     * running, always on a low-priority background thread, deduped by
     * fingerprint and throttled (return/pre-import bypass the time
     * throttle; the fingerprint still dedups). Manual "Backup Saves"
     * above is unchanged. Restore is manual only. */
    private void maybeAutoBackup(String reason, boolean bypassThrottle) {
        if (saveProfileBusy && !autoBackupRunning) {
            // The return-from-game backup must not be lost just
            // because the async profile ensure is still copying.
            pendingAutoBackupReason = reason;
            pendingAutoBackupBypass |= bypassThrottle;
            return;
        }
        // Never back up while the :game process is alive (it can sit
        // behind the launcher still writing saves). Wait and retry
        // instead of dropping the trigger; a PLAY cancels the retry.
        if (launchingGame) {
            // PLAY wins: drop any pending retry so it cannot fire
            // while the game is in the foreground, and start clean
            // for the next return.
            ui.removeCallbacks(autoBackupRetry);
            autoBackupRetryScheduled = false;
            autoBackupRetries = 0;
            return;
        }
        if (gameProcessAlive()) {
            if (!autoBackupRetryScheduled
                    && autoBackupRetries < AUTO_BACKUP_MAX_RETRIES) {
                autoBackupRetryScheduled = true;
                autoBackupRetries++;
                autoBackupRetryReason = reason;
                autoBackupRetryBypass = bypassThrottle;
                ui.postDelayed(autoBackupRetry, AUTO_BACKUP_RETRY_MS);
            }
            return;
        }
        autoBackupRetries = 0;
        if (cacheImporting || importer != null || autoBackupRunning
                || manualBackupRunning || saveProfileBusy
                || cacheClearRunning) return;
        if (!bypassThrottle) {
            long lastAt = getSharedPreferences(PREFS, MODE_PRIVATE)
                    .getLong(PREF_AUTO_BACKUP_AT, 0L);
            if (lastAt > 0L && System.currentTimeMillis() - lastAt
                    < AUTO_BACKUP_MIN_INTERVAL_MS) return;
        }
        autoBackupRunning = true;
        final AutoBackup.Cancellation cancellation =
                new AutoBackup.Cancellation();
        autoBackupCancellation = cancellation;
        Thread t = new Thread(() -> {
            android.os.Process.setThreadPriority(
                    android.os.Process.THREAD_PRIORITY_BACKGROUND);
            try {
                runAutoBackupSync(reason, false, cancellation, false);
            } finally {
                if (autoBackupCancellation == cancellation) {
                    autoBackupCancellation = null;
                }
                autoBackupRunning = false;
                ui.post(() -> {
                    if (saveProfileEnsurePending)
                        ensureSaveProfilesAsync();
                    runPendingAutoBackup();
                });
            }
        }, "auto-backup");
        t.setPriority(Thread.MIN_PRIORITY);
        t.start();
    }

    /** Synchronous core, background threads only. Records the covered
     *  fingerprint on success and the attempt time for the throttle
     *  on every outcome except CANCELLED (PLAY won: no prefs at all,
     *  no status line). Reports on the status line unless
     *  {@code quiet} (pre-import: import progress owns the status).
     *  {@code cancellation} is null for pre-import, which PLAY must
     *  never cancel. */
    private AutoBackup.Result runAutoBackupSync(String reason, boolean quiet,
                                                AutoBackup.Cancellation cancellation,
                                                boolean includeJit) {
        SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
        String last = p.getString(PREF_AUTO_BACKUP_LAST, "");
        int cut = last.indexOf(" (");
        AutoBackup.Result r = AutoBackup.run(backupDir(this), saveDir(this),
                new File(userDir(this), "steam_saves"), userDir(this), reason,
                "v" + BuildConfig.VERSION_NAME + " (" + BuildConfig.VERSION_CODE + ")",
                p.getString(PREF_AUTO_BACKUP_FP, ""),
                cut > 0 ? last.substring(0, cut) : last, cancellation,
                includeJit);
        if (r.kind == AutoBackup.Kind.CANCELLED) return r;
        // Attempt throttle: unchanged/empty/no-space/failed runs also
        // count, so launcher-open does not retry them back to back.
        // Return-from-game and pre-import bypass the throttle check.
        p.edit().putLong(PREF_AUTO_BACKUP_AT, System.currentTimeMillis())
                .apply();
        if (r.kind == AutoBackup.Kind.DONE) {
            SharedPreferences.Editor e = p.edit()
                    .putString(PREF_AUTO_BACKUP_LAST,
                            r.file.getName() + " (" + cacheSizeLabel(r.bytes) + ")");
            if (!r.fingerprint.isEmpty()) e.putString(PREF_AUTO_BACKUP_FP, r.fingerprint);
            e.apply();
            if (!quiet) {
                ui.post(() -> {
                    if (!isFinishing() && !isDestroyed()) {
                        status.setText(getString(R.string.status_auto_backup_done,
                                r.file.getName(), cacheSizeLabel(r.bytes)));
                    }
                });
            }
        } else if (!quiet && r.kind == AutoBackup.Kind.SKIPPED_SPACE) {
            ui.post(() -> {
                if (!isFinishing() && !isDestroyed()) {
                    status.setText(getString(
                            R.string.status_auto_backup_no_space, r.message));
                }
            });
        } else if (!quiet && r.kind == AutoBackup.Kind.FAILED) {
            ui.post(() -> {
                if (!isFinishing() && !isDestroyed()) {
                    status.setText(getString(
                            R.string.status_auto_backup_failed, r.message));
                }
            });
        }
        return r;
    }

    /** Pre-import guard, called on the import/download background
     *  thread before extractCacheZip swaps the cache folders: the
     *  current saves + cache are backed up first (dedup makes this a
     *  no-op when the newest backup already covers them). A failed
     *  backup is logged (AutoBackup.TAG) but does not block the
     *  import the user confirmed / the automatic embedded import. */
    private void backupBeforeCacheImport() {
        try {
            if (optimizedCacheBytes() <= 0L) return;
            // Null token: pre-import is never PLAY-cancelled.
            // includeJit=true: this is the one backup that must still
            // cover the whole cache being replaced.
            runAutoBackupSync("pre-import", true, null, true);
        } catch (Exception e) {
            android.util.Log.w(AutoBackup.TAG,
                    "pre-import backup failed: " + e);
        }
    }

    private void copyRuntimeLog() {
        StringBuilder sb = new StringBuilder();
        appendDiagnosticHeader(sb);
        File logFile = new File(userDir(this), "runtime.log");
        boolean hasLog = logFile.isFile() && logFile.length() > 0L;
        if (hasLog) {
            appendTailFiltered(sb, logFile, 256L * 1024L, "copy-log");
        }
        File errFile = new File(userDir(this), "mali_crash_log.txt");
        if (!errFile.isFile()) errFile = new File(userDir(this), "stderr.log");
        if (errFile.isFile() && errFile.length() > 0L) {
            String errTail = readSmallFile(errFile);
            if (!errTail.isEmpty()) {
                sb.append("\n--- stderr / JIT ---\n").append(errTail).append('\n');
            }
        }
        String out = sb.toString();
        ClipboardManager cm = (ClipboardManager) getSystemService(CLIPBOARD_SERVICE);
        if (cm != null) {
            cm.setPrimaryClip(ClipData.newPlainText("re7-runtime.log", out));
            if (hasLog) status.setText(getString(R.string.status_log_copied, Math.max(1, out.length() / 1024)));
            else status.setText(R.string.status_log_empty);
        }
    }

    private String buildExportLog() {
        StringBuilder sb = new StringBuilder(65536);
        appendDiagnosticHeader(sb);
        File u = userDir(this);
        sb.append("\n=== runtime.log ===\n");
        appendTailFiltered(sb, new File(u, "runtime.log"), 2L * 1024L * 1024L, "export-log");

        /* archive_prev_log() in android_main.c moves the previous session's
         * runtime.log into logs/runtime_YYYYMMDD_HHMMSS.log at each app
         * start, so the export also carries the newest archived session. */
        File logsDir = new File(u, "logs");
        File[] prevLogs = logsDir.listFiles((dir, name) ->
                name.startsWith("runtime_") && name.endsWith(".log"));
        if (prevLogs != null && prevLogs.length > 0) {
            java.util.Arrays.sort(prevLogs,
                    (a, b) -> Long.compare(b.lastModified(), a.lastModified()));
            File newestPrev = prevLogs[0];
            if (newestPrev != null && newestPrev.isFile() && newestPrev.length() > 0L) {
                sb.append("\n=== logs/").append(newestPrev.getName()).append(" ===\n");
                appendTailFiltered(sb, newestPrev, 2L * 1024L * 1024L, "export-log");
            }
        }

        File errFile = new File(u, "mali_crash_log.txt");
        if (!errFile.isFile()) errFile = new File(u, "stderr.log");
        if (errFile.isFile() && errFile.length() > 0L) {
            sb.append("\n=== ").append(errFile.getName()).append(" ===\n");
            /* The driver prints its boot lines (e.g. "[FristOneRR]
             * ... kraid mask=0x0" with FRR_LOG=1) at the very top,
             * which the 512 KB tail below drops once the log grows.
             * Keep the first 16 KB too, labelled, so the A/B proof
             * is always in the export. */
            if (errFile.length() > 512L * 1024L) {
                appendHead(sb, errFile, 16L * 1024L, "export-log-head");
            }
            appendTailFiltered(sb, errFile, 512L * 1024L, "export-log");
        }

        File[] extras = u.listFiles((dir, name) -> {
            String lo = name.toLowerCase(Locale.US);
            return lo.startsWith("crash") || lo.startsWith("stopdump") || lo.startsWith("port-last-trap")
                    || lo.endsWith("_d3d11.log") || lo.endsWith("_dxgi.log") || lo.endsWith(".dmp.txt");
        });
        if (extras != null && extras.length > 0) {
            java.util.Arrays.sort(extras, (a, b) -> Long.compare(b.lastModified(), a.lastModified()));
            int count = Math.min(extras.length, 4);
            for (int i = 0; i < count; i++) {
                if (!extras[i].isFile() || extras[i].length() <= 0L) continue;
                sb.append("\n=== ").append(extras[i].getName()).append(" ===\n");
                appendTailFiltered(sb, extras[i], 256L * 1024L, "export-log");
            }
        }

        sb.append("\n=== logcat (recent process lines) ===\n");
        try {
            /* The game runs in android:process=":game", not in this launcher
             * process: read the game pid from ActivityManager. If it is gone
             * (crash before the export), take the recent system buffer and
             * drop the native RE2Recomp mirror of runtime.log. */
            int gamePid = -1;
            try {
                android.app.ActivityManager am =
                        (android.app.ActivityManager) getSystemService(ACTIVITY_SERVICE);
                if (am != null) {
                    List<android.app.ActivityManager.RunningAppProcessInfo> procs =
                            am.getRunningAppProcesses();
                    if (procs != null) {
                        for (android.app.ActivityManager.RunningAppProcessInfo pi : procs) {
                            if (pi != null && pi.processName != null
                                    && pi.processName.endsWith(":game")) {
                                gamePid = pi.pid;
                                break;
                            }
                        }
                    }
                }
            } catch (Exception ignored) {
                gamePid = -1;
            }
            final int maxChars = 200 * 1024;
            Process proc;
            if (gamePid > 0) {
                proc = new ProcessBuilder("logcat", "-d", "-t", "800", "--pid=" + gamePid)
                        .redirectErrorStream(true).start();
            } else {
                proc = new ProcessBuilder("logcat", "-d", "-t", "2000")
                        .redirectErrorStream(true).start();
            }
            try (BufferedReader br = new BufferedReader(new InputStreamReader(proc.getInputStream(), StandardCharsets.UTF_8))) {
                String line;
                if (gamePid > 0) {
                    int totalChars = 0;
                    while ((line = br.readLine()) != null && totalChars < maxChars) {
                        sb.append(line).append('\n');
                        totalChars += line.length() + 1;
                    }
                } else {
                    java.util.ArrayDeque<String> kept = new java.util.ArrayDeque<>();
                    while ((line = br.readLine()) != null) {
                        if (line.contains(" RE2Recomp:")) continue;
                        if (kept.size() == 400) kept.removeFirst();
                        kept.addLast(line);
                    }
                    int totalChars = 0;
                    for (String k : kept) totalChars += k.length() + 1;
                    while (totalChars > maxChars && !kept.isEmpty()) {
                        totalChars -= kept.removeFirst().length() + 1;
                    }
                    for (String k : kept) sb.append(k).append('\n');
                }
            }
            proc.destroy();
        } catch (Exception e) {
            sb.append("(logcat unavailable: ").append(e.getMessage()).append(")\n");
        }
        return sb.toString();
    }

    /* Export log must always give a visible sign of life. The old
     * flow only opened the ACTION_CREATE_DOCUMENT picker and sent
     * every result to `status`, which lives on the home screen
     * BEHIND the settings panel: a failed/cancelled picker looked
     * like "nothing happens". Now the file is written directly to
     * the accessible diagnostics/ folder (same place as the diag
     * zip) with Toast + dialog feedback visible over the panel;
     * the picker is only the fallback when the direct write fails. */
    private void exportRuntimeLog() {
        if (logExportRunning) {
            Toast.makeText(this, R.string.log_export_working, Toast.LENGTH_SHORT).show();
            return;
        }
        logExportRunning = true;
        Toast.makeText(this, R.string.log_export_working, Toast.LENGTH_SHORT).show();
        String ts = new java.text.SimpleDateFormat("yyyyMMdd-HHmmss", Locale.US).format(new java.util.Date());
        new Thread(() -> {
            File out = null;
            try {
                byte[] payload = buildExportLog().getBytes(StandardCharsets.UTF_8);
                out = new File(diagnosticsDir(this), "re7-log-" + ts + ".txt");
                try (FileOutputStream fos = new FileOutputStream(out)) {
                    fos.write(payload);
                    fos.flush();
                }
                if (!out.isFile() || out.length() <= 0L)
                    throw new IOException("direct log write produced no file");
                final String path = out.getAbsolutePath();
                final String name = out.getName();
                final long kb = Math.max(1L, (out.length() + 1023L) / 1024L);
                ui.post(() -> {
                    logExportRunning = false;
                    if (isFinishing() || isDestroyed()) return;
                    status.setText(getString(R.string.status_log_exported, (int) kb));
                    Toast.makeText(this, getString(R.string.status_log_exported, (int) kb),
                            Toast.LENGTH_LONG).show();
                    showSavedFileDialog(R.string.log_export_title,
                            getString(R.string.log_export_message, name, path, kb), path);
                });
            } catch (Exception e) {
                // Never leave a truncated log behind in diagnostics/:
                // remove the partial direct-write file before the
                // picker fallback offers a fresh destination.
                if (out != null && out.isFile()) out.delete();
                ui.post(() -> {
                    logExportRunning = false;
                    if (isFinishing() || isDestroyed()) return;
                    String msg = getString(R.string.status_log_export_failed,
                            String.valueOf(e.getMessage()));
                    status.setText(msg);
                    Toast.makeText(this, msg, Toast.LENGTH_LONG).show();
                    exportRuntimeLogViaPicker(ts);
                });
            }
        }, "log-export-direct").start();
    }

    /* Fallback only: let the user pick the destination. Launch
     * failure and picker cancellation are reported with Toast/dialog
     * over the panel, never only through the hidden `status`. */
    private void exportRuntimeLogViaPicker(String ts) {
        Intent i = new Intent(Intent.ACTION_CREATE_DOCUMENT);
        i.addCategory(Intent.CATEGORY_OPENABLE);
        i.setType("text/plain");
        i.putExtra(Intent.EXTRA_TITLE, "re7-log-" + ts + ".txt");
        try {
            startActivityForResult(i, EXPORT_LOG);
        } catch (Exception e) {
            String msg = getString(R.string.status_log_export_failed,
                    String.valueOf(e.getMessage()));
            status.setText(msg);
            Toast.makeText(this, msg, Toast.LENGTH_LONG).show();
            new AlertDialog.Builder(this)
                    .setTitle(R.string.log_export_title)
                    .setMessage(msg)
                    .setPositiveButton(android.R.string.ok, null)
                    .show();
        }
    }

    /* "Saved to ..." dialog shared by log export and the diagnostic
     * package: name/path/size in the message, copy-path button. */
    private void showSavedFileDialog(int titleRes, String message, String path) {
        new AlertDialog.Builder(this)
                .setTitle(titleRes)
                .setMessage(message)
                .setPositiveButton(android.R.string.ok, null)
                .setNeutralButton(R.string.diag_zip_copy_path, (d, w) -> {
                    ClipboardManager cm = (ClipboardManager)
                            getSystemService(CLIPBOARD_SERVICE);
                    if (cm != null) {
                        cm.setPrimaryClip(ClipData.newPlainText(
                                "re7-saved-file-path", path));
                        Toast.makeText(this, R.string.log_export_path_copied,
                                Toast.LENGTH_SHORT).show();
                    }
                })
                .show();
    }

    /* Item 3 (fila local): etiquetas personalizadas nos logs salvos.
     * Tools -> "Saved Logs & Tags": snapshot the current export
     * payload into user/saved_logs with user tags (sanitized by
     * LogTags, never a path), list/filter snapshots by tag, edit
     * tags, copy or delete one. Same sheet palette/rows as the rest
     * of Tools; hero background and ambient music are untouched.
     * Listing/saving run off the main thread; the dialog only shows
     * what is actually on disk. */
    private void showLogTagsDialog() {
        String filter = getSharedPreferences(PREFS, MODE_PRIVATE)
                .getString(PREF_LOG_TAGS_FILTER, "");
        File dir = LogTags.savedLogsDir(userDir(this));
        new Thread(() -> {
            List<LogTags.Entry> all = LogTags.listSaved(dir, "");
            List<LogTags.Entry> shown = LogTags.listSaved(dir, filter);
            ui.post(() -> {
                if (isFinishing() || isDestroyed()) return;
                buildLogTagsDialog(dir, all, shown, filter);
            });
        }, "log-tags-list").start();
    }

    private EditText logTagsInput(String hint, String prefill) {
        EditText input = new EditText(this);
        input.setHint(hint);
        input.setText(prefill == null ? "" : prefill);
        input.setSelection(input.getText().length());
        input.setSingleLine(true);
        input.setTextColor(COL_TEXT);
        input.setHintTextColor(COL_MUTED);
        input.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13);
        input.setBackground(heroBg(COL_CARD_GLASS, COL_MOSS_STROKE, 10));
        input.setPadding(dp(12), dp(8), dp(12), dp(8));
        input.setInputType(android.text.InputType.TYPE_CLASS_TEXT
                | android.text.InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS);
        return input;
    }

    private TextView logTagsLabel(String text, int color, float sp) {
        TextView t = new TextView(this);
        t.setText(text);
        t.setTextColor(color);
        t.setTextSize(TypedValue.COMPLEX_UNIT_SP, sp);
        return t;
    }

    private String logSizeLabel(long bytes) {
        if (bytes < 1024L) return bytes + " B";
        if (bytes < 1024L * 1024L)
            return String.format(Locale.ROOT, "%.0f KB", bytes / 1024.0);
        return String.format(Locale.ROOT, "%.1f MB", bytes / (1024.0 * 1024.0));
    }

    private void buildLogTagsDialog(File dir, List<LogTags.Entry> all,
                                    List<LogTags.Entry> shown, String filter) {
        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setPadding(dp(18), dp(14), dp(18), dp(10));
        root.setBackgroundColor(COL_CHARCOAL);
        root.addView(logTagsLabel(getString(R.string.log_tags_hint), COL_MUTED, 12));
        List<String> known = LogTags.allTags(all);
        if (!known.isEmpty()) {
            TextView knownView = logTagsLabel(
                    getString(R.string.log_tags_known, LogTags.formatTags(known)),
                    COL_AMBER_LIGHT, 12);
            knownView.setPadding(0, dp(6), 0, 0);
            root.addView(knownView);
        }
        EditText filterInput = logTagsInput(
                getString(R.string.log_tags_filter_hint), filter);
        LinearLayout.LayoutParams inputLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT);
        inputLp.topMargin = dp(10);
        root.addView(filterInput, inputLp);

        final AlertDialog[] holder = new AlertDialog[1];
        LinearLayout filterRow = new LinearLayout(this);
        filterRow.setOrientation(LinearLayout.HORIZONTAL);
        filterRow.setPadding(0, dp(8), 0, 0);
        Button applyBtn = new Button(this);
        applyBtn.setText(R.string.log_tags_filter_apply);
        styleHeroButton(applyBtn, COL_MOSS, COL_PILL_STROKE);
        applyBtn.setOnClickListener(v -> {
            String next = LogTags.formatTags(
                    LogTags.parseTags(filterInput.getText().toString()));
            getSharedPreferences(PREFS, MODE_PRIVATE).edit()
                    .putString(PREF_LOG_TAGS_FILTER, next).apply();
            if (holder[0] != null) holder[0].dismiss();
            showLogTagsDialog();
        });
        filterRow.addView(applyBtn, new LinearLayout.LayoutParams(
                0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        Button clearBtn = new Button(this);
        clearBtn.setText(R.string.log_tags_filter_clear);
        styleHeroButton(clearBtn, COL_CARD_GLASS, COL_MOSS_STROKE);
        clearBtn.setOnClickListener(v -> {
            getSharedPreferences(PREFS, MODE_PRIVATE).edit()
                    .putString(PREF_LOG_TAGS_FILTER, "").apply();
            if (holder[0] != null) holder[0].dismiss();
            showLogTagsDialog();
        });
        LinearLayout.LayoutParams clearLp = new LinearLayout.LayoutParams(
                0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        clearLp.leftMargin = dp(8);
        filterRow.addView(clearBtn, clearLp);
        root.addView(filterRow);

        Button saveBtn = new Button(this);
        saveBtn.setText(R.string.log_tags_save_current);
        styleHeroButton(saveBtn, COL_AMBER, COL_AMBER_LIGHT);
        saveBtn.setTextColor(0xFF241605);
        saveBtn.setTypeface(Typeface.DEFAULT_BOLD);
        saveBtn.setOnClickListener(v -> promptSaveLogWithTags(dir, holder[0]));
        LinearLayout.LayoutParams saveLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT);
        saveLp.topMargin = dp(8);
        root.addView(saveBtn, saveLp);

        TextView countView = logTagsLabel(
                getString(R.string.log_tags_count, shown.size(), all.size()),
                COL_MUTED, 12);
        countView.setPadding(0, dp(10), 0, dp(2));
        root.addView(countView);

        LinearLayout list = new LinearLayout(this);
        list.setOrientation(LinearLayout.VERTICAL);
        if (shown.isEmpty()) {
            list.addView(logTagsLabel(filter == null || filter.isEmpty()
                    ? getString(R.string.log_tags_empty)
                    : getString(R.string.log_tags_empty_filtered, filter),
                    COL_MUTED, 13));
        }
        java.text.SimpleDateFormat dateFmt =
                new java.text.SimpleDateFormat("yyyy-MM-dd HH:mm", Locale.US);
        for (LogTags.Entry e : shown) {
            Button row = new Button(this);
            String tagsLabel = e.tags.isEmpty()
                    ? getString(R.string.log_tags_no_tags)
                    : LogTags.formatTags(e.tags);
            row.setText(twoLineText(e.name(),
                    getString(R.string.log_tags_entry_sub,
                            dateFmt.format(new java.util.Date(e.modifiedMs)),
                            logSizeLabel(e.bytes), tagsLabel),
                    13f, 11f, COL_TEXT));
            row.setGravity(Gravity.START | Gravity.CENTER_VERTICAL);
            styleHeroButton(row, COL_PANEL_ALT, COL_MOSS_STROKE);
            row.setOnClickListener(v -> showSavedLogActions(dir, e, holder[0]));
            LinearLayout.LayoutParams rowLp = new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT,
                    ViewGroup.LayoutParams.WRAP_CONTENT);
            rowLp.topMargin = dp(6);
            list.addView(row, rowLp);
        }
        ScrollView scroll = new ScrollView(this);
        scroll.addView(list);
        root.addView(scroll, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dp(260)));

        holder[0] = new AlertDialog.Builder(this)
                .setTitle(R.string.log_tags_title)
                .setView(root)
                .setNegativeButton(android.R.string.cancel, null)
                .show();
    }

    private void promptSaveLogWithTags(File dir, AlertDialog parent) {
        String last = getSharedPreferences(PREFS, MODE_PRIVATE)
                .getString(PREF_LOG_TAGS_LAST, "");
        EditText input = logTagsInput(getString(R.string.log_tags_prompt_hint), last);
        new AlertDialog.Builder(this)
                .setTitle(R.string.log_tags_prompt_title)
                .setView(input)
                .setPositiveButton(R.string.log_tags_save, (d, w) -> {
                    String raw = input.getText().toString();
                    List<String> tags = LogTags.parseTags(raw);
                    getSharedPreferences(PREFS, MODE_PRIVATE).edit()
                            .putString(PREF_LOG_TAGS_LAST,
                                    LogTags.formatTags(tags)).apply();
                    if (parent != null) parent.dismiss();
                    status.setText(R.string.log_tags_saving);
                    new Thread(() -> {
                        try {
                            LogTags.Entry saved = LogTags.save(dir,
                                    buildExportLog(), raw,
                                    System.currentTimeMillis());
                            ui.post(() -> {
                                if (isFinishing() || isDestroyed()) return;
                                status.setText(getString(R.string.log_tags_saved,
                                        saved.name(),
                                        saved.tags.isEmpty()
                                                ? getString(R.string.log_tags_no_tags)
                                                : LogTags.formatTags(saved.tags)));
                                showLogTagsDialog();
                            });
                        } catch (Exception e) {
                            String msg = String.valueOf(e.getMessage());
                            ui.post(() -> {
                                if (isFinishing() || isDestroyed()) return;
                                status.setText(msg.contains("saved-logs full")
                                        ? getString(R.string.log_tags_full,
                                                LogTags.MAX_SAVED_LOGS)
                                        : getString(R.string.log_tags_save_failed, msg));
                            });
                        }
                    }, "log-tags-save").start();
                })
                .setNegativeButton(android.R.string.cancel, null)
                .show();
    }

    private void showSavedLogActions(File dir, LogTags.Entry entry,
                                     AlertDialog parent) {
        CharSequence[] items = {
                getString(R.string.log_tags_edit),
                getString(R.string.log_tags_copy),
                getString(R.string.log_tags_delete) };
        new AlertDialog.Builder(this)
                .setTitle(entry.name())
                .setItems(items, (d, which) -> {
                    if (which == 0) promptEditLogTags(dir, entry, parent);
                    else if (which == 1) copySavedLog(dir, entry);
                    else confirmDeleteSavedLog(dir, entry, parent);
                })
                .setNegativeButton(android.R.string.cancel, null)
                .show();
    }

    private void promptEditLogTags(File dir, LogTags.Entry entry,
                                   AlertDialog parent) {
        EditText input = logTagsInput(getString(R.string.log_tags_prompt_hint),
                LogTags.formatTags(entry.tags));
        new AlertDialog.Builder(this)
                .setTitle(R.string.log_tags_edit_title)
                .setView(input)
                .setPositiveButton(R.string.log_tags_save, (d, w) -> {
                    String raw = input.getText().toString();
                    new Thread(() -> {
                        try {
                            List<String> tags = LogTags.setTags(dir, entry.file, raw);
                            ui.post(() -> {
                                if (isFinishing() || isDestroyed()) return;
                                status.setText(getString(R.string.log_tags_updated,
                                        entry.name(),
                                        tags.isEmpty()
                                                ? getString(R.string.log_tags_no_tags)
                                                : LogTags.formatTags(tags)));
                                if (parent != null) parent.dismiss();
                                showLogTagsDialog();
                            });
                        } catch (Exception e) {
                            ui.post(() -> {
                                if (isFinishing() || isDestroyed()) return;
                                status.setText(getString(
                                        R.string.log_tags_action_failed,
                                        String.valueOf(e.getMessage())));
                            });
                        }
                    }, "log-tags-edit").start();
                })
                .setNegativeButton(android.R.string.cancel, null)
                .show();
    }

    private void copySavedLog(File dir, LogTags.Entry entry) {
        new Thread(() -> {
            // LogTags.copyText re-validates dir+file at read time
            // (entry swapped for a symlink after listing is refused,
            // never copied through) and returns the current-tag
            // header plus a bounded 256 KB tail, like Copy Runtime
            // Log: the clipboard never gets a snapshot whole.
            final String out;
            try {
                out = LogTags.copyText(dir, entry.file, 256L * 1024L);
            } catch (Exception e) {
                ui.post(() -> {
                    if (isFinishing() || isDestroyed()) return;
                    status.setText(getString(R.string.log_tags_action_failed,
                            String.valueOf(e.getMessage())));
                });
                return;
            }
            ui.post(() -> {
                if (isFinishing() || isDestroyed()) return;
                ClipboardManager cm =
                        (ClipboardManager) getSystemService(CLIPBOARD_SERVICE);
                if (cm != null) {
                    cm.setPrimaryClip(ClipData.newPlainText(entry.name(), out));
                    status.setText(getString(R.string.log_tags_copied,
                            entry.name()));
                }
            });
        }, "log-tags-copy").start();
    }

    private void confirmDeleteSavedLog(File dir, LogTags.Entry entry,
                                       AlertDialog parent) {
        new AlertDialog.Builder(this)
                .setTitle(R.string.log_tags_delete_title)
                .setMessage(getString(R.string.log_tags_delete_message,
                        entry.name()))
                .setPositiveButton(R.string.log_tags_delete, (d, w) ->
                        new Thread(() -> {
                            try {
                                LogTags.delete(dir, entry.file);
                                ui.post(() -> {
                                    if (isFinishing() || isDestroyed()) return;
                                    status.setText(getString(
                                            R.string.log_tags_deleted, entry.name()));
                                    if (parent != null) parent.dismiss();
                                    showLogTagsDialog();
                                });
                            } catch (Exception e) {
                                ui.post(() -> {
                                    if (isFinishing() || isDestroyed()) return;
                                    status.setText(getString(
                                            R.string.log_tags_action_failed,
                                            String.valueOf(e.getMessage())));
                                });
                            }
                        }, "log-tags-delete").start())
                .setNegativeButton(android.R.string.cancel, null)
                .show();
    }

    /* Item 4: one-tap diagnostic package (.zip) in Tools. Bundles the
     * runtime log tail, mali_crash_log.txt (stderr.log fallback), the
     * last-session summary, a config snapshot (diagnostic header + all
     * launcher prefs) and the log tags when there are any (item 3
     * saved_logs/*.tags + log_tags_last/log_tags_filter prefs, read by
     * name so this works whether or not item 3 has landed). Written to
     * the accessible diagnostics/ folder; the dialog shows the full
     * path with a copy button so it can be pasted/sent as-is.
     * Read-only: no setting, save, cache or game file is touched, and
     * the launcher style/background/music are unchanged. */
    private String buildConfigSnapshot() {
        StringBuilder sb = new StringBuilder(8192);
        appendDiagnosticHeader(sb);
        sb.append("\n=== Config snapshot (launcher prefs) ===\n");
        Map<String, ?> all = getSharedPreferences(PREFS, MODE_PRIVATE).getAll();
        List<String> keys = new ArrayList<>(all.keySet());
        java.util.Collections.sort(keys);
        for (String k : keys) {
            String lo = k.toLowerCase(Locale.US);
            // Never ship a credential-shaped pref in a sendable zip,
            // even if a future feature stores one here.
            if (lo.contains("token") || lo.contains("password")
                    || lo.contains("secret") || lo.contains("api_key")) {
                sb.append(k).append("=(omitido)\n");
                continue;
            }
            sb.append(k).append('=').append(String.valueOf(all.get(k))).append('\n');
        }
        sb.append("\n=== Paths ===\n");
        sb.append("userDir=").append(userDir(this).getAbsolutePath()).append('\n');
        sb.append("saveDir=").append(saveDir(this).getAbsolutePath()).append('\n');
        sb.append("backupDir=").append(backupDir(this).getAbsolutePath()).append('\n');
        sb.append("diagnosticsDir=").append(diagnosticsDir(this).getAbsolutePath()).append('\n');
        sb.append("gameDir=").append(gameDir(this).getAbsolutePath()).append('\n');
        return sb.toString();
    }

    private void createDiagnosticPackage() {
        if (diagZipRunning) {
            Toast.makeText(this, R.string.status_diag_zip_working,
                    Toast.LENGTH_SHORT).show();
            return;
        }
        diagZipRunning = true;
        if (diagZipBtn != null) diagZipBtn.setEnabled(false);
        status.setText(R.string.status_diag_zip_working);
        // Immediate visible feedback over the settings panel; the
        // `status` line alone sits behind it on the home screen.
        Toast.makeText(this, R.string.status_diag_zip_working,
                Toast.LENGTH_SHORT).show();
        new Thread(() -> {
            try {
                SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
                String tags = DiagnosticPackage.collectTagsText(userDir(this),
                        p.getString("log_tags_last", ""),
                        p.getString("log_tags_filter", ""));
                DiagnosticPackage.Result r = DiagnosticPackage.create(
                        diagnosticsDir(this), userDir(this),
                        buildConfigSnapshot(), tags,
                        "v" + BuildConfig.VERSION_NAME
                                + " (code " + BuildConfig.VERSION_CODE + ")",
                        System.currentTimeMillis());
                final String path = r.file.getAbsolutePath();
                final long kb = Math.max(1L, (r.bytes + 1023L) / 1024L);
                ui.post(() -> {
                    diagZipRunning = false;
                    if (diagZipBtn != null) diagZipBtn.setEnabled(true);
                    if (isFinishing() || isDestroyed()) return;
                    status.setText(getString(R.string.status_diag_zip_done,
                            r.file.getName(), kb));
                    Toast.makeText(this, getString(R.string.status_diag_zip_done,
                            r.file.getName(), kb), Toast.LENGTH_LONG).show();
                    showSavedFileDialog(R.string.diag_zip_title,
                            getString(R.string.diag_zip_message, path, kb), path);
                });
            } catch (Exception e) {
                ui.post(() -> {
                    diagZipRunning = false;
                    if (diagZipBtn != null) diagZipBtn.setEnabled(true);
                    if (isFinishing() || isDestroyed()) return;
                    String msg = getString(R.string.status_diag_zip_failed,
                            String.valueOf(e.getMessage()));
                    status.setText(msg);
                    Toast.makeText(this, msg, Toast.LENGTH_LONG).show();
                    new AlertDialog.Builder(this)
                            .setTitle(R.string.diag_zip_title)
                            .setMessage(msg)
                            .setPositiveButton(android.R.string.ok, null)
                            .show();
                });
            }
        }, "diagnostic-zip").start();
    }

    @Override protected void onCreate(Bundle b) {
        /* b == null is the framework's fresh-start contract and
         * super handles it; faking an empty Bundle would read as
         * a restore. Our own reads of b are null-guarded below.
         * The launch Intent, though, is normalized before super:
         * a MAIN/LAUNCHER intent normally carries no extras. */
        setIntent(normalizeIntent(getIntent()));
        super.onCreate(b);
        // Launcher runs immersive: status/navigation bars stay hidden
        // (revealed only by an edge swipe) and the shell is padded by
        // the system-bar + cutout insets, so no control sits under a
        // bar or the gesture area (targetSdk 35 forces edge-to-edge).
        applyImmersive();
        /* Predictive back (Android 13+ gesture; default-on for
         * targetSdk 35): the system routes gesture back to this
         * callback instead of onBackPressed, so without it swiping
         * back with the settings sheet open exited the app instead
         * of closing the sheet. Register before any early return,
         * mirroring Re7Activity. */
        if (Build.VERSION.SDK_INT >= 33 && backCallback == null) {
            backCallback = this::handleBack;
            getOnBackInvokedDispatcher().registerOnBackInvokedCallback(
                    OnBackInvokedDispatcher.PRIORITY_DEFAULT, backCallback);
        }
        Intent launchIntent = normalizeIntent(getIntent());
        if (!isTaskRoot() && launchIntent != null
                && Intent.ACTION_MAIN.equals(launchIntent.getAction())
                && launchIntent.hasCategory(Intent.CATEGORY_LAUNCHER)) {
            finish();
            return;
        }
        for (File d : allImportDirs(this)) d.mkdirs();
        userDir(this).mkdirs();
        saveDir(this);
        /* AOT/full-precompile variant defaults (exp/aot-compilar-tudo):
         * seed compile-all + wait ON exactly once, only when the pref
         * was never stored. A saved choice always wins afterwards --
         * "Play now", the Settings toggles and the hero 2-COMPILE
         * segment all write these same prefs, so turning wait/all off
         * sticks across boots and is never re-forced. With a complete
         * cache the existing coverage gate releases in ~1.7 s with
         * zero workers, so later boots do not recompile anything. */
        if (BuildConfig.AOT_VARIANT) {
            SharedPreferences ap = getSharedPreferences(PREFS, MODE_PRIVATE);
            if (!ap.contains(PREF_JIT_PRECOMPILE_ALL)
                    || !ap.contains(PREF_JIT_PRECOMPILE_WAIT)) {
                SharedPreferences.Editor ae = ap.edit();
                if (!ap.contains(PREF_JIT_PRECOMPILE_ALL))
                    ae.putBoolean(PREF_JIT_PRECOMPILE_ALL, true);
                if (!ap.contains(PREF_JIT_PRECOMPILE_WAIT))
                    ae.putBoolean(PREF_JIT_PRECOMPILE_WAIT, true);
                ae.apply();
            }
        }
        // Isolated save profiles: adopt existing saves into the
        // default profile on first run and recover any interrupted
        // switch before PLAY/autostart can touch the live saves.
        // Async (adoption/recovery copy whole saves); the busy gate
        // holds PLAY/autostart/import/backup until it finishes, and
        // only a failed journal recovery blocks PLAY afterwards.
        ensureSaveProfilesAsync();
        /* Pre-warm the bundled PanVK extractions off the main thread:
         * the first extraction decodes/inflates ~30 MB, and doing that
         * synchronously at game start risks an ANR. Since 6.0.4 Auto
         * on Mali is imported > FristOneRR v4.0.1 > faux123 rc17 >
         * System, so auto (or a stale custom:<id> normalizing to
         * auto) and explicit FristOneRR extract BOTH bundled drivers
         * while the user is still in the launcher; explicit rc17
         * extracts rc17 only. The game-start calls then hit the
         * marker fast path. Explicit system/turnip/valid-custom
         * selections skip it. */
        {
            android.content.SharedPreferences dp =
                    getSharedPreferences(PREFS, MODE_PRIVATE);
            String dmode = dp.getString(VulkanDriverManager.PREF_DRIVER_MODE, "auto");
            boolean fristWanted = VulkanDriverManager.MODE_BUNDLED_FRIST.equals(dmode);
            boolean frist370Wanted = VulkanDriverManager.MODE_BUNDLED_FRIST370.equals(dmode);
            boolean rc17Wanted = VulkanDriverManager.MODE_BUNDLED_RC17.equals(dmode);
            boolean bundledWanted = !fristWanted && !frist370Wanted && !rc17Wanted && !"system".equals(dmode) && !"turnip".equals(dmode)
                    && VulkanDriverManager.findSelected(this, dp) == null;
            if (bundledWanted || fristWanted || frist370Wanted || rc17Wanted) {
                android.content.Context appCtx = getApplicationContext();
                Thread t = new Thread(
                        () -> {
                            if (frist370Wanted) {
                                VulkanDriverManager.ensureBundledFrist370(appCtx);
                            } else if (!rc17Wanted) {
                                VulkanDriverManager.ensureBundledFristOneRR(appCtx);
                            }
                            VulkanDriverManager.ensureBundledPanVk(appCtx);
                        },
                        "bundled-panvk-extract");
                t.setPriority(Thread.MIN_PRIORITY);
                t.setDaemon(true);
                t.start();
            }
        }

        LinearLayout col = new LinearLayout(this);
        col.setOrientation(LinearLayout.VERTICAL);
        col.setPadding(dp(28), dp(22), dp(28), dp(22));
        col.setBackgroundColor(COL_CHARCOAL);

        TextView title = new TextView(this);
        title.setText(R.string.app_name);
        title.setTextColor(COL_AMBER_LIGHT);
        title.setTextSize(TypedValue.COMPLEX_UNIT_SP, 32);
        title.setTypeface(Typeface.DEFAULT_BOLD);
        col.addView(title);

        // Visual footer brand removed at owner request; upstream
        // attribution/license stay in LICENSE, README and notices.

        TextView sub = new TextView(this);
        sub.setText(getString((!BuildConfig.LAZY_JIT || Re7Activity.hasBundledAot(this)) ? R.string.subtitle_aot : R.string.subtitle_lazy, BuildConfig.VERSION_NAME));
        sub.setTextColor(Color.rgb(182, 174, 170));
        sub.setPadding(0, 0, 0, dp(14));
        col.addView(sub);

        status = new TextView(this);
        status.setTextColor(Color.rgb(236, 232, 228));
        status.setTextSize(TypedValue.COMPLEX_UNIT_SP, 15);
        status.setPadding(0, 0, 0, dp(8));
        col.addView(status);

        bar = new ProgressBar(this, null, android.R.attr.progressBarStyleHorizontal);
        bar.setMax(1000);
        bar.setVisibility(View.GONE);
        col.addView(bar, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, dp(14)));

        LinearLayout.LayoutParams wp = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.MATCH_PARENT, 1f);

        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setPadding(0, dp(8), 0, 0);
        play = new Button(this);
        play.setText(R.string.btn_play);
        play.setOnClickListener(v -> startGame());
        importBtn = new Button(this);
        importBtn.setText(R.string.btn_import_folder);
        importBtn.setOnClickListener(v -> pickFolder());
        packBtn = new Button(this);
        packBtn.setText(R.string.btn_import_pack);
        packBtn.setOnClickListener(v -> pickPack());
        cancelBtn = new Button(this);
        cancelBtn.setText(R.string.btn_cancel);
        cancelBtn.setVisibility(View.GONE);
        cancelBtn.setOnClickListener(v -> {
            if (updateDownloading && appUpdater != null) {
                appUpdater.cancel();
            }
            else if (cacheImporting) {
                cacheImportCancel = true;
                HttpURLConnection conn = cacheDownloadConnection;
                if (conn != null) conn.disconnect();
            }
            else if (importer != null) importer.cancel();
        });
        row.addView(play, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.MATCH_PARENT, 0.8f));
        row.addView(importBtn, wp);
        row.addView(packBtn, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.MATCH_PARENT, 1.2f));
        row.addView(cancelBtn, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.MATCH_PARENT));
        col.addView(row);

        maliPresetBtn = new Button(this);
        maliPresetBtn.setText(R.string.btn_mali_g99_preset);
        maliPresetBtn.setOnClickListener(v -> applyMaliG99Preset());
        LinearLayout.LayoutParams maliLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        maliLp.topMargin = dp(8);
        col.addView(maliPresetBtn, maliLp);

        LinearLayout settingsRow1 = new LinearLayout(this);
        settingsRow1.setOrientation(LinearLayout.HORIZONTAL);
        settingsRow1.setPadding(0, dp(8), 0, 0);
        presetBtn = new Button(this);
        presetBtn.setOnClickListener(v -> showPresetDialog());
        resBtn = new Button(this);
        resBtn.setOnClickListener(v -> {
            SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
            String cur = p.getString(PREF_RES, defaultRes());
            String next = "720".equals(cur) ? "900" : "900".equals(cur) ? "1080" : "1080".equals(cur) ? "native" : "native".equals(cur) ? "540" : "540".equals(cur) ? "360" : "720";
            p.edit().putString(PREF_RES, next).apply();
            updateSettingButtons();
        });
        fpsBtn = new Button(this);
        fpsBtn.setOnClickListener(v -> {
            SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
            int cur = p.getInt(PREF_FPS, defaultFps());
            int next = FpsCap.prev(cur);
            p.edit().putInt(PREF_FPS, next).apply();
            updateSettingButtons();
        });
        settingsRow1.addView(presetBtn, wp);
        settingsRow1.addView(resBtn, wp);
        settingsRow1.addView(fpsBtn, wp);
        col.addView(settingsRow1);

        LinearLayout settingsRow2 = new LinearLayout(this);
        settingsRow2.setOrientation(LinearLayout.HORIZONTAL);
        settingsRow2.setPadding(0, dp(6), 0, 0);
        drvBtn = new Button(this);
        drvBtn.setOnClickListener(v -> cycleDriver());
        importDrvBtn = new Button(this);
        importDrvBtn.setText(R.string.btn_import_driver);
        importDrvBtn.setOnClickListener(v -> pickDriver());
        removeDrvBtn = new Button(this);
        removeDrvBtn.setText(R.string.btn_remove_driver);
        removeDrvBtn.setOnClickListener(v -> {
            SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
            VulkanDriverManager.CustomDriver cd = VulkanDriverManager.findSelected(this, p);
            if (cd != null) {
                VulkanDriverManager.remove(this, cd.id);
                p.edit().putString(VulkanDriverManager.PREF_DRIVER_MODE, "auto").apply();
                updateSettingButtons();
                status.setText(R.string.drv_removed);
            }
        });
        touchBtn = new Button(this);
        touchBtn.setOnClickListener(v -> {
            SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
            String cur = p.getString(PREF_TOUCH, "auto");
            String next = "auto".equals(cur) ? "on" : "on".equals(cur) ? "off" : "auto";
            p.edit().putString(PREF_TOUCH, next).apply();
            updateSettingButtons();
        });
        settingsRow2.addView(drvBtn, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.MATCH_PARENT, 1.3f));
        settingsRow2.addView(importDrvBtn, wp);
        settingsRow2.addView(removeDrvBtn, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.MATCH_PARENT));
        settingsRow2.addView(touchBtn, wp);
        col.addView(settingsRow2);

        LinearLayout settingsRow3 = new LinearLayout(this);
        settingsRow3.setOrientation(LinearLayout.HORIZONTAL);
        settingsRow3.setPadding(0, dp(6), 0, 0);
        hudBtn = new Button(this);
        hudBtn.setOnClickListener(v -> {
            SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
            p.edit().putBoolean(PREF_FPS_HUD, !p.getBoolean(PREF_FPS_HUD, false)).apply();
            updateSettingButtons();
        });
        turboBtn = new Button(this);
        turboBtn.setOnClickListener(v -> {
            SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
            p.edit().putBoolean(PREF_ADRENO_TURBO, !p.getBoolean(PREF_ADRENO_TURBO, false)).apply();
            updateSettingButtons();
        });
        perfLogBtn = new Button(this);
        perfLogBtn.setOnClickListener(v -> {
            SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
            p.edit().putBoolean(PREF_PERF_LOG, !p.getBoolean(PREF_PERF_LOG, false)).apply();
            updateSettingButtons();
        });
        jitCompatBtn = new Button(this);
        jitCompatBtn.setOnClickListener(v -> {
            SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
            p.edit().putBoolean(PREF_JIT_COMPAT, !p.getBoolean(PREF_JIT_COMPAT, false)).apply();
            updateSettingButtons();
        });
        resIdxFixBtn = new Button(this);
        resIdxFixBtn.setOnClickListener(v -> {
            SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
            p.edit().putBoolean(PREF_RES_IDX_FIX, !p.getBoolean(PREF_RES_IDX_FIX, true)).apply();
            updateSettingButtons();
        });
        settingsRow3.addView(hudBtn, wp);
        settingsRow3.addView(turboBtn, wp);
        settingsRow3.addView(perfLogBtn, wp);
        settingsRow3.addView(jitCompatBtn, wp);
        settingsRow3.addView(resIdxFixBtn, wp);
        col.addView(settingsRow3);

        LinearLayout settingsRow4 = new LinearLayout(this);
        settingsRow4.setOrientation(LinearLayout.HORIZONTAL);
        settingsRow4.setPadding(0, dp(6), 0, 0);
        cpuBtn = new Button(this);
        cpuBtn.setOnClickListener(v -> {
            SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
            String cur = p.getString(PREF_CPU_CORES, "auto");
            String next = "auto".equals(cur) ? "6" : "6".equals(cur) ? "4" : "4".equals(cur) ? "8" : "auto";
            p.edit().putString(PREF_CPU_CORES, next).apply();
            updateSettingButtons();
        });
        testPresetBtn = new Button(this);
        testPresetBtn.setOnClickListener(v -> {
            // A/B test preset (MaliPreset.TEST_*): writes only
            // cpu_cores=4 + vram_mb=1500, saving the previous
            // values so the second tap restores them exactly.
            // State is the explicit PREF_TEST_PRESET_ON flag, not
            // a value match: changing cpu/vram by hand while the
            // preset is on must not lose the saved originals
            // (a match-based toggle would re-save the hand-edited
            // values as "previous"), and hand-setting 4/1500
            // without the preset must not fake an "on" state.
            // Graphics/resolution/DXVK/driver untouched; proven
            // defaults (CPU auto/6, VRAM 1800) unchanged.
            SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
            if (p.getBoolean(PREF_TEST_PRESET_ON, false)) {
                p.edit()
                    .putString(PREF_CPU_CORES,
                            p.getString(PREF_TEST_PREV_CPU, "auto"))
                    .putString(PREF_VRAM_MB,
                            p.getString(PREF_TEST_PREV_VRAM,
                                    MaliPreset.VRAM_MB))
                    .putBoolean(PREF_TEST_PRESET_ON, false)
                    .apply();
            } else {
                p.edit()
                    .putString(PREF_TEST_PREV_CPU,
                            p.getString(PREF_CPU_CORES, "auto"))
                    .putString(PREF_TEST_PREV_VRAM,
                            p.getString(PREF_VRAM_MB, MaliPreset.VRAM_MB))
                    .putString(PREF_CPU_CORES, MaliPreset.TEST_CPU_CORES)
                    .putString(PREF_VRAM_MB, MaliPreset.TEST_VRAM_MB)
                    .putBoolean(PREF_TEST_PRESET_ON, true)
                    .apply();
            }
            updateSettingButtons();
        });
        shaderBtn = new Button(this);
        shaderBtn.setOnClickListener(v -> {
            SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
            String cur = p.getString(PREF_SHADER_THREADS, "3");
            String next = "3".equals(cur) ? "2" : "2".equals(cur) ? "4" : "3";
            p.edit().putString(PREF_SHADER_THREADS, next).apply();
            updateSettingButtons();
        });
        shaderWarmupBtn = new Button(this);
        shaderWarmupBtn.setOnClickListener(v -> {
            SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
            p.edit().putBoolean(PREF_SHADER_WARMUP,
                    !p.getBoolean(PREF_SHADER_WARMUP, true)).apply();
            updateSettingButtons();
        });
        aspectBtn = new Button(this);
        aspectBtn.setOnClickListener(v -> {
            SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
            String cur = p.getString(PREF_ASPECT, "full");
            String next = "full".equals(cur) ? "16_9" : "16_9".equals(cur) ? "16_10" : "16_10".equals(cur) ? "4_3" : "full";
            p.edit().putString(PREF_ASPECT, next).apply();
            updateSettingButtons();
        });
        jitPrecompileBtn = new Button(this);
        jitPrecompileBtn.setOnClickListener(v -> {
            SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
            p.edit().putBoolean(PREF_JIT_PRECOMPILE, !p.getBoolean(PREF_JIT_PRECOMPILE, true)).apply();
            updateSettingButtons();
        });
        settingsRow4.addView(cpuBtn, wp);
        settingsRow4.addView(testPresetBtn, wp);
        settingsRow4.addView(shaderBtn, wp);
        settingsRow4.addView(aspectBtn, wp);
        settingsRow4.addView(jitPrecompileBtn, wp);
        col.addView(settingsRow4);

        LinearLayout settingsRow5 = new LinearLayout(this);
        settingsRow5.setOrientation(LinearLayout.HORIZONTAL);
        settingsRow5.setPadding(0, dp(6), 0, 0);
        interlacedBtn = new Button(this);
        interlacedBtn.setOnClickListener(v -> {
            SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
            String cur = p.getString(PREF_INTERLACED, "auto");
            String next = "auto".equals(cur) ? "on" : "on".equals(cur) ? "off" : "auto";
            p.edit().putString(PREF_INTERLACED, next).apply();
            updateSettingButtons();
        });
        gpuProfBtn = new Button(this);
        gpuProfBtn.setOnClickListener(v -> {
            SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
            p.edit().putBoolean(PREF_GPU_PROF, !p.getBoolean(PREF_GPU_PROF, false)).apply();
            updateSettingButtons();
        });
        jitPrecompileAllBtn = new Button(this);
        jitPrecompileAllBtn.setOnClickListener(v -> {
            SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
            boolean next = !p.getBoolean(PREF_JIT_PRECOMPILE_ALL, false);
            // Waiting for a sweep that will not run makes no sense:
            // turning the sweep off also turns the wait off.
            p.edit().putBoolean(PREF_JIT_PRECOMPILE_ALL, next)
                    .putBoolean(PREF_JIT_PRECOMPILE_WAIT,
                            next && p.getBoolean(PREF_JIT_PRECOMPILE_WAIT, false))
                    .apply();
            File cancel = new File(jitCacheDir(this), "precompile_all.cancel");
            try {
                if (next) {
                    if (cancel.exists()) cancel.delete();
                    status.setText(getString(R.string.status_jit_precompile_all_armed));
                } else {
                    jitCacheDir(this).mkdirs();
                    cancel.createNewFile();
                    status.setText(getString(R.string.status_jit_precompile_all_cancelled));
                }
            } catch (Exception ignored) { }
            updateSettingButtons();
        });
        jitPrecompileWaitBtn = new Button(this);
        jitPrecompileWaitBtn.setOnClickListener(v -> {
            SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
            boolean next = !p.getBoolean(PREF_JIT_PRECOMPILE_WAIT, false);
            // The wait holds entry until the .pdata sweep completes,
            // so arming it also arms the sweep itself (and clears any
            // cancel file that would stop it). Turning the wait off
            // leaves the sweep setting untouched.
            if (next) {
                p.edit().putBoolean(PREF_JIT_PRECOMPILE_WAIT, true)
                        .putBoolean(PREF_JIT_PRECOMPILE_ALL, true).apply();
                try {
                    File cancel = new File(jitCacheDir(this), "precompile_all.cancel");
                    if (cancel.exists()) cancel.delete();
                } catch (Exception ignored) { }
                status.setText(getString(R.string.status_jit_precompile_wait_armed));
            } else {
                p.edit().putBoolean(PREF_JIT_PRECOMPILE_WAIT, false).apply();
            }
            updateSettingButtons();
        });
        settingsRow5.addView(interlacedBtn, wp);
        settingsRow5.addView(gpuProfBtn, wp);
        settingsRow5.addView(jitPrecompileAllBtn, wp);
        settingsRow5.addView(jitPrecompileWaitBtn, wp);
        col.addView(settingsRow5);

        LinearLayout settingsRow6 = new LinearLayout(this);
        settingsRow6.setOrientation(LinearLayout.HORIZONTAL);
        settingsRow6.setPadding(0, dp(6), 0, 0);
        frameQueueBtn = new Button(this);
        frameQueueBtn.setOnClickListener(v -> {
            SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
            int cur = p.getInt(PREF_FRAME_QUEUE, 1);
            int next = (cur == 1) ? 2 : (cur == 2) ? 3 : 1;
            p.edit().putInt(PREF_FRAME_QUEUE, next).apply();
            updateSettingButtons();
        });
        tbdrSafeBtn = new Button(this);
        tbdrSafeBtn.setOnClickListener(v -> {
            SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
            p.edit().putBoolean(PREF_TBDR_SAFE, !p.getBoolean(PREF_TBDR_SAFE, true)).apply();
            updateSettingButtons();
        });
        thermalBtn = new Button(this);
        thermalBtn.setOnClickListener(v -> {
            SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
            p.edit().putBoolean(PREF_THERMAL_ADAPTIVE, !p.getBoolean(PREF_THERMAL_ADAPTIVE, false)).apply();
            updateSettingButtons();
        });
        // HP_TOPO_ADAPT toggle (default ON since 1.0.0; a saved
        // choice always wins, only no-pref installs get ON):
        // Re7Activity exports it as env at game-process boot, so it
        // applies from the next game start (caption says so), never
        // live to threads that already exist.
        topoAdaptBtn = new Button(this);
        topoAdaptBtn.setOnClickListener(v -> {
            SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
            p.edit().putBoolean(PREF_TOPO_ADAPT, !p.getBoolean(PREF_TOPO_ADAPT, true)).apply();
            updateSettingButtons();
        });
        // TSO mode 4 toggle (default ON since 10116; the toggle stays
        // so it can be turned OFF): Re7Activity exports
        // SE64_JIT_TSO=4/3 at game-process boot, so it applies from
        // the next game start (caption says so, including the
        // first-session JIT cache recompile).
        tsoFastBtn = new Button(this);
        tsoFastBtn.setOnClickListener(v -> {
            SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
            p.edit().putBoolean(PREF_TSO_FAST, !p.getBoolean(PREF_TSO_FAST, true)).apply();
            updateSettingButtons();
        });
        // Worker busy-wait nap toggle (10111, weeks-plan item 2;
        // opt-in, default OFF): Re7Activity exports
        // HP_WORKER_YIELD=1/0 at game-process boot, so it applies
        // from the next game start (caption says so, and that it
        // is a measure-the-ms test, not a promised gain).
        workerYieldBtn = new Button(this);
        workerYieldBtn.setOnClickListener(v -> {
            SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
            p.edit().putBoolean(PREF_WORKER_YIELD, !p.getBoolean(PREF_WORKER_YIELD, false)).apply();
            updateSettingButtons();
        });
        // Owner order 2026-12-31 ("coloque um botão pra todas as
        // novas otimizações"): one toggle per opt-in of the
        // 10113/10114 wave, default ON since 10116 (owner tested
        // them ON in 10115), exported by Re7Activity as env at
        // game-process boot (next game start). The three
        // codegen ones (PAUSE, FLAGS, TSO_RMW) use a dedicated JIT
        // cache/bundle, so their first enabled session recompiles;
        // captions say so.
        jitL1SecpuBtn = makeOptInButton(PREF_JIT_L1_SECPU);
        jitL1OnceBtn = makeOptInButton(PREF_JIT_L1_ONCE);
        jitL1EarlyBtn = makeOptInButton(PREF_JIT_L1_EARLY, false);
        // 10119: L1 miss probe (HP_JIT_L1_PROBE=1), diagnostic only,
        // default OFF: counts conflict/empty/recent-victim misses in
        // [sys] l1p=, never on a hit.
        jitL1ProbeBtn = makeOptInButton(PREF_JIT_L1_PROBE, false);
        jitGpr32Btn = makeOptInButton(PREF_JIT_GPR32, false);
        jitPauseBtn = makeOptInButton(PREF_JIT_PAUSE);
        jitFlagsBtn = makeOptInButton(PREF_JIT_FLAGS);
        jitTsoRmwBtn = makeOptInButton(PREF_JIT_TSO_RMW);
        yieldFutexBtn = makeOptInButton(PREF_YIELD_FUTEX);
        presentProbeBtn = makeOptInButton(PREF_PRESENT_PROBE);
        // Kraid off (FristOneRR v4.0.1): opt-in, default OFF. Unlike the
        // 10113/10114 toggles above it defaults OFF (new perf switch
        // stays opt-in until a log proves it), so it uses the default
        // false variant.
        kraidOffBtn = makeOptInButton(PREF_KRAID_OFF, false);
        // Superlog batching (HP_SL_BATCH): opt-in, default OFF; the
        // A/B against per-call atomics decides the default later.
        slBatchBtn = makeOptInButton(PREF_SL_BATCH, false);
        // XAudio2 mixer switches (log 10117: sched_yield between mixer
        // slices = 3,77% of samples, all at the mixer; mixer nice -16
        // above game-main -12 on cpuset 0xc0): opt-in, default OFF.
        xaNoYieldBtn = makeOptInButton(PREF_XA_NO_YIELD, false);
        xaMixerLowBtn = makeOptInButton(PREF_XA_MIXER_LOW, false);
        // HP_CPUSET_FOLLOW (log 16:41): the system top-app cpuset
        // oscillates 0xc0/0xff while every game thread stayed on the
        // frozen 0xc0. Default ON since 10118 (owner order); the
        // button turns it off (exports HP_CPUSET_FOLLOW=0).
        cpusetFollowBtn = makeOptInButton(PREF_CPUSET_FOLLOW, true);
        // HP_CPUSET_FOLLOW_LITTLE=1: opt-in A/B, default OFF (follow ON
        // only; the log decides, lulu measured ps_wait x wrk_cpu +0,82).
        cpusetFollowLittleBtn = makeOptInButton(PREF_CPUSET_FOLLOW_LITTLE, false);
        // HP_CPUSET_FOLLOW_DXVK=1: opt-in A/B, default OFF (follow ON
        // only; the DXVK plugin threads dxvk-submit/queue/cs get the
        // worker class mask, the log decides).
        cpusetFollowDxvkBtn = makeOptInButton(PREF_CPUSET_FOLLOW_DXVK, false);
        settingsRow6.addView(frameQueueBtn, wp);
        settingsRow6.addView(tbdrSafeBtn, wp);
        settingsRow6.addView(thermalBtn, wp);
        settingsRow6.addView(topoAdaptBtn, wp);
        settingsRow6.addView(tsoFastBtn, wp);
        settingsRow6.addView(workerYieldBtn, wp);
        col.addView(settingsRow6);

        LinearLayout settingsRow7 = new LinearLayout(this);
        settingsRow7.setOrientation(LinearLayout.HORIZONTAL);
        settingsRow7.setPadding(0, dp(6), 0, 0);
        dxvkBtn = new Button(this);
        dxvkBtn.setOnClickListener(v -> {
            SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
            String cur = p.getString(PREF_DXVK_VER, "3.2.1");
            String next = "1.9.2".equals(cur) ? "2.6.9" : "2.6.9".equals(cur) ? "1.10.3-async"
                    : "1.10.3-async".equals(cur) ? "3.2.1" : "3.2.1".equals(cur) ? "2.7.1"
                    : "2.7.1".equals(cur) ? "3.1.1" : "3.1.1".equals(cur) ? "1.7.3" : "1.7.3".equals(cur) ? "1.7.2" : "1.7.2".equals(cur) ? "1.5.5" : "1.5.5".equals(cur) ? "1.10 Mali" : "1.10 Mali".equals(cur) ? "3.2.0" : "3.2.0".equals(cur) ? "3.1.0" : "3.1.0".equals(cur) ? "2.7.0" : "2.7.0".equals(cur) ? "2.6.2" : "1.9.2";
            p.edit().putString(PREF_DXVK_VER, next).apply();
            updateSettingButtons();
        });
        asyncBtn = new Button(this);
        asyncBtn.setOnClickListener(v -> {
            SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
            String cur = p.getString(PREF_DXVK_ASYNC, "gpl_async");
            String next = "gpl_async".equals(cur) ? "async" : "async".equals(cur) ? "off" : "gpl_async";
            p.edit().putString(PREF_DXVK_ASYNC, next).apply();
            updateSettingButtons();
        });
        vramBtn = new Button(this);
        vramBtn.setOnClickListener(v -> {
            SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
            String cur = p.getString(PREF_VRAM_MB, MaliPreset.VRAM_MB);
            String next = "auto".equals(cur) ? "1500" : "1500".equals(cur) ? "1800" : "1800".equals(cur) ? "2048" : "2048".equals(cur) ? "3072"
                    : "3072".equals(cur) ? "4096" : "4096".equals(cur) ? "6144" : "auto";
            p.edit().putString(PREF_VRAM_MB, next).apply();
            updateSettingButtons();
        });
        rumbleBtn = new Button(this);
        rumbleBtn.setOnClickListener(v -> {
            SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
            int cur = p.getInt(PREF_RUMBLE, 3);
            int next = (cur == 3) ? 1 : (cur == 1) ? 2 : (cur == 2) ? 0 : 3;
            p.edit().putInt(PREF_RUMBLE, next).apply();
            updateSettingButtons();
        });
        languageBtn = new Button(this);
        languageBtn.setOnClickListener(v -> {
            // Manual language: persist, then recreate so every
            // string (hero, settings, dialogs) re-resolves in the
            // new locale via attachBaseContext. The settings sheet
            // state is saved/restored across the recreate below.
            getSharedPreferences(PREFS, MODE_PRIVATE).edit()
                    .putString(AppLocale.PREF_LANGUAGE, AppLocale.next(this))
                    .apply();
            recreate();
        });
        settingsRow7.addView(dxvkBtn, wp);
        settingsRow7.addView(asyncBtn, wp);
        settingsRow7.addView(vramBtn, wp);
        settingsRow7.addView(rumbleBtn, wp);
        settingsRow7.addView(languageBtn, wp);
        col.addView(settingsRow7);

        updateSettingButtons();

        LinearLayout toolsRow = new LinearLayout(this);
        toolsRow.setOrientation(LinearLayout.HORIZONTAL);
        toolsRow.setPadding(0, dp(6), 0, 0);
        if (BuildConfig.LAZY_JIT) {
            clearJitBtn = new Button(this);
            clearJitBtn.setOnClickListener(v -> {
                if (!confirmClear(1, "JIT")) return;
                if (cacheClearRunning) return;
                cacheClearRunning = true;
                cacheClearUiOwner = new java.lang.ref.WeakReference<>(this);
                setBusy(true);
                final File jitDir = jitCacheDir(this);
                // Deleting the JIT cache is ~1.9 GB of FUSE files: do
                // it on a worker thread so the launcher stays responsive.
                // The busy gate (setBusy above) disables PLAY and the
                // clear buttons until the delete and the embedded-cache
                // re-import (if any) are done.
                Thread t = new Thread(() -> {
                    deleteRecursive(jitDir);
                    ui.post(() -> finishCacheClear(1));
                }, "clear-jit");
                t.setDaemon(true);
                t.start();
            });
            toolsRow.addView(clearJitBtn, wp);
        }
        clearDxvkBtn = new Button(this);
        clearDxvkBtn.setOnClickListener(v -> {
            if (!confirmClear(2, "DXVK/pipeline")) return;
            if (cacheClearRunning) return;
            cacheClearRunning = true;
            cacheClearUiOwner = new java.lang.ref.WeakReference<>(this);
            setBusy(true);
            final File u = userDir(this);
            Thread t = new Thread(() -> {
                deleteRecursive(new File(u, "dxvk_cache"));
                deleteRecursive(new File(u, "dxvk269_cache"));
                deleteRecursive(new File(u, "dxvk1103_cache"));
                deleteRecursive(new File(u, "dxvk321_cache"));
                deleteRecursive(new File(u, "dxvk271_cache"));
                deleteRecursive(new File(u, "dxvk311_cache"));
                deleteRecursive(new File(u, "dxvk173_cache"));
                deleteRecursive(new File(u, "dxvk172_cache"));
                deleteRecursive(new File(u, "dxvk155_cache"));
                deleteRecursive(new File(u, "dxvkpan_cache"));
                deleteRecursive(new File(u, "dxvk320_cache"));
                deleteRecursive(new File(u, "dxvk310_cache"));
                deleteRecursive(new File(u, "dxvk270_cache"));
                deleteRecursive(new File(u, "dxvk262_cache"));
                new File(u, "app_process64.dxvk-cache").delete();
                new File(u, "vk_pipeline.cache").delete();
                new File(u, "vk_pipeline.cache.tmp").delete();
                ui.post(() -> finishCacheClear(2));
            }, "clear-dxvk");
            t.setDaemon(true);
            t.start();
        });
        toolsRow.addView(clearDxvkBtn, wp);
        clearMesaBtn = new Button(this);
        clearMesaBtn.setOnClickListener(v -> {
            if (!confirmClear(3, "Mesa/driver")) return;
            if (cacheClearRunning) return;
            cacheClearRunning = true;
            cacheClearUiOwner = new java.lang.ref.WeakReference<>(this);
            setBusy(true);
            final File u = userDir(this);
            final File cd = getCacheDir();
            Thread t = new Thread(() -> {
                deleteRecursive(new File(u, "mesa_cache"));
                deleteRecursive(new File(cd, "mesa_cache"));
                deleteRecursive(new File(cd, "mesa_cache_frist370"));
                deleteRecursive(new File(cd, "adrenotools"));
                ui.post(() -> finishCacheClear(3));
            }, "clear-mesa");
            t.setDaemon(true);
            t.start();
        });
        toolsRow.addView(clearMesaBtn, wp);
        col.addView(toolsRow);
        updateJitCacheButton();

        LinearLayout cacheRow = new LinearLayout(this);
        cacheRow.setOrientation(LinearLayout.HORIZONTAL);
        cacheRow.setPadding(0, dp(6), 0, 0);
        importCacheBtn = new Button(this);
        importCacheBtn.setText(R.string.btn_import_optimized_cache);
        importCacheBtn.setOnClickListener(v -> pickCacheZip());
        cacheRow.addView(importCacheBtn, wp);
        downloadCacheBtn = new Button(this);
        downloadCacheBtn.setText(R.string.btn_download_optimized_cache);
        downloadCacheBtn.setOnClickListener(v -> confirmAndDownloadCache());
        cacheRow.addView(downloadCacheBtn, wp);
        col.addView(cacheRow);
        // Cutscene conversion (Dados e cache): converts WMVs the
        // runtime captured from the user's own game files into
        // MP4s the override plays. Counts live in the label.
        convertCutscenesBtn = new Button(this);
        convertCutscenesBtn.setOnClickListener(v -> convertCutscenes());
        updateCutsceneButton();
        cancelCutscenesBtn = new Button(this);
        cancelCutscenesBtn.setText(R.string.btn_cancel_cutscene_conversion);
        cancelCutscenesBtn.setOnClickListener(
                v -> cancelCutsceneConversion());
        cancelCutscenesBtn.setVisibility(View.GONE);

        LinearLayout logRow = new LinearLayout(this);
        logRow.setOrientation(LinearLayout.HORIZONTAL);
        logRow.setPadding(0, dp(6), 0, 0);
        copyLogBtn = new Button(this);
        copyLogBtn.setText(R.string.btn_copy_log);
        copyLogBtn.setOnClickListener(v -> copyRuntimeLog());
        logRow.addView(copyLogBtn, wp);
        exportLogBtn = new Button(this);
        exportLogBtn.setText(R.string.btn_export_log);
        exportLogBtn.setOnClickListener(v -> exportRuntimeLog());
        logRow.addView(exportLogBtn, wp);
        logTagsBtn = new Button(this);
        logTagsBtn.setText(R.string.btn_log_tags);
        logTagsBtn.setOnClickListener(v -> showLogTagsDialog());
        logRow.addView(logTagsBtn, wp);
        col.addView(logRow);

        LinearLayout sessionRow = new LinearLayout(this);
        sessionRow.setOrientation(LinearLayout.HORIZONTAL);
        sessionRow.setPadding(0, dp(6), 0, 0);
        summaryBtn = new Button(this);
        summaryBtn.setText(R.string.btn_session_summary);
        summaryBtn.setOnClickListener(v -> showSessionSummary());
        sessionRow.addView(summaryBtn, wp);
        backupSavesBtn = new Button(this);
        backupSavesBtn.setText(R.string.btn_backup_saves);
        backupSavesBtn.setOnClickListener(v -> backupSaves());
        sessionRow.addView(backupSavesBtn, wp);
        col.addView(sessionRow);

        LinearLayout diagRow = new LinearLayout(this);
        diagRow.setOrientation(LinearLayout.HORIZONTAL);
        diagRow.setPadding(0, dp(6), 0, 0);
        diagZipBtn = new Button(this);
        diagZipBtn.setText(R.string.btn_diagnostic_zip);
        diagZipBtn.setOnClickListener(v -> createDiagnosticPackage());
        diagRow.addView(diagZipBtn, wp);
        col.addView(diagRow);

        helpView = new TextView(this);
        helpView.setTextColor(Color.rgb(164, 156, 154));
        helpView.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13);
        helpView.setPadding(0, dp(14), 0, 0);
        col.addView(helpView);

        // ---- J/K/L shell (criar-modelos-jkl-fita.js) ----
        // One rail (Inicio/Ajustes/Mods/Saves/Atualizacoes) stays
        // on screen; the content host swaps J home, K settings
        // tabs, Mods, Saves, Updates and L import. Every existing
        // button object is reparented with its listener and
        // preference untouched; only containers/styling are new.
        // Proportions follow the 1280x720 boards: rail 272 wide,
        // content from x310, hero 356 high, cards 196, tabs 62,
        // rows 86 with a pill action on the right.
        ((ViewGroup) play.getParent()).removeView(play);
        ((ViewGroup) cancelBtn.getParent()).removeView(cancelBtn);
        col.removeView(status);
        col.removeView(bar);
        col.removeView(title);
        col.removeView(sub);
        col.removeView(helpView);

        // Existing hero buttons, created once and reparented
        // into their J/K/L homes below.
        heroExportBtn = new Button(this);
        heroExportBtn.setText(R.string.hero_export_log);
        heroExportBtn.setContentDescription(
                getString(R.string.hero_export_log));
        heroExportBtn.setOnClickListener(v -> exportRuntimeLog());
        heroFilesBtn = new Button(this);
        heroFilesBtn.setText(R.string.jkl_open);
        heroFilesBtn.setContentDescription(getString(R.string.hero_files));
        heroFilesBtn.setOnClickListener(v -> pickFolder());
        styleFilesButton(heroFilesBtn);
        launchWaitBtn = new Button(this);
        launchWaitBtn.setAllCaps(false);
        launchWaitBtn.setPadding(dp(14), dp(4), dp(10), dp(4));
        launchWaitBtn.setOnClickListener(v -> setLaunchMode(
                !getSharedPreferences(PREFS, MODE_PRIVATE)
                        .getBoolean(PREF_JIT_PRECOMPILE_WAIT, false)));
        launchNowBtn = new Button(this);
        launchNowBtn.setAllCaps(false);
        launchNowBtn.setPadding(dp(14), dp(4), dp(10), dp(4));
        launchNowBtn.setOnClickListener(v -> setLaunchMode(false));
        heroProfileBtn = new Button(this);
        heroProfileBtn.setOnClickListener(v -> cycleHeroProfile());
        styleHeroButton(heroProfileBtn, COL_PANEL, 0);
        heroProfileBtn.setBackground(heroBg(COL_PANEL, 0, 11));
        heroProfileBtn.setGravity(Gravity.START | Gravity.CENTER_VERTICAL);
        heroSaveProfileBtn = new Button(this);
        heroSaveProfileBtn.setAllCaps(false);
        heroSaveProfileBtn.setSingleLine(true);
        heroSaveProfileBtn.setEllipsize(android.text.TextUtils.TruncateAt.END);
        heroSaveProfileBtn.setGravity(Gravity.START | Gravity.CENTER_VERTICAL);
        heroSaveProfileBtn.setPadding(dp(14), 0, dp(14), 0);
        heroSaveProfileBtn.setBackground(heroBg(COL_PANEL, 0, 11));
        heroSaveProfileBtn.setTextColor(COL_TEXT);
        heroSaveProfileBtn.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
        heroSaveProfileBtn.setOnClickListener(
                v -> showScreen(SCREEN_SAVES));
        heroCacheBtn = new Button(this);
        heroCacheBtn.setOnClickListener(v -> {
            if (jitPrecompileAllBtn != null)
                jitPrecompileAllBtn.performClick();
        });
        styleHeroButton(heroCacheBtn, COL_PANEL, 0);
        heroCacheBtn.setBackground(heroBg(COL_PANEL, 0, 11));
        heroCacheBtn.setGravity(Gravity.START | Gravity.CENTER_VERTICAL);
        heroMusicBtn = new Button(this);
        heroMusicBtn.setOnClickListener(v -> cycleMusicVolume());
        styleHeroButton(heroMusicBtn, COL_PANEL, 0);
        heroMusicBtn.setBackground(heroBg(COL_PANEL, 0, 11));
        heroMusicBtn.setGravity(Gravity.START | Gravity.CENTER_VERTICAL);
        repoBtn = new Button(this);
        repoBtn.setText(R.string.btn_repo_github);
        repoBtn.setOnClickListener(v -> {
            try {
                startActivity(new Intent(Intent.ACTION_VIEW, Uri.parse(
                        "https://github.com/lucasfrasco104-rgb/Biohazard-7-Android")));
            } catch (Exception ignored) { }
        });
        updateBtn = new Button(this);
        updateBtn.setText(R.string.btn_check_update);
        updateBtn.setOnClickListener(v -> onUpdateButtonTap());
        heroSettingsBtn = new Button(this);
        heroSettingsBtn.setText(R.string.jkl_adjust_performance);
        heroSettingsBtn.setOnClickListener(v -> showSettingsTab(1));
        stylePlayButton(heroSettingsBtn);
        heroSettingsBtn.setGravity(Gravity.CENTER);
        heroSettingsBtn.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
        play.setText("\u25B6  " + getString(R.string.jkl_play));
        play.setContentDescription(getString(R.string.hero_play));
        stylePlayButton(play);
        play.setGravity(Gravity.CENTER);
        play.setTextSize(TypedValue.COMPLEX_UNIT_SP, 15);
        jklBackupBtn = new Button(this);
        jklBackupBtn.setText(R.string.jkl_backup_save);
        jklBackupBtn.setOnClickListener(v -> {
            if (backupSavesBtn != null) backupSavesBtn.performClick();
            else backupSaves();
        });
        styleHeroButton(jklBackupBtn, COL_PANEL, COL_LINE);
        jklBackupBtn.setBackground(heroBg(COL_PANEL, COL_LINE, 10));
        jklBackupBtn.setGravity(Gravity.CENTER);
        jklBackupBtn.setTypeface(Typeface.DEFAULT_BOLD);
        cancelBtn.setVisibility(View.GONE);
        styleJklPill(cancelBtn, false);
        jklContinueBtn = new Button(this);
        jklContinueBtn.setText(R.string.jkl_continue);
        stylePlayButton(jklContinueBtn);
        jklContinueBtn.setGravity(Gravity.CENTER);
        jklContinueBtn.setTextSize(TypedValue.COMPLEX_UNIT_SP, 14);
        jklContinueBtn.setOnClickListener(v -> {
            // Conforme o estado: sem jogo, CONTINUAR volta ao
            // Inicio; com o jogo importado, entra no jogo.
            if (Boolean.TRUE.equals(jklContinueBtn.getTag()))
                startGame();
            else
                showScreen(SCREEN_HOME);
        });
        Button dataBtn = new Button(this);
        dataBtn.setText(R.string.jkl_data_manage);
        dataBtn.setOnClickListener(v -> showScreen(SCREEN_IMPORT));
        styleJklPill(dataBtn, false);
        dataBtn.setBackground(
                heroBg(Color.TRANSPARENT, COL_AMBER2, 10));

        FrameLayout root = new FrameLayout(this);
        root.setBackgroundColor(COL_CHARCOAL);
        root.addView(new SlimBackgroundView(this),
                new FrameLayout.LayoutParams(
                        ViewGroup.LayoutParams.MATCH_PARENT,
                        ViewGroup.LayoutParams.MATCH_PARENT));
        LinearLayout shell = new LinearLayout(this);
        shell.setOrientation(LinearLayout.HORIZONTAL);
        insetShell = shell;
        root.setOnApplyWindowInsetsListener((v, insets) -> {
            applyShellInsets(insets);
            return insets;
        });
        root.addView(shell, new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT));

        // Rail (model x42 w230, content from x310 of 1280).
        LinearLayout rail = new LinearLayout(this);
        rail.setOrientation(LinearLayout.VERTICAL);
        rail.setPadding(dp(24), dp(18), dp(14), dp(14));
        shell.addView(rail, new LinearLayout.LayoutParams(
                0, ViewGroup.LayoutParams.MATCH_PARENT, 272f));
        LinearLayout brandRow = new LinearLayout(this);
        brandRow.setOrientation(LinearLayout.HORIZONTAL);
        brandRow.setGravity(Gravity.CENTER_VERTICAL);
        View sun = new View(this);
        sun.setBackground(circleBg(COL_AMBER, 0));
        brandRow.addView(sun, new LinearLayout.LayoutParams(dp(13), dp(13)));
        View brandLine = new View(this);
        brandLine.setBackgroundColor(COL_AMBER2);
        LinearLayout.LayoutParams brandLineLp =
                new LinearLayout.LayoutParams(dp(26), dp(2));
        brandLineLp.leftMargin = dp(8);
        brandRow.addView(brandLine, brandLineLp);
        rail.addView(brandRow);
        TextView brand = jklText(0, 18, COL_TEXT, true);
        brand.setText("Biohazard 7");
        brand.setSingleLine(true);
        brand.setEllipsize(android.text.TextUtils.TruncateAt.END);
        brand.setPadding(0, dp(8), 0, 0);
        rail.addView(brand);
        rail.addView(jklText(R.string.jkl_tape_sub, 10, COL_MUTED, false));
        int[] railRes = new int[] { R.string.nav_home,
                R.string.jkl_rail_settings, R.string.jkl_rail_mods,
                R.string.jkl_rail_saves, R.string.jkl_rail_updates };
        navBtns = new Button[railRes.length];
        for (int i = 0; i < railRes.length; i++) {
            final int navIdx = i;
            Button nav = new Button(this);
            styleRailButton(nav, railRes[i], i == 0);
            // Rail index == screen index (Inicio..Atualizacoes).
            nav.setOnClickListener(v -> showScreen(navIdx));
            navBtns[i] = nav;
            LinearLayout.LayoutParams navLp = new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT, dp(36));
            navLp.topMargin = dp(i == 0 ? 14 : 8);
            rail.addView(nav, navLp);
        }
        rail.addView(new View(this),
                new LinearLayout.LayoutParams(1, 0, 1f));
        jklRailFoot = jklText(0, 10, COL_MUTED, false);
        jklRailFoot.setSingleLine(true);
        jklRailFoot.setEllipsize(android.text.TextUtils.TruncateAt.END);
        rail.addView(jklRailFoot);

        // Content host + slim status strip (status/bar/cancel stay
        // reachable on every screen, incl. during import/update).
        LinearLayout content = new LinearLayout(this);
        content.setOrientation(LinearLayout.VERTICAL);
        content.setPadding(dp(22), dp(17), dp(24), dp(8));
        shell.addView(content, new LinearLayout.LayoutParams(
                0, ViewGroup.LayoutParams.MATCH_PARENT, 1008f));
        FrameLayout screenHost = new FrameLayout(this);
        content.addView(screenHost, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, 0, 1f));
        LinearLayout strip = new LinearLayout(this);
        strip.setOrientation(LinearLayout.HORIZONTAL);
        strip.setGravity(Gravity.CENTER_VERTICAL);
        strip.setPadding(dp(2), dp(6), 0, 0);
        status.setTextColor(COL_MUTED);
        status.setTextSize(TypedValue.COMPLEX_UNIT_SP, 10);
        status.setSingleLine(true);
        status.setEllipsize(android.text.TextUtils.TruncateAt.END);
        status.setPadding(0, 0, 0, 0);
        strip.addView(status, new LinearLayout.LayoutParams(
                0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        LinearLayout.LayoutParams barLp = new LinearLayout.LayoutParams(
                dp(110), dp(6));
        barLp.leftMargin = dp(8);
        strip.addView(bar, barLp);
        LinearLayout.LayoutParams cancelLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, dp(28));
        cancelLp.leftMargin = dp(8);
        strip.addView(cancelBtn, cancelLp);
        content.addView(strip, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT));

        jklScreens = new View[6];

        // ---- J: Inicio (hero 356 + cards 196) ----
        LinearLayout home = new LinearLayout(this);
        home.setOrientation(LinearLayout.VERTICAL);
        screenHost.addView(home, new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT));
        jklScreens[SCREEN_HOME] = home;
        LinearLayout heroCard = new LinearLayout(this);
        heroCard.setOrientation(LinearLayout.VERTICAL);
        heroCard.setPadding(dp(23), dp(14), dp(23), dp(14));
        heroCard.setBackground(heroBg(COL_PANEL_ALT, 0, 12));
        home.addView(heroCard, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, 0, 356f));
        LinearLayout heroTop = new LinearLayout(this);
        heroTop.setOrientation(LinearLayout.HORIZONTAL);
        heroCard.addView(heroTop, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, 0, 1f));
        LinearLayout heroTexts = new LinearLayout(this);
        heroTexts.setOrientation(LinearLayout.VERTICAL);
        heroTop.addView(heroTexts, new LinearLayout.LayoutParams(
                0, ViewGroup.LayoutParams.MATCH_PARENT, 1.6f));
        jklHeroEyebrow = jklText(0, 10, COL_AMBER, true);
        jklHeroEyebrow.setSingleLine(true);
        jklHeroEyebrow.setEllipsize(
                android.text.TextUtils.TruncateAt.END);
        heroTexts.addView(jklHeroEyebrow);
        TextView heroTitle = jklText(0, 27, COL_TEXT, true);
        heroTitle.setText("Resident Evil 7");
        heroTitle.setSingleLine(true);
        heroTitle.setEllipsize(android.text.TextUtils.TruncateAt.END);
        heroTitle.setPadding(0, dp(4), 0, 0);
        heroTexts.addView(heroTitle);
        jklHeroSub = jklText(R.string.jkl_hero_sub_import, 12,
                COL_MUTED, false);
        jklHeroSub.setMaxLines(2);
        jklHeroSub.setEllipsize(android.text.TextUtils.TruncateAt.END);
        jklHeroSub.setPadding(0, dp(4), dp(8), 0);
        heroTexts.addView(jklHeroSub);
        View heroRule = new View(this);
        heroRule.setBackgroundColor(COL_AMBER2);
        LinearLayout.LayoutParams heroRuleLp =
                new LinearLayout.LayoutParams(dp(64), dp(2));
        heroRuleLp.topMargin = dp(10);
        heroTexts.addView(heroRule, heroRuleLp);
        // Board home: eyebrow, title, sub, amber rule, then the
        // PLAY + Backup row. No GPU/cache/driver pill row.
        LinearLayout.LayoutParams tapeLp = new LinearLayout.LayoutParams(
                0, ViewGroup.LayoutParams.MATCH_PARENT, 0.85f);
        tapeLp.leftMargin = dp(8);
        heroTop.addView(new VhsTapeView(this, false), tapeLp);
        LinearLayout playRow = new LinearLayout(this);
        playRow.setOrientation(LinearLayout.HORIZONTAL);
        playRow.addView(play, new LinearLayout.LayoutParams(
                0, ViewGroup.LayoutParams.MATCH_PARENT, 560f));
        LinearLayout.LayoutParams backupLp = new LinearLayout.LayoutParams(
                0, ViewGroup.LayoutParams.MATCH_PARENT, 262f);
        backupLp.leftMargin = dp(14);
        playRow.addView(jklBackupBtn, backupLp);
        LinearLayout.LayoutParams playRowLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dp(42));
        playRowLp.topMargin = dp(10);
        heroCard.addView(playRow, playRowLp);

        LinearLayout cards = new LinearLayout(this);
        cards.setOrientation(LinearLayout.HORIZONTAL);
        LinearLayout.LayoutParams cardsLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, 0, 196f);
        cardsLp.topMargin = dp(14);
        home.addView(cards, cardsLp);
        LinearLayout dataCard = new LinearLayout(this);
        dataCard.setOrientation(LinearLayout.VERTICAL);
        dataCard.setPadding(dp(18), dp(12), dp(18), dp(12));
        dataCard.setBackground(heroBg(COL_PANEL, 0, 11));
        cards.addView(dataCard, new LinearLayout.LayoutParams(
                0, ViewGroup.LayoutParams.MATCH_PARENT, 1f));
        dataCard.addView(jklText(R.string.jkl_data_title, 15,
                COL_TEXT, true));
        jklDataSub = jklText(R.string.jkl_data_sub_missing, 11,
                COL_MUTED, false);
        jklDataSub.setPadding(0, dp(4), 0, 0);
        dataCard.addView(jklDataSub);
        dataCard.addView(new View(this),
                new LinearLayout.LayoutParams(1, 0, 1f));
        dataCard.addView(dataBtn, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dp(32)));
        LinearLayout driverCard = new LinearLayout(this);
        driverCard.setOrientation(LinearLayout.VERTICAL);
        driverCard.setPadding(dp(18), dp(12), dp(18), dp(12));
        driverCard.setBackground(heroBg(COL_PANEL, 0, 11));
        LinearLayout.LayoutParams driverCardLp =
                new LinearLayout.LayoutParams(
                        0, ViewGroup.LayoutParams.MATCH_PARENT, 1f);
        driverCardLp.leftMargin = dp(14);
        cards.addView(driverCard, driverCardLp);
        driverCard.addView(jklText(R.string.jkl_driver_preset_title,
                15, COL_TEXT, true));
        jklDriverSub = jklText(0, 11, COL_MUTED, false);
        jklDriverSub.setSingleLine(true);
        jklDriverSub.setEllipsize(android.text.TextUtils.TruncateAt.END);
        jklDriverSub.setPadding(0, dp(4), 0, 0);
        driverCard.addView(jklDriverSub);
        driverCard.addView(new View(this),
                new LinearLayout.LayoutParams(1, 0, 1f));
        driverCard.addView(heroSettingsBtn, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dp(32)));

        // ---- K: Ajustes (abas Controles/Graficos/Audio/Sistema) ----
        LinearLayout settings = new LinearLayout(this);
        settings.setOrientation(LinearLayout.VERTICAL);
        settings.setVisibility(View.GONE);
        screenHost.addView(settings, new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT));
        jklScreens[SCREEN_SETTINGS] = settings;
        advancedPanel = settings;
        int[] tabRes = new int[] { R.string.jkl_tab_controls,
                R.string.settings_tab_graphics,
                R.string.jkl_tab_audio, R.string.jkl_tab_system };
        LinearLayout tabsRow = new LinearLayout(this);
        tabsRow.setOrientation(LinearLayout.HORIZONTAL);
        settingsTabBtns = new Button[tabRes.length];
        for (int i = 0; i < tabRes.length; i++) {
            final int tabIdx = i;
            Button tab = new Button(this);
            styleTabButton(tab, tabRes[i], i == 1, false);
            tab.setOnClickListener(v -> showSettingsTab(tabIdx));
            settingsTabBtns[i] = tab;
            LinearLayout.LayoutParams tabLp = new LinearLayout.LayoutParams(
                    0, ViewGroup.LayoutParams.MATCH_PARENT, 1f);
            if (i > 0) tabLp.leftMargin = dp(10);
            tabsRow.addView(tab, tabLp);
        }
        settings.addView(tabsRow, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dp(36)));
        LinearLayout headerRow = new LinearLayout(this);
        headerRow.setOrientation(LinearLayout.HORIZONTAL);
        headerRow.setGravity(Gravity.CENTER_VERTICAL);
        LinearLayout headerTexts = new LinearLayout(this);
        headerTexts.setOrientation(LinearLayout.VERTICAL);
        settingsHeaderTitle = jklText(0, 21, COL_TEXT, true);
        settingsHeaderTitle.setSingleLine(true);
        settingsHeaderTitle.setEllipsize(
                android.text.TextUtils.TruncateAt.END);
        headerTexts.addView(settingsHeaderTitle);
        settingsHeaderSub = jklText(0, 11, COL_MUTED, false);
        settingsHeaderSub.setSingleLine(true);
        settingsHeaderSub.setEllipsize(
                android.text.TextUtils.TruncateAt.END);
        headerTexts.addView(settingsHeaderSub);
        headerRow.addView(headerTexts, new LinearLayout.LayoutParams(
                0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        headerRow.addView(new VhsTapeView(this, true),
                new LinearLayout.LayoutParams(dp(96), dp(38)));
        LinearLayout.LayoutParams headerRowLp =
                new LinearLayout.LayoutParams(
                        ViewGroup.LayoutParams.MATCH_PARENT,
                        ViewGroup.LayoutParams.WRAP_CONTENT);
        headerRowLp.topMargin = dp(12);
        settings.addView(headerRow, headerRowLp);
        FrameLayout pageHost = new FrameLayout(this);
        LinearLayout.LayoutParams pageHostLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, 0, 1f);
        pageHostLp.topMargin = dp(4);
        settings.addView(pageHost, pageHostLp);
        settingsPages = new View[tabRes.length];
        LinearLayout[] tabPages = new LinearLayout[tabRes.length];
        for (int i = 0; i < tabRes.length; i++) {
            ScrollView pageScroll = new ScrollView(this);
            pageScroll.setFillViewport(true);
            LinearLayout page = new LinearLayout(this);
            page.setOrientation(LinearLayout.VERTICAL);
            page.setPadding(0, 0, 0, dp(8));
            pageScroll.addView(page);
            pageScroll.setVisibility(
                    i == 1 ? View.VISIBLE : View.GONE);
            pageHost.addView(pageScroll, new FrameLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT,
                    ViewGroup.LayoutParams.MATCH_PARENT));
            settingsPages[i] = pageScroll;
            tabPages[i] = page;
        }

        // ---- Rail screens: Mods / Saves / Atualizacoes ----
        LinearLayout modsScreen = new LinearLayout(this);
        modsScreen.setOrientation(LinearLayout.VERTICAL);
        modsScreen.setVisibility(View.GONE);
        screenHost.addView(modsScreen, new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT));
        jklScreens[SCREEN_MODS] = modsScreen;
        modsScreen.addView(jklText(R.string.settings_tab_cheats_mods,
                19, COL_TEXT, true));
        modsScreen.addView(jklText(
                R.string.settings_header_cheats_mods_sub, 11,
                COL_MUTED, false));
        ScrollView modsScroll = new ScrollView(this);
        modsScroll.setFillViewport(true);
        LinearLayout modsPage = new LinearLayout(this);
        modsPage.setOrientation(LinearLayout.VERTICAL);
        modsPage.setPadding(0, dp(4), 0, dp(8));
        modsScroll.addView(modsPage);
        modsScreen.addView(modsScroll, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, 0, 1f));

        LinearLayout savesScreen = new LinearLayout(this);
        savesScreen.setOrientation(LinearLayout.VERTICAL);
        savesScreen.setVisibility(View.GONE);
        screenHost.addView(savesScreen, new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT));
        jklScreens[SCREEN_SAVES] = savesScreen;
        savesScreen.addView(jklText(R.string.jkl_rail_saves, 19,
                COL_TEXT, true));
        savesScreen.addView(jklText(R.string.jkl_saves_sub, 11,
                COL_MUTED, false));
        ScrollView savesScroll = new ScrollView(this);
        savesScroll.setFillViewport(true);
        LinearLayout savesPage = new LinearLayout(this);
        savesPage.setOrientation(LinearLayout.VERTICAL);
        savesPage.setPadding(0, dp(4), 0, dp(8));
        savesScroll.addView(savesPage);
        savesScreen.addView(savesScroll, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, 0, 1f));

        LinearLayout updatesScreen = new LinearLayout(this);
        updatesScreen.setOrientation(LinearLayout.VERTICAL);
        updatesScreen.setVisibility(View.GONE);
        screenHost.addView(updatesScreen, new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT));
        jklScreens[SCREEN_UPDATES] = updatesScreen;
        updatesScreen.addView(jklText(R.string.jkl_rail_updates, 19,
                COL_TEXT, true));
        updatesScreen.addView(jklText(R.string.jkl_updates_sub, 11,
                COL_MUTED, false));
        ScrollView updatesScroll = new ScrollView(this);
        updatesScroll.setFillViewport(true);
        LinearLayout updatesPage = new LinearLayout(this);
        updatesPage.setOrientation(LinearLayout.VERTICAL);
        updatesPage.setPadding(0, dp(4), 0, dp(8));
        updatesScroll.addView(updatesPage);
        updatesScreen.addView(updatesScroll, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, 0, 1f));

        // ---- L: Importar (abas com Controles creme, como no modelo) ----
        LinearLayout importScreen = new LinearLayout(this);
        importScreen.setOrientation(LinearLayout.VERTICAL);
        importScreen.setVisibility(View.GONE);
        screenHost.addView(importScreen, new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT));
        jklScreens[SCREEN_IMPORT] = importScreen;
        LinearLayout importTabs = new LinearLayout(this);
        importTabs.setOrientation(LinearLayout.HORIZONTAL);
        jklImportTabBtns = new Button[tabRes.length];
        for (int i = 0; i < tabRes.length; i++) {
            final int tabIdx = i;
            Button tab = new Button(this);
            styleTabButton(tab, tabRes[i], i == 0, true);
            tab.setOnClickListener(v -> showSettingsTab(tabIdx));
            jklImportTabBtns[i] = tab;
            LinearLayout.LayoutParams tabLp = new LinearLayout.LayoutParams(
                    0, ViewGroup.LayoutParams.MATCH_PARENT, 1f);
            if (i > 0) tabLp.leftMargin = dp(10);
            importTabs.addView(tab, tabLp);
        }
        importScreen.addView(importTabs, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dp(36)));
        TextView importTitle = jklText(R.string.jkl_import_title, 21,
                COL_TEXT, true);
        importTitle.setPadding(0, dp(14), 0, 0);
        importScreen.addView(importTitle);
        importScreen.addView(jklText(R.string.jkl_import_sub, 12,
                COL_MUTED, false));
        // Board card: only the "Escolher pasta" row with the Abrir
        // pill. The data-pack (ZIP) import stays in Settings >
        // Sistema (packBtn), unchanged.
        LinearLayout folderCard = new LinearLayout(this);
        folderCard.setOrientation(LinearLayout.VERTICAL);
        folderCard.setBackground(heroBg(COL_PANEL, 0, 12));
        LinearLayout folderRow = new LinearLayout(this);
        folderRow.setOrientation(LinearLayout.HORIZONTAL);
        folderRow.setGravity(Gravity.CENTER_VERTICAL);
        folderRow.setPadding(dp(18), dp(10), dp(14), dp(10));
        LinearLayout folderTexts = new LinearLayout(this);
        folderTexts.setOrientation(LinearLayout.VERTICAL);
        folderTexts.addView(jklText(R.string.jkl_import_folder, 15,
                COL_TEXT, true));
        TextView folderSub = jklText(R.string.jkl_import_folder_sub,
                11, COL_MUTED, false);
        folderSub.setPadding(0, dp(2), 0, 0);
        folderTexts.addView(folderSub);
        folderRow.addView(folderTexts, new LinearLayout.LayoutParams(
                0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        folderRow.addView(heroFilesBtn, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, dp(34)));
        folderCard.addView(folderRow, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dp(66)));
        LinearLayout.LayoutParams folderLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT);
        folderLp.topMargin = dp(14);
        importScreen.addView(folderCard, folderLp);
        jklImportNote = jklText(R.string.jkl_import_note, 11,
                COL_CLAY, true);
        jklImportNote.setPadding(0, dp(12), 0, 0);
        importScreen.addView(jklImportNote);
        LinearLayout importBottom = new LinearLayout(this);
        importBottom.setOrientation(LinearLayout.HORIZONTAL);
        importScreen.addView(importBottom, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, 0, 1f));
        FrameLayout continueHost = new FrameLayout(this);
        importBottom.addView(continueHost, new LinearLayout.LayoutParams(
                0, ViewGroup.LayoutParams.MATCH_PARENT, 340f));
        FrameLayout.LayoutParams continueLp = new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dp(42),
                Gravity.BOTTOM | Gravity.START);
        continueLp.bottomMargin = dp(18);
        continueHost.addView(jklContinueBtn, continueLp);
        importBottom.addView(new VhsTapeView(this, false),
                new LinearLayout.LayoutParams(
                        0, ViewGroup.LayoutParams.MATCH_PARENT, 588f));

        // ---- Fill K tabs: every existing option, reparented ----
        // Controles: driver import/remove, touch and language.
        addJklSection(tabPages[0], R.string.nav_driver);
        addSettingRow(tabPages[0], importDrvBtn,
                R.string.caption_import_driver);
        addSettingRow(tabPages[0], removeDrvBtn,
                R.string.caption_remove_driver);
        addJklSection(tabPages[0], R.string.jkl_tab_controls);
        addSettingRow(tabPages[0], touchBtn, R.string.caption_touch);
        addSettingRow(tabPages[0], languageBtn,
                R.string.caption_language);
        // Graficos (board 1000522791): only the four headline rows
        // up top, in this order, then a discreet "Mais opcoes" line
        // that opens the box holding every other option (nothing
        // removed, everything still works).
        addSettingRow(tabPages[1], drvBtn, R.string.caption_driver);
        addSettingRow(tabPages[1], dxvkBtn, R.string.caption_dxvk);
        addSettingRow(tabPages[1], presetBtn, R.string.caption_preset);
        addSettingRow(tabPages[1], perfLogBtn,
                R.string.caption_perf_log);
        final LinearLayout moreBox = new LinearLayout(this);
        moreBox.setOrientation(LinearLayout.VERTICAL);
        moreBox.setVisibility(View.GONE);
        final TextView moreToggle = jklText(0, 11, COL_AMBER, false);
        moreToggle.setGravity(Gravity.START);
        moreToggle.setText(getString(R.string.jkl_more_options)
                + " \u25BE");
        moreToggle.setPadding(dp(6), dp(10), dp(6), dp(2));
        moreToggle.setClickable(true);
        moreToggle.setOnClickListener(v -> {
            boolean show = moreBox.getVisibility() != View.VISIBLE;
            moreBox.setVisibility(show ? View.VISIBLE : View.GONE);
            moreToggle.setText(getString(R.string.jkl_more_options)
                    + (show ? " \u25B4" : " \u25BE"));
        });
        // Owner order: Graficos stays exactly like the print (four
        // headline rows). The toggle and the box with every other
        // option live at the top of Sistema, so nothing is lost and
        // nothing extra shows on the Graficos board.
        tabPages[3].addView(moreToggle, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT));
        // Box: guide, profile card, Graficos and Desempenho sections
        // with all their rows, and the live summary card.
        TextView presetGuide = jklText(R.string.preset_guide, 11,
                COL_MUTED, false);
        presetGuide.setPadding(dp(14), dp(10), dp(14), dp(10));
        presetGuide.setBackground(heroBg(COL_PANEL, 0, 11));
        LinearLayout.LayoutParams guideLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT);
        guideLp.topMargin = dp(7);
        moreBox.addView(presetGuide, guideLp);
        LinearLayout profileCard = new LinearLayout(this);
        profileCard.setOrientation(LinearLayout.HORIZONTAL);
        profileCard.setGravity(Gravity.CENTER_VERTICAL);
        profileCard.setPadding(dp(12), dp(8), dp(12), dp(8));
        profileCard.setBackground(heroBg(COL_PANEL, 0, 11));
        TextView profileCheck = new TextView(this);
        profileCheck.setText("\u2713");
        profileCheck.setTextColor(COL_INK);
        profileCheck.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13);
        profileCheck.setTypeface(Typeface.DEFAULT_BOLD);
        profileCheck.setGravity(Gravity.CENTER);
        profileCheck.setBackground(circleBg(COL_AMBER, 0));
        profileCard.addView(profileCheck,
                new LinearLayout.LayoutParams(dp(28), dp(28)));
        LinearLayout profileText = new LinearLayout(this);
        profileText.setOrientation(LinearLayout.VERTICAL);
        profileText.setPadding(dp(10), 0, 0, 0);
        settingsProfileName = jklText(0, 13, COL_TEXT, true);
        settingsProfileName.setSingleLine(true);
        settingsProfileName.setEllipsize(
                android.text.TextUtils.TruncateAt.END);
        profileText.addView(settingsProfileName);
        settingsProfileSummary = jklText(0, 11, COL_MUTED, false);
        settingsProfileSummary.setSingleLine(true);
        settingsProfileSummary.setEllipsize(
                android.text.TextUtils.TruncateAt.END);
        profileText.addView(settingsProfileSummary);
        profileCard.addView(profileText, new LinearLayout.LayoutParams(
                0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        settingsPresetPill = jklText(0, 11, COL_AMBER, true);
        settingsPresetPill.setSingleLine(true);
        settingsPresetPill.setEllipsize(
                android.text.TextUtils.TruncateAt.END);
        settingsPresetPill.setPadding(dp(12), dp(6), dp(12), dp(6));
        settingsPresetPill.setBackground(
                heroBg(Color.TRANSPARENT, COL_AMBER2, 20));
        profileCard.addView(settingsPresetPill);
        LinearLayout.LayoutParams profileCardLp =
                new LinearLayout.LayoutParams(
                        ViewGroup.LayoutParams.MATCH_PARENT,
                        ViewGroup.LayoutParams.WRAP_CONTENT);
        profileCardLp.topMargin = dp(7);
        moreBox.addView(profileCard, profileCardLp);
        LinearLayout.LayoutParams heroProfileLp =
                new LinearLayout.LayoutParams(
                        ViewGroup.LayoutParams.MATCH_PARENT, dp(46));
        heroProfileLp.topMargin = dp(7);
        moreBox.addView(heroProfileBtn, heroProfileLp);
        addJklSection(moreBox, R.string.settings_tab_graphics);
        addSettingRow(moreBox, resBtn, R.string.caption_res);
        addSettingRow(moreBox, aspectBtn, R.string.caption_aspect);
        addSettingRow(moreBox, interlacedBtn,
                R.string.caption_interlaced);
        addSettingRow(moreBox, fpsBtn, R.string.caption_fps);
        addSettingRow(moreBox, frameQueueBtn,
                R.string.caption_frame_queue);
        addSettingRow(moreBox, tbdrSafeBtn,
                R.string.caption_tbdr_safe);
        addSettingRow(moreBox, asyncBtn, R.string.caption_async);
        addSettingRow(moreBox, vramBtn, R.string.caption_vram);
        ViewGroup maliParent = (ViewGroup) maliPresetBtn.getParent();
        if (maliParent != null) maliParent.removeView(maliPresetBtn);
        maliPresetBtn.setText(R.string.settings_reset_preset);
        addSettingRow(moreBox, maliPresetBtn,
                R.string.caption_reset_preset);
        addJklSection(moreBox, R.string.settings_tab_performance);
        addSettingRow(moreBox, cpuBtn, R.string.caption_cpu_cores);
        addSettingRow(moreBox, testPresetBtn,
                R.string.caption_test_preset);
        addSettingRow(moreBox, shaderBtn,
                R.string.caption_shader_threads);
        addSettingRow(moreBox, shaderWarmupBtn,
                R.string.caption_shader_warmup);
        addSettingRow(moreBox, thermalBtn,
                R.string.caption_thermal_adaptive);
        addSettingRow(moreBox, topoAdaptBtn,
                R.string.caption_topo_adapt);
        addSettingRow(moreBox, turboBtn, R.string.caption_turbo);
        addSettingRow(moreBox, gpuProfBtn,
                R.string.caption_gpu_prof);
        addSettingRow(moreBox, jitCompatBtn,
                R.string.caption_jit_compat);
        addSettingRow(moreBox, jitPrecompileBtn,
                R.string.caption_jit_precompile);
        addSettingRow(moreBox, jitPrecompileAllBtn,
                R.string.caption_jit_precompile_all);
        addSettingRow(moreBox, jitPrecompileWaitBtn,
                R.string.caption_jit_precompile_wait);
        addSettingRow(moreBox, tsoFastBtn,
                R.string.caption_tso_fast);
        addSettingRow(moreBox, workerYieldBtn,
                R.string.caption_worker_yield);
        addSettingRow(moreBox, resIdxFixBtn,
                R.string.caption_res_idx_fix);
        addSettingRow(moreBox, hudBtn, R.string.caption_fps_hud);
        addJklSection(moreBox, R.string.jkl_section_new_opts);
        addSettingRow(moreBox, jitL1SecpuBtn, R.string.caption_jit_l1_secpu);
        addSettingRow(moreBox, jitL1OnceBtn, R.string.caption_jit_l1_once);
        addSettingRow(moreBox, jitL1EarlyBtn, R.string.caption_jit_l1_early);
        addSettingRow(moreBox, jitL1ProbeBtn, R.string.caption_jit_l1_probe);
        addSettingRow(moreBox, jitGpr32Btn, R.string.caption_jit_gpr32);
        addSettingRow(moreBox, jitPauseBtn, R.string.caption_jit_pause);
        addSettingRow(moreBox, jitFlagsBtn, R.string.caption_jit_flags);
        addSettingRow(moreBox, jitTsoRmwBtn, R.string.caption_jit_tso_rmw);
        addSettingRow(moreBox, yieldFutexBtn, R.string.caption_yield_futex);
        addSettingRow(moreBox, presentProbeBtn, R.string.caption_present_probe);
        addSettingRow(moreBox, kraidOffBtn, R.string.caption_kraid_off);
        addSettingRow(moreBox, slBatchBtn, R.string.caption_sl_batch);
        addSettingRow(moreBox, xaNoYieldBtn, R.string.caption_xa_no_yield);
        addSettingRow(moreBox, xaMixerLowBtn, R.string.caption_xa_mixer_low);
        addSettingRow(moreBox, cpusetFollowBtn, R.string.caption_cpuset_follow);
        addSettingRow(moreBox, cpusetFollowLittleBtn, R.string.caption_cpuset_follow_little);
        addSettingRow(moreBox, cpusetFollowDxvkBtn, R.string.caption_cpuset_follow_dxvk);
        // Live active-config summary, compact until tapped.
        LinearLayout summaryCard = new LinearLayout(this);
        summaryCard.setOrientation(LinearLayout.VERTICAL);
        summaryCard.setPadding(dp(14), dp(8), dp(14), dp(8));
        summaryCard.setBackground(heroBg(COL_PANEL, 0, 11));
        LinearLayout summaryHead = new LinearLayout(this);
        summaryHead.setOrientation(LinearLayout.HORIZONTAL);
        summaryHead.setGravity(Gravity.CENTER_VERTICAL);
        TextView summaryTitle = jklText(
                R.string.settings_summary_title, 11, COL_AMBER, true);
        summaryTitle.setLetterSpacing(0.08f);
        summaryTitle.setSingleLine(true);
        summaryTitle.setEllipsize(android.text.TextUtils.TruncateAt.END);
        summaryHead.addView(summaryTitle);
        TextView summaryNote = jklText(
                R.string.settings_summary_note, 10, COL_MUTED, false);
        summaryNote.setSingleLine(true);
        summaryNote.setEllipsize(android.text.TextUtils.TruncateAt.END);
        summaryNote.setPadding(dp(10), 0, 0, 0);
        summaryHead.addView(summaryNote, new LinearLayout.LayoutParams(
                0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        TextView summaryChevron = jklText(0, 13, COL_AMBER, false);
        summaryChevron.setText("\u25BE");
        summaryChevron.setPadding(dp(8), 0, 0, 0);
        summaryHead.addView(summaryChevron);
        summaryCard.addView(summaryHead);
        settingsSummaryBody = jklText(0, 11, COL_TEXT, false);
        settingsSummaryBody.setLineSpacing(0f, 1.25f);
        settingsSummaryBody.setPadding(0, dp(3), 0, 0);
        settingsSummaryExpanded = false;
        settingsSummaryBody.setMaxLines(2);
        settingsSummaryBody.setEllipsize(
                android.text.TextUtils.TruncateAt.END);
        summaryCard.addView(settingsSummaryBody);
        summaryCard.setClickable(true);
        summaryCard.setOnClickListener(v -> {
            settingsSummaryExpanded = !settingsSummaryExpanded;
            settingsSummaryBody.setMaxLines(
                    settingsSummaryExpanded ? 6 : 2);
            settingsSummaryBody.setEllipsize(
                    android.text.TextUtils.TruncateAt.END);
            summaryChevron.setText(
                    settingsSummaryExpanded ? "\u25B4" : "\u25BE");
        });
        LinearLayout.LayoutParams summaryLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT);
        summaryLp.topMargin = dp(10);
        moreBox.addView(summaryCard, summaryLp);
        tabPages[3].addView(moreBox, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT));
        // Audio: launcher music + vibration.
        LinearLayout.LayoutParams heroMusicLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dp(48));
        heroMusicLp.topMargin = dp(7);
        tabPages[2].addView(heroMusicBtn, heroMusicLp);
        addSettingRow(tabPages[2], rumbleBtn, R.string.caption_rumble);
        // Sistema: data/cache, launch mode, tools, quick menu.
        addJklSection(tabPages[3], R.string.settings_tab_data);
        importBtn.setText(R.string.hero_files);
        addSettingRow(tabPages[3], importBtn,
                R.string.caption_import_folder);
        addSettingRow(tabPages[3], packBtn,
                R.string.caption_import_pack);
        addSettingRow(tabPages[3], clearJitBtn,
                R.string.caption_clear_jit);
        addSettingRow(tabPages[3], clearDxvkBtn,
                R.string.caption_clear_dxvk);
        addSettingRow(tabPages[3], clearMesaBtn,
                R.string.caption_clear_mesa);
        addSettingRow(tabPages[3], importCacheBtn,
                R.string.caption_import_cache);
        addSettingRow(tabPages[3], downloadCacheBtn,
                R.string.caption_download_cache);
        addSettingRow(tabPages[3], convertCutscenesBtn,
                R.string.caption_convert_cutscenes);
        addSettingRow(tabPages[3], cancelCutscenesBtn, 0);
        LinearLayout.LayoutParams heroCacheLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dp(46));
        heroCacheLp.topMargin = dp(7);
        tabPages[3].addView(heroCacheBtn, heroCacheLp);
        addJklSection(tabPages[3], R.string.jkl_launch_mode);
        LinearLayout launchRow = new LinearLayout(this);
        launchRow.setOrientation(LinearLayout.HORIZONTAL);
        launchRow.addView(launchWaitBtn, new LinearLayout.LayoutParams(
                0, ViewGroup.LayoutParams.MATCH_PARENT, 1f));
        LinearLayout.LayoutParams launchNowLp =
                new LinearLayout.LayoutParams(
                        0, ViewGroup.LayoutParams.MATCH_PARENT, 1f);
        launchNowLp.leftMargin = dp(8);
        launchRow.addView(launchNowBtn, launchNowLp);
        LinearLayout.LayoutParams launchRowLp =
                new LinearLayout.LayoutParams(
                        ViewGroup.LayoutParams.MATCH_PARENT, dp(46));
        launchRowLp.topMargin = dp(7);
        tabPages[3].addView(launchRow, launchRowLp);
        addJklSection(tabPages[3], R.string.settings_tab_tools);
        addSettingRow(tabPages[3], copyLogBtn,
                R.string.caption_copy_log);
        addSettingRow(tabPages[3], exportLogBtn,
                R.string.caption_export_log);
        addSettingRow(tabPages[3], heroExportBtn,
                R.string.caption_export_log);
        addSettingRow(tabPages[3], logTagsBtn,
                R.string.caption_log_tags);
        addSettingRow(tabPages[3], summaryBtn,
                R.string.caption_session_summary);
        addSettingRow(tabPages[3], diagZipBtn,
                R.string.caption_diagnostic);
        addJklSection(tabPages[3], R.string.nav_quick);
        addInfoRow(tabPages[3], R.string.quick_touch, R.string.qcap_touch);
        addInfoRow(tabPages[3], R.string.quick_hud, R.string.qcap_hud);
        addInfoRow(tabPages[3], R.string.quick_pdata, R.string.qcap_pdata);
        addInfoRow(tabPages[3], R.string.quick_fps_cap, R.string.qcap_fps);
        addInfoRow(tabPages[3], R.string.quick_save_cache, R.string.qcap_savecache);
        addInfoRow(tabPages[3], R.string.quick_export_log, R.string.qcap_export);
        addInfoRow(tabPages[3], R.string.qm_capture_png, R.string.qcap_capture);
        addInfoRow(tabPages[3], R.string.quick_edit_layout, R.string.qcap_edit);
        addInfoRow(tabPages[3], R.string.quick_reset_layout, R.string.qcap_reset);
        addInfoRow(tabPages[3], R.string.quick_opacity_label, R.string.qcap_opacity);
        addInfoRow(tabPages[3], R.string.quick_scale_label, R.string.qcap_scale);
        addInfoRow(tabPages[3], R.string.quick_sens_label, R.string.qcap_sens);
        addInfoRow(tabPages[3], R.string.quick_rumble_label, R.string.qcap_rumble);
        addInfoRow(tabPages[3], R.string.qm_cas, R.string.qcap_cas);
        addInfoRow(tabPages[3], R.string.qm_telemetry, R.string.qcap_telemetry);
        addInfoRow(tabPages[3], R.string.qm_memshed, R.string.qcap_memshed);
        addInfoRow(tabPages[3], R.string.qm_backup_save, R.string.qcap_backup);
        addInfoRow(tabPages[3], R.string.qm_tab_power, R.string.qcap_power);
        addInfoRow(tabPages[3], R.string.quick_exit_to_launcher, R.string.qcap_exit);
        addInfoRow(tabPages[3], R.string.quick_resume, R.string.qcap_resume);
        helpView.setTextColor(COL_MUTED);
        helpView.setTextSize(TypedValue.COMPLEX_UNIT_SP, 11);
        LinearLayout.LayoutParams helpLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT);
        helpLp.topMargin = dp(12);
        tabPages[3].addView(helpView, helpLp);

        // Mods screen: cheats + .pak mods (existing objects).
        TextView cheatsWarning = jklText(R.string.cheats_warning, 11,
                COL_MUTED, false);
        cheatsWarning.setPadding(dp(14), dp(10), dp(14), dp(10));
        cheatsWarning.setBackground(heroBg(COL_PANEL, 0, 11));
        LinearLayout.LayoutParams cheatsWarnLp =
                new LinearLayout.LayoutParams(
                        ViewGroup.LayoutParams.MATCH_PARENT,
                        ViewGroup.LayoutParams.WRAP_CONTENT);
        cheatsWarnLp.topMargin = dp(7);
        modsPage.addView(cheatsWarning, cheatsWarnLp);
        cheatHealthBtn = makeCheatToggle(PREF_CHEAT_HEALTH);
        cheatAmmoBtn = makeCheatToggle(PREF_CHEAT_AMMO);
        cheatNoReloadBtn = makeCheatToggle(PREF_CHEAT_NO_RELOAD);
        cheatItemsBtn = makeCheatToggle(PREF_CHEAT_ITEMS);
        cheatHighDamageBtn = makeCheatToggle(PREF_CHEAT_HIGH_DAMAGE);
        cheatScanBtn = makeCheatToggle(PREF_CHEAT_SCAN);
        addSettingRow(modsPage, cheatHealthBtn,
                R.string.caption_cheat_health);
        addSettingRow(modsPage, cheatAmmoBtn,
                R.string.caption_cheat_ammo);
        addSettingRow(modsPage, cheatNoReloadBtn,
                R.string.caption_cheat_no_reload);
        addSettingRow(modsPage, cheatItemsBtn,
                R.string.caption_cheat_items);
        addSettingRow(modsPage, cheatHighDamageBtn,
                R.string.caption_cheat_high_damage);
        addSettingRow(modsPage, cheatScanBtn,
                R.string.caption_cheat_scan);
        cheatsOffAllBtn = new Button(this);
        cheatsOffAllBtn.setText(R.string.btn_cheats_off_all);
        cheatsOffAllBtn.setOnClickListener(v -> {
            getSharedPreferences(PREFS, MODE_PRIVATE).edit()
                    .putBoolean(PREF_CHEAT_HEALTH, false)
                    .putBoolean(PREF_CHEAT_AMMO, false)
                    .putBoolean(PREF_CHEAT_NO_RELOAD, false)
                    .putBoolean(PREF_CHEAT_ITEMS, false)
                    .putBoolean(PREF_CHEAT_HIGH_DAMAGE, false)
                    .putBoolean(PREF_CHEAT_SCAN, false)
                    .apply();
            updateSettingButtons();
            status.setText(R.string.status_cheats_off_all);
            Toast.makeText(this, R.string.status_cheats_off_all,
                    Toast.LENGTH_SHORT).show();
        });
        addSettingRow(modsPage, cheatsOffAllBtn,
                R.string.caption_cheats_off_all);
        addInfoRow(modsPage, R.string.mods_title, R.string.caption_mods);
        importModBtn = new Button(this);
        importModBtn.setText(R.string.btn_import_mod);
        importModBtn.setOnClickListener(v -> pickMod());
        addSettingRow(modsPage, importModBtn,
                R.string.caption_import_mod);
        TextView modsListTitle = jklText(R.string.mods_list_title, 11,
                COL_AMBER, true);
        modsListTitle.setLetterSpacing(0.08f);
        modsListTitle.setPadding(dp(4), dp(12), dp(4), dp(2));
        modsPage.addView(modsListTitle);
        modsListText = jklText(0, 12, COL_TEXT, false);
        modsListText.setPadding(dp(4), dp(2), dp(4), dp(6));
        modsPage.addView(modsListText);
        removeModsBtn = new Button(this);
        removeModsBtn.setText(R.string.btn_remove_mods);
        removeModsBtn.setOnClickListener(v -> removeImportedMods());
        addSettingRow(modsPage, removeModsBtn,
                R.string.caption_remove_mods);
        refreshModsList();

        // Saves screen: active profile, backup, profile manager.
        LinearLayout.LayoutParams heroSaveLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dp(42));
        heroSaveLp.topMargin = dp(7);
        savesPage.addView(heroSaveProfileBtn, heroSaveLp);
        addSettingRow(savesPage, backupSavesBtn,
                R.string.caption_backup_saves);
        buildSaveProfilesSection(savesPage);

        // Updates screen: version, updater, repo, config summary.
        title.setTextSize(TypedValue.COMPLEX_UNIT_SP, 14);
        title.setTextColor(COL_TEXT);
        title.setSingleLine(true);
        title.setEllipsize(android.text.TextUtils.TruncateAt.END);
        title.setPadding(0, dp(7), 0, 0);
        updatesPage.addView(title);
        sub.setTextSize(TypedValue.COMPLEX_UNIT_SP, 11);
        sub.setTextColor(COL_MUTED);
        sub.setPadding(0, dp(2), 0, dp(4));
        updatesPage.addView(sub);
        addSettingRow(updatesPage, updateBtn, 0);
        addSettingRow(updatesPage, repoBtn, 0);
        heroConfigSummary = jklText(0, 10, COL_MUTED, false);
        heroConfigSummary.setMaxLines(4);
        heroConfigSummary.setEllipsize(
                android.text.TextUtils.TruncateAt.END);
        heroConfigSummary.setPadding(dp(4), dp(12), dp(4), 0);
        updatesPage.addView(heroConfigSummary);

        selectSettingsTab(1);
        // Language change recreates the activity; reopen the same
        // screen/tab so the tap feels like a live switch. State
        // from before J/K/L carries a legacy page index instead.
        if (b != null && b.containsKey(STATE_SCREEN)) {
            selectSettingsTab(b.getInt(STATE_SETTINGS_TAB, 1));
            int screen = b.getInt(STATE_SCREEN, SCREEN_HOME);
            showScreen(Math.max(0, Math.min(5, screen)));
        } else if (b != null && b.getBoolean(STATE_PANEL_OPEN, false)) {
            selectLegacyPage(b.getInt(STATE_SETTINGS_TAB, 0));
        } else {
            showScreen(SCREEN_HOME);
        }

        setContentView(root);
        root.requestApplyInsets();
        applyImmersive();
        updateSettingButtons();
        updateJitCacheButton();
        refresh();
        if (saveProfileBusy) {
            // Auto cache import + autostart wait for the async
            // profile ensure; its completion runs them in order.
            startupDeferredForSaveProfiles = true;
            if (launchIntent != null
                    && launchIntent.getBooleanExtra("autostart", false)
                    && GameImporter.installed(gameDir(this)))
                pendingAutostart = true;
        } else {
            boolean autoCacheImport = maybeAutoImportEmbeddedCache() || maybeAutoImportDownloadCache();
            if (launchIntent != null && launchIntent.getBooleanExtra("autostart", false)
                    && GameImporter.installed(gameDir(this))) {
                if (autoCacheImport) pendingAutostart = true;
                else startGame();
            }
        }
        maybeAutoCheckForUpdate();
        runShaderWarmupPass();
    }

    /** Background inventory/backup/restore of the DXVK recorded
     *  shader/pipeline combinations (ShaderWarmup). Never blocks
     *  PLAY; throttled so onResume returns do not churn I/O. */
    private long lastShaderWarmupPassMs;
    private void runShaderWarmupPass() {
        if (!getSharedPreferences(PREFS, MODE_PRIVATE)
                .getBoolean(PREF_SHADER_WARMUP, true)) return;
        long now = System.currentTimeMillis();
        if (now - lastShaderWarmupPassMs < 60_000) return;
        lastShaderWarmupPassMs = now;
        final File user = userDir(this);
        new Thread(() -> {
            // Master hot-first catalog first (small file, atomic
            // install next to the local recording; invalid or
            // older catalogs are ignored inside). Never blocks
            // PLAY: if PLAY wins this race the catalog applies
            // from the next boot.
            try (InputStream in = getAssets()
                    .open(HotFirstCatalog.ASSET_NAME)) {
                HotFirstCatalog.install(user,
                        HotFirstCatalog.readCapped(in));
            } catch (Exception e) {
                Log.w("RE7Recomp", "[hotfirst-catalog] bundled"
                        + " asset unreadable, skipped: " + e);
            }
            ShaderWarmup.runPass(user);
        }, "shader-warmup").start();
    }

    /** Opt-in toggle button bound to one boolean pref: tap flips
     *  it (default ON since 10116; OFF stays exportable) and
     *  refreshes every label/summary. */
    private Button makeOptInButton(String prefKey) {
        return makeOptInButton(prefKey, true);
    }

    /** Same toggle, explicit default for prefs that ship OFF. */
    private Button makeOptInButton(String prefKey, boolean defaultOn) {
        Button b = new Button(this);
        b.setOnClickListener(v -> {
            SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
            p.edit().putBoolean(prefKey, !p.getBoolean(prefKey, defaultOn)).apply();
            updateSettingButtons();
        });
        return b;
    }
    /** K option row: P card (r18 model), sage/amber marker,
     *  label+value and caption on the left, the existing button
     *  reparented as the pill action on the right. Same button,
     *  same listener, same preference; only layout is new. */
    private void addSettingRow(LinearLayout page, Button btn) {
        addSettingRow(page, btn, 0);
    }

    private void addSettingRow(LinearLayout page, Button btn,
                               int captionRes) {
        if (btn == null) return;
        ViewGroup parent = (ViewGroup) btn.getParent();
        if (parent != null) parent.removeView(btn);
        if (!settingRowBtns.contains(btn)) settingRowBtns.add(btn);
        LinearLayout rowBox = new LinearLayout(this);
        rowBox.setOrientation(LinearLayout.HORIZONTAL);
        rowBox.setGravity(Gravity.CENTER_VERTICAL);
        rowBox.setPadding(dp(16), dp(8), dp(12), dp(8));
        rowBox.setBackground(heroBg(COL_PANEL, 0, 11));
        View marker = new View(this);
        marker.setBackground(circleBg(COL_SAGE, 0));
        LinearLayout.LayoutParams markerLp =
                new LinearLayout.LayoutParams(dp(7), dp(7));
        markerLp.rightMargin = dp(12);
        rowBox.addView(marker, markerLp);
        LinearLayout rowText = new LinearLayout(this);
        rowText.setOrientation(LinearLayout.VERTICAL);
        TextView label = jklText(0, 13, COL_TEXT, true);
        label.setMaxLines(2);
        label.setEllipsize(android.text.TextUtils.TruncateAt.END);
        rowText.addView(label);
        TextView caption = null;
        if (captionRes != 0) {
            caption = jklText(captionRes, 10, COL_MUTED, false);
            caption.setPadding(0, dp(2), dp(8), 0);
            rowText.addView(caption);
        }
        rowBox.addView(rowText, new LinearLayout.LayoutParams(
                0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        styleJklPill(btn, false);
        rowBox.addView(btn, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, dp(30)));
        settingRowContainers.put(btn, rowBox);
        jklRowLabels.put(btn, label);
        jklRowMarkers.put(btn, marker);
        jklRowTexts.put(btn, rowText);
        if (caption != null) jklRowCaptions.put(btn, caption);
        rowBox.setVisibility(btn.getVisibility());
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.topMargin = dp(7);
        page.addView(rowBox, lp);
        restyleSettingRows();
    }

    /** Passive explained row (quick menu in Sistema): the real
     *  control is in game; this only says what it does. */
    private void addInfoRow(LinearLayout page, int labelRes,
                            int captionRes) {
        LinearLayout rowBox = new LinearLayout(this);
        rowBox.setOrientation(LinearLayout.HORIZONTAL);
        rowBox.setGravity(Gravity.CENTER_VERTICAL);
        rowBox.setPadding(dp(16), dp(8), dp(12), dp(8));
        rowBox.setBackground(heroBg(COL_PANEL, 0, 11));
        View marker = new View(this);
        marker.setBackground(circleBg(COL_SAGE, 0));
        LinearLayout.LayoutParams markerLp =
                new LinearLayout.LayoutParams(dp(7), dp(7));
        markerLp.rightMargin = dp(12);
        rowBox.addView(marker, markerLp);
        LinearLayout rowText = new LinearLayout(this);
        rowText.setOrientation(LinearLayout.VERTICAL);
        rowText.addView(jklText(labelRes, 13, COL_TEXT, true));
        TextView caption = jklText(captionRes, 10, COL_MUTED, false);
        caption.setPadding(0, dp(2), dp(8), 0);
        rowText.addView(caption);
        rowBox.addView(rowText, new LinearLayout.LayoutParams(
                0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.topMargin = dp(7);
        page.addView(rowBox, lp);
    }

    /** One cheat toggle: default OFF, persisted, applies on the
     *  next game start via extras -> HP_CHEAT_* env. */
    private Button makeCheatToggle(String pref) {
        Button btn = new Button(this);
        btn.setOnClickListener(v -> {
            SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
            p.edit().putBoolean(pref, !p.getBoolean(pref, false)).apply();
            updateSettingButtons();
        });
        return btn;
    }

    private File modsOverlayDir() {
        return new File(userDir(this), "game_overlay");
    }

    private File modsRegistryFile() {
        return new File(userDir(this), ModManager.REGISTRY_NAME);
    }

    /** Re-render the imported-mods list from the registry. */
    private void refreshModsList() {
        if (modsListText == null) return;
        List<ModManager.ModRecord> records =
                ModManager.listImported(modsRegistryFile());
        if (records.isEmpty()) {
            modsListText.setText(R.string.mods_none);
            return;
        }
        StringBuilder sb = new StringBuilder();
        for (ModManager.ModRecord r : records) {
            if (sb.length() > 0) sb.append('\n');
            sb.append(getString(R.string.mod_list_entry, r.originalName,
                    r.patchFile, cacheSizeLabel(r.size)));
        }
        modsListText.setText(sb.toString());
    }

    private void pickMod() {
        if (blockIfUpdateBusy()) return;
        if (modImporting || cacheImporting || importer != null) return;
        Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT);
        i.addCategory(Intent.CATEGORY_OPENABLE);
        i.setType("*/*");
        i.putExtra(Intent.EXTRA_MIME_TYPES,
                new String[] { "application/octet-stream" });
        try {
            startActivityForResult(i, PICK_MOD);
        } catch (Exception e) {
            String msg = getString(R.string.status_mod_import_failed,
                    String.valueOf(e.getMessage()));
            status.setText(msg);
            Toast.makeText(this, msg, Toast.LENGTH_LONG).show();
        }
    }

    /** Copy the picked .pak into the overlay as the next patch
     *  (ModManager.install: temp + rename, never overwrites).
     *  Runs on a worker thread; status + toast report the result
     *  because the status line sits behind the settings panel. */
    private void importMod(Uri uri) {
        if (blockIfUpdateBusy()) return;
        if (modImporting) return;
        String name = queryDocumentName(uri);
        if (!ModManager.isPakName(name)) {
            status.setText(R.string.status_mod_not_pak);
            Toast.makeText(this, R.string.status_mod_not_pak,
                    Toast.LENGTH_LONG).show();
            return;
        }
        long modSize = queryDocumentSize(uri);
        if (modSize == 0L) {
            status.setText(R.string.status_mod_empty);
            Toast.makeText(this, R.string.status_mod_empty,
                    Toast.LENGTH_LONG).show();
            return;
        }
        // 10107 (audit M5): when the provider reports a size,
        // refuse up front if it cannot fit above the free-space
        // reserve; ModManager still caps the copy itself for
        // unknown/lying sizes.
        if (modSize > 0 && modSize > GameImporter.freeBytes(
                modsOverlayDir()) - ModManager.FREE_RESERVE_BYTES) {
            status.setText(R.string.status_mod_low_space);
            Toast.makeText(this, R.string.status_mod_low_space,
                    Toast.LENGTH_LONG).show();
            return;
        }
        modImporting = true;
        if (importModBtn != null) importModBtn.setEnabled(false);
        status.setText(getString(R.string.status_mod_importing, name));
        final File game = gameDir(this);
        final File overlay = modsOverlayDir();
        final File registry = modsRegistryFile();
        new Thread(() -> {
            String msg;
            try (InputStream in = getContentResolver().openInputStream(uri)) {
                if (in == null) throw new IOException("openInputStream returned null");
                ModManager.ModRecord r = ModManager.install(in, game, overlay,
                        registry, name, System.currentTimeMillis());
                msg = getString(R.string.status_mod_imported,
                        r.originalName, r.patchFile);
            } catch (Exception e) {
                msg = getString(R.string.status_mod_import_failed,
                        String.valueOf(e.getMessage()));
            }
            final String done = msg;
            ui.post(() -> {
                modImporting = false;
                if (importModBtn != null) importModBtn.setEnabled(true);
                if (isFinishing() || isDestroyed()) return;
                status.setText(done);
                Toast.makeText(this, done, Toast.LENGTH_LONG).show();
                refreshModsList();
            });
        }, "mod-import").start();
    }

    /** Delete only the mods this tab imported (registry-named
     *  overlay patches); official/manual patches are untouched. */
    private void removeImportedMods() {
        if (modImporting) return;
        ModManager.RemoveResult r;
        try {
            r = ModManager.removeImported(
                    modsOverlayDir(), modsRegistryFile());
        } catch (IOException e) {
            // Registry exists but could not be read: nothing was
            // deleted and the registry is preserved; say so.
            String msg = getString(R.string.status_mods_registry_unreadable);
            status.setText(msg);
            Toast.makeText(this, msg, Toast.LENGTH_LONG).show();
            refreshModsList();
            return;
        }
        String msg;
        if (r.failed > 0) {
            msg = getString(R.string.status_mods_remove_failed, r.failed);
        } else if (r.removed + r.missing == 0) {
            msg = getString(R.string.status_mods_none_to_remove);
        } else {
            msg = getString(R.string.status_mods_removed, r.removed);
        }
        status.setText(msg);
        Toast.makeText(this, msg, Toast.LENGTH_LONG).show();
        refreshModsList();
    }

    /** K tabs: 0 Controles, 1 Graficos, 2 Audio, 3 Sistema.
     *  Legacy page indices from before J/K/L (0 graphics,
     *  1 performance, 2 driver, 3 data, 4 tools, 5 cheats,
     *  6 quick) are mapped by selectLegacyPage below; this
     *  method only ever receives a tab index. */
    private void selectSettingsTab(int idx) {
        if (settingsPages == null) return;
        idx = Math.max(0, Math.min(settingsPages.length - 1, idx));
        selectedSettingsTab = idx;
        for (int i = 0; i < settingsPages.length; i++) {
            settingsPages[i].setVisibility(
                    i == idx ? View.VISIBLE : View.GONE);
        }
        int[] tabRes = new int[] { R.string.jkl_tab_controls,
                R.string.settings_tab_graphics,
                R.string.jkl_tab_audio, R.string.jkl_tab_system };
        for (int i = 0; settingsTabBtns != null
                && i < settingsTabBtns.length && i < tabRes.length; i++) {
            styleTabButton(settingsTabBtns[i], tabRes[i],
                    i == idx, false);
        }
        int[] titleRes = new int[] { R.string.settings_tab_driver,
                R.string.settings_tab_performance,
                R.string.jkl_tab_audio, R.string.jkl_tab_system };
        int[] subRes = new int[] { R.string.jkl_controls_sub,
                R.string.jkl_perf_sub, R.string.jkl_audio_sub,
                R.string.jkl_system_sub };
        if (settingsHeaderTitle != null)
            settingsHeaderTitle.setText(titleRes[idx]);
        if (settingsHeaderSub != null)
            settingsHeaderSub.setText(subRes[idx]);
    }

    /** Pre-J/K/L page index -> new home for that page. */
    private void selectLegacyPage(int page) {
        switch (page) {
            case 2: showSettingsTab(0); break;
            case 3: case 4: case 6: showSettingsTab(3); break;
            case 5: showScreen(SCREEN_MODS); break;
            default: showSettingsTab(1); break;
        }
    }

    /* Shared back path: predictive-back callback (gesture) and
     * onBackPressed (button / pre-33) both land here. Back closes
     * the settings sheet first; only with it closed does back
     * leave the Launcher. */
    private void handleBack() {
        if (currentScreen != SCREEN_HOME) {
            showScreen(SCREEN_HOME);
            return;
        }
        finish();
    }

    @Override public void onBackPressed() {
        handleBack();
    }

    private static final String STATE_PANEL_OPEN = "state_panel_open";
    private static final String STATE_SETTINGS_TAB = "state_settings_tab";
    private static final String STATE_SCREEN = "state_screen";

    @Override protected void onNewIntent(Intent intent) {
        Intent normalized = normalizeIntent(intent);
        super.onNewIntent(normalized);
        setIntent(normalized);
    }

    @Override protected void onRestoreInstanceState(Bundle savedInstanceState) {
        /* Framework contract is non-null here; guard anyway. The
         * actual panel/tab restore happens in onCreate from the
         * same Bundle (null-guarded there). */
        if (savedInstanceState == null) return;
        super.onRestoreInstanceState(savedInstanceState);
    }

    @Override protected void onSaveInstanceState(Bundle outState) {
        /* The framework never passes null here; guard anyway so
         * this callback can never be an NPE source. */
        if (outState == null) return;
        super.onSaveInstanceState(outState);
        outState.putBoolean(STATE_PANEL_OPEN, isPanelOpen());
        outState.putInt(STATE_SETTINGS_TAB, selectedSettingsTab);
        outState.putInt(STATE_SCREEN, currentScreen);
    }

    @Override protected void onDestroy() {
        if (appUpdater != null) {
            // Cancel any download and drop UI callbacks; a
            // committed install session keeps its receiver on the
            // application context until its terminal status.
            appUpdater.cancel();
            appUpdater.detach();
            appUpdater = null;
        }
        if (videoBackground != null) {
            videoBackground.release();
            videoBackground = null;
        }
        if (ambientAudio != null) {
            ambientAudio.release();
            ambientAudio = null;
        }
        if (Build.VERSION.SDK_INT >= 33 && backCallback != null) {
            try { getOnBackInvokedDispatcher().unregisterOnBackInvokedCallback(backCallback); }
            catch (Throwable ignored) { }
            backCallback = null;
        }
        super.onDestroy();
    }

    private boolean isPanelOpen() {
        return currentScreen != SCREEN_HOME;
    }

    /** Photo backdrop animates only when it is actually the
     *  visible backdrop: hero screen resumed, panel closed, game
     *  not launching, and the video not covering it (video
     *  failure/uncover re-enables the photo automatically). */
    private void updateHeroAnimation() {
        if (heroBackground == null) return;
        heroBackground.setAnimationPaused(isPanelOpen()
                || !launcherResumed || launchingGame
                || (videoBackground != null && videoBackground.isCovering()));
    }

    /** Legacy entry point kept for existing callers: the
     *  settings sheet is now the K screen in the shell. */
    private void setAdvancedPanelVisible(boolean visible) {
        if (visible) showScreen(SCREEN_SETTINGS);
        else showScreen(SCREEN_HOME);
        if (videoBackground != null) {
            videoBackground.setWanted(!visible && launcherResumed
                    && !launchingGame);
        }
        updateHeroAnimation();
        if (launcherResumed && !launchingGame) {
            startAmbientAudio();
        }
    }

    private void startAmbientAudio() {
        if (ambientAudio == null) ambientAudio = new LauncherAmbientAudio(this);
        ambientAudio.setUserVolumeScale(musicVolumePct(
                getSharedPreferences(PREFS, MODE_PRIVATE)) / 100f);
        ambientAudio.start();
    }

    /** Hero active-config line from the real stored prefs. The
     *  DXVK values mirror the native rules in android_main.c:
     *  DXVK 2.6.9 + Mali forces gplAsyncCache/minSwapchainLatency
     *  False; off Mali they follow async/frame-queue; unknown SoC
     *  or other backends show n/a, never an invented value. ADPF is the
     *  runtime APerformanceHint session (API 31+, on unless
     *  RE2_ADPF=0, which the launcher never sets). MP4 video goes
     *  through AMediaCodec (re2_compat.c). Display only. */
    private void updateHeroConfigSummary(SharedPreferences p) {
        if (heroConfigSummary == null) return;
        String profile = displayHeroProfile(p);
        int name = MaliPreset.PROFILE_LOW.equals(profile)
                ? R.string.hero_profile_low
                : MaliPreset.PROFILE_HIGH.equals(profile)
                        ? R.string.hero_profile_high
                        : MaliPreset.PROFILE_CUSTOM.equals(profile)
                                ? R.string.hero_profile_custom
                                : R.string.hero_profile_mid;
        String vram = p.getString(PREF_VRAM_MB, MaliPreset.VRAM_MB);
        String vramLabel = "auto".equals(vram)
                ? getString(R.string.config_vram_auto)
                : vram + " MiB";
        boolean dxvk269 = "2.6.9".equals(p.getString(PREF_DXVK_VER, "3.2.1"));
        // Native rule (android_main.c): the forced False pair is
        // Mali+2.6.9 only. Off Mali the conf emits gplAsyncCache=
        // (async && gpl) and minSwapchainLatency=(frameQueue==1).
        // GPU vendor is not directly readable in the launcher, so
        // derive it from the SoC (MediaTek = Mali on this device
        // class, Qualcomm = Adreno); unknown SoC shows n/a instead
        // of inventing a value.
        String soc = "";
        if (Build.VERSION.SDK_INT >= 31) {
            soc = (Build.SOC_MANUFACTURER + " " + Build.SOC_MODEL)
                    .toLowerCase(Locale.ROOT);
        }
        String hw = (Build.HARDWARE == null ? "" : Build.HARDWARE)
                .toLowerCase(Locale.ROOT);
        boolean maliSoc = soc.contains("mediatek") || hw.startsWith("mt");
        boolean adrenoSoc = soc.contains("qualcomm")
                || hw.contains("qcom");
        String gpl = "n/a";
        String msl = "n/a";
        if (dxvk269 && maliSoc) {
            gpl = "False";
            msl = "False";
        } else if (dxvk269 && adrenoSoc) {
            boolean gplAsync = "gpl_async".equals(
                    p.getString(PREF_DXVK_ASYNC, "gpl_async"));
            gpl = gplAsync ? "True" : "False";
            msl = p.getInt(PREF_FRAME_QUEUE, 1) == 1 ? "True" : "False";
        }
        String adpf = getString(Build.VERSION.SDK_INT >= 31
                ? R.string.config_value_on : R.string.config_value_off);
        heroConfigSummary.setText(getString(R.string.config_summary_line,
                getString(name), vramLabel, gpl, msl, adpf));
    }

    @Override protected void onPause() {
        launcherResumed = false;
        // Foreground gate: no update commit/prompt/dialog while
        // paused (game, background, settings, system prompt).
        // A verified install defers until the foreground
        // onResume releases it; a download keeps running and
        // defers at the gate if it finishes meanwhile.
        if (appUpdater != null) appUpdater.holdInstall();
        ui.removeCallbacks(autoBackupTick);
        ui.removeCallbacks(delayedReturnBackup);
        if (launchingGame) gameLaunchPaused = true;
        if (videoBackground != null) videoBackground.setWanted(false);
        updateHeroAnimation();
        if (ambientAudio != null) ambientAudio.stop();
        super.onPause();
    }

    @Override protected void onResume() {
        super.onResume();
        launcherResumed = true;
        if (cacheClearRunning) {
            // A cache clear survived a rotation: keep PLAY and the
            // clear buttons disabled on this new instance until the
            // worker finishes (finishCacheClear lands here).
            cacheClearUiOwner = new java.lang.ref.WeakReference<>(this);
            setBusy(true);
        }
        // Conversion callbacks target the live instance; if a
        // batch is running (incl. after recreation),
        // updateCutsceneButton()/refresh() below re-show it with
        // Play disabled and Cancel reachable.
        cutsceneUiOwner = new java.lang.ref.WeakReference<>(this);
        // Autostart launches the game from onCreate, yet this
        // activity still gets a brief onResume before pausing;
        // backdrop video/audio must not start for that blip.
        // Only the return from the game (a pause happened in
        // between) clears the launch state.
        boolean launchBlip = launchingGame && !gameLaunchPaused;
        boolean returnedFromGame = launchingGame && gameLaunchPaused;
        if (returnedFromGame) runShaderWarmupPass();
        if (returnedFromGame) {
            launchingGame = false;
            gameLaunchPaused = false;
        }
        // Refresh save-profile identity/stats: returning from the
        // game the live folder is newer than the snapshot the UI
        // holds, and saves may have been edited over USB while the
        // launcher was backgrounded. Async; the busy gate holds
        // PLAY/backup/import until it finishes (a journal would mean
        // a switch was interrupted, which recovery must finish
        // before PLAY anyway).
        if (!launchBlip) ensureSaveProfilesAsync();
        // Returning from the game, cutscenes may have been captured.
        updateCutsceneButton();
        boolean panelOpen = isPanelOpen();
        if (videoBackground != null) {
            videoBackground.setWanted(!panelOpen && !launchBlip);
        }
        updateHeroAnimation();
        if (!launchBlip) startAmbientAudio(); // continuous: hero + settings
        maybeAutoImportEmbeddedCache();
        // Automatic backup: right after returning from the game
        // (fresh save/cache), otherwise throttled+fingerprint-deduped
        // on launcher open; periodic re-check while it stays open.
        // Skipped on the autostart blip and while a cache import runs
        // (the import path backs up first, see backupBeforeCacheImport).
        if (!launchBlip) {
            // The return-from-game backup waits 5 s so the launcher
            // finishes its own onResume work first; it also refuses
            // to run while the :game process is still alive.
            ui.removeCallbacks(delayedReturnBackup);
            if (returnedFromGame) {
                autoBackupRetries = 0;
                returnBackupPolls = 0;
                ui.postDelayed(delayedReturnBackup,
                        AUTO_BACKUP_RETURN_DELAY_MS);
            } else {
                maybeAutoBackup("launcher", false);
            }
            ui.removeCallbacks(autoBackupTick);
            ui.postDelayed(autoBackupTick, AUTO_BACKUP_PERIOD_MS);
        }
        updateJitCacheButton();
        updateSettingButtons();
        // A mod import may have finished while this instance was
        // paused/destroyed (modImporting is static); re-render.
        refreshModsList();
        if (play != null && importer == null) refresh();
        showDriverFailureWarning();
        // Foreground again (not the autostart blip): surface
        // any update status/dialog that arrived while paused
        // (e.g. download cancelled by PLAY, shown clearly now
        // that the game returned), then release the install
        // gate so a deferred verified install commits here --
        // in the foreground, never under the game. Release
        // also reopens the gate for the permission-resume
        // install below.
        if (!launchBlip && !isFinishing() && !isDestroyed()) {
            if (pendingUpdateStatus != null) {
                if (!cacheImporting && importer == null
                        && status != null)
                    status.setText(pendingUpdateStatus);
                pendingUpdateStatus = null;
            }
            if (pendingUpdateDialog != UPDATE_DIALOG_NONE) {
                int dialog = pendingUpdateDialog;
                pendingUpdateDialog = UPDATE_DIALOG_NONE;
                if (dialog == UPDATE_DIALOG_PERMISSION)
                    showUpdatePermissionDialog();
                else
                    showUpdateSignatureDialog();
            }
            if (appUpdater != null) appUpdater.releaseInstall();
        }
        // Returning from the "install unknown apps" settings
        // screen: resume the pending install (the verified APK is
        // already cached, so this does not re-download), or say
        // plainly that the permission was not granted.
        if (pendingInstallAfterPermission && !launchBlip) {
            pendingInstallAfterPermission = false;
            if (pendingUpdate != null && appUpdater != null
                    && appUpdater.canInstallPackages()) {
                startUpdateDownloadAndInstall();
            } else if (status != null) {
                status.setText(R.string.status_update_permission_denied);
            }
        }
    }

    private void refresh() {
        File target = bestImportDir(this);
        String targetKind = getString(isSdCard(this, target) ? R.string.status_source_sdcard : R.string.status_source_internal);
        File obb = getObbDir();
        helpView.setText(getString(R.string.help_text,
                targetKind,
                GameImporter.freeBytes(target) / 1e9,
                target.getAbsolutePath(),
                obb != null ? obb.getAbsolutePath() : "Android/obb/ch.plum.re7recomp",
                saveDir(this).getAbsolutePath(),
                userDir(this).getAbsolutePath(),
                backupDir(this).getAbsolutePath()));
        // updateJklState() runs at the END of every refresh()
        // exit path below, never here: it reads play.isEnabled()
        // to gate CONTINUAR, so calling it before refresh()
        // settles Play would sync the J/L state from the stale
        // pre-refresh enablement.
        if (cutsceneConverting) {
            // Never re-enable Play or overwrite the converting
            // status on resume/recreation mid-conversion; also
            // keeps a found pack from unpacking over the encoder.
            // The finish callback refreshes again when done.
            showCutsceneConvertingUi();
            updateJklState();
            return;
        }
        if (cacheImporting) {
            play.setEnabled(false);
            updateJklState();
            return;
        }
        if (saveProfileBusy || !saveProfileReady) {
            play.setEnabled(false);
            status.setText(R.string.save_profile_loading);
            updateJklState();
            return;
        }
        if (saveProfileBlocking) {
            play.setEnabled(false);
            status.setText(getString(R.string.save_profile_failed,
                    saveProfileError != null ? saveProfileError : "?"));
            updateJklState();
            return;
        }

        File found = gameDir(this);
        boolean ok = GameImporter.installed(found);
        List<File> packSearch = new ArrayList<>(allObbDirs(this));
        packSearch.add(GameImporter.HUB_FALLBACK);
        File pack = ok ? null : GameImporter.findPack(packSearch);
        // updateBusy owns status/bar/cancelBtn; the pack is
        // picked up by a later refresh once the update ends.
        if (pack != null && importer == null && !updateBusy) {
            unpack(pack, pack::delete);
            // After unpack(): importer is now assigned, so the
            // busy gate in updateJklState sees the running import
            // (setBusy(true) inside unpack ran before that).
            updateJklState();
            return;
        }
        // Degraded (state null, no journal) still plays: the live
        // saves were never touched by the failed adoption/migration.
        play.setEnabled(ok && !saveProfileBusy && !manualBackupRunning
                && !cutsceneConverting);
        if (ok) {
            String src;
            if (isSdCard(this, found)) src = getString(R.string.status_source_sdcard);
            else if (obb != null && found.getAbsolutePath().startsWith(obb.getAbsolutePath())) src = getString(R.string.status_source_hub);
            else src = getString(R.string.status_source_internal);
            status.setText(getString(R.string.status_data_found, src, found.getAbsolutePath()));
        } else {
            status.setText(R.string.status_no_data);
        }
        updateJklState();
    }

    // ------------------------------------------------ in-app updater

    private AppUpdater updater() {
        if (appUpdater == null) appUpdater = new AppUpdater(this);
        return appUpdater;
    }

    /** Inverse UI guard: while an update check/download/install
     *  owns status/bar/cancelBtn, the import, cache and picker
     *  entries sharing that row must not start over it. Returns
     *  true (with a clear status) when the caller must abort.
     *  Buttons are also disabled for the duration (see
     *  applyUpdateBusyUi/finishUpdateUi/setBusy); this guard
     *  covers auto paths, confirm dialogs and picker results
     *  that can outlive the tap that opened them. */
    private boolean blockIfUpdateBusy() {
        if (!updateBusy) return false;
        if (status != null)
            status.setText(R.string.status_update_busy_other);
        return true;
    }

    /** Disables/re-enables the import/cache/picker buttons to
     *  match updateBusy (and any cache/import already running,
     *  whose own completion re-enables via setBusy). PLAY is
     *  deliberately untouched. */
    private void applyUpdateBusyUi() {
        boolean enabled = !updateBusy && !cacheImporting
                && importer == null;
        if (importBtn != null) importBtn.setEnabled(enabled);
        if (packBtn != null) packBtn.setEnabled(enabled);
        if (importDrvBtn != null) importDrvBtn.setEnabled(enabled);
        if (importCacheBtn != null)
            importCacheBtn.setEnabled(enabled && !saveProfileBusy);
        if (downloadCacheBtn != null)
            downloadCacheBtn.setEnabled(enabled && !saveProfileBusy);
    }

    /** Update status that must survive refresh() on return:
     *  shown immediately when resumed in the foreground,
     *  otherwise stashed for the next foreground onResume
     *  (download cancelled by PLAY, install result behind the
     *  system prompt, update found while in game). */
    private void setUpdateStatus(CharSequence text) {
        if (launcherResumed && !launchingGame) {
            pendingUpdateStatus = null;
            if (status != null) status.setText(text);
        } else {
            pendingUpdateStatus = text;
        }
    }

    /** Dialogs only on a resumed, non-finishing Activity that
     *  is not launching the game; otherwise stash for the
     *  next foreground onResume. */
    private boolean canShowUpdateDialog() {
        return launcherResumed && !launchingGame
                && !isFinishing() && !isDestroyed();
    }

    private void showUpdatePermissionDialog() {
        if (!canShowUpdateDialog()) {
            pendingUpdateDialog = UPDATE_DIALOG_PERMISSION;
            return;
        }
        new AlertDialog.Builder(this)
                .setTitle(R.string.status_update_permission_title)
                .setMessage(R.string.status_update_permission_message)
                .setPositiveButton(R.string.status_update_permission_button,
                        (d, w) -> {
                            pendingInstallAfterPermission = true;
                            try {
                                startActivity(new Intent(
                                        Settings.ACTION_MANAGE_UNKNOWN_APP_SOURCES,
                                        Uri.parse("package:" + getPackageName())));
                            } catch (Exception e) {
                                pendingInstallAfterPermission = false;
                                if (status != null) status.setText(
                                        R.string.status_update_permission_denied);
                            }
                        })
                .setNegativeButton(android.R.string.cancel, null)
                .show();
    }

    private void showUpdateSignatureDialog() {
        if (!canShowUpdateDialog()) {
            pendingUpdateDialog = UPDATE_DIALOG_SIGNATURE;
            return;
        }
        new AlertDialog.Builder(this)
                .setTitle(R.string.btn_check_update)
                .setMessage(R.string.err_update_signature_mismatch)
                .setPositiveButton(android.R.string.ok, null)
                .show();
    }

    /** Silent auto-check on open, throttled to once per 6h.
     *  Never downloads, never blocks PLAY, errors stay silent. */
    private void maybeAutoCheckForUpdate() {
        if (updateBusy || launchingGame || pendingAutostart
                || cacheImporting || importer != null) return;
        SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
        long last = p.getLong(PREF_UPDATE_LAST_CHECK_MS, 0L);
        if (System.currentTimeMillis() - last < 6L * 60L * 60L * 1000L) return;
        checkForUpdate(false);
    }

    private void onUpdateButtonTap() {
        if (updateBusy) return;
        // The status/bar/cancel row is shared with cache import;
        // do not run two heavy downloads over the same UI.
        if (cacheImporting || importer != null) {
            if (status != null)
                status.setText(R.string.status_update_busy_other);
            return;
        }
        if (pendingUpdate != null) {
            // Known update: this tap is the explicit go-ahead to
            // download and install over the top (data kept).
            startUpdateDownloadAndInstall();
        } else {
            checkForUpdate(true);
        }
    }

    private void checkForUpdate(boolean manual) {
        if (updateBusy) return;
        updateBusy = true;
        if (updateBtn != null) updateBtn.setEnabled(false);
        applyUpdateBusyUi();
        getSharedPreferences(PREFS, MODE_PRIVATE).edit()
                .putLong(PREF_UPDATE_LAST_CHECK_MS, System.currentTimeMillis())
                .apply();
        if (manual && status != null) status.setText(R.string.status_update_checking);
        updater().checkForUpdate(new AppUpdater.CheckCallback() {
            @Override public void onResult(AppUpdater.CheckResult result) {
                finishUpdateUi();
                if (result.updateAvailable) {
                    pendingUpdate = result.latest;
                    if (updateBtn != null) updateBtn.setText(getString(
                            R.string.btn_update_available,
                            result.latest.versionName));
                    restyleSettingRows();
                    setUpdateStatus(getString(
                            R.string.status_update_available,
                            result.latest.versionName));
                } else {
                    pendingUpdate = null;
                    if (updateBtn != null)
                        updateBtn.setText(R.string.btn_check_update);
                    restyleSettingRows();
                    if (manual) setUpdateStatus(getString(
                            R.string.status_update_up_to_date,
                            BuildConfig.VERSION_NAME));
                }
            }

            @Override public void onError(AppUpdater.UpdateException error) {
                finishUpdateUi();
                Log.w("RE7Recomp", "[updater] check failed: "
                        + error.kind + " " + error.getMessage());
                if (manual) setUpdateStatus(updateErrorText(error));
            }
        });
    }

    private void startUpdateDownloadAndInstall() {
        if (updateBusy || pendingUpdate == null) return;
        // Permission-resume path reaches here directly, without
        // onUpdateButtonTap's guard: never overlap an import.
        if (cacheImporting || importer != null) {
            if (status != null)
                status.setText(R.string.status_update_busy_other);
            return;
        }
        updateBusy = true;
        updateDownloading = true;
        updateInstallPhase = true;
        if (updateBtn != null) updateBtn.setEnabled(false);
        applyUpdateBusyUi();
        if (bar != null) {
            bar.setIndeterminate(false);
            bar.setProgress(0);
            bar.setVisibility(View.VISIBLE);
        }
        if (cancelBtn != null) cancelBtn.setVisibility(View.VISIBLE);
        updater().downloadAndInstall(pendingUpdate,
                new AppUpdater.InstallCallback() {
            @Override public void onDownloadProgress(long done, long total) {
                int pct = total > 0 ? (int) (done * 100 / total) : 0;
                if (bar != null && total > 0)
                    bar.setProgress((int) (done * 1000 / total));
                if (status != null) status.setText(getString(
                        R.string.status_update_downloading,
                        pct, done / 1e6));
            }

            @Override public void onVerifying() {
                updateDownloading = false;
                if (cancelBtn != null && !cacheImporting && importer == null)
                    cancelBtn.setVisibility(View.GONE);
                if (bar != null) bar.setIndeterminate(true);
                setUpdateStatus(getString(
                        R.string.status_update_verifying));
            }

            @Override public void onInstallDeferred() {
                // Verified, but PLAY/background won: commit is
                // deferred until the foreground onResume
                // releases it. updateBusy stays true (import
                // entries stay blocked, update button disabled)
                // and the status is stashed for the return.
                updateDownloading = false;
                if (cancelBtn != null && !cacheImporting && importer == null)
                    cancelBtn.setVisibility(View.GONE);
                if (bar != null) {
                    bar.setIndeterminate(false);
                    if (!cacheImporting && importer == null)
                        bar.setVisibility(View.GONE);
                }
                setUpdateStatus(getString(
                        R.string.status_update_deferred));
            }

            @Override public void onInstalling() {
                if (bar != null) {
                    bar.setIndeterminate(true);
                    bar.setVisibility(View.VISIBLE);
                }
                setUpdateStatus(getString(
                        R.string.status_update_installing));
            }

            @Override public void onPermissionNeeded() {
                finishUpdateUi();
                // Dialog only on a resumed Activity; if PLAY or
                // backgrounding raced the callback, it is
                // stashed and shown on the foreground return.
                showUpdatePermissionDialog();
            }

            @Override public void onPendingUserAction() {
                if (bar != null) {
                    bar.setIndeterminate(false);
                    bar.setVisibility(View.GONE);
                }
                setUpdateStatus(getString(
                        R.string.status_update_install_confirm));
            }

            @Override public void onSuccess() {
                pendingUpdate = null;
                if (updateBtn != null)
                    updateBtn.setText(R.string.btn_check_update);
                restyleSettingRows();
                finishUpdateUi();
                setUpdateStatus(getString(
                        R.string.status_update_installed));
            }

            @Override public void onError(AppUpdater.UpdateException error) {
                Log.w("RE7Recomp", "[updater] install failed: "
                        + error.kind + " " + error.getMessage());
                // A wrong/signature-mismatched/not-newer APK will
                // never become installable by retrying the same
                // download; reset to a fresh check.
                if (error.kind == AppUpdater.ErrorKind.SIGNATURE_MISMATCH
                        || error.kind == AppUpdater.ErrorKind.PACKAGE_MISMATCH
                        || error.kind == AppUpdater.ErrorKind.VERSION_NOT_NEWER
                        || error.kind == AppUpdater.ErrorKind.INVALID_APK) {
                    pendingUpdate = null;
                    if (updateBtn != null)
                        updateBtn.setText(R.string.btn_check_update);
                    restyleSettingRows();
                }
                finishUpdateUi();
                // Stashed when paused (e.g. PLAY cancelled the
                // download): shown clearly on the return.
                setUpdateStatus(error.kind == AppUpdater.ErrorKind.CANCELLED
                        ? getString(R.string.status_update_cancelled)
                        : updateErrorText(error));
                // The status pill is single-line/ellipsized; the
                // signature-mismatch explanation (one-time key
                // change, backup + manual reinstall) must be
                // readable in full, so it also gets a dialog --
                // only on a resumed Activity, else on return.
                if (error.kind == AppUpdater.ErrorKind.SIGNATURE_MISMATCH) {
                    showUpdateSignatureDialog();
                }
            }
        });
    }

    /** Ends update UI: re-enables the update button and the
     *  import/cache/picker entries blocked by the inverse
     *  guard, without touching PLAY state. */
    private void finishUpdateUi() {
        updateBusy = false;
        updateDownloading = false;
        updateInstallPhase = false;
        if (updateBtn != null) updateBtn.setEnabled(true);
        applyUpdateBusyUi();
        if (bar != null) {
            bar.setIndeterminate(false);
            if (!cacheImporting && importer == null)
                bar.setVisibility(View.GONE);
        }
        if (cancelBtn != null && !cacheImporting && importer == null)
            cancelBtn.setVisibility(View.GONE);
    }

    private String updateErrorText(AppUpdater.UpdateException e) {
        switch (e.kind) {
            case NETWORK: return getString(R.string.err_update_network);
            case RATE_LIMIT: return getString(R.string.err_update_rate_limit);
            case NOT_FOUND: return getString(R.string.err_update_not_found);
            case HTTP: return getString(R.string.err_update_http, e.httpCode);
            case NO_APK: return getString(R.string.err_update_no_apk);
            case NO_APK_FOR_VARIANT:
                return getString(R.string.err_update_no_apk_variant);
            case NO_VERSION: return getString(R.string.err_update_no_version);
            case BAD_RESPONSE: return getString(R.string.err_update_bad_response);
            case DOWNLOAD: return getString(R.string.err_update_download);
            case DIGEST_MISMATCH:
            case SIZE_MISMATCH: return getString(R.string.err_update_digest);
            case INVALID_APK: return getString(R.string.err_update_invalid_apk);
            case PACKAGE_MISMATCH:
                return getString(R.string.err_update_package_mismatch);
            case SIGNATURE_MISMATCH:
                return getString(R.string.err_update_signature_mismatch);
            case VERSION_NOT_NEWER:
                return getString(R.string.err_update_not_newer);
            case PERMISSION:
                return getString(R.string.status_update_permission_denied);
            case INSTALL:
                return getString(R.string.err_update_install_failed,
                        String.valueOf(e.getMessage()));
            case CANCELLED: return getString(R.string.status_update_cancelled);
            default:
                return getString(R.string.err_update_generic,
                        String.valueOf(e.getMessage()));
        }
    }

    private void setBusy(boolean busy) {
        // An unrelated completion calling setBusy(false) (e.g. the
        // save-profile ensure that runs on the return onResume) must
        // not lift the busy gate while a cache-clear thread is still
        // deleting: PLAY would start under a half-deleted cache.
        if (!busy && cacheClearRunning) return;
        uiBusy = busy;
        play.setEnabled(!busy && !cacheImporting && !saveProfileBusy
                && saveProfileReady && !saveProfileBlocking
                && !manualBackupRunning && !cutsceneConverting
                && GameImporter.installed(gameDir(this)));
        // Inverse guard: an update in flight keeps the
        // import/cache/picker entries disabled even when an
        // unrelated completion calls setBusy(false) (e.g.
        // save-profile ensure on the return onResume).
        importBtn.setEnabled(!busy && !updateBusy);
        packBtn.setEnabled(!busy && !updateBusy);
        if (heroFilesBtn != null) heroFilesBtn.setEnabled(!busy && !updateBusy);
        if (importDrvBtn != null)
            importDrvBtn.setEnabled(!busy && !updateBusy);
        if (importCacheBtn != null)
            importCacheBtn.setEnabled(!busy && !updateBusy
                    && !saveProfileBusy);
        if (backupSavesBtn != null)
            backupSavesBtn.setEnabled(!busy && !saveProfileBusy
                    && !manualBackupRunning);
        if (diagZipBtn != null) diagZipBtn.setEnabled(!busy && !diagZipRunning);
        if (launchNowBtn != null) launchNowBtn.setEnabled(!busy);
        if (launchWaitBtn != null) launchWaitBtn.setEnabled(!busy);
        if (downloadCacheBtn != null)
            downloadCacheBtn.setEnabled(!busy && !updateBusy
                    && !saveProfileBusy);
        if (convertCutscenesBtn != null)
            convertCutscenesBtn.setEnabled(!busy && !cutsceneConverting
                    && !updateBusy);
        // Cancel stays visible/reachable while converting, even
        // when setBusy runs on a recreated Activity; it only
        // disables once a cancel is already requested.
        if (cutsceneConverting) setCutsceneCancelVisible(true);
        if (busy) {
            if (clearJitBtn != null) clearJitBtn.setEnabled(false);
            if (clearDxvkBtn != null) clearDxvkBtn.setEnabled(false);
            if (clearMesaBtn != null) clearMesaBtn.setEnabled(false);
        } else {
            renderCacheSizes();
            refreshCacheSizes(null);
        }
        // Shared row: setBusy(false) from an unrelated
        // completion must not hide the update's bar/cancel.
        cancelBtn.setVisibility(busy || updateDownloading
                ? View.VISIBLE : View.GONE);
        bar.setVisibility(busy || updateInstallPhase
                ? View.VISIBLE : View.GONE);
        updateSaveProfileUi();
        updateJklState();
    }

    private void unpack(File pack, Runnable afterwards) {
        if (blockIfUpdateBusy()) return;
        setBusy(true);
        File dest = bestImportDir(this);
        importer = new GameImporter(this, dest, (file, done, total, bps) -> ui.post(() -> {
            bar.setProgress(total > 0 ? (int) (done * 1000 / total) : 0);
            String rate = bps > 0 ? String.format(Locale.ROOT, " (%.0f MB/s)", bps / 1e6) : "";
            status.setText(getString(R.string.progress_extracting, file, done / 1e9, total / 1e9, rate));
        }));
        final GameImporter imp = importer;
        final android.os.ParcelFileDescriptor pfd = packFd;
        new Thread(() -> {
            GameImporter.Result r;
            if (pfd != null) {
                try (java.io.FileInputStream fis = new java.io.FileInputStream(pfd.getFileDescriptor())) {
                    r = imp.extractPack(fis.getChannel(), afterwards);
                } catch (Exception e) {
                    r = new GameImporter.Result(false, getString(R.string.imp_extract_failed, String.valueOf(e.getMessage())));
                }
            } else {
                r = imp.extractPack(pack, afterwards);
            }
            final GameImporter.Result res = r;
            ui.post(() -> {
                importer = null;
                if (packFd != null) { try { packFd.close(); } catch (Exception ignored) { } packFd = null; }
                setBusy(false);
                refresh();
                ensureSaveProfilesAsync();
                boolean ok = GameImporter.installed(gameDir(this));
                play.setEnabled(ok && saveProfileReady
                        && !saveProfileBusy && !saveProfileBlocking
                        && !manualBackupRunning && !cutsceneConverting);
                if (cutsceneConverting) showCutsceneConvertingUi();
                else status.setText(ok ? getString(R.string.status_ready_to_play, res.message) : res.message);
            });
        }, "unpack").start();
    }

    /** UI half of a cache clear (1 JIT, 2 DXVK, 3 Mesa), on the UI
     *  thread of whichever instance is alive now (a rotation during
     *  the delete recreates the Activity). Clears the process-wide
     *  flag first so the setBusy(false) below is not held back. */
    private void finishCacheClear(int which) {
        cacheClearRunning = false;
        Launcher owner = cacheClearUiOwner != null
                ? cacheClearUiOwner.get() : null;
        Launcher t = (owner != null && !owner.isDestroyed()) ? owner : this;
        if (t.isFinishing() || t.isDestroyed()) return;
        t.invalidateCacheSizes();
        t.updateJitCacheButton();
        if (which == 1) {
            // Clearing is the explicit "start over": forget any
            // remembered auto-import failure and extract the
            // embedded cache now instead of on some future launch.
            t.getSharedPreferences(PREFS, MODE_PRIVATE).edit()
                    .remove(PREF_CACHE_ZIP_ATTEMPT)
                    .remove(PREF_CACHE_IMPORT_OK).apply();
            if (!t.maybeAutoImportEmbeddedCache()) {
                // No embedded re-import started: release the busy
                // gate here. When an import starts, it owns the gate
                // and releases it on finish.
                t.setBusy(false);
                t.status.setText(R.string.status_jit_cache_cleared);
            }
        } else {
            t.setBusy(false);
            t.status.setText(which == 2
                    ? R.string.status_dxvk_cache_cleared
                    : R.string.status_mesa_cache_cleared);
        }
    }
    /** 2-tap confirm for cache-clear buttons: first tap arms for 3 s and explains the cost. */
    private boolean confirmClear(int which, String label) {
        long now = System.currentTimeMillis();
        if (clearArmWhich == which && now < clearArmUntilMs) {
            clearArmWhich = 0; clearArmUntilMs = 0;
            return true;
        }
        clearArmWhich = which; clearArmUntilMs = now + 3000;
        status.setText(getString(R.string.status_clear_confirm, label));
        return false;
    }

    private void startGame() {
        if (cutsceneConverting) {
            // Defence in depth behind the disabled Play button:
            // autostart/launch-mode paths must not launch the
            // game over a running encoder either.
            showCutsceneConvertingUi();
            return;
        }
        if (cacheImporting || cacheClearRunning) {
            status.setText(R.string.status_cache_import_wait);
            return;
        }
        if (saveProfileBusy || !saveProfileReady) {
            status.setText(R.string.save_profile_loading);
            return;
        }
        if (manualBackupRunning) {
            status.setText(R.string.save_profile_busy);
            return;
        }
        // Only a failed journal recovery blocks PLAY. Degraded
        // (adoption/migration failed without a journal, state null)
        // plays on the untouched live saves, profiles disabled.
        if (saveProfileBlocking) {
            status.setText(getString(R.string.save_profile_failed,
                    saveProfileError != null ? saveProfileError : "?"));
            return;
        }
        // Update vs PLAY: never install (or prompt) with the
        // :game process running. A download in flight is
        // cancelled (PLAY wins; the cancelled status is
        // stashed and shown clearly on the return onResume,
        // and a fully downloaded cached APK is reused on the
        // next tap). A downloaded/verified update awaiting
        // install is deferred: the gate holds the commit
        // until the foreground return onResume releases it.
        // Only a session already committed (system prompt up
        // or imminent) makes PLAY wait -- starting the game
        // then would put the prompt/install over it.
        if (appUpdater != null) {
            // Hold/cancel FIRST (serialized with the commit on
            // the updater's gate lock), then check committed:
            // the reverse order would let a commit slip
            // between the check and the hold.
            if (updateDownloading) appUpdater.cancelForGameStart();
            else appUpdater.holdInstall();
            if (appUpdater.isInstallCommitted()) {
                // Prompt up/imminent and the launcher stays in
                // the foreground (no onPause/onResume pair is
                // coming): reopen the gate, PLAY waits here.
                appUpdater.releaseInstall();
                status.setText(R.string.status_update_install_confirm);
                return;
            }
        }
        // The gate is held from here on: any exception
        // before the game is actually launched must reopen
        // it (catch below), or a deferred install would be
        // held forever with the launcher in the foreground.
        try {
            // PLAY wins over a background auto backup: cancel it
            // cooperatively (per entry/block, before rename) so the
            // game gets no backup I/O competition. It publishes and
            // prunes nothing and records no prefs. A pre-import backup
            // has no token and is unaffected (PLAY is also blocked
            // above while an import runs).
            AutoBackup.Cancellation backupCancel = autoBackupCancellation;
            if (backupCancel != null) backupCancel.cancel();
            ui.removeCallbacks(delayedReturnBackup);
            ui.removeCallbacks(autoBackupRetry);
            autoBackupRetryScheduled = false;
            autoBackupRetries = 0;
            SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
            Intent i = new Intent(this, Re7Activity.class);
            i.putExtra("game_dir", gameDir(this).getAbsolutePath());
            i.putExtra("user_dir", userDir(this).getAbsolutePath());
            i.putExtra("save_dir", saveDir(this).getAbsolutePath());
            i.putExtra("res_mode", p.getString(PREF_RES, defaultRes()));
            i.putExtra("gfx_preset", p.getString(PREF_PRESET, defaultPreset()));
            i.putExtra("fps_cap", FpsCap.normalize(p.getInt(PREF_FPS, defaultFps())));
            i.putExtra("touch_mode", p.getString(PREF_TOUCH, "auto"));
            i.putExtra("fps_hud", p.getBoolean(PREF_FPS_HUD, false));
            i.putExtra("adreno_turbo", p.getBoolean(PREF_ADRENO_TURBO, false));
            i.putExtra("perf_log", p.getBoolean(PREF_PERF_LOG, false));
            i.putExtra("jit_compat", p.getBoolean(PREF_JIT_COMPAT, false));
            i.putExtra("jit_precompile", p.getBoolean(PREF_JIT_PRECOMPILE, true));
            i.putExtra("jit_precompile_all", p.getBoolean(PREF_JIT_PRECOMPILE_ALL, false));
            i.putExtra("jit_precompile_wait", p.getBoolean(PREF_JIT_PRECOMPILE_WAIT, false));
            i.putExtra("res_idx_fix", p.getBoolean(PREF_RES_IDX_FIX, true));
            i.putExtra("cpu_cores", p.getString(PREF_CPU_CORES, "auto"));
            i.putExtra("shader_threads", p.getString(PREF_SHADER_THREADS, "3"));
            i.putExtra("shader_warmup", p.getBoolean(PREF_SHADER_WARMUP, true));
            i.putExtra("aspect_mode", p.getString(PREF_ASPECT, "full"));
            i.putExtra("interlaced_mode", p.getString(PREF_INTERLACED, "auto"));
            i.putExtra("gpu_prof", p.getBoolean(PREF_GPU_PROF, false));
            i.putExtra("frame_queue", p.getInt(PREF_FRAME_QUEUE, 1));
            i.putExtra("tbdr_safe", p.getBoolean(PREF_TBDR_SAFE, true));
            i.putExtra("thermal_adaptive", p.getBoolean(PREF_THERMAL_ADAPTIVE, false));
            i.putExtra("tso_fast", p.getBoolean(PREF_TSO_FAST, true));
            i.putExtra("worker_yield", p.getBoolean(PREF_WORKER_YIELD, false));
            i.putExtra("jit_l1_secpu", p.getBoolean(PREF_JIT_L1_SECPU, true));
            i.putExtra("jit_l1_once", p.getBoolean(PREF_JIT_L1_ONCE, true));
            i.putExtra("jit_l1_early", p.getBoolean(PREF_JIT_L1_EARLY, false));
            i.putExtra("jit_l1_probe", p.getBoolean(PREF_JIT_L1_PROBE, false));
            i.putExtra("jit_gpr32", p.getBoolean(PREF_JIT_GPR32, false));
            i.putExtra("jit_pause", p.getBoolean(PREF_JIT_PAUSE, true));
            i.putExtra("jit_flags", p.getBoolean(PREF_JIT_FLAGS, true));
            i.putExtra("jit_tso_rmw", p.getBoolean(PREF_JIT_TSO_RMW, true));
            i.putExtra("yield_futex", p.getBoolean(PREF_YIELD_FUTEX, true));
            i.putExtra("present_probe", p.getBoolean(PREF_PRESENT_PROBE, true));
            i.putExtra("kraid_off", p.getBoolean(PREF_KRAID_OFF, false));
            i.putExtra("sl_batch", p.getBoolean(PREF_SL_BATCH, false));
            i.putExtra("xa_no_yield", p.getBoolean(PREF_XA_NO_YIELD, false));
            i.putExtra("xa_mixer_low", p.getBoolean(PREF_XA_MIXER_LOW, false));
            i.putExtra("cpuset_follow", p.getBoolean(PREF_CPUSET_FOLLOW, true));
            i.putExtra("cpuset_follow_little", p.getBoolean(PREF_CPUSET_FOLLOW_LITTLE, false));
            i.putExtra("cpuset_follow_dxvk", p.getBoolean(PREF_CPUSET_FOLLOW_DXVK, false));
            // Cheats & Mods: default OFF, next-start only. The
            // runtime logs [cheats] requested=... writes=off until
            // a verified memory profile exists.
            boolean cheatHealth = p.getBoolean(PREF_CHEAT_HEALTH, false);
            boolean cheatAmmo = p.getBoolean(PREF_CHEAT_AMMO, false);
            boolean cheatNoReload = p.getBoolean(PREF_CHEAT_NO_RELOAD, false);
            boolean cheatItems = p.getBoolean(PREF_CHEAT_ITEMS, false);
            boolean cheatHighDamage = p.getBoolean(PREF_CHEAT_HIGH_DAMAGE, false);
            boolean cheatScan = p.getBoolean(PREF_CHEAT_SCAN, false);
            i.putExtra("cheat_health", cheatHealth);
            i.putExtra("cheat_ammo", cheatAmmo);
            i.putExtra("cheat_no_reload", cheatNoReload);
            i.putExtra("cheat_items", cheatItems);
            i.putExtra("cheat_high_damage", cheatHighDamage);
            i.putExtra("cheat_scan", cheatScan);
            Log.i("RE7Recomp", "[settings] cheats health=" + (cheatHealth ? 1 : 0)
                    + " ammo=" + (cheatAmmo ? 1 : 0)
                    + " no_reload=" + (cheatNoReload ? 1 : 0)
                    + " items=" + (cheatItems ? 1 : 0)
                    + " high_damage=" + (cheatHighDamage ? 1 : 0)
                    + " scan=" + (cheatScan ? 1 : 0));
            String overrideDxvk = normalizeIntent(getIntent()).getStringExtra("dxvk_ver");
            i.putExtra("dxvk_ver", overrideDxvk != null ? overrideDxvk : p.getString(PREF_DXVK_VER, "3.2.1"));
            i.putExtra("dxvk_async", p.getString(PREF_DXVK_ASYNC, "gpl_async"));
            i.putExtra("vram_mb", p.getString(PREF_VRAM_MB, MaliPreset.VRAM_MB));
            i.putExtra("rumble_mode", p.getInt(PREF_RUMBLE, 3));
            i.putExtra("mouse_sens", p.getFloat(PREF_MOUSE_SENS, 1.0f));
            VulkanDriverManager.CustomDriver cd = VulkanDriverManager.findSelected(this, p);
            if (cd != null) {
                i.putExtra("vk_driver", "custom");
                i.putExtra("vk_dir", cd.dirPath);
                i.putExtra("vk_lib", cd.libName);
                i.putExtra("vk_name", cd.name);
            } else {
                i.putExtra("vk_driver", p.getString(VulkanDriverManager.PREF_DRIVER_MODE, "auto"));
            }
            // Backdrop video and ambient audio stop before the game
            // takes the screen; the return onResume restarts them.
            launchingGame = true;
            gameLaunchPaused = false;
            if (videoBackground != null) videoBackground.setWanted(false);
            updateHeroAnimation();
            if (ambientAudio != null) ambientAudio.stop();
            startActivity(i);
        } catch (RuntimeException e) {
            launchingGame = false;
            // Game never launched (exception after the
            // install gate was held above, startActivity
            // included) and no onPause/onResume pair is
            // coming: reopen the install gate here so a
            // deferred update is not held forever.
            if (appUpdater != null) appUpdater.releaseInstall();
            updateHeroAnimation();
            throw e;
        }
    }

    private void pickPack() {
        if (blockIfUpdateBusy()) return;
        Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT);
        i.addCategory(Intent.CATEGORY_OPENABLE);
        i.setType("*/*");
        i.putExtra(Intent.EXTRA_MIME_TYPES, new String[] { "application/zip", "application/x-zip-compressed", "application/octet-stream" });
        startActivityForResult(i, PICK_PACK);
    }

    private void pickDriver() {
        if (blockIfUpdateBusy()) return;
        Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT);
        i.addCategory(Intent.CATEGORY_OPENABLE);
        i.setType("*/*");
        startActivityForResult(i, PICK_DRIVER);
    }

    private void pickFolder() {
        if (blockIfUpdateBusy()) return;
        Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE);
        // Open the picker at the internal storage root instead of
        // whatever folder it remembered last (e.g. a private app
        // folder such as save_backups, where Android 11+ disables
        // "Use this folder" with "Can't use this folder / To
        // protect your privacy, choose another folder"). Same extras
        // StorageVolume.createOpenDocumentTreeIntent() uses. The
        // picker may still ignore it and reopen at its last location;
        // the user then browses with the menu (hamburger) to the
        // folder that holds re7.exe and re_chunk_000.pak.
        i.putExtra(DocumentsContract.EXTRA_INITIAL_URI,
                DocumentsContract.buildRootUri(
                        "com.android.externalstorage.documents", "primary"));
        // System API constant (no public SDK field): same literal
        // value StorageVolume.createOpenDocumentTreeIntent() puts.
        i.putExtra("android.content.extra.SHOW_ADVANCED", true);
        startActivityForResult(i, PICK_FOLDER);
    }

    @Override protected void onActivityResult(int req, int res, Intent data) {
        /* Defensive: a null result Intent, or one without extras, has
           been seen to NPE in framework result delivery on this Xiaomi
           build (ActivityThread deliverResultsIfNeeded,
           Bundle.getString on null; still logged on 0.5.17 return to
           the Launcher). The framework may log before this callback
           runs, so this cannot promise to silence that line; it does
           guarantee super and every read below see a non-null Intent
           with a non-null extras Bundle. Cancel paths are unchanged:
           a normalized empty Intent has getData() == null, exactly
           like the null data it replaces. */
        data = normalizeIntent(data);
        super.onActivityResult(req, res, data);
        /* Evidence line: if the HyperOS deliverResultsIfNeeded NPE
         * appears in logcat BEFORE this line, it fired inside the
         * framework's own delivery, before our callback -- not in
         * app code (which never calls Bundle.getString). */
        Log.i("RE7Recomp", "[npe-guard] Launcher.onActivityResult req=" + req
                + " res=" + res + " data=" + (data.getData() != null ? "uri" : "empty")
                + " extras=" + extrasState(data));
        if (req == EXPORT_LOG && res == RESULT_OK && data != null && data.getData() != null) {
            Uri uri = data.getData();
            new Thread(() -> {
                try {
                    byte[] payload = buildExportLog().getBytes(StandardCharsets.UTF_8);
                    try (java.io.OutputStream os = getContentResolver().openOutputStream(uri, "wt")) {
                        if (os == null) throw new java.io.IOException("openOutputStream returned null");
                        os.write(payload);
                        os.flush();
                    }
                    int kb = Math.max(1, (payload.length + 1023) / 1024);
                    ui.post(() -> {
                        if (isFinishing() || isDestroyed()) return;
                        String msg = getString(R.string.status_log_exported, kb);
                        status.setText(msg);
                        Toast.makeText(this, msg, Toast.LENGTH_LONG).show();
                    });
                } catch (Exception e) {
                    ui.post(() -> {
                        if (isFinishing() || isDestroyed()) return;
                        String msg = getString(R.string.status_log_export_failed,
                                String.valueOf(e.getMessage()));
                        status.setText(msg);
                        Toast.makeText(this, msg, Toast.LENGTH_LONG).show();
                        new AlertDialog.Builder(this)
                                .setTitle(R.string.log_export_title)
                                .setMessage(msg)
                                .setPositiveButton(android.R.string.ok, null)
                                .show();
                    });
                }
            }, "log-export").start();
            return;
        }
        if (req == EXPORT_LOG) {
            // Picker cancelled/failed: say so visibly instead of the
            // old silent return (status sits behind the panel).
            Toast.makeText(this, R.string.log_export_cancelled,
                    Toast.LENGTH_LONG).show();
            return;
        }
        if (req == EXPORT_SAVES) {
            if (res == RESULT_OK && data != null && data.getData() != null) {
                writeSavesBackup(data.getData());
            } else {
                manualBackupRunning = false;
                updateSaveProfileUi();
                if (play != null && importer == null) refresh();
                ensureSaveProfilesAsync();
            }
            return;
        }
        if (req == PICK_MOD) {
            if (res == RESULT_OK && data != null && data.getData() != null) {
                importMod(data.getData());
            }
            return;
        }
        if (req == PICK_CACHE && res == RESULT_OK && data != null && data.getData() != null) {
            confirmAndImportCache(data.getData());
            return;
        }
        if (req == PICK_DRIVER && res == RESULT_OK && data != null && data.getData() != null) {
            if (blockIfUpdateBusy()) return;
            Uri uri = data.getData();
            new Thread(() -> {
                try {
                    VulkanDriverManager.CustomDriver drv = VulkanDriverManager.importUri(this, uri);
                    getSharedPreferences(PREFS, MODE_PRIVATE).edit()
                            .putString(VulkanDriverManager.PREF_DRIVER_MODE, "custom:" + drv.id).apply();
                    ui.post(() -> {
                        updateSettingButtons();
                        status.setText(getString(R.string.drv_imported, drv.name));
                    });
                } catch (Exception e) {
                    ui.post(() -> status.setText(getString(R.string.drv_import_failed, String.valueOf(e.getMessage()))));
                }
            }, "drv-import").start();
            return;
        }
        if (req == PICK_PACK && res == RESULT_OK && data != null && data.getData() != null) {
            if (blockIfUpdateBusy()) return;
            Uri doc = data.getData();
            try {
                packFd = getContentResolver().openFileDescriptor(doc, "r");
                if (packFd == null) { status.setText(R.string.status_pack_unreadable); return; }
                unpack(null, () -> {
                    try { android.provider.DocumentsContract.deleteDocument(getContentResolver(), doc); } catch (Exception ignored) { }
                });
            } catch (Exception e) {
                status.setText(getString(R.string.status_pack_unreadable_err, String.valueOf(e.getMessage())));
            }
            return;
        }
        if (req != PICK_FOLDER || res != RESULT_OK || data == null || data.getData() == null) return;
        if (blockIfUpdateBusy()) return;
        Uri tree = data.getData();
        setBusy(true);
        File dest = bestImportDir(this);
        importer = new GameImporter(this, dest, (file, done, total, bps) -> ui.post(() -> {
            bar.setProgress(total > 0 ? (int) (done * 1000 / total) : 0);
            String rate = bps > 0 ? String.format(Locale.ROOT, " (%.0f MB/s)", bps / 1e6) : "";
            status.setText(getString(R.string.progress_copying, file, done / 1e9, total / 1e9, rate));
        }));
        new Thread(() -> {
            GameImporter.Result r = importer.importTree(tree);
            ui.post(() -> {
                importer = null;
                setBusy(false);
                refresh();
                if (!r.ok || !GameImporter.installed(gameDir(this))) status.setText(r.message);
                else status.setText(getString(R.string.status_ready_to_play, r.message));
            });
        }, "import").start();
    }
}
