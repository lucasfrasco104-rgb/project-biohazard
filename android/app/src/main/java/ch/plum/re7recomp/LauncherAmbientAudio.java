package ch.plum.re7recomp;

import android.content.Context;
import android.media.AudioAttributes;
import android.media.AudioFocusRequest;
import android.media.AudioManager;
import android.media.MediaPlayer;
import android.os.Handler;
import android.os.Looper;
import android.util.Base64;
import android.util.Base64InputStream;

import java.io.File;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.io.OutputStream;

/**
 * Light ambient sound for the launcher only, two looping layers
 * under one audio-focus request and one shared fade:
 *
 *  - Piano (lead): an ORIGINAL somber classical-style piece
 *    composed and synthesized for this launcher (slow D-minor
 *    progression, sparse melody, hall reverb, 32 s seamless
 *    loop) — deliberately not a copy of any existing game track.
 *    Stored as assets/launcher_piano.ogg.b64. If the owner later
 *    supplies his own music file, swap that one asset (and bump
 *    the track's cache name below); nothing else changes.
 *  - Wind/leaves (bed): the previous procedurally generated
 *    filtered-noise loop (24 s), now mixed far under the piano.
 *
 * Volumes are fixed player volumes under the system media
 * volume (never touches stream volume; a muted phone stays
 * silent): piano 0.22 + wind 0.08 keeps the combined loudness
 * at about the old wind-only level instead of stacking on top.
 * Audio focus is transient-may-duck so other audio is ducked,
 * not killed — and if focus is refused, no sound. Each layer
 * fails independently: a broken piano asset still leaves the
 * wind, and vice versa; if both fail, focus is handed back
 * instead of ducking other audio for silence.
 *
 * Launcher starts it on resume and keeps it playing across the
 * hero screen and the settings sheet; it stops on pause and
 * before the game launches; release() on destroy frees players
 * and focus.
 * No new permission needed. Every failure is silent: ambient
 * audio must never break the launcher.
 */
final class LauncherAmbientAudio {
    private static final int FADE_STEPS = 15;
    private static final long FADE_STEP_MS = 100L; // ~1.5 s fade-in

    /** One looping layer: base64 OGG asset decoded to cache. */
    private static final class Track {
        final String asset;
        final String cacheName;
        final float targetVolume;
        MediaPlayer player;

        Track(String asset, String cacheName, float targetVolume) {
            this.asset = asset;
            this.cacheName = cacheName;
            this.targetVolume = targetVolume;
        }
    }

    private final Context context;
    private final Handler handler = new Handler(Looper.getMainLooper());
    // To replace the music with the owner's own file later:
    // swap launcher_piano.ogg.b64 and bump launcher_piano_v1.
    private final Track piano = new Track(
            "launcher_piano.ogg.b64", "launcher_piano_v1.ogg", 0.22f);
    private final Track wind = new Track(
            "ambient_wind.ogg.b64", "ambient_wind_v1.ogg", 0.08f);
    private final Track[] tracks = {piano, wind};

    private AudioManager audioManager;
    private AudioFocusRequest focusRequest;
    private boolean wanted;
    /** Owner's music-volume scale (dock button, 0..1). Multiplies
     *  each layer's fixed target; 1 = previous loudness exactly,
     *  0 = silent layers (focus still held, same as before). */
    private float userVolumeScale = 1f;
    private boolean focusHeld;
    private float fadeFraction;
    private Runnable fadeStep;

    LauncherAmbientAudio(Context context) {
        this.context = context.getApplicationContext();
    }

    /** Start (or resume) both loops with a gentle fade-in. */
    void start() {
        wanted = true;
        try {
            if (!requestFocus()) return; // someone else owns audio
            boolean anyPlaying = false;
            boolean anyStarted = false;
            for (Track track : tracks) {
                if (track.player != null && track.player.isPlaying()) {
                    anyPlaying = true;
                }
            }
            if (!anyPlaying) fadeFraction = 0f;
            for (Track track : tracks) {
                if (startTrack(track)) anyStarted = true;
            }
            if (!anyStarted) {
                // Both layers failed: never keep focus (and keep
                // ducking other audio) for silence. Next start()
                // retries from scratch.
                abandonFocus();
                return;
            }
            applyVolumes();
            if (fadeFraction < 1f) fadeIn();
        } catch (Exception ignored) {
            releasePlayers();
            abandonFocus();
        }
    }

    private boolean startTrack(Track track) {
        try {
            if (track.player == null && !createPlayer(track)) return false;
            if (!track.player.isPlaying()) track.player.start();
            return true;
        } catch (Exception e) {
            releasePlayer(track);
            return false;
        }
    }

    /**
     * Create and prepare one layer's player. A corrupt/truncated
     * cached OGG would fail prepare() on every start forever, so
     * on failure the cache file is deleted and the asset
     * re-decoded for one retry.
     */
    private boolean createPlayer(Track track) {
        for (int attempt = 0; attempt < 2; attempt++) {
            File file = decodeAsset(track);
            if (file == null) return false;
            try {
                track.player = new MediaPlayer();
                track.player.setAudioAttributes(new AudioAttributes.Builder()
                        .setUsage(AudioAttributes.USAGE_MEDIA)
                        .setContentType(AudioAttributes.CONTENT_TYPE_MUSIC)
                        .build());
                track.player.setDataSource(file.getAbsolutePath());
                track.player.setLooping(true);
                track.player.prepare();
                return true;
            } catch (Exception e) {
                releasePlayer(track);
                //noinspection ResultOfMethodCallIgnored
                file.delete(); // force re-decode on the retry
            }
        }
        return false;
    }

    /** Apply the owner's volume scale live (no restart/fade). */
    void setUserVolumeScale(float scale) {
        userVolumeScale = Math.max(0f, Math.min(1f, scale));
        applyVolumes();
    }

    /** Pause playback and give audio focus back. */
    void stop() {
        wanted = false;
        cancelFade();
        pausePlayers();
        abandonFocus();
    }

    /** Full teardown for onDestroy. */
    void release() {
        stop();
        releasePlayers();
    }

    private void pausePlayers() {
        for (Track track : tracks) {
            try {
                if (track.player != null && track.player.isPlaying()) {
                    track.player.pause();
                }
            } catch (Exception ignored) { }
        }
    }

    private void applyVolumes() {
        for (Track track : tracks) {
            if (track.player == null) continue;
            float v = fadeFraction * track.targetVolume * userVolumeScale;
            try { track.player.setVolume(v, v); }
            catch (Exception ignored) { }
        }
    }

    private void fadeIn() {
        cancelFade();
        fadeStep = new Runnable() {
            @Override public void run() {
                if (!wanted) return;
                fadeFraction = Math.min(1f,
                        fadeFraction + 1f / FADE_STEPS);
                applyVolumes();
                if (fadeFraction < 1f) {
                    handler.postDelayed(this, FADE_STEP_MS);
                }
            }
        };
        handler.postDelayed(fadeStep, FADE_STEP_MS);
    }

    private void cancelFade() {
        if (fadeStep != null) handler.removeCallbacks(fadeStep);
        fadeStep = null;
    }

    private boolean requestFocus() {
        if (focusHeld) return true;
        audioManager = (AudioManager)
                context.getSystemService(Context.AUDIO_SERVICE);
        if (audioManager == null) return false;
        if (focusRequest == null) {
            focusRequest = new AudioFocusRequest.Builder(
                    AudioManager.AUDIOFOCUS_GAIN_TRANSIENT_MAY_DUCK)
                    .setAudioAttributes(new AudioAttributes.Builder()
                            .setUsage(AudioAttributes.USAGE_MEDIA)
                            .setContentType(
                                    AudioAttributes.CONTENT_TYPE_MUSIC)
                            .build())
                    .setOnAudioFocusChangeListener(change -> {
                        try {
                            if (change == AudioManager.AUDIOFOCUS_LOSS) {
                                stop();
                            } else if (change
                                    == AudioManager.AUDIOFOCUS_LOSS_TRANSIENT
                                    || change == AudioManager
                                            .AUDIOFOCUS_LOSS_TRANSIENT_CAN_DUCK) {
                                cancelFade();
                                pausePlayers();
                            } else if (change
                                    == AudioManager.AUDIOFOCUS_GAIN
                                    && wanted) {
                                // Focus is back: resume both layers
                                // at full target volume (no re-fade,
                                // matching the previous behavior).
                                fadeFraction = 1f;
                                for (Track track : tracks) {
                                    startTrack(track);
                                }
                                applyVolumes();
                            }
                        } catch (Exception ignored) { }
                    })
                    .build();
        }
        int result = audioManager.requestAudioFocus(focusRequest);
        focusHeld = result == AudioManager.AUDIOFOCUS_REQUEST_GRANTED;
        return focusHeld;
    }

    private void abandonFocus() {
        if (focusHeld && audioManager != null && focusRequest != null) {
            try { audioManager.abandonAudioFocusRequest(focusRequest); }
            catch (Exception ignored) { }
        }
        focusHeld = false;
    }

    private void releasePlayer(Track track) {
        if (track.player != null) {
            try { track.player.release(); } catch (Exception ignored) { }
            track.player = null;
        }
    }

    private void releasePlayers() {
        cancelFade();
        for (Track track : tracks) releasePlayer(track);
    }

    /**
     * Decode one layer's base64 OGG into the cache dir once
     * (versioned name, so a future loop replaces cleanly).
     * Written to a temp file and renamed, so a killed decode
     * never leaves a truncated file that later looks valid.
     */
    private File decodeAsset(Track track) {
        File out = new File(context.getCacheDir(), track.cacheName);
        if (out.isFile() && out.length() > 0) return out;
        File tmp = new File(context.getCacheDir(), track.cacheName + ".tmp");
        try (InputStream in = new Base64InputStream(
                context.getAssets().open(track.asset), Base64.DEFAULT);
             OutputStream os = new FileOutputStream(tmp)) {
            byte[] buf = new byte[16384];
            int n;
            while ((n = in.read(buf)) > 0) os.write(buf, 0, n);
        } catch (Exception e) {
            //noinspection ResultOfMethodCallIgnored
            tmp.delete();
            return null;
        }
        if (tmp.length() == 0 || !tmp.renameTo(out)) {
            //noinspection ResultOfMethodCallIgnored
            tmp.delete();
            return null;
        }
        return out;
    }
}
