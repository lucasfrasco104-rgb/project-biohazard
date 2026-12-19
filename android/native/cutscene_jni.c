/*
 * cutscene_jni.c - libhp_cutscene.so: on-device WMV -> MP4 conversion
 * for captured cutscenes (user/videos_wmv/<hash16>.wmv ->
 * user/videos_mp4/<hash16>.mp4). The user's own files only; nothing
 * is downloaded or distributed.
 *
 * Decode: FFmpeg 7.1.1, LGPL v2.1+ build, minimal component set
 * (ASF demuxer, VC-1/WMV3 + WMA decoders, VC-1 parser, file
 * protocol, swscale/swresample; no GPL parts, no libx264). Source
 * is fetched pinned by tools/fetch_deps.sh (HP_CUTSCENE_FFMPEG=1)
 * and cross-compiled by tools/build_ffmpeg_android.sh; this file is
 * compiled only when third_party/ffmpeg-android exists (see
 * android/native/CMakeLists.txt). Without it the launcher reports
 * the engine as missing instead of pretending to convert.
 *
 * Encode: Android MediaCodec (H.264 video + AAC audio) and
 * MediaMuxer (MP4), the same stack the runtime MP4 override plays
 * back through AMediaExtractor/AMediaCodec.
 *
 * Return codes (surfaced in the launcher status line):
 *   0 ok, -1 open input, -2 no video stream, -3 video decoder,
 *   -4 encoder, -5 muxer, -6 decode/encode loop, -7 output io,
 *   -8 pre-muxer sample queue overflow, -9 audio present but
 *   undecodable (never silently dropped: the WMV is kept),
 *   -10 empty output (zero video frames, or zero audio samples
 *   when an audio track exists), -11 encoder wait timeout,
 *   -12 cancelled by the user, -13 a conversion is already
 *   running. Every failure path deletes nothing itself: the
 *   caller discards the .part and keeps the WMV.
 *
 * Cancellation is cooperative: nativeCancel() sets an atomic flag
 * checked in the decode loop and in every encoder wait; all
 * MediaCodec waits are finite (ENC_WAIT_TIMEOUT_MS without
 * progress), so a wedged encoder fails with -11 instead of
 * hanging the launcher with Play disabled. Single-flight: one
 * conversion at a time (the launcher guards this; -13 enforces
 * it), which is what makes the process-wide cancel flag safe.
 * The flag is cleared by nativeResetCancel() before a batch
 * starts, never at nativeConvert() entry, so a cancel tapped
 * before the worker thread enters native code is not lost.
 */
#define _GNU_SOURCE
#include <jni.h>
#include <android/log.h>
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>
#include <media/NdkMediaMuxer.h>

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/mathematics.h>
#include <libavutil/mem.h>
#include <libavutil/samplefmt.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>

#include <fcntl.h>
#include <stdatomic.h>
#include <stdint.h>
#include <time.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define TAG "hp-cutscene"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

/* COLOR_FormatYUV420SemiPlanar (NV12), the encoder input format
 * Android H.264 encoders accept from byte buffers. */
#define COLOR_FORMAT_NV12 21

typedef struct Sample {
    struct Sample *next;
    int track; /* 0 video, 1 audio */
    uint8_t *data;
    int32_t size;
    int64_t pts_us;
    uint32_t flags;
} Sample;

typedef struct {
    /* decode */
    AVFormatContext *fmt;
    AVCodecContext *vdec, *adec;
    int vstream, astream;
    struct SwsContext *sws;
    SwrContext *swr;
    /* encode */
    AMediaCodec *venc, *aenc;
    AMediaMuxer *muxer;
    int out_fd;
    int vtrack, atrack;     /* muxer track indexes, -1 until added */
    int muxer_started;
    Sample *q_head, *q_tail;
    int q_count;
    int64_t q_bytes;
    int64_t last_vpts, last_apts;
    int64_t audio_samples_queued; /* for drift-free audio pts */
    int64_t audio_samples_decoded; /* zero at EOF = empty audio */
    int64_t video_samples_written, audio_samples_written;
    int64_t base_pts_us;          /* first video pts; both tracks
                                     are rebased to it for A/V sync */
    int base_pts_set, audio_pts_set;
    int audio_rate, audio_channels;
    int width, height, fps;
    int stride, slice_h;
    int venc_eos, aenc_eos;
    /* progress */
    JNIEnv *env;
    jobject progress_obj;
    jmethodID progress_mid;
    int last_percent;
} Conv;

/* No encoder wait may block longer than this without progress. */
#define ENC_WAIT_TIMEOUT_MS 15000

static _Atomic int g_cancel_requested;
static _Atomic int g_converting;

static int64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* 0 to continue, -12 when the user cancelled. */
static int check_cancel(void)
{
    return atomic_load(&g_cancel_requested) ? -12 : 0;
}

/* 0 to continue, -12 cancelled, -11 wait deadline exceeded. */
static int check_wait(int64_t deadline_ms, const char *what)
{
    int r = check_cancel();
    if (r) return r;
    if (now_ms() >= deadline_ms) {
        LOGE("encoder wait timeout (%s, %d ms without progress)",
             what, ENC_WAIT_TIMEOUT_MS);
        return -11;
    }
    return 0;
}

static void report_progress(Conv *c, int percent)
{
    if (!c->env || !c->progress_obj || !c->progress_mid) return;
    if (percent < 0) percent = 0;
    if (percent > 100) percent = 100;
    if (percent == c->last_percent) return;
    c->last_percent = percent;
    (*c->env)->CallVoidMethod(c->env, c->progress_obj, c->progress_mid,
                              (jint)percent);
    if ((*c->env)->ExceptionCheck(c->env))
        (*c->env)->ExceptionClear(c->env);
}

static int queue_sample(Conv *c, int track, const uint8_t *data,
                        int32_t size, int64_t pts_us, uint32_t flags)
{
    if (c->q_count > 1024 || c->q_bytes > (64 << 20)) return -8;
    Sample *s = (Sample *)calloc(1, sizeof(Sample));
    if (!s) return -8;
    s->data = (uint8_t *)malloc(size > 0 ? (size_t)size : 1);
    if (!s->data) { free(s); return -8; }
    memcpy(s->data, data, (size_t)size);
    s->track = track;
    s->size = size;
    s->pts_us = pts_us;
    s->flags = flags;
    if (c->q_tail) c->q_tail->next = s; else c->q_head = s;
    c->q_tail = s;
    c->q_count++;
    c->q_bytes += size;
    return 0;
}

static int write_sample(Conv *c, int track, const uint8_t *data,
                        int32_t size, int64_t pts_us, uint32_t flags)
{
    /* Codec-config (csd) travels in the track format for MP4;
     * writing it as a sample corrupts some muxers. */
    if (flags & AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG) return 0;
    if (size <= 0) return 0;
    if (track == 0) c->video_samples_written++;
    else c->audio_samples_written++;
    /* MediaMuxer requires strictly increasing pts per track. */
    int64_t *last = (track == 0) ? &c->last_vpts : &c->last_apts;
    if (pts_us <= *last) pts_us = *last + 1;
    *last = pts_us;
    if (!c->muxer_started)
        return queue_sample(c, track, data, size, pts_us, flags);
    AMediaCodecBufferInfo info;
    memset(&info, 0, sizeof info);
    info.offset = 0;
    info.size = size;
    info.presentationTimeUs = pts_us;
    info.flags = flags;
    int idx = (track == 0) ? c->vtrack : c->atrack;
    if (idx < 0) return -5;
    media_status_t st = AMediaMuxer_writeSampleData(
        c->muxer, (size_t)idx, data, &info);
    return st == AMEDIA_OK ? 0 : -5;
}

static int maybe_start_muxer(Conv *c)
{
    if (c->muxer_started) return 0;
    if (c->vtrack < 0) return 0;
    if (c->aenc && c->atrack < 0) return 0;
    if (AMediaMuxer_start(c->muxer) != AMEDIA_OK) return -5;
    c->muxer_started = 1;
    /* Flush samples encoded before both track formats were known.
     * last_*pts were already advanced when they were queued, so
     * write them directly without re-clamping. */
    Sample *s = c->q_head;
    c->q_head = c->q_tail = NULL;
    c->q_count = 0;
    c->q_bytes = 0;
    while (s) {
        Sample *next = s->next;
        AMediaCodecBufferInfo info;
        memset(&info, 0, sizeof info);
        info.size = s->size;
        info.presentationTimeUs = s->pts_us;
        info.flags = s->flags;
        int idx = (s->track == 0) ? c->vtrack : c->atrack;
        media_status_t st = (idx < 0) ? -1 : AMediaMuxer_writeSampleData(
            c->muxer, (size_t)idx, s->data, &info);
        free(s->data);
        free(s);
        if (st != AMEDIA_OK) {
            while (next) {
                Sample *n2 = next->next;
                free(next->data);
                free(next);
                next = n2;
            }
            return -5;
        }
        s = next;
    }
    return 0;
}

/* Drain one encoder's output. Returns 0, or a negative code. */
static int drain_encoder(Conv *c, AMediaCodec *enc, int track, int *eos)
{
    int64_t deadline = now_ms() + ENC_WAIT_TIMEOUT_MS;
    for (;;) {
        int w = check_wait(deadline, "drain output");
        if (w) return w;
        AMediaCodecBufferInfo info;
        memset(&info, 0, sizeof info);
        ssize_t idx = AMediaCodec_dequeueOutputBuffer(enc, &info, 0);
        if (idx == AMEDIACODEC_INFO_TRY_AGAIN_LATER) return 0;
        if (idx == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
            AMediaFormat *ofmt = AMediaCodec_getOutputFormat(enc);
            if (!ofmt) return -4;
            ssize_t t = AMediaMuxer_addTrack(c->muxer, ofmt);
            /* The muxer copies what it needs; not deleting ofmt
             * leaks one small format per conversion but avoids any
             * ownership ambiguity across Android versions. */
            if (t < 0) return -5;
            if (track == 0) c->vtrack = (int)t; else c->atrack = (int)t;
            int r = maybe_start_muxer(c);
            if (r) return r;
            continue;
        }
        if (idx == AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED) continue;
        if (idx < 0) return -4;
        deadline = now_ms() + ENC_WAIT_TIMEOUT_MS; /* progress */
        size_t cap = 0;
        uint8_t *buf = AMediaCodec_getOutputBuffer(enc, (size_t)idx, &cap);
        int r = 0;
        if (buf && info.size > 0) {
            r = write_sample(c, track, buf + info.offset, info.size,
                             info.presentationTimeUs, info.flags);
        }
        if (info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) *eos = 1;
        AMediaCodec_releaseOutputBuffer(enc, (size_t)idx, false);
        if (r) return r;
        if (*eos) return 0;
    }
}

static int drain_all(Conv *c)
{
    int r = drain_encoder(c, c->venc, 0, &c->venc_eos);
    if (r) return r;
    if (c->aenc) return drain_encoder(c, c->aenc, 1, &c->aenc_eos);
    return 0;
}

/* Queue one NV12 frame to the video encoder (blocking with drain,
 * so a full encoder queue can never deadlock the conversion). */
static int queue_video_frame(Conv *c, AVFrame *frame, int64_t pts_us)
{
    int64_t deadline = now_ms() + ENC_WAIT_TIMEOUT_MS;
    for (;;) {
        int w = check_wait(deadline, "video input buffer");
        if (w) return w;
        ssize_t idx = AMediaCodec_dequeueInputBuffer(c->venc, 10000);
        if (idx >= 0) {
            size_t cap = 0;
            uint8_t *buf = AMediaCodec_getInputBuffer(c->venc, (size_t)idx, &cap);
            if (!buf) return -4;
            /* Encoder stride/slice-height may pad the frame; read
             * them once from the input format, default tight. */
            if (c->stride <= 0) {
                c->stride = c->width;
                c->slice_h = c->height;
                AMediaFormat *ifmt = AMediaCodec_getInputFormat(c->venc);
                if (ifmt) {
                    int32_t v;
                    if (AMediaFormat_getInt32(ifmt, AMEDIAFORMAT_KEY_STRIDE, &v)
                            && v >= c->width)
                        c->stride = v;
                    if (AMediaFormat_getInt32(ifmt, AMEDIAFORMAT_KEY_SLICE_HEIGHT, &v)
                            && v >= c->height)
                        c->slice_h = v;
                    AMediaFormat_delete(ifmt);
                }
            }
            size_t need = (size_t)c->stride * (size_t)c->slice_h * 3 / 2;
            if (need > cap) {
                LOGE("encoder input buffer too small: need %zu cap %zu", need, cap);
                return -4;
            }
            if (!c->sws) {
                c->sws = sws_getContext(
                    frame->width, frame->height, (enum AVPixelFormat)frame->format,
                    c->width, c->height, AV_PIX_FMT_NV12,
                    SWS_BILINEAR, NULL, NULL, NULL);
                if (!c->sws) return -3;
            }
            uint8_t *dst[4] = { buf, buf + (size_t)c->stride * c->slice_h,
                                NULL, NULL };
            int dst_stride[4] = { c->stride, c->stride, 0, 0 };
            sws_scale(c->sws, (const uint8_t *const *)frame->data,
                      frame->linesize, 0, frame->height, dst, dst_stride);
            media_status_t st = AMediaCodec_queueInputBuffer(
                c->venc, (size_t)idx, 0, need, (uint64_t)pts_us, 0);
            if (st != AMEDIA_OK) return -4;
            return drain_all(c);
        }
        int r = drain_all(c);
        if (r) return r;
    }
}

static int queue_audio_pcm(Conv *c, const uint8_t *pcm, int bytes)
{
    int offset = 0;
    int64_t deadline = now_ms() + ENC_WAIT_TIMEOUT_MS;
    while (offset < bytes) {
        int w = check_wait(deadline, "audio input buffer");
        if (w) return w;
        ssize_t idx = AMediaCodec_dequeueInputBuffer(c->aenc, 10000);
        if (idx < 0) {
            int r = drain_all(c);
            if (r) return r;
            continue;
        }
        size_t cap = 0;
        uint8_t *buf = AMediaCodec_getInputBuffer(c->aenc, (size_t)idx, &cap);
        if (!buf || cap == 0) return -4;
        int frame_bytes = c->audio_channels * 2; /* s16 interleaved */
        int chunk = bytes - offset;
        if ((size_t)chunk > cap) chunk = (int)cap;
        chunk -= chunk % frame_bytes;
        if (chunk <= 0) return -4;
        memcpy(buf, pcm + offset, (size_t)chunk);
        int64_t pts_us = c->audio_samples_queued * 1000000 / c->audio_rate;
        media_status_t st = AMediaCodec_queueInputBuffer(
            c->aenc, (size_t)idx, 0, (size_t)chunk, (uint64_t)pts_us, 0);
        if (st != AMEDIA_OK) return -4;
        c->audio_samples_queued += chunk / frame_bytes;
        offset += chunk;
        deadline = now_ms() + ENC_WAIT_TIMEOUT_MS; /* progress */
        int r = drain_all(c);
        if (r) return r;
    }
    return 0;
}

static int queue_eos(Conv *c, AMediaCodec *enc)
{
    int64_t deadline = now_ms() + ENC_WAIT_TIMEOUT_MS;
    for (;;) {
        int w = check_wait(deadline, "eos input buffer");
        if (w) return w;
        ssize_t idx = AMediaCodec_dequeueInputBuffer(enc, 10000);
        if (idx >= 0) {
            media_status_t st = AMediaCodec_queueInputBuffer(
                enc, (size_t)idx, 0, 0, 0,
                AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM);
            return st == AMEDIA_OK ? 0 : -4;
        }
        int r = drain_all(c);
        if (r) return r;
    }
}

static int64_t frame_pts_us(AVFrame *frame, AVRational tb, int64_t fallback)
{
    int64_t pts = frame->best_effort_timestamp;
    if (pts == AV_NOPTS_VALUE) return fallback;
    return av_rescale_q(pts, tb, AV_TIME_BASE_Q);
}

static void conv_cleanup(Conv *c)
{
    Sample *s = c->q_head;
    while (s) {
        Sample *next = s->next;
        free(s->data);
        free(s);
        s = next;
    }
    if (c->venc) { AMediaCodec_stop(c->venc); AMediaCodec_delete(c->venc); }
    if (c->aenc) { AMediaCodec_stop(c->aenc); AMediaCodec_delete(c->aenc); }
    if (c->muxer) AMediaMuxer_delete(c->muxer);
    if (c->out_fd >= 0) close(c->out_fd);
    if (c->sws) sws_freeContext(c->sws);
    if (c->swr) swr_free(&c->swr);
    if (c->vdec) avcodec_free_context(&c->vdec);
    if (c->adec) avcodec_free_context(&c->adec);
    if (c->fmt) avformat_close_input(&c->fmt);
}

static AVCodecContext *open_decoder(AVStream *stream)
{
    const AVCodec *codec = avcodec_find_decoder(stream->codecpar->codec_id);
    if (!codec) return NULL;
    AVCodecContext *ctx = avcodec_alloc_context3(codec);
    if (!ctx) return NULL;
    if (stream->codecpar->codec_type == AVMEDIA_TYPE_VIDEO)
        ctx->thread_count = 4; /* VC-1 decode is the bottleneck */
    if (avcodec_parameters_to_context(ctx, stream->codecpar) < 0 ||
        avcodec_open2(ctx, codec, NULL) < 0) {
        avcodec_free_context(&ctx);
        return NULL;
    }
    return ctx;
}

static int convert_wmv_to_mp4(Conv *c, const char *in_path,
                              const char *out_path)
{
    c->vstream = c->astream = -1;
    c->vtrack = c->atrack = -1;
    c->out_fd = -1;
    c->last_vpts = c->last_apts = -1;
    c->last_percent = -1;

    if (avformat_open_input(&c->fmt, in_path, NULL, NULL) < 0) return -1;
    if (avformat_find_stream_info(c->fmt, NULL) < 0) return -1;
    for (unsigned i = 0; i < c->fmt->nb_streams; i++) {
        enum AVMediaType type = c->fmt->streams[i]->codecpar->codec_type;
        if (type == AVMEDIA_TYPE_VIDEO && c->vstream < 0) c->vstream = (int)i;
        if (type == AVMEDIA_TYPE_AUDIO && c->astream < 0) c->astream = (int)i;
    }
    if (c->vstream < 0) return -2;
    AVStream *vs = c->fmt->streams[c->vstream];
    c->vdec = open_decoder(vs);
    if (!c->vdec) return -3;
    c->width = vs->codecpar->width & ~1;
    c->height = vs->codecpar->height & ~1;
    if (c->width < 16 || c->height < 16) return -2;
    AVRational fr = vs->avg_frame_rate;
    if (fr.num <= 0 || fr.den <= 0) fr = vs->r_frame_rate;
    c->fps = (fr.num > 0 && fr.den > 0) ? (int)(fr.num / fr.den) : 30;
    if (c->fps < 1) c->fps = 30;
    if (c->fps > 60) c->fps = 60;

    AVStream *as = NULL;
    if (c->astream >= 0) {
        as = c->fmt->streams[c->astream];
        c->adec = open_decoder(as);
        if (!c->adec) {
            /* Audio exists but cannot be decoded: fail loudly and
             * keep the WMV. Converting video-only and deleting the
             * source would silently lose the audio forever. */
            LOGE("audio decoder unavailable (%s); refusing video-only "
                 "conversion, WMV preserved",
                 avcodec_get_name(as->codecpar->codec_id));
            return -9;
        }
    }
    if (as) {
        c->audio_rate = as->codecpar->sample_rate;
        if (c->audio_rate <= 0) c->audio_rate = 44100;
        if (c->audio_rate > 48000) c->audio_rate = 48000;
        c->audio_channels = as->codecpar->ch_layout.nb_channels;
        if (c->audio_channels < 1) c->audio_channels = 2;
        if (c->audio_channels > 2) c->audio_channels = 2;
    }

    /* Encoders + muxer. */
    c->out_fd = open(out_path, O_CREAT | O_TRUNC | O_WRONLY, 0664);
    if (c->out_fd < 0) return -7;
    c->muxer = AMediaMuxer_new(c->out_fd, AMEDIAMUXER_OUTPUT_FORMAT_MPEG_4);
    if (!c->muxer) return -5;

    int64_t bitrate = (int64_t)c->width * c->height * c->fps * 12 / 100;
    if (bitrate < 1500000) bitrate = 1500000;
    if (bitrate > 14000000) bitrate = 14000000;
    AMediaFormat *vfmt = AMediaFormat_new();
    AMediaFormat_setString(vfmt, AMEDIAFORMAT_KEY_MIME, "video/avc");
    AMediaFormat_setInt32(vfmt, AMEDIAFORMAT_KEY_WIDTH, c->width);
    AMediaFormat_setInt32(vfmt, AMEDIAFORMAT_KEY_HEIGHT, c->height);
    AMediaFormat_setInt32(vfmt, AMEDIAFORMAT_KEY_COLOR_FORMAT,
                          COLOR_FORMAT_NV12);
    AMediaFormat_setInt32(vfmt, AMEDIAFORMAT_KEY_BIT_RATE, (int32_t)bitrate);
    AMediaFormat_setInt32(vfmt, AMEDIAFORMAT_KEY_FRAME_RATE, c->fps);
    AMediaFormat_setInt32(vfmt, AMEDIAFORMAT_KEY_I_FRAME_INTERVAL, 2);
    c->venc = AMediaCodec_createEncoderByType("video/avc");
    if (!c->venc ||
        AMediaCodec_configure(c->venc, vfmt, NULL, NULL,
                              AMEDIACODEC_CONFIGURE_FLAG_ENCODE) != AMEDIA_OK ||
        AMediaCodec_start(c->venc) != AMEDIA_OK) {
        AMediaFormat_delete(vfmt);
        return -4;
    }
    AMediaFormat_delete(vfmt);

    if (as) {
        AMediaFormat *afmt = AMediaFormat_new();
        AMediaFormat_setString(afmt, AMEDIAFORMAT_KEY_MIME, "audio/mp4a-latm");
        AMediaFormat_setInt32(afmt, AMEDIAFORMAT_KEY_SAMPLE_RATE,
                              c->audio_rate);
        AMediaFormat_setInt32(afmt, AMEDIAFORMAT_KEY_CHANNEL_COUNT,
                              c->audio_channels);
        AMediaFormat_setInt32(afmt, AMEDIAFORMAT_KEY_BIT_RATE, 160000);
        AMediaFormat_setInt32(afmt, AMEDIAFORMAT_KEY_AAC_PROFILE, 2);
        AMediaFormat_setInt32(afmt, AMEDIAFORMAT_KEY_MAX_INPUT_SIZE, 65536);
        c->aenc = AMediaCodec_createEncoderByType("audio/mp4a-latm");
        if (!c->aenc ||
            AMediaCodec_configure(c->aenc, afmt, NULL, NULL,
                                  AMEDIACODEC_CONFIGURE_FLAG_ENCODE) != AMEDIA_OK ||
            AMediaCodec_start(c->aenc) != AMEDIA_OK) {
            AMediaFormat_delete(afmt);
            return -4;
        }
        AMediaFormat_delete(afmt);

        AVChannelLayout out_layout = (c->audio_channels == 1)
            ? (AVChannelLayout)AV_CHANNEL_LAYOUT_MONO
            : (AVChannelLayout)AV_CHANNEL_LAYOUT_STEREO;
        if (swr_alloc_set_opts2(&c->swr, &out_layout, AV_SAMPLE_FMT_S16,
                                c->audio_rate, &c->adec->ch_layout,
                                c->adec->sample_fmt, c->adec->sample_rate,
                                0, NULL) < 0 ||
            swr_init(c->swr) < 0) {
            LOGE("audio resampler init failed; WMV preserved");
            return -9;
        }
    }

    LOGI("converting %s: %dx%d@%d video%s, bitrate %lld",
         in_path, c->width, c->height, c->fps,
         as ? " + AAC audio" : " (video-only)",
         (long long)bitrate);
    report_progress(c, 0);

    AVPacket *pkt = av_packet_alloc();
    AVFrame *frame = av_frame_alloc();
    if (!pkt || !frame) { av_packet_free(&pkt); av_frame_free(&frame); return -6; }
    int64_t duration_us = c->fmt->duration > 0 ? c->fmt->duration : 0;
    int64_t vframe_count = 0;
    int result = 0;
    int input_done = 0;
    int pkt_pending = 0;
    int pkt_retries = 0;

    while (!input_done && result == 0) {
        result = check_cancel();
        if (result) break;
        int rr = pkt_pending ? 0 : av_read_frame(c->fmt, pkt);
        if (rr < 0) {
            input_done = 1;
            /* Flush both decoders. */
            avcodec_send_packet(c->vdec, NULL);
            if (c->adec) avcodec_send_packet(c->adec, NULL);
        } else if (pkt->stream_index == c->vstream) {
            if (duration_us > 0 && pkt->pts != AV_NOPTS_VALUE) {
                int64_t us = av_rescale_q(pkt->pts, vs->time_base,
                                          AV_TIME_BASE_Q);
                report_progress(c, (int)(us * 100 / duration_us));
            }
            int sr = avcodec_send_packet(c->vdec, pkt);
            if (sr == AVERROR(EAGAIN)) pkt_pending = 1;
            else if (sr < 0) result = -6;
            else pkt_pending = 0;
        } else if (pkt->stream_index == c->astream && c->adec) {
            int sr = avcodec_send_packet(c->adec, pkt);
            if (sr == AVERROR(EAGAIN)) pkt_pending = 1;
            else if (sr < 0) {
                LOGE("audio decode failed (send_packet); WMV preserved");
                result = -9;
            } else pkt_pending = 0;
        }
        if (pkt_pending && ++pkt_retries > 1000) result = -6;
        if (!pkt_pending) { pkt_retries = 0; av_packet_unref(pkt); }
        if (result) break;

        /* Drain decoded video frames. */
        for (;;) {
            int fr2 = avcodec_receive_frame(c->vdec, frame);
            if (fr2 == AVERROR(EAGAIN) || fr2 == AVERROR_EOF) break;
            if (fr2 < 0) { result = -6; break; }
            int64_t fallback = vframe_count * 1000000 / c->fps;
            int64_t pts_us = frame_pts_us(frame, vs->time_base, fallback);
            if (pts_us < 0) pts_us = fallback;
            if (!c->base_pts_set) {
                c->base_pts_us = pts_us;
                c->base_pts_set = 1;
            }
            pts_us -= c->base_pts_us;
            if (pts_us < 0) pts_us = fallback;
            vframe_count++;
            result = queue_video_frame(c, frame, pts_us);
            av_frame_unref(frame);
            if (result) break;
        }
        if (result) break;

        /* Drain decoded audio frames -> s16 PCM -> AAC encoder. */
        while (c->adec) {
            int fr2 = avcodec_receive_frame(c->adec, frame);
            if (fr2 == AVERROR(EAGAIN) || fr2 == AVERROR_EOF) break;
            if (fr2 < 0) {
                LOGE("audio decode failed (receive_frame %d); "
                     "WMV preserved", fr2);
                result = -9;
                break;
            }
            if (!c->audio_pts_set) {
                /* Start AAC at the audio stream's own offset from
                 * the video base, then count samples (no drift). */
                int64_t apts = frame_pts_us(frame, as->time_base, 0);
                if (c->base_pts_set && apts > c->base_pts_us)
                    c->audio_samples_queued =
                        (apts - c->base_pts_us) * c->audio_rate / 1000000;
                c->audio_pts_set = 1;
            }
            int out_samples = (int)av_rescale_rnd(
                swr_get_delay(c->swr, c->adec->sample_rate) + frame->nb_samples,
                c->audio_rate, c->adec->sample_rate, AV_ROUND_UP);
            uint8_t *pcm = NULL;
            if (av_samples_alloc(&pcm, NULL, c->audio_channels, out_samples,
                                 AV_SAMPLE_FMT_S16, 0) < 0) {
                av_frame_unref(frame);
                result = -6;
                break;
            }
            int got = swr_convert(c->swr, &pcm, out_samples,
                                  (const uint8_t **)frame->data,
                                  frame->nb_samples);
            av_frame_unref(frame);
            if (got < 0) {
                LOGE("audio resample failed (%d); WMV preserved", got);
                av_freep(&pcm);
                result = -9;
                break;
            }
            if (got > 0) c->audio_samples_decoded += got;
            if (got > 0)
                result = queue_audio_pcm(
                    c, pcm, got * c->audio_channels * 2);
            av_freep(&pcm);
            if (result) break;
        }
    }

    /* Zero-output guards: an MP4 with no video frames, or with an
     * audio track that produced no samples, must never replace
     * (and delete) the WMV. */
    if (result == 0 && vframe_count == 0) {
        LOGE("no video frames decoded; WMV preserved");
        result = -10;
    }
    if (result == 0 && as && c->audio_samples_decoded == 0) {
        LOGE("audio track present but zero samples decoded; "
             "WMV preserved");
        result = -10;
    }
    if (result == 0) result = queue_eos(c, c->venc);
    if (result == 0 && c->aenc) result = queue_eos(c, c->aenc);
    /* Final drain until both encoders report EOS, with a finite
     * deadline and cancellation like every other wait. */
    {
        int64_t deadline = now_ms() + ENC_WAIT_TIMEOUT_MS;
        while (result == 0) {
            if (c->venc_eos && (!c->aenc || c->aenc_eos)) break;
            result = check_wait(deadline, "final encoder drain");
            if (result) break;
            result = drain_all(c);
            if (result) break;
            if (c->venc_eos && (!c->aenc || c->aenc_eos)) break;
            usleep(5000);
        }
    }
    av_packet_free(&pkt);
    av_frame_free(&frame);
    if (result) return result;
    if (!c->muxer_started) {
        /* Encoders never produced a format: not a playable MP4. */
        int r = maybe_start_muxer(c);
        if (r || !c->muxer_started) return -5;
    }
    if (c->video_samples_written == 0 ||
        (c->aenc && c->audio_samples_written == 0)) {
        LOGE("encoder produced no %s samples; WMV preserved",
             c->video_samples_written == 0 ? "video" : "audio");
        return -10;
    }
    if (AMediaMuxer_stop(c->muxer) != AMEDIA_OK) return -5;
    fsync(c->out_fd);
    report_progress(c, 100);
    LOGI("conversion done: %s -> %s", in_path, out_path);
    return 0;
}

JNIEXPORT jint JNICALL
Java_ch_plum_re7recomp_CutsceneNative_nativeConvert(
    JNIEnv *env, jobject thiz, jstring wmv_path, jstring mp4_part_path,
    jobject progress)
{
    (void)thiz;
    const char *in = (*env)->GetStringUTFChars(env, wmv_path, NULL);
    const char *out = (*env)->GetStringUTFChars(env, mp4_part_path, NULL);
    if (!in || !out) {
        if (in) (*env)->ReleaseStringUTFChars(env, wmv_path, in);
        if (out) (*env)->ReleaseStringUTFChars(env, mp4_part_path, out);
        return -1;
    }
    if (atomic_exchange(&g_converting, 1)) {
        (*env)->ReleaseStringUTFChars(env, wmv_path, in);
        (*env)->ReleaseStringUTFChars(env, mp4_part_path, out);
        return -13;
    }
    Conv c;
    memset(&c, 0, sizeof c);
    c.env = env;
    if (progress) {
        jclass cls = (*env)->GetObjectClass(env, progress);
        if (cls) {
            c.progress_mid = (*env)->GetMethodID(env, cls, "onProgress",
                                                 "(I)V");
            if (c.progress_mid) c.progress_obj = progress;
            else (*env)->ExceptionClear(env);
            (*env)->DeleteLocalRef(env, cls);
        }
    }
    int r = convert_wmv_to_mp4(&c, in, out);
    /* Cleanup runs on every path (success, failure, timeout,
     * cancel): codecs stopped/deleted, muxer deleted unstopped
     * unless finished, queue freed, fd closed. The caller then
     * discards the .part and keeps the WMV on any r != 0. */
    conv_cleanup(&c);
    atomic_store(&g_converting, 0);
    if (r != 0) LOGE("conversion failed: code %d (%s)", r, in);
    (*env)->ReleaseStringUTFChars(env, wmv_path, in);
    (*env)->ReleaseStringUTFChars(env, mp4_part_path, out);
    return (jint)r;
}

/* Cooperative cancellation: safe to call from any thread (the
 * launcher UI thread) while nativeConvert runs on the worker. */
JNIEXPORT void JNICALL
Java_ch_plum_re7recomp_CutsceneNative_nativeCancel(
    JNIEnv *env, jobject thiz)
{
    (void)env;
    (void)thiz;
    atomic_store(&g_cancel_requested, 1);
    LOGI("cancellation requested");
}

/* Clear a previous batch's cancel. The launcher calls this on
 * the UI thread before enabling the Cancel button and starting
 * the worker, so a fast cancel tap can never be erased. */
JNIEXPORT void JNICALL
Java_ch_plum_re7recomp_CutsceneNative_nativeResetCancel(
    JNIEnv *env, jobject thiz)
{
    (void)env;
    (void)thiz;
    atomic_store(&g_cancel_requested, 0);
}
