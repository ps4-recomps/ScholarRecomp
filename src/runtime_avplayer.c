/* libSceAvPlayer:
 * - On Android (__ANDROID__): native hardware MP4 decoding via NDK libmediandk
 *   (AMediaExtractor + AMediaCodec for H.264/HEVC -> NV12 video and AAC -> PCM16 audio).
 * - On Linux / Windows (DCP_AVPLAYER_FFMPEG): native MP4 decoding via FFmpeg
 *   (libavformat + libavcodec + libswscale + libswresample -> PS4 NV12 video & PCM16 audio).
 *   Set DCP_AVPLAYER_STUB=1 to force instant-skip behavior for diagnostics.
 * - Fallback (when neither backend is compiled in): cleanly advances READY -> PLAY -> STOP. */
#include "runtime.h"
#include "dcpgpu.h"
#include "guest_exec.h"
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__ANDROID__) || defined(DCP_AVPLAYER_FFMPEG)
#define DCP_AVPLAYER_NATIVE 1
#include <errno.h>
#include <sys/stat.h>
#include <time.h>
#endif

#ifdef __ANDROID__
#include <fcntl.h>
#include <unistd.h>
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaExtractor.h>
#include <media/NdkMediaFormat.h>
#elif defined(DCP_AVPLAYER_FFMPEG)
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <libavutil/version.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
#endif

enum {
    AVPLAYER_STATE_STOP      = 1,
    AVPLAYER_STATE_READY     = 2,
    AVPLAYER_STATE_PLAY      = 3,
    AVPLAYER_STATE_PAUSE     = 4,
    AVPLAYER_STATE_BUFFERING = 5,
};

enum {
    AVPLAYER_STREAM_VIDEO     = 0,
    AVPLAYER_STREAM_AUDIO     = 1,
    AVPLAYER_STREAM_TIMEDTEXT = 2,
    AVPLAYER_STREAM_UNKNOWN   = 3,
};

/* Exact PS4 libSceAvPlayer ABI structs (LP64 / SysV AMD64 & AAPCS64). */
typedef struct {
    void *object_ptr;
    void *allocate;
    void *deallocate;
    void *allocate_texture;
    void *deallocate_texture;
} AvMemAllocator;

typedef struct {
    void *object_ptr;
    void *open;
    void *close;
    void *read_offset;
    void *size;
} AvFileReplacement;

typedef struct {
    void *object_ptr;
    void *event_callback;
} AvEventReplacement;

typedef struct {
    AvMemAllocator     memory_replacement;
    AvFileReplacement  file_replacement;
    AvEventReplacement event_replacement;
    int32_t            debug_level;
    uint32_t           base_priority;
    int32_t            num_output_video_framebuffers;
    uint8_t            auto_start;
    uint8_t            reserved[3];
    const char        *default_language;
} AvInitData;

typedef struct {
    uint16_t channel_count;
    uint8_t  reserved1[2];
    uint32_t sample_rate;
    uint32_t size;
    char     language_code[4];
} AvAudioDetails;

typedef struct {
    uint32_t width;
    uint32_t height;
    float    aspect_ratio;
    char     language_code[4];
} AvVideoDetails;

typedef union {
    uint8_t        reserved[16];
    AvAudioDetails audio;
    AvVideoDetails video;
} AvStreamDetails;

typedef struct {
    uint32_t        type;
    uint8_t         reserved[4];
    AvStreamDetails details;
    uint64_t        duration;
    uint64_t        start_time;
} AvStreamInfo;

typedef struct {
    uint8_t        *p_data;
    uint8_t         reserved[4];
    uint64_t        timestamp;
    AvStreamDetails details;
} AvFrameInfo;

typedef struct {
    uint32_t width;
    uint32_t height;
    float    aspect_ratio;
    uint8_t  language_code[4];
    uint32_t framerate;
    uint32_t crop_left_offset;
    uint32_t crop_right_offset;
    uint32_t crop_top_offset;
    uint32_t crop_bottom_offset;
    uint32_t pitch;
    uint8_t  luma_bit_depth;
    uint8_t  chroma_bit_depth;
    uint8_t  video_full_range_flag;
    uint8_t  reserved1[37];
} AvVideoDetailsEx;

typedef union {
    AvVideoDetailsEx video;
    uint8_t          reserved1[80];
} AvStreamDetailsEx;

typedef struct {
    void             *p_data;
    uint8_t           reserved[4];
    uint64_t          timestamp;
    AvStreamDetailsEx details;
} AvFrameInfoEx;

_Static_assert(offsetof(AvInitData, event_replacement) == 0x50, "AvInitData.event_replacement offset");
_Static_assert(offsetof(AvInitData, num_output_video_framebuffers) == 0x68, "AvInitData.num_output_video_framebuffers");
_Static_assert(offsetof(AvInitData, auto_start) == 0x6C, "AvInitData.auto_start");
_Static_assert(sizeof(AvStreamInfo) == 0x28, "AvStreamInfo size");
_Static_assert(sizeof(AvFrameInfo) == 0x28, "AvFrameInfo size");
_Static_assert(offsetof(AvFrameInfo, timestamp) == 0x10, "AvFrameInfo.timestamp");
_Static_assert(sizeof(AvFrameInfoEx) == 0x68, "AvFrameInfoEx size");
_Static_assert(offsetof(AvFrameInfoEx, timestamp) == 0x10, "AvFrameInfoEx.timestamp");
_Static_assert(offsetof(AvVideoDetailsEx, pitch) == 0x24, "AvVideoDetailsEx.pitch");

static unsigned calls_init, calls_add_source, calls_start, calls_active, calls_video, calls_audio;
static pthread_mutex_t g_slots_lock = PTHREAD_MUTEX_INITIALIZER;

static void log_once(int *flag, const char *name, const char *detail) {
    if (*flag) return;
    *flag = 1;
    if (detail && *detail) printf("AvPlayer: %s (%s)\n", name, detail);
    else printf("AvPlayer: %s\n", name);
}

static void emit_event_raw(void *cb, void *obj, int32_t event_id) {
    if (!cb) return;
    guest_exec_call4((uintptr_t)cb, (uintptr_t)obj, (uintptr_t)(intptr_t)event_id, 0, 0);
}

#ifdef DCP_AVPLAYER_NATIVE

#define MAX_PLAYERS        4
#define MAX_STREAMS        8
#define MAX_VIDEO_BUFS     8
#define MAX_AUDIO_BUFS     16
#define AUDIO_MAX_SAMPLES  1024
#define AUDIO_BUF_BYTES    (8u * 4u * AUDIO_MAX_SAMPLES) /* 32 KiB */

typedef struct {
    int          track_index;
    AvStreamInfo info;
    char         mime[64];
    uint32_t     raw_width;
    uint32_t     raw_height;
    uint32_t     fps_num; /* framerate in AvPlayer units (fps * 100 or fps) */
} AvTrack;

typedef struct {
    void         *buf;
    AvFrameInfoEx info;
} AvVideoFrame;

typedef struct {
    void       *buf;
    AvFrameInfo info;
} AvAudioFrame;

typedef struct {
    int in_use;
    int stub_mode;
    pthread_mutex_t mtx;
    pthread_cond_t  v_free_cv;
    pthread_cond_t  a_free_cv;

    AvInitData init;

    char     host_path[1024];
    int64_t  file_size;
    AvTrack  streams[MAX_STREAMS];
    int      stream_count;
    int      video_stream; /* index into streams[], or -1 */
    int      audio_stream; /* index into streams[], or -1 */
    uint64_t duration_ms;

    int      playing;
    int      paused;
    int      looping;
    int      stop_req;
    int      eof_stop_sent;

    /* Monotonic clock A/V sync */
    uint64_t start_ns;
    uint64_t pause_start_ns;
    uint64_t paused_total_ns;
    int      has_audio_clock;
    uint64_t last_audio_ts_ms;
    uint64_t last_audio_clock_ns;

    /* Video pool + ready FIFO */
    void         *v_allocs[MAX_VIDEO_BUFS];
    int           v_alloc_count;
    uint32_t      v_buf_size;
    void         *v_free[MAX_VIDEO_BUFS];
    int           v_free_head, v_free_tail, v_free_count;
    AvVideoFrame  v_ready[MAX_VIDEO_BUFS];
    int           v_ready_head, v_ready_tail, v_ready_count;
    void         *v_current;
    int           v_eof;
    int           v_thread_running;
    pthread_t     v_thread;
    uint64_t      v_frames_decoded;
    uint64_t      v_frames_shown;

    /* Audio pool + ready FIFO */
    void         *a_allocs[MAX_AUDIO_BUFS];
    int           a_alloc_count;
    void         *a_free[MAX_AUDIO_BUFS];
    int           a_free_head, a_free_tail, a_free_count;
    AvAudioFrame  a_ready[MAX_AUDIO_BUFS];
    int           a_ready_head, a_ready_tail, a_ready_count;
    void         *a_current;
    int           a_eof;
    int           a_thread_running;
    pthread_t     a_thread;
    uint64_t      a_frames_decoded;
    uint64_t      a_frames_shown;
} AvPlayerSlot;

static AvPlayerSlot players[MAX_PLAYERS];

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
}

static uint32_t align_up_u32(uint32_t v, uint32_t a) {
    return (v + a - 1u) & ~(a - 1u);
}

static int force_stub_mode(void) {
    const char *e = getenv("DCP_AVPLAYER_STUB");
    return e && e[0] == '1';
}

static AvPlayerSlot *slot_for(void *handle) {
    for (int i = 0; i < MAX_PLAYERS; ++i)
        if (handle == &players[i] && players[i].in_use) return &players[i];
    return NULL;
}

static void v_free_push_locked(AvPlayerSlot *s, void *buf) {
    if (!buf || s->v_free_count >= MAX_VIDEO_BUFS) return;
    s->v_free[s->v_free_tail] = buf;
    s->v_free_tail = (s->v_free_tail + 1) % MAX_VIDEO_BUFS;
    s->v_free_count++;
    pthread_cond_signal(&s->v_free_cv);
}

static void *v_free_pop_locked(AvPlayerSlot *s) {
    if (s->v_free_count <= 0) return NULL;
    void *b = s->v_free[s->v_free_head];
    s->v_free_head = (s->v_free_head + 1) % MAX_VIDEO_BUFS;
    s->v_free_count--;
    return b;
}

static void a_free_push_locked(AvPlayerSlot *s, void *buf) {
    if (!buf || s->a_free_count >= MAX_AUDIO_BUFS) return;
    s->a_free[s->a_free_tail] = buf;
    s->a_free_tail = (s->a_free_tail + 1) % MAX_AUDIO_BUFS;
    s->a_free_count++;
    pthread_cond_signal(&s->a_free_cv);
}

static void *a_free_pop_locked(AvPlayerSlot *s) {
    if (s->a_free_count <= 0) return NULL;
    void *b = s->a_free[s->a_free_head];
    s->a_free_head = (s->a_free_head + 1) % MAX_AUDIO_BUFS;
    s->a_free_count--;
    return b;
}

#ifdef __ANDROID__
static void copy_yuv_to_ps4_nv12(
    uint8_t *dst, uint32_t dst_size,
    const uint8_t *src, size_t src_size,
    uint32_t w, uint32_t h,
    uint32_t src_stride, uint32_t src_slice_h,
    uint32_t crop_left, uint32_t crop_top,
    int color_format) {
    const uint32_t dst_pitch = align_up_u32(w, 64);
    const uint32_t dst_h     = align_up_u32(h, 16);
    const uint64_t written   = (uint64_t)dst_pitch * dst_h * 3 / 2;
    if (written > dst_size) return;

    dcpgpu_invalidate_memory((uintptr_t)dst, written);

    uint8_t *y_dst  = dst;
    uint8_t *uv_dst = dst + (size_t)dst_pitch * dst_h;

    if (src_stride < w) src_stride = w;
    if (src_slice_h < h) src_slice_h = h;

    /* Luma plane (Y) */
    for (uint32_t y = 0; y < h; ++y) {
        size_t soff = (size_t)(crop_top + y) * src_stride + crop_left;
        if (soff + w <= src_size) {
            memcpy(y_dst + (size_t)y * dst_pitch, src + soff, w);
        }
    }
    for (uint32_t y = h; y < dst_h; ++y) {
        memcpy(y_dst + (size_t)y * dst_pitch, y_dst + (size_t)(h - 1) * dst_pitch, w);
    }

    /* Chroma plane (NV12 interleaved UV) */
    const uint32_t ch = h / 2;
    const uint32_t cw = w / 2;
    const uint32_t dst_ch = dst_h / 2;
    const size_t y_plane_bytes = (size_t)src_stride * src_slice_h;

    if (color_format == 19 /* COLOR_FormatYUV420Planar / I420 */) {
        const uint32_t c_stride = src_stride / 2;
        const size_t u_base = y_plane_bytes;
        const size_t v_base = u_base + (size_t)c_stride * (src_slice_h / 2);
        for (uint32_t y = 0; y < ch; ++y) {
            size_t uoff = u_base + (size_t)(crop_top / 2 + y) * c_stride + crop_left / 2;
            size_t voff = v_base + (size_t)(crop_top / 2 + y) * c_stride + crop_left / 2;
            uint8_t *row = uv_dst + (size_t)y * dst_pitch;
            if (uoff + cw <= src_size && voff + cw <= src_size) {
                for (uint32_t x = 0; x < cw; ++x) {
                    row[x * 2 + 0] = src[uoff + x];
                    row[x * 2 + 1] = src[voff + x];
                }
            }
        }
    } else {
        /* Semi-planar NV12 (21 / QTI 0x7FA30C04 / 0x7FA30C06 / Flexible) */
        const size_t uv_base = y_plane_bytes;
        for (uint32_t y = 0; y < ch; ++y) {
            size_t soff = uv_base + (size_t)(crop_top / 2 + y) * src_stride + (crop_left & ~1u);
            if (soff + w <= src_size) {
                memcpy(uv_dst + (size_t)y * dst_pitch, src + soff, w);
            }
        }
    }
    for (uint32_t y = ch; y < dst_ch; ++y) {
        memcpy(uv_dst + (size_t)y * dst_pitch, uv_dst + (size_t)(ch - 1) * dst_pitch, w);
    }

    dcpgpu_invalidate_memory((uintptr_t)dst, written);
}

static void *video_decoder_main(void *arg) {
    AvPlayerSlot *s = (AvPlayerSlot *)arg;
    const AvTrack *tr = &s->streams[s->video_stream];

    int fd = open(s->host_path, O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "AvPlayer: video thread cannot open %s (%d)\n", s->host_path, errno);
        goto done;
    }

    AMediaExtractor *ex = AMediaExtractor_new();
    if (!ex || AMediaExtractor_setDataSourceFd(ex, fd, 0, s->file_size) != AMEDIA_OK) {
        fprintf(stderr, "AvPlayer: video AMediaExtractor_setDataSourceFd failed\n");
        if (ex) AMediaExtractor_delete(ex);
        close(fd);
        goto done;
    }
    close(fd); /* extractor dup'd it */

    AMediaExtractor_selectTrack(ex, (size_t)tr->track_index);
    AMediaFormat *fmt = AMediaExtractor_getTrackFormat(ex, (size_t)tr->track_index);
    AMediaCodec *codec = AMediaCodec_createDecoderByType(tr->mime);
    if (!fmt || !codec) {
        fprintf(stderr, "AvPlayer: video decoder create failed for %s\n", tr->mime);
        if (fmt) AMediaFormat_delete(fmt);
        if (codec) AMediaCodec_delete(codec);
        AMediaExtractor_delete(ex);
        goto done;
    }

    /* Request NV12 semi-planar output (21); fall back to Flexible (0x7f420888) if rejected. */
    AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_COLOR_FORMAT, 21);
    if (AMediaCodec_configure(codec, fmt, NULL, NULL, 0) != AMEDIA_OK) {
        AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_COLOR_FORMAT, 0x7f420888);
        if (AMediaCodec_configure(codec, fmt, NULL, NULL, 0) != AMEDIA_OK) {
            fprintf(stderr, "AvPlayer: video AMediaCodec_configure failed\n");
            AMediaFormat_delete(fmt);
            AMediaCodec_delete(codec);
            AMediaExtractor_delete(ex);
            goto done;
        }
    }
    AMediaFormat_delete(fmt);

    if (AMediaCodec_start(codec) != AMEDIA_OK) {
        fprintf(stderr, "AvPlayer: video AMediaCodec_start failed\n");
        AMediaCodec_delete(codec);
        AMediaExtractor_delete(ex);
        goto done;
    }

    uint32_t out_w = tr->raw_width, out_h = tr->raw_height;
    uint32_t out_stride = out_w, out_slice_h = out_h;
    uint32_t crop_left = 0, crop_top = 0;
    int color_fmt = 21;
    int input_eos = 0, output_eos = 0;

    printf("AvPlayer: video MediaCodec started (%s %ux%u)\n", tr->mime, out_w, out_h);

    while (!output_eos) {
        pthread_mutex_lock(&s->mtx);
        int stop = s->stop_req;
        pthread_mutex_unlock(&s->mtx);
        if (stop) break;

        if (!input_eos) {
            ssize_t in_idx = AMediaCodec_dequeueInputBuffer(codec, 5000);
            if (in_idx >= 0) {
                size_t in_cap = 0;
                uint8_t *in_buf = AMediaCodec_getInputBuffer(codec, (size_t)in_idx, &in_cap);
                ssize_t sample_sz = in_buf ? AMediaExtractor_readSampleData(ex, in_buf, in_cap) : -1;
                if (sample_sz < 0) {
                    if (s->looping) {
                        AMediaExtractor_seekTo(ex, 0, AMEDIAEXTRACTOR_SEEK_CLOSEST_SYNC);
                        sample_sz = in_buf ? AMediaExtractor_readSampleData(ex, in_buf, in_cap) : -1;
                    }
                    if (sample_sz < 0) {
                        AMediaCodec_queueInputBuffer(codec, (size_t)in_idx, 0, 0, 0,
                                                     AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM);
                        input_eos = 1;
                    }
                }
                if (sample_sz >= 0) {
                    int64_t pts = AMediaExtractor_getSampleTime(ex);
                    if (pts < 0) pts = 0;
                    AMediaCodec_queueInputBuffer(codec, (size_t)in_idx, 0, (size_t)sample_sz,
                                                 (uint64_t)pts, 0);
                    AMediaExtractor_advance(ex);
                }
            }
        }

        AMediaCodecBufferInfo info;
        memset(&info, 0, sizeof(info));
        ssize_t out_idx = AMediaCodec_dequeueOutputBuffer(codec, &info, 5000);
        if (out_idx == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
            AMediaFormat *ofmt = AMediaCodec_getOutputFormat(codec);
            if (ofmt) {
                int32_t v = 0;
                if (AMediaFormat_getInt32(ofmt, AMEDIAFORMAT_KEY_WIDTH, &v) && v > 0) out_w = (uint32_t)v;
                if (AMediaFormat_getInt32(ofmt, AMEDIAFORMAT_KEY_HEIGHT, &v) && v > 0) out_h = (uint32_t)v;
                out_stride = out_w;
                out_slice_h = out_h;
                if (AMediaFormat_getInt32(ofmt, AMEDIAFORMAT_KEY_STRIDE, &v) && v > 0) out_stride = (uint32_t)v;
                if (AMediaFormat_getInt32(ofmt, AMEDIAFORMAT_KEY_SLICE_HEIGHT, &v) && v > 0) out_slice_h = (uint32_t)v;
                if (AMediaFormat_getInt32(ofmt, AMEDIAFORMAT_KEY_COLOR_FORMAT, &v)) color_fmt = v;
                int32_t cl = 0, ct = 0, cr = 0, cb = 0;
                if (AMediaFormat_getInt32(ofmt, "crop-left", &cl) &&
                    AMediaFormat_getInt32(ofmt, "crop-top", &ct) &&
                    AMediaFormat_getInt32(ofmt, "crop-right", &cr) &&
                    AMediaFormat_getInt32(ofmt, "crop-bottom", &cb) &&
                    cr >= cl && cb >= ct) {
                    crop_left = (uint32_t)cl;
                    crop_top  = (uint32_t)ct;
                    out_w = (uint32_t)(cr - cl + 1);
                    out_h = (uint32_t)(cb - ct + 1);
                }
                printf("AvPlayer: video output format %ux%u stride=%u slice=%u crop=(%u,%u) fmt=0x%x\n",
                       out_w, out_h, out_stride, out_slice_h, crop_left, crop_top, color_fmt);
                AMediaFormat_delete(ofmt);
            }
        } else if (out_idx >= 0) {
            if (info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) {
                output_eos = 1;
            }
            if (info.size > 0) {
                /* Wait for a free guest texture buffer. */
                pthread_mutex_lock(&s->mtx);
                while (!s->stop_req && s->v_free_count == 0) {
                    pthread_cond_wait(&s->v_free_cv, &s->mtx);
                }
                void *guest_buf = s->stop_req ? NULL : v_free_pop_locked(s);
                pthread_mutex_unlock(&s->mtx);

                if (guest_buf) {
                    size_t out_cap = 0;
                    uint8_t *out_ptr = AMediaCodec_getOutputBuffer(codec, (size_t)out_idx, &out_cap);
                    uint32_t w = out_w <= tr->raw_width ? out_w : tr->raw_width;
                    uint32_t h = out_h <= tr->raw_height ? out_h : tr->raw_height;
                    if (out_ptr && (size_t)info.offset < out_cap) {
                        copy_yuv_to_ps4_nv12(
                            (uint8_t *)guest_buf, s->v_buf_size,
                            out_ptr + info.offset, out_cap - (size_t)info.offset,
                            w, h, out_stride, out_slice_h, crop_left, crop_top, color_fmt);
                    }

                    const uint32_t aligned_w = align_up_u32(w, 16);
                    const uint32_t aligned_h = align_up_u32(h, 16);
                    const uint32_t pitch     = align_up_u32(w, 64);

                    AvVideoFrame vf;
                    memset(&vf, 0, sizeof(vf));
                    vf.buf = guest_buf;
                    vf.info.p_data = guest_buf;
                    vf.info.timestamp = info.presentationTimeUs > 0 ? (uint64_t)(info.presentationTimeUs / 1000) : 0;
                    vf.info.details.video.width = aligned_w;
                    vf.info.details.video.height = aligned_h;
                    vf.info.details.video.aspect_ratio = (float)w / (float)(h ? h : 1);
                    vf.info.details.video.framerate = tr->fps_num;
                    vf.info.details.video.crop_left_offset = 0;
                    vf.info.details.video.crop_right_offset = pitch - w;
                    vf.info.details.video.crop_top_offset = 0;
                    vf.info.details.video.crop_bottom_offset = aligned_h - h;
                    vf.info.details.video.pitch = pitch;
                    vf.info.details.video.luma_bit_depth = 8;
                    vf.info.details.video.chroma_bit_depth = 8;
                    vf.info.details.video.video_full_range_flag = 0;

                    pthread_mutex_lock(&s->mtx);
                    if (s->stop_req || s->v_ready_count >= MAX_VIDEO_BUFS) {
                        v_free_push_locked(s, guest_buf);
                    } else {
                        s->v_ready[s->v_ready_tail] = vf;
                        s->v_ready_tail = (s->v_ready_tail + 1) % MAX_VIDEO_BUFS;
                        s->v_ready_count++;
                        s->v_frames_decoded++;
                    }
                    pthread_mutex_unlock(&s->mtx);
                }
            }
            AMediaCodec_releaseOutputBuffer(codec, (size_t)out_idx, false);
        }
    }

    AMediaCodec_stop(codec);
    AMediaCodec_delete(codec);
    AMediaExtractor_delete(ex);

done:
    pthread_mutex_lock(&s->mtx);
    s->v_eof = 1;
    pthread_mutex_unlock(&s->mtx);
    printf("AvPlayer: video thread done (decoded=%llu)\n", (unsigned long long)s->v_frames_decoded);
    return NULL;
}

static void *audio_decoder_main(void *arg) {
    AvPlayerSlot *s = (AvPlayerSlot *)arg;
    const AvTrack *tr = &s->streams[s->audio_stream];

    int fd = open(s->host_path, O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "AvPlayer: audio thread cannot open %s (%d)\n", s->host_path, errno);
        goto done;
    }

    AMediaExtractor *ex = AMediaExtractor_new();
    if (!ex || AMediaExtractor_setDataSourceFd(ex, fd, 0, s->file_size) != AMEDIA_OK) {
        fprintf(stderr, "AvPlayer: audio AMediaExtractor_setDataSourceFd failed\n");
        if (ex) AMediaExtractor_delete(ex);
        close(fd);
        goto done;
    }
    close(fd);

    AMediaExtractor_selectTrack(ex, (size_t)tr->track_index);
    AMediaFormat *fmt = AMediaExtractor_getTrackFormat(ex, (size_t)tr->track_index);
    AMediaCodec *codec = AMediaCodec_createDecoderByType(tr->mime);
    if (!fmt || !codec) {
        fprintf(stderr, "AvPlayer: audio decoder create failed for %s\n", tr->mime);
        if (fmt) AMediaFormat_delete(fmt);
        if (codec) AMediaCodec_delete(codec);
        AMediaExtractor_delete(ex);
        goto done;
    }

    if (AMediaCodec_configure(codec, fmt, NULL, NULL, 0) != AMEDIA_OK) {
        fprintf(stderr, "AvPlayer: audio AMediaCodec_configure failed\n");
        AMediaFormat_delete(fmt);
        AMediaCodec_delete(codec);
        AMediaExtractor_delete(ex);
        goto done;
    }
    AMediaFormat_delete(fmt);

    if (AMediaCodec_start(codec) != AMEDIA_OK) {
        fprintf(stderr, "AvPlayer: audio AMediaCodec_start failed\n");
        AMediaCodec_delete(codec);
        AMediaExtractor_delete(ex);
        goto done;
    }

    uint16_t channels = tr->info.details.audio.channel_count ? tr->info.details.audio.channel_count : 2;
    uint32_t rate     = tr->info.details.audio.sample_rate ? tr->info.details.audio.sample_rate : 48000;
    int input_eos = 0, output_eos = 0;

    printf("AvPlayer: audio MediaCodec started (%s %u ch @ %u Hz)\n", tr->mime, channels, rate);

    while (!output_eos) {
        pthread_mutex_lock(&s->mtx);
        int stop = s->stop_req;
        pthread_mutex_unlock(&s->mtx);
        if (stop) break;

        if (!input_eos) {
            ssize_t in_idx = AMediaCodec_dequeueInputBuffer(codec, 5000);
            if (in_idx >= 0) {
                size_t in_cap = 0;
                uint8_t *in_buf = AMediaCodec_getInputBuffer(codec, (size_t)in_idx, &in_cap);
                ssize_t sample_sz = in_buf ? AMediaExtractor_readSampleData(ex, in_buf, in_cap) : -1;
                if (sample_sz < 0) {
                    if (s->looping) {
                        AMediaExtractor_seekTo(ex, 0, AMEDIAEXTRACTOR_SEEK_CLOSEST_SYNC);
                        sample_sz = in_buf ? AMediaExtractor_readSampleData(ex, in_buf, in_cap) : -1;
                    }
                    if (sample_sz < 0) {
                        AMediaCodec_queueInputBuffer(codec, (size_t)in_idx, 0, 0, 0,
                                                     AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM);
                        input_eos = 1;
                    }
                }
                if (sample_sz >= 0) {
                    int64_t pts = AMediaExtractor_getSampleTime(ex);
                    if (pts < 0) pts = 0;
                    AMediaCodec_queueInputBuffer(codec, (size_t)in_idx, 0, (size_t)sample_sz,
                                                 (uint64_t)pts, 0);
                    AMediaExtractor_advance(ex);
                }
            }
        }

        AMediaCodecBufferInfo info;
        memset(&info, 0, sizeof(info));
        ssize_t out_idx = AMediaCodec_dequeueOutputBuffer(codec, &info, 5000);
        if (out_idx == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
            AMediaFormat *ofmt = AMediaCodec_getOutputFormat(codec);
            if (ofmt) {
                int32_t v = 0;
                if (AMediaFormat_getInt32(ofmt, AMEDIAFORMAT_KEY_CHANNEL_COUNT, &v) && v > 0) channels = (uint16_t)v;
                if (AMediaFormat_getInt32(ofmt, AMEDIAFORMAT_KEY_SAMPLE_RATE, &v) && v > 0) rate = (uint32_t)v;
                AMediaFormat_delete(ofmt);
            }
        } else if (out_idx >= 0) {
            if (info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) {
                output_eos = 1;
            }
            if (info.size > 0) {
                size_t out_cap = 0;
                uint8_t *out_ptr = AMediaCodec_getOutputBuffer(codec, (size_t)out_idx, &out_cap);
                if (out_ptr && (size_t)info.offset < out_cap) {
                    size_t avail = out_cap - (size_t)info.offset;
                    size_t total = (size_t)info.size < avail ? (size_t)info.size : avail;
                    const uint32_t frame_bytes = (uint32_t)channels * sizeof(int16_t);
                    const size_t max_chunk = (size_t)AUDIO_MAX_SAMPLES * frame_bytes;
                    uint64_t base_ts_ms = info.presentationTimeUs > 0 ? (uint64_t)(info.presentationTimeUs / 1000) : 0;
                    size_t pos = 0;
                    uint64_t sample_off = 0;

                    while (pos < total) {
                        size_t chunk = total - pos;
                        if (chunk > max_chunk) chunk = max_chunk;
                        if (chunk > AUDIO_BUF_BYTES) chunk = AUDIO_BUF_BYTES;

                        pthread_mutex_lock(&s->mtx);
                        while (!s->stop_req && s->a_free_count == 0) {
                            pthread_cond_wait(&s->a_free_cv, &s->mtx);
                        }
                        void *guest_buf = s->stop_req ? NULL : a_free_pop_locked(s);
                        pthread_mutex_unlock(&s->mtx);
                        if (!guest_buf) break;

                        memcpy(guest_buf, out_ptr + info.offset + pos, chunk);

                        AvAudioFrame af;
                        memset(&af, 0, sizeof(af));
                        af.buf = guest_buf;
                        af.info.p_data = (uint8_t *)guest_buf;
                        af.info.timestamp = base_ts_ms + (rate ? (sample_off * 1000u) / rate : 0);
                        af.info.details.audio.channel_count = channels;
                        af.info.details.audio.sample_rate = rate;
                        af.info.details.audio.size = (uint32_t)chunk;

                        pthread_mutex_lock(&s->mtx);
                        if (s->stop_req || s->a_ready_count >= MAX_AUDIO_BUFS) {
                            a_free_push_locked(s, guest_buf);
                        } else {
                            s->a_ready[s->a_ready_tail] = af;
                            s->a_ready_tail = (s->a_ready_tail + 1) % MAX_AUDIO_BUFS;
                            s->a_ready_count++;
                            s->a_frames_decoded++;
                        }
                        pthread_mutex_unlock(&s->mtx);

                        pos += chunk;
                        if (frame_bytes) sample_off += chunk / frame_bytes;
                    }
                }
            }
            AMediaCodec_releaseOutputBuffer(codec, (size_t)out_idx, false);
        }
    }

    AMediaCodec_stop(codec);
    AMediaCodec_delete(codec);
    AMediaExtractor_delete(ex);

done:
    pthread_mutex_lock(&s->mtx);
    s->a_eof = 1;
    pthread_mutex_unlock(&s->mtx);
    printf("AvPlayer: audio thread done (decoded=%llu)\n", (unsigned long long)s->a_frames_decoded);
    return NULL;
}

static int av_probe_source(AvPlayerSlot *s, const char *host, int64_t file_size) {
    int fd = open(host, O_RDONLY);
    AMediaExtractor *ex = fd >= 0 ? AMediaExtractor_new() : NULL;
    if (fd < 0 || !ex || AMediaExtractor_setDataSourceFd(ex, fd, 0, file_size) != AMEDIA_OK) {
        fprintf(stderr, "AvPlayer: AMediaExtractor failed for %s -> fallback skip\n", host);
        if (ex) AMediaExtractor_delete(ex);
        if (fd >= 0) close(fd);
        return -1;
    }
    close(fd);
    size_t ntracks = AMediaExtractor_getTrackCount(ex);
    pthread_mutex_lock(&s->mtx);
    snprintf(s->host_path, sizeof(s->host_path), "%s", host);
    s->file_size = file_size;
    s->stream_count = 0;
    s->video_stream = -1;
    s->audio_stream = -1;
    s->duration_ms = 0;

    for (size_t i = 0; i < ntracks && s->stream_count < MAX_STREAMS; ++i) {
        AMediaFormat *f = AMediaExtractor_getTrackFormat(ex, i);
        if (!f) continue;
        const char *mime = NULL;
        if (!AMediaFormat_getString(f, AMEDIAFORMAT_KEY_MIME, &mime) || !mime) {
            AMediaFormat_delete(f);
            continue;
        }
        int is_v = !strncmp(mime, "video/", 6);
        int is_a = !strncmp(mime, "audio/", 6);
        if (!is_v && !is_a) {
            AMediaFormat_delete(f);
            continue;
        }
        AvTrack *tr = &s->streams[s->stream_count];
        memset(tr, 0, sizeof(*tr));
        tr->track_index = (int)i;
        snprintf(tr->mime, sizeof(tr->mime), "%s", mime);
        int64_t dur_us = 0;
        if (AMediaFormat_getInt64(f, AMEDIAFORMAT_KEY_DURATION, &dur_us) && dur_us > 0) {
            tr->info.duration = (uint64_t)(dur_us / 1000);
            if (tr->info.duration > s->duration_ms) s->duration_ms = tr->info.duration;
        }
        const char *lang = NULL;
        AMediaFormat_getString(f, AMEDIAFORMAT_KEY_LANGUAGE, &lang);
        if (is_v) {
            int32_t w = 0, h = 0, fps = 30;
            AMediaFormat_getInt32(f, AMEDIAFORMAT_KEY_WIDTH, &w);
            AMediaFormat_getInt32(f, AMEDIAFORMAT_KEY_HEIGHT, &h);
            AMediaFormat_getInt32(f, AMEDIAFORMAT_KEY_FRAME_RATE, &fps);
            tr->raw_width  = w > 0 ? (uint32_t)w : 1280;
            tr->raw_height = h > 0 ? (uint32_t)h : 720;
            tr->fps_num    = fps > 0 ? (uint32_t)fps * 100u : 3000u;
            tr->info.type = AVPLAYER_STREAM_VIDEO;
            tr->info.details.video.width  = align_up_u32(tr->raw_width, 16);
            tr->info.details.video.height = align_up_u32(tr->raw_height, 16);
            tr->info.details.video.aspect_ratio = (float)tr->raw_width / (float)tr->raw_height;
            if (lang) memcpy(tr->info.details.video.language_code, lang, strnlen(lang, 3));
            printf("AvPlayer: stream[%d] VIDEO %s %ux%u (%u fps, %llu ms)\n",
                   s->stream_count, mime, tr->raw_width, tr->raw_height,
                   tr->fps_num / 100u, (unsigned long long)tr->info.duration);
        } else {
            int32_t ch = 2, sr = 48000;
            AMediaFormat_getInt32(f, AMEDIAFORMAT_KEY_CHANNEL_COUNT, &ch);
            AMediaFormat_getInt32(f, AMEDIAFORMAT_KEY_SAMPLE_RATE, &sr);
            tr->info.type = AVPLAYER_STREAM_AUDIO;
            tr->info.details.audio.channel_count = ch > 0 ? (uint16_t)ch : 2;
            tr->info.details.audio.sample_rate   = sr > 0 ? (uint32_t)sr : 48000;
            tr->info.details.audio.size = 0;
            if (lang) memcpy(tr->info.details.audio.language_code, lang, strnlen(lang, 3));
            printf("AvPlayer: stream[%d] AUDIO %s %u ch @ %u Hz (%llu ms)\n",
                   s->stream_count, mime, tr->info.details.audio.channel_count,
                   tr->info.details.audio.sample_rate, (unsigned long long)tr->info.duration);
        }
        s->stream_count++;
        AMediaFormat_delete(f);
    }
    int found = s->stream_count;
    pthread_mutex_unlock(&s->mtx);
    AMediaExtractor_delete(ex);
    return found > 0 ? 0 : -1;
}

#elif defined(DCP_AVPLAYER_FFMPEG)

static void copy_avframe_to_ps4_nv12(uint8_t *dst, uint32_t dst_size,
                                     const AVFrame *frame, uint32_t w, uint32_t h,
                                     struct SwsContext **sws_ptr) {
    const uint32_t dst_pitch = align_up_u32(w, 64);
    const uint32_t dst_h     = align_up_u32(h, 16);
    const uint64_t written   = (uint64_t)dst_pitch * dst_h * 3 / 2;
    if (written > dst_size) return;

    dcpgpu_invalidate_memory((uintptr_t)dst, written);

    uint8_t *y_dst  = dst;
    uint8_t *uv_dst = dst + (size_t)dst_pitch * dst_h;
    const uint32_t ch     = h / 2;
    const uint32_t cw     = w / 2;
    const uint32_t dst_ch = dst_h / 2;

    if (frame->format == AV_PIX_FMT_YUV420P || frame->format == AV_PIX_FMT_YUVJ420P) {
        for (uint32_t y = 0; y < h; ++y) {
            memcpy(y_dst + (size_t)y * dst_pitch,
                   frame->data[0] + (size_t)y * (size_t)frame->linesize[0], w);
        }
        for (uint32_t y = 0; y < ch; ++y) {
            const uint8_t *u_row = frame->data[1] + (size_t)y * (size_t)frame->linesize[1];
            const uint8_t *v_row = frame->data[2] + (size_t)y * (size_t)frame->linesize[2];
            uint8_t *out = uv_dst + (size_t)y * dst_pitch;
            for (uint32_t x = 0; x < cw; ++x) {
                out[x * 2 + 0] = u_row[x];
                out[x * 2 + 1] = v_row[x];
            }
        }
    } else if (frame->format == AV_PIX_FMT_NV12) {
        for (uint32_t y = 0; y < h; ++y) {
            memcpy(y_dst + (size_t)y * dst_pitch,
                   frame->data[0] + (size_t)y * (size_t)frame->linesize[0], w);
        }
        for (uint32_t y = 0; y < ch; ++y) {
            memcpy(uv_dst + (size_t)y * dst_pitch,
                   frame->data[1] + (size_t)y * (size_t)frame->linesize[1], w);
        }
    } else {
        *sws_ptr = sws_getCachedContext(*sws_ptr, frame->width, frame->height, (enum AVPixelFormat)frame->format,
                                        (int)w, (int)h, AV_PIX_FMT_NV12, SWS_BILINEAR, NULL, NULL, NULL);
        if (*sws_ptr) {
            uint8_t *dst_planes[4] = {y_dst, uv_dst, NULL, NULL};
            int dst_lines[4] = {(int)dst_pitch, (int)dst_pitch, 0, 0};
            sws_scale(*sws_ptr, (const uint8_t *const *)frame->data, frame->linesize, 0, frame->height,
                      dst_planes, dst_lines);
        }
    }

    for (uint32_t y = h; y < dst_h; ++y) {
        memcpy(y_dst + (size_t)y * dst_pitch, y_dst + (size_t)(h - 1) * dst_pitch, w);
    }
    for (uint32_t y = ch; y < dst_ch; ++y) {
        memcpy(uv_dst + (size_t)y * dst_pitch, uv_dst + (size_t)(ch - 1) * dst_pitch, w);
    }

    dcpgpu_invalidate_memory((uintptr_t)dst, written);
}

static void *video_decoder_main(void *arg) {
    AvPlayerSlot *s = (AvPlayerSlot *)arg;
    const AvTrack *tr = &s->streams[s->video_stream];

    AVFormatContext *fc = NULL;
    AVCodecContext *cc = NULL;
    AVFrame *frame = NULL;
    AVPacket *pkt = NULL;
    struct SwsContext *sws = NULL;

    if (avformat_open_input(&fc, s->host_path, NULL, NULL) < 0 ||
        avformat_find_stream_info(fc, NULL) < 0 ||
        tr->track_index < 0 || (unsigned)tr->track_index >= fc->nb_streams) {
        fprintf(stderr, "AvPlayer: FFmpeg video cannot open %s\n", s->host_path);
        goto done;
    }

    AVStream *vst = fc->streams[tr->track_index];
    const AVCodec *dec = avcodec_find_decoder(vst->codecpar->codec_id);
    if (!dec) {
        fprintf(stderr, "AvPlayer: FFmpeg no video decoder for codec_id=%d\n", vst->codecpar->codec_id);
        goto done;
    }
    cc = avcodec_alloc_context3(dec);
    if (!cc || avcodec_parameters_to_context(cc, vst->codecpar) < 0) goto done;
    cc->thread_count = 4;
    if (avcodec_open2(cc, dec, NULL) < 0) goto done;

    frame = av_frame_alloc();
    pkt   = av_packet_alloc();
    if (!frame || !pkt) goto done;

    printf("AvPlayer: video FFmpeg started (%s %ux%u)\n", dec->name, tr->raw_width, tr->raw_height);

    int flushing = 0;
    for (;;) {
        pthread_mutex_lock(&s->mtx);
        int stop = s->stop_req;
        pthread_mutex_unlock(&s->mtx);
        if (stop) break;

        if (!flushing) {
            int r = av_read_frame(fc, pkt);
            if (r < 0) {
                if (s->looping) {
                    av_seek_frame(fc, tr->track_index, 0, AVSEEK_FLAG_BACKWARD);
                    avcodec_flush_buffers(cc);
                    continue;
                }
                avcodec_send_packet(cc, NULL);
                flushing = 1;
            } else {
                if (pkt->stream_index == tr->track_index) {
                    avcodec_send_packet(cc, pkt);
                }
                av_packet_unref(pkt);
            }
        }

        int got_any = 0;
        while (avcodec_receive_frame(cc, frame) == 0) {
            got_any = 1;
            pthread_mutex_lock(&s->mtx);
            while (!s->stop_req && s->v_free_count == 0) {
                pthread_cond_wait(&s->v_free_cv, &s->mtx);
            }
            void *guest_buf = s->stop_req ? NULL : v_free_pop_locked(s);
            pthread_mutex_unlock(&s->mtx);
            if (!guest_buf) break;

            uint32_t w = (uint32_t)frame->width;
            uint32_t h = (uint32_t)frame->height;
            if (w > tr->raw_width)  w = tr->raw_width;
            if (h > tr->raw_height) h = tr->raw_height;
            copy_avframe_to_ps4_nv12((uint8_t *)guest_buf, s->v_buf_size, frame, w, h, &sws);

            int64_t pts = frame->best_effort_timestamp;
            uint64_t ts_ms = (pts != AV_NOPTS_VALUE && pts > 0)
                                 ? (uint64_t)((double)pts * av_q2d(vst->time_base) * 1000.0)
                                 : 0;

            const uint32_t aligned_w = align_up_u32(w, 16);
            const uint32_t aligned_h = align_up_u32(h, 16);
            const uint32_t pitch     = align_up_u32(w, 64);

            AvVideoFrame vf;
            memset(&vf, 0, sizeof(vf));
            vf.buf = guest_buf;
            vf.info.p_data = guest_buf;
            vf.info.timestamp = ts_ms;
            vf.info.details.video.width = aligned_w;
            vf.info.details.video.height = aligned_h;
            vf.info.details.video.aspect_ratio = (float)w / (float)(h ? h : 1);
            vf.info.details.video.framerate = tr->fps_num;
            vf.info.details.video.crop_left_offset = 0;
            vf.info.details.video.crop_right_offset = pitch - w;
            vf.info.details.video.crop_top_offset = 0;
            vf.info.details.video.crop_bottom_offset = aligned_h - h;
            vf.info.details.video.pitch = pitch;
            vf.info.details.video.luma_bit_depth = 8;
            vf.info.details.video.chroma_bit_depth = 8;
            vf.info.details.video.video_full_range_flag = 0;

            pthread_mutex_lock(&s->mtx);
            if (s->stop_req || s->v_ready_count >= MAX_VIDEO_BUFS) {
                v_free_push_locked(s, guest_buf);
            } else {
                s->v_ready[s->v_ready_tail] = vf;
                s->v_ready_tail = (s->v_ready_tail + 1) % MAX_VIDEO_BUFS;
                s->v_ready_count++;
                s->v_frames_decoded++;
            }
            pthread_mutex_unlock(&s->mtx);
            av_frame_unref(frame);
        }
        if (flushing && !got_any) break;
    }

done:
    if (sws)   sws_freeContext(sws);
    if (pkt)   av_packet_free(&pkt);
    if (frame) av_frame_free(&frame);
    if (cc)    avcodec_free_context(&cc);
    if (fc)    avformat_close_input(&fc);

    pthread_mutex_lock(&s->mtx);
    s->v_eof = 1;
    pthread_mutex_unlock(&s->mtx);
    printf("AvPlayer: video FFmpeg thread done (decoded=%llu)\n", (unsigned long long)s->v_frames_decoded);
    return NULL;
}

static void *audio_decoder_main(void *arg) {
    AvPlayerSlot *s = (AvPlayerSlot *)arg;
    const AvTrack *tr = &s->streams[s->audio_stream];

    AVFormatContext *fc = NULL;
    AVCodecContext *cc = NULL;
    AVFrame *frame = NULL;
    AVPacket *pkt = NULL;
    SwrContext *swr = NULL;
    uint8_t *pcm_tmp = NULL;
    size_t pcm_tmp_cap = 0;

    if (avformat_open_input(&fc, s->host_path, NULL, NULL) < 0 ||
        avformat_find_stream_info(fc, NULL) < 0 ||
        tr->track_index < 0 || (unsigned)tr->track_index >= fc->nb_streams) {
        fprintf(stderr, "AvPlayer: FFmpeg audio cannot open %s\n", s->host_path);
        goto done;
    }

    AVStream *ast = fc->streams[tr->track_index];
    const AVCodec *dec = avcodec_find_decoder(ast->codecpar->codec_id);
    if (!dec) {
        fprintf(stderr, "AvPlayer: FFmpeg no audio decoder for codec_id=%d\n", ast->codecpar->codec_id);
        goto done;
    }
    cc = avcodec_alloc_context3(dec);
    if (!cc || avcodec_parameters_to_context(cc, ast->codecpar) < 0) goto done;
    if (avcodec_open2(cc, dec, NULL) < 0) goto done;

    frame = av_frame_alloc();
    pkt   = av_packet_alloc();
    if (!frame || !pkt) goto done;

#if LIBAVUTIL_VERSION_MAJOR >= 58
    uint16_t channels = (uint16_t)(cc->ch_layout.nb_channels > 0 ? cc->ch_layout.nb_channels : 2);
#else
    uint16_t channels = (uint16_t)(cc->channels > 0 ? cc->channels : 2);
#endif
    uint32_t rate = cc->sample_rate > 0 ? (uint32_t)cc->sample_rate : 48000;

#if LIBAVUTIL_VERSION_MAJOR >= 58
    if (swr_alloc_set_opts2(&swr, &cc->ch_layout, AV_SAMPLE_FMT_S16, (int)rate,
                            &cc->ch_layout, cc->sample_fmt, cc->sample_rate, 0, NULL) < 0 ||
        !swr || swr_init(swr) < 0) {
        fprintf(stderr, "AvPlayer: FFmpeg swr_init failed\n");
        goto done;
    }
#else
    int64_t ch_layout = cc->channel_layout ? (int64_t)cc->channel_layout : av_get_default_channel_layout(channels);
    swr = swr_alloc_set_opts(NULL, ch_layout, AV_SAMPLE_FMT_S16, (int)rate,
                             ch_layout, cc->sample_fmt, cc->sample_rate, 0, NULL);
    if (!swr || swr_init(swr) < 0) {
        fprintf(stderr, "AvPlayer: FFmpeg swr_init failed\n");
        goto done;
    }
#endif

    printf("AvPlayer: audio FFmpeg started (%s %u ch @ %u Hz)\n", dec->name, channels, rate);

    int flushing = 0;
    for (;;) {
        pthread_mutex_lock(&s->mtx);
        int stop = s->stop_req;
        pthread_mutex_unlock(&s->mtx);
        if (stop) break;

        if (!flushing) {
            int r = av_read_frame(fc, pkt);
            if (r < 0) {
                if (s->looping) {
                    av_seek_frame(fc, tr->track_index, 0, AVSEEK_FLAG_BACKWARD);
                    avcodec_flush_buffers(cc);
                    continue;
                }
                avcodec_send_packet(cc, NULL);
                flushing = 1;
            } else {
                if (pkt->stream_index == tr->track_index) {
                    avcodec_send_packet(cc, pkt);
                }
                av_packet_unref(pkt);
            }
        }

        int got_any = 0;
        while (avcodec_receive_frame(cc, frame) == 0) {
            got_any = 1;
            const uint32_t frame_bytes = (uint32_t)channels * sizeof(int16_t);
            const size_t need_bytes = (size_t)frame->nb_samples * frame_bytes;
            if (need_bytes > pcm_tmp_cap) {
                uint8_t *nb = (uint8_t *)realloc(pcm_tmp, need_bytes);
                if (!nb) break;
                pcm_tmp = nb;
                pcm_tmp_cap = need_bytes;
            }
            uint8_t *out_planes[1] = {pcm_tmp};
            int out_samples = swr_convert(swr, out_planes, frame->nb_samples,
                                          (const uint8_t **)frame->extended_data, frame->nb_samples);
            if (out_samples > 0) {
                int64_t pts = frame->best_effort_timestamp;
                uint64_t base_ts_ms = (pts != AV_NOPTS_VALUE && pts > 0)
                                          ? (uint64_t)((double)pts * av_q2d(ast->time_base) * 1000.0)
                                          : 0;
                const size_t total = (size_t)out_samples * frame_bytes;
                const size_t max_chunk = (size_t)AUDIO_MAX_SAMPLES * frame_bytes;
                size_t pos = 0;
                uint64_t sample_off = 0;

                while (pos < total) {
                    size_t chunk = total - pos;
                    if (chunk > max_chunk) chunk = max_chunk;
                    if (chunk > AUDIO_BUF_BYTES) chunk = AUDIO_BUF_BYTES;

                    pthread_mutex_lock(&s->mtx);
                    while (!s->stop_req && s->a_free_count == 0) {
                        pthread_cond_wait(&s->a_free_cv, &s->mtx);
                    }
                    void *guest_buf = s->stop_req ? NULL : a_free_pop_locked(s);
                    pthread_mutex_unlock(&s->mtx);
                    if (!guest_buf) break;

                    memcpy(guest_buf, pcm_tmp + pos, chunk);

                    AvAudioFrame af;
                    memset(&af, 0, sizeof(af));
                    af.buf = guest_buf;
                    af.info.p_data = (uint8_t *)guest_buf;
                    af.info.timestamp = base_ts_ms + (rate ? (sample_off * 1000u) / rate : 0);
                    af.info.details.audio.channel_count = channels;
                    af.info.details.audio.sample_rate = rate;
                    af.info.details.audio.size = (uint32_t)chunk;

                    pthread_mutex_lock(&s->mtx);
                    if (s->stop_req || s->a_ready_count >= MAX_AUDIO_BUFS) {
                        a_free_push_locked(s, guest_buf);
                    } else {
                        s->a_ready[s->a_ready_tail] = af;
                        s->a_ready_tail = (s->a_ready_tail + 1) % MAX_AUDIO_BUFS;
                        s->a_ready_count++;
                        s->a_frames_decoded++;
                    }
                    pthread_mutex_unlock(&s->mtx);

                    pos += chunk;
                    if (frame_bytes) sample_off += chunk / frame_bytes;
                }
            }
            av_frame_unref(frame);
        }
        if (flushing && !got_any) break;
    }

done:
    free(pcm_tmp);
    if (swr)   swr_free(&swr);
    if (pkt)   av_packet_free(&pkt);
    if (frame) av_frame_free(&frame);
    if (cc)    avcodec_free_context(&cc);
    if (fc)    avformat_close_input(&fc);

    pthread_mutex_lock(&s->mtx);
    s->a_eof = 1;
    pthread_mutex_unlock(&s->mtx);
    printf("AvPlayer: audio FFmpeg thread done (decoded=%llu)\n", (unsigned long long)s->a_frames_decoded);
    return NULL;
}

static int av_probe_source(AvPlayerSlot *s, const char *host, int64_t file_size) {
    AVFormatContext *fc = NULL;
    if (avformat_open_input(&fc, host, NULL, NULL) < 0 || avformat_find_stream_info(fc, NULL) < 0) {
        fprintf(stderr, "AvPlayer: FFmpeg failed to open %s -> fallback skip\n", host);
        if (fc) avformat_close_input(&fc);
        return -1;
    }

    pthread_mutex_lock(&s->mtx);
    snprintf(s->host_path, sizeof(s->host_path), "%s", host);
    s->file_size = file_size;
    s->stream_count = 0;
    s->video_stream = -1;
    s->audio_stream = -1;
    s->duration_ms = (fc->duration > 0 && fc->duration != AV_NOPTS_VALUE)
                         ? (uint64_t)(fc->duration / (AV_TIME_BASE / 1000))
                         : 0;

    for (unsigned i = 0; i < fc->nb_streams && s->stream_count < MAX_STREAMS; ++i) {
        AVStream *st = fc->streams[i];
        AVCodecParameters *par = st->codecpar;
        int is_v = (par->codec_type == AVMEDIA_TYPE_VIDEO);
        int is_a = (par->codec_type == AVMEDIA_TYPE_AUDIO);
        if (!is_v && !is_a) continue;

        AvTrack *tr = &s->streams[s->stream_count];
        memset(tr, 0, sizeof(*tr));
        tr->track_index = (int)i;
        const char *cname = avcodec_get_name(par->codec_id);
        snprintf(tr->mime, sizeof(tr->mime), "%s", cname ? cname : "unknown");
        if (st->duration > 0 && st->duration != AV_NOPTS_VALUE) {
            tr->info.duration = (uint64_t)((double)st->duration * av_q2d(st->time_base) * 1000.0);
            if (tr->info.duration > s->duration_ms) s->duration_ms = tr->info.duration;
        } else {
            tr->info.duration = s->duration_ms;
        }
        AVDictionaryEntry *lang_tag = av_dict_get(st->metadata, "language", NULL, 0);
        const char *lang = lang_tag ? lang_tag->value : NULL;

        if (is_v) {
            double fps = (st->avg_frame_rate.den > 0 && st->avg_frame_rate.num > 0)
                             ? av_q2d(st->avg_frame_rate)
                             : 30.0;
            tr->raw_width  = par->width  > 0 ? (uint32_t)par->width  : 1280;
            tr->raw_height = par->height > 0 ? (uint32_t)par->height : 720;
            tr->fps_num    = (uint32_t)(fps * 100.0 + 0.5);
            if (tr->fps_num == 0) tr->fps_num = 3000u;
            tr->info.type = AVPLAYER_STREAM_VIDEO;
            tr->info.details.video.width  = align_up_u32(tr->raw_width, 16);
            tr->info.details.video.height = align_up_u32(tr->raw_height, 16);
            tr->info.details.video.aspect_ratio = (float)tr->raw_width / (float)tr->raw_height;
            if (lang) memcpy(tr->info.details.video.language_code, lang, strnlen(lang, 3));
            printf("AvPlayer: stream[%d] VIDEO %s %ux%u (%u fps, %llu ms)\n",
                   s->stream_count, tr->mime, tr->raw_width, tr->raw_height,
                   tr->fps_num / 100u, (unsigned long long)tr->info.duration);
        } else {
#if LIBAVUTIL_VERSION_MAJOR >= 58
            int ch = par->ch_layout.nb_channels;
#else
            int ch = par->channels;
#endif
            int sr = par->sample_rate;
            tr->info.type = AVPLAYER_STREAM_AUDIO;
            tr->info.details.audio.channel_count = ch > 0 ? (uint16_t)ch : 2;
            tr->info.details.audio.sample_rate   = sr > 0 ? (uint32_t)sr : 48000;
            tr->info.details.audio.size = 0;
            if (lang) memcpy(tr->info.details.audio.language_code, lang, strnlen(lang, 3));
            printf("AvPlayer: stream[%d] AUDIO %s %u ch @ %u Hz (%llu ms)\n",
                   s->stream_count, tr->mime, tr->info.details.audio.channel_count,
                   tr->info.details.audio.sample_rate, (unsigned long long)tr->info.duration);
        }
        s->stream_count++;
    }
    int found = s->stream_count;
    pthread_mutex_unlock(&s->mtx);
    avformat_close_input(&fc);
    return found > 0 ? 0 : -1;
}
#endif /* __ANDROID__ / DCP_AVPLAYER_FFMPEG */

static void stop_and_free_buffers(AvPlayerSlot *s, int emit_stop) {
    pthread_t vt = 0, at = 0;
    int join_v = 0, join_a = 0;
    void *v_allocs[MAX_VIDEO_BUFS];
    void *a_allocs[MAX_AUDIO_BUFS];
    int v_n = 0, a_n = 0;
    void *mem_obj = NULL, *dealloc_tex = NULL, *dealloc = NULL;
    void *ev_cb = NULL, *ev_obj = NULL;
    int should_emit = 0;
    uint64_t v_shown = 0, a_shown = 0;

    pthread_mutex_lock(&s->mtx);
    s->stop_req = 1;
    pthread_cond_broadcast(&s->v_free_cv);
    pthread_cond_broadcast(&s->a_free_cv);
    if (s->v_thread_running) { vt = s->v_thread; join_v = 1; s->v_thread_running = 0; }
    if (s->a_thread_running) { at = s->a_thread; join_a = 1; s->a_thread_running = 0; }
    pthread_mutex_unlock(&s->mtx);

    if (join_v) pthread_join(vt, NULL);
    if (join_a) pthread_join(at, NULL);

    pthread_mutex_lock(&s->mtx);
    v_shown = s->v_frames_shown;
    a_shown = s->a_frames_shown;
    v_n = s->v_alloc_count;
    for (int i = 0; i < v_n; ++i) v_allocs[i] = s->v_allocs[i];
    a_n = s->a_alloc_count;
    for (int i = 0; i < a_n; ++i) a_allocs[i] = s->a_allocs[i];
    s->v_alloc_count = 0;
    s->a_alloc_count = 0;
    s->v_free_head = s->v_free_tail = s->v_free_count = 0;
    s->v_ready_head = s->v_ready_tail = s->v_ready_count = 0;
    s->a_free_head = s->a_free_tail = s->a_free_count = 0;
    s->a_ready_head = s->a_ready_tail = s->a_ready_count = 0;
    s->v_current = NULL;
    s->a_current = NULL;
    s->playing = 0;
    s->paused = 0;
    s->v_eof = 0;
    s->a_eof = 0;
    s->stop_req = 0;
    s->has_audio_clock = 0;
    s->paused_total_ns = 0;

    mem_obj     = s->init.memory_replacement.object_ptr;
    dealloc_tex = s->init.memory_replacement.deallocate_texture;
    dealloc     = s->init.memory_replacement.deallocate;
    if (emit_stop && !s->eof_stop_sent) {
        s->eof_stop_sent = 1;
        should_emit = 1;
        ev_cb  = s->init.event_replacement.event_callback;
        ev_obj = s->init.event_replacement.object_ptr;
    }
    pthread_mutex_unlock(&s->mtx);

    /* Free guest buffers back to DS2 on the calling (game) thread. */
    for (int i = 0; i < v_n; ++i) {
        if (v_allocs[i] && dealloc_tex)
            guest_exec_call2((uintptr_t)dealloc_tex, (uintptr_t)mem_obj, (uintptr_t)v_allocs[i]);
    }
    for (int i = 0; i < a_n; ++i) {
        if (a_allocs[i] && dealloc)
            guest_exec_call2((uintptr_t)dealloc, (uintptr_t)mem_obj, (uintptr_t)a_allocs[i]);
    }
    if (v_shown || a_shown) {
        printf("AvPlayer: stopped (video_shown=%llu, audio_shown=%llu)\n",
               (unsigned long long)v_shown, (unsigned long long)a_shown);
    }
    if (should_emit) {
        emit_event_raw(ev_cb, ev_obj, AVPLAYER_STATE_STOP);
    }
}

static int start_playback(AvPlayerSlot *s) {
    /* Allocate guest video/audio buffers on the calling (game) thread before spawning decoders. */
    pthread_mutex_lock(&s->mtx);
    if (s->stub_mode) {
        pthread_mutex_unlock(&s->mtx);
        return 0;
    }
    if (s->playing) {
        pthread_mutex_unlock(&s->mtx);
        stop_and_free_buffers(s, 0);
        pthread_mutex_lock(&s->mtx);
    }
    int vs = s->video_stream;
    int as = s->audio_stream;
    if (vs < 0 && as < 0) {
        pthread_mutex_unlock(&s->mtx);
        return -1;
    }
    int req_vbufs = s->init.num_output_video_framebuffers;
    if (req_vbufs < 2) req_vbufs = 2;
    if (req_vbufs > MAX_VIDEO_BUFS) req_vbufs = MAX_VIDEO_BUFS;
    uint32_t v_size = 0;
    if (vs >= 0) {
        uint32_t pitch = align_up_u32(s->streams[vs].raw_width, 64);
        uint32_t ah    = align_up_u32(s->streams[vs].raw_height, 16);
        v_size = pitch * ah * 3 / 2;
    }
    void *mem_obj   = s->init.memory_replacement.object_ptr;
    void *alloc_tex = s->init.memory_replacement.allocate_texture;
    void *alloc_mem = s->init.memory_replacement.allocate;
    pthread_mutex_unlock(&s->mtx);

    void *v_bufs[MAX_VIDEO_BUFS];
    int v_count = 0;
    if (vs >= 0 && alloc_tex && v_size > 0) {
        for (int i = 0; i < req_vbufs; ++i) {
            void *p = (void *)(uintptr_t)guest_exec_call4((uintptr_t)alloc_tex, (uintptr_t)mem_obj, 0x100, v_size, 0);
            if (!p) break;
            v_bufs[v_count++] = p;
        }
        if (v_count == 0) {
            fprintf(stderr, "AvPlayer: guest allocate_texture failed (size=%u)\n", v_size);
            return -1;
        }
    }

    int req_abufs = req_vbufs * 2;
    if (req_abufs > MAX_AUDIO_BUFS) req_abufs = MAX_AUDIO_BUFS;
    void *a_bufs[MAX_AUDIO_BUFS];
    int a_count = 0;
    if (as >= 0 && alloc_mem) {
        for (int i = 0; i < req_abufs; ++i) {
            void *p = (void *)(uintptr_t)guest_exec_call4((uintptr_t)alloc_mem, (uintptr_t)mem_obj, 0x10, AUDIO_BUF_BYTES, 0);
            if (!p) break;
            a_bufs[a_count++] = p;
        }
    }

    void *ev_cb = NULL, *ev_obj = NULL;
    pthread_mutex_lock(&s->mtx);
    s->v_buf_size = v_size;
    s->v_alloc_count = v_count;
    s->v_free_head = s->v_free_tail = s->v_free_count = 0;
    s->v_ready_head = s->v_ready_tail = s->v_ready_count = 0;
    s->v_current = NULL;
    for (int i = 0; i < v_count; ++i) {
        s->v_allocs[i] = v_bufs[i];
        v_free_push_locked(s, v_bufs[i]);
    }
    s->a_alloc_count = a_count;
    s->a_free_head = s->a_free_tail = s->a_free_count = 0;
    s->a_ready_head = s->a_ready_tail = s->a_ready_count = 0;
    s->a_current = NULL;
    for (int i = 0; i < a_count; ++i) {
        s->a_allocs[i] = a_bufs[i];
        a_free_push_locked(s, a_bufs[i]);
    }
    s->v_eof = (vs < 0 || v_count == 0);
    s->a_eof = (as < 0 || a_count == 0);
    s->v_frames_decoded = s->v_frames_shown = 0;
    s->a_frames_decoded = s->a_frames_shown = 0;
    s->stop_req = 0;
    s->eof_stop_sent = 0;
    s->paused = 0;
    s->paused_total_ns = 0;
    s->has_audio_clock = 0;
    s->start_ns = now_ns();
    s->playing = 1;

    if (vs >= 0 && v_count > 0) {
        if (pthread_create(&s->v_thread, NULL, video_decoder_main, s) == 0) s->v_thread_running = 1;
        else s->v_eof = 1;
    }
    if (as >= 0 && a_count > 0) {
        if (pthread_create(&s->a_thread, NULL, audio_decoder_main, s) == 0) s->a_thread_running = 1;
        else s->a_eof = 1;
    }
    ev_cb  = s->init.event_replacement.event_callback;
    ev_obj = s->init.event_replacement.object_ptr;
    pthread_mutex_unlock(&s->mtx);

    emit_event_raw(ev_cb, ev_obj, AVPLAYER_STATE_PLAY);
    return 0;
}

static uint64_t current_time_locked(const AvPlayerSlot *s) {
    if (!s->playing) return 0;
    uint64_t cur_ns = s->paused ? s->pause_start_ns : now_ns();
    if (s->audio_stream >= 0 && s->has_audio_clock) {
        int64_t delta_ns = (int64_t)(cur_ns - s->last_audio_clock_ns) - (int64_t)s->paused_total_ns;
        if (delta_ns < 0) delta_ns = 0;
        return s->last_audio_ts_ms + (uint64_t)delta_ns / 1000000u;
    }
    int64_t elapsed_ns = (int64_t)(cur_ns - s->start_ns) - (int64_t)s->paused_total_ns;
    if (elapsed_ns <= 0) return 0;
    uint64_t ms = (uint64_t)elapsed_ns / 1000000u;
    if (s->duration_ms && ms > s->duration_ms) ms = s->duration_ms;
    return ms;
}

static int is_stream_alive_locked(const AvPlayerSlot *s) {
    if (!s->playing || s->stub_mode) return 0;
    int v_alive = (s->video_stream >= 0) && (!s->v_eof || s->v_ready_count > 0);
    int a_alive = (s->audio_stream >= 0) && (!s->a_eof || s->a_ready_count > 0);
    return v_alive || a_alive;
}

static ABI void *av_init(const uint8_t *init_data) {
    static int seen;
    pthread_mutex_lock(&g_slots_lock);
    ++calls_init;
#ifdef __ANDROID__
    log_once(&seen, "sceAvPlayerInit", "Android MediaCodec");
#else
    log_once(&seen, "sceAvPlayerInit", "FFmpeg");
#endif
    AvPlayerSlot *slot = NULL;
    for (int i = 0; i < MAX_PLAYERS; ++i) {
        if (!players[i].in_use) {
            memset(&players[i], 0, sizeof(players[i]));
            pthread_mutex_init(&players[i].mtx, NULL);
            pthread_cond_init(&players[i].v_free_cv, NULL);
            pthread_cond_init(&players[i].a_free_cv, NULL);
            players[i].in_use = 1;
            players[i].video_stream = -1;
            players[i].audio_stream = -1;
            if (init_data) {
                memcpy(&players[i].init, init_data, sizeof(AvInitData));
            }
            slot = &players[i];
            break;
        }
    }
    pthread_mutex_unlock(&g_slots_lock);
    if (slot) {
        printf("AvPlayer: init auto_start=%u fbs=%d file_rep=%d alloc_tex=%d\n",
               slot->init.auto_start, slot->init.num_output_video_framebuffers,
               slot->init.file_replacement.open != NULL,
               slot->init.memory_replacement.allocate_texture != NULL);
    }
    return slot;
}

static ABI int32_t av_post_init(void *handle, void *post_init) {
    (void)handle; (void)post_init;
    return 0;
}

static ABI int32_t av_close(void *handle) {
    AvPlayerSlot *s = slot_for(handle);
    if (!s) return 0;
    stop_and_free_buffers(s, 0);
    pthread_mutex_lock(&g_slots_lock);
    pthread_cond_destroy(&s->v_free_cv);
    pthread_cond_destroy(&s->a_free_cv);
    pthread_mutex_destroy(&s->mtx);
    s->in_use = 0;
    pthread_mutex_unlock(&g_slots_lock);
    return 0;
}

static ABI int32_t av_add_source(void *handle, const char *filename) {
    AvPlayerSlot *s = slot_for(handle);
    if (!s || !filename) return -1;
    __atomic_add_fetch(&calls_add_source, 1, __ATOMIC_RELAXED);

    char host[1024];
    int fallback = force_stub_mode() || !s->init.memory_replacement.allocate_texture;
    struct stat st;
    if (!fallback) {
        if (runtime_file_translate(filename, host, sizeof(host)) != 0 || stat(host, &st) != 0 || st.st_size <= 0) {
            fprintf(stderr, "AvPlayer: cannot open %s -> fallback skip\n", filename);
            fallback = 1;
        }
    }

    if (!fallback) {
        if (av_probe_source(s, host, (int64_t)st.st_size) != 0) {
            fallback = 1;
        }
    }

    if (fallback) {
        pthread_mutex_lock(&s->mtx);
        s->stub_mode = 1;
        void *cb = s->init.event_replacement.event_callback;
        void *obj = s->init.event_replacement.object_ptr;
        pthread_mutex_unlock(&s->mtx);
        emit_event_raw(cb, obj, AVPLAYER_STATE_READY);
        emit_event_raw(cb, obj, AVPLAYER_STATE_PLAY);
        emit_event_raw(cb, obj, AVPLAYER_STATE_STOP);
        return 0;
    }

    pthread_mutex_lock(&s->mtx);
    int auto_start = s->init.auto_start || !s->init.event_replacement.event_callback;
    void *cb = s->init.event_replacement.event_callback;
    void *obj = s->init.event_replacement.object_ptr;
    if (auto_start) {
        for (int i = 0; i < s->stream_count; ++i) {
            if (s->streams[i].info.type == AVPLAYER_STREAM_VIDEO && s->video_stream < 0) s->video_stream = i;
            if (s->streams[i].info.type == AVPLAYER_STREAM_AUDIO && s->audio_stream < 0) s->audio_stream = i;
        }
    }
    pthread_mutex_unlock(&s->mtx);

    if (auto_start) {
        start_playback(s);
    } else {
        emit_event_raw(cb, obj, AVPLAYER_STATE_READY);
    }
    return 0;
}

static ABI int32_t av_stream_count(void *handle) {
    AvPlayerSlot *s = slot_for(handle);
    if (!s || s->stub_mode) return 0;
    pthread_mutex_lock(&s->mtx);
    int n = s->stream_count;
    pthread_mutex_unlock(&s->mtx);
    return n;
}

static ABI int32_t av_get_stream_info(void *handle, uint32_t stream_id, void *info) {
    AvPlayerSlot *s = slot_for(handle);
    if (!s || s->stub_mode || !info) return -1;
    pthread_mutex_lock(&s->mtx);
    int ok = (int)stream_id < s->stream_count;
    if (ok) memcpy(info, &s->streams[stream_id].info, sizeof(AvStreamInfo));
    pthread_mutex_unlock(&s->mtx);
    return ok ? 0 : -1;
}

static ABI int32_t av_enable_stream(void *handle, uint32_t stream_id) {
    AvPlayerSlot *s = slot_for(handle);
    if (!s || s->stub_mode) return 0;
    pthread_mutex_lock(&s->mtx);
    if ((int)stream_id < s->stream_count) {
        if (s->streams[stream_id].info.type == AVPLAYER_STREAM_VIDEO) s->video_stream = (int)stream_id;
        else if (s->streams[stream_id].info.type == AVPLAYER_STREAM_AUDIO) s->audio_stream = (int)stream_id;
    }
    pthread_mutex_unlock(&s->mtx);
    return 0;
}

static ABI int32_t av_start(void *handle) {
    AvPlayerSlot *s = slot_for(handle);
    if (!s) return -1;
    __atomic_add_fetch(&calls_start, 1, __ATOMIC_RELAXED);
    return start_playback(s);
}

static ABI int32_t av_stop(void *handle) {
    AvPlayerSlot *s = slot_for(handle);
    if (!s) return 0;
    stop_and_free_buffers(s, 1);
    return 0;
}

static ABI int32_t av_pause(void *handle) {
    AvPlayerSlot *s = slot_for(handle);
    if (!s || s->stub_mode) return 0;
    void *cb = NULL, *obj = NULL;
    pthread_mutex_lock(&s->mtx);
    if (s->playing && !s->paused) {
        s->paused = 1;
        s->pause_start_ns = now_ns();
        cb = s->init.event_replacement.event_callback;
        obj = s->init.event_replacement.object_ptr;
    }
    pthread_mutex_unlock(&s->mtx);
    if (cb) emit_event_raw(cb, obj, AVPLAYER_STATE_PAUSE);
    return 0;
}

static ABI int32_t av_resume(void *handle) {
    AvPlayerSlot *s = slot_for(handle);
    if (!s || s->stub_mode) return 0;
    void *cb = NULL, *obj = NULL;
    pthread_mutex_lock(&s->mtx);
    if (s->playing && s->paused) {
        s->paused_total_ns += now_ns() - s->pause_start_ns;
        s->paused = 0;
        cb = s->init.event_replacement.event_callback;
        obj = s->init.event_replacement.object_ptr;
    }
    pthread_mutex_unlock(&s->mtx);
    if (cb) emit_event_raw(cb, obj, AVPLAYER_STATE_PLAY);
    return 0;
}

static ABI int32_t av_set_looping(void *handle, uint32_t loop) {
    AvPlayerSlot *s = slot_for(handle);
    if (!s) return 0;
    pthread_mutex_lock(&s->mtx);
    s->looping = loop != 0;
    pthread_mutex_unlock(&s->mtx);
    return 0;
}

static ABI uint32_t av_is_active(void *handle) {
    __atomic_add_fetch(&calls_active, 1, __ATOMIC_RELAXED);
    AvPlayerSlot *s = slot_for(handle);
    if (!s || s->stub_mode) return 0;
    void *cb = NULL, *obj = NULL;
    pthread_mutex_lock(&s->mtx);
    int alive = is_stream_alive_locked(s);
    if (!alive && s->playing && !s->eof_stop_sent) {
        s->eof_stop_sent = 1;
        cb = s->init.event_replacement.event_callback;
        obj = s->init.event_replacement.object_ptr;
    }
    pthread_mutex_unlock(&s->mtx);
    if (cb) emit_event_raw(cb, obj, AVPLAYER_STATE_STOP);
    return alive ? 1u : 0u;
}

static ABI uint64_t av_current_time(void *handle) {
    AvPlayerSlot *s = slot_for(handle);
    if (!s || s->stub_mode) return 0;
    pthread_mutex_lock(&s->mtx);
    uint64_t ms = current_time_locked(s);
    pthread_mutex_unlock(&s->mtx);
    return ms;
}

static ABI uint32_t av_get_audio_data(void *handle, void *audio_info) {
    __atomic_add_fetch(&calls_audio, 1, __ATOMIC_RELAXED);
    AvPlayerSlot *s = slot_for(handle);
    if (!s || s->stub_mode || !audio_info) return 0;
    pthread_mutex_lock(&s->mtx);
    if (!is_stream_alive_locked(s) || s->paused || s->a_ready_count == 0) {
        pthread_mutex_unlock(&s->mtx);
        return 0;
    }
    if (s->a_current) {
        a_free_push_locked(s, s->a_current);
        s->a_current = NULL;
    }
    AvAudioFrame af = s->a_ready[s->a_ready_head];
    s->a_ready_head = (s->a_ready_head + 1) % MAX_AUDIO_BUFS;
    s->a_ready_count--;
    s->a_current = af.buf;
    s->a_frames_shown++;
    s->has_audio_clock = 1;
    s->last_audio_ts_ms = af.info.timestamp;
    s->last_audio_clock_ns = now_ns();
    s->paused_total_ns = 0;
    memcpy(audio_info, &af.info, sizeof(AvFrameInfo));
    pthread_mutex_unlock(&s->mtx);
    return 1;
}

static ABI uint32_t av_get_video_data_ex(void *handle, void *video_info) {
    __atomic_add_fetch(&calls_video, 1, __ATOMIC_RELAXED);
    AvPlayerSlot *s = slot_for(handle);
    if (!s || s->stub_mode || !video_info) return 0;
    pthread_mutex_lock(&s->mtx);
    if (!is_stream_alive_locked(s) || s->paused || s->v_ready_count == 0) {
        pthread_mutex_unlock(&s->mtx);
        return 0;
    }
    uint64_t cur_ms = current_time_locked(s);
    if (s->v_ready[s->v_ready_head].info.timestamp > cur_ms) {
        pthread_mutex_unlock(&s->mtx);
        return 0;
    }
    if (s->v_current) {
        v_free_push_locked(s, s->v_current);
        s->v_current = NULL;
    }
    AvVideoFrame vf = s->v_ready[s->v_ready_head];
    s->v_ready_head = (s->v_ready_head + 1) % MAX_VIDEO_BUFS;
    s->v_ready_count--;
    s->v_current = vf.buf;
    s->v_frames_shown++;
    memcpy(video_info, &vf.info, sizeof(AvFrameInfoEx));
    pthread_mutex_unlock(&s->mtx);
    return 1;
}

#else /* Non-Android Phase 0 oracle stub */

typedef struct {
    int in_use;
    int started;
    int looping;
    void *event_obj;
    void *event_cb;
} AvPlayerSlot;

#define MAX_PLAYERS 8
static AvPlayerSlot players[MAX_PLAYERS];

static AvPlayerSlot *slot_for(void *handle) {
    for (int i = 0; i < MAX_PLAYERS; ++i)
        if (handle == &players[i] && players[i].in_use) return &players[i];
    return NULL;
}

static ABI void *av_init(const uint8_t *init_data) {
    static int seen;
    pthread_mutex_lock(&g_slots_lock);
    ++calls_init;
    log_once(&seen, "sceAvPlayerInit", "stub");
    AvPlayerSlot *slot = NULL;
    for (int i = 0; i < MAX_PLAYERS; ++i) {
        if (!players[i].in_use) {
            memset(&players[i], 0, sizeof(players[i]));
            players[i].in_use = 1;
            if (init_data) {
                memcpy(&players[i].event_obj, init_data + 0x50, sizeof(players[i].event_obj));
                memcpy(&players[i].event_cb, init_data + 0x58, sizeof(players[i].event_cb));
            }
            slot = &players[i];
            break;
        }
    }
    pthread_mutex_unlock(&g_slots_lock);
    return slot;
}

static ABI int32_t av_post_init(void *handle, void *post_init) { (void)handle; (void)post_init; return 0; }
static ABI int32_t av_close(void *handle) {
    pthread_mutex_lock(&g_slots_lock);
    AvPlayerSlot *s = slot_for(handle);
    if (s) s->in_use = 0;
    pthread_mutex_unlock(&g_slots_lock);
    return 0;
}
static ABI int32_t av_add_source(void *handle, const char *filename) {
    static int seen;
    pthread_mutex_lock(&g_slots_lock);
    ++calls_add_source;
    log_once(&seen, "sceAvPlayerAddSource", filename ? filename : "<null>");
    AvPlayerSlot *s = slot_for(handle);
    AvPlayerSlot copy = s ? *s : (AvPlayerSlot){0};
    pthread_mutex_unlock(&g_slots_lock);
    emit_event_raw(copy.event_cb, copy.event_obj, AVPLAYER_STATE_READY);
    emit_event_raw(copy.event_cb, copy.event_obj, AVPLAYER_STATE_PLAY);
    emit_event_raw(copy.event_cb, copy.event_obj, AVPLAYER_STATE_STOP);
    return 0;
}
static ABI int32_t av_stream_count(void *handle) { (void)handle; return 0; }
static ABI int32_t av_get_stream_info(void *handle, uint32_t stream_id, void *info) { (void)handle; (void)stream_id; (void)info; return -1; }
static ABI int32_t av_enable_stream(void *handle, uint32_t stream_id) { (void)handle; (void)stream_id; return 0; }
static ABI int32_t av_start(void *handle) {
    pthread_mutex_lock(&g_slots_lock);
    ++calls_start;
    AvPlayerSlot *s = slot_for(handle);
    if (s) s->started = 1;
    pthread_mutex_unlock(&g_slots_lock);
    return 0;
}
static ABI int32_t av_stop(void *handle) {
    pthread_mutex_lock(&g_slots_lock);
    AvPlayerSlot *s = slot_for(handle);
    if (s) s->started = 0;
    pthread_mutex_unlock(&g_slots_lock);
    return 0;
}
static ABI int32_t av_pause(void *handle) { (void)handle; return 0; }
static ABI int32_t av_resume(void *handle) { (void)handle; return 0; }
static ABI int32_t av_set_looping(void *handle, uint32_t loop) {
    pthread_mutex_lock(&g_slots_lock);
    AvPlayerSlot *s = slot_for(handle);
    if (s) s->looping = loop != 0;
    pthread_mutex_unlock(&g_slots_lock);
    return 0;
}
static ABI uint32_t av_is_active(void *handle) { (void)handle; __atomic_add_fetch(&calls_active, 1, __ATOMIC_RELAXED); return 0; }
static ABI uint64_t av_current_time(void *handle) { (void)handle; return 0; }
static ABI uint32_t av_get_audio_data(void *handle, void *audio_info) { (void)handle; (void)audio_info; __atomic_add_fetch(&calls_audio, 1, __ATOMIC_RELAXED); return 0; }
static ABI uint32_t av_get_video_data_ex(void *handle, void *video_info) { (void)handle; (void)video_info; __atomic_add_fetch(&calls_video, 1, __ATOMIC_RELAXED); return 0; }

#endif /* DCP_AVPLAYER_NATIVE */

static const RuntimeExport avplayer_exports[] = {
    {"sceAvPlayerInit", av_init},
    {"sceAvPlayerPostInit", av_post_init},
    {"sceAvPlayerClose", av_close},
    {"sceAvPlayerAddSource", av_add_source},
    {"sceAvPlayerStreamCount", av_stream_count},
    {"sceAvPlayerGetStreamInfo", av_get_stream_info},
    {"sceAvPlayerEnableStream", av_enable_stream},
    {"sceAvPlayerStart", av_start},
    {"sceAvPlayerStop", av_stop},
    {"sceAvPlayerPause", av_pause},
    {"sceAvPlayerResume", av_resume},
    {"sceAvPlayerSetLooping", av_set_looping},
    {"sceAvPlayerIsActive", av_is_active},
    {"sceAvPlayerCurrentTime", av_current_time},
    {"sceAvPlayerGetAudioData", av_get_audio_data},
    {"sceAvPlayerGetVideoDataEx", av_get_video_data_ex},
};

uintptr_t runtime_avplayer_resolve(const char *name) {
    const char *hash = strchr(name, '#');
    if (!hash || strcmp(hash + 1, "libSceAvPlayer")) return 0;
    return RUNTIME_LOOKUP(avplayer_exports, name);
}

void runtime_avplayer_report(void) {
    printf("Runtime: avplayer init=%u, sources=%u, starts=%u, active=%u, video=%u, audio=%u\n",
           calls_init, calls_add_source, calls_start, calls_active, calls_video, calls_audio);
}
