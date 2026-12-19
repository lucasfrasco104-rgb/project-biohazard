package ch.plum.re7recomp;

import java.io.File;

/**
 * JNI bridge to libhp_cutscene.so (android/native/cutscene_jni.c):
 * FFmpeg (LGPL, minimal ASF/VC-1/WMA decode) + Android MediaCodec
 * H.264/AAC encode + MediaMuxer MP4, all on-device.
 *
 * The library is built only when the pinned FFmpeg was fetched and
 * cross-compiled (tools/fetch_deps.sh HP_CUTSCENE_FFMPEG=1 +
 * tools/build_ffmpeg_android.sh). When it is absent from the APK,
 * available() is false and the launcher says so plainly -- it
 * never pretends a conversion happened.
 */
final class CutsceneNative implements CutsceneConverter.Engine {
    private static final boolean LOADED;
    static {
        boolean ok;
        try {
            System.loadLibrary("hp_cutscene");
            ok = true;
        } catch (UnsatisfiedLinkError | SecurityException e) {
            ok = false;
        }
        LOADED = ok;
    }

    /** Progress sink called from the native conversion thread. */
    interface NativeProgress {
        void onProgress(int percent);
    }

    private native int nativeConvert(String wmvPath, String mp4PartPath,
                                     NativeProgress progress);
    private native void nativeCancel();
    private native void nativeResetCancel();

    private volatile boolean cancelRequested;

    @Override
    public boolean available() {
        return LOADED;
    }

    @Override
    public void cancel() {
        cancelRequested = true;
        if (LOADED) nativeCancel();
    }

    @Override
    public boolean cancelRequested() {
        return cancelRequested;
    }

    @Override
    public void resetCancel() {
        cancelRequested = false;
        if (LOADED) nativeResetCancel();
    }

    @Override
    public int convert(File wmv, File mp4Part,
                       final CutsceneConverter.Progress progress) {
        if (!LOADED) return -1001;
        if (cancelRequested) return CutsceneConverter.CODE_CANCELLED;
        final String name = wmv.getName();
        return nativeConvert(wmv.getAbsolutePath(), mp4Part.getAbsolutePath(),
                percent -> {
                    if (progress != null) progress.onProgress(name, percent);
                });
    }
}
