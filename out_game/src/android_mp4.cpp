#include "android_mp4.h"

#include <SDL.h>
#include <android/log.h>
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaExtractor.h>
#include <media/NdkMediaFormat.h>

#ifdef __aarch64__
#include <arm_neon.h>
#endif

extern "C" {
void     wasapi_movie_start(int src_rate);
void     wasapi_movie_stop(void);
uint32_t wasapi_movie_queued_frames(void);
int64_t  wasapi_movie_played_us(void);
int      wasapi_movie_write(const int16_t *pcm, int frames, int channels);
}

#include <errno.h>
#include <fcntl.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#define MP4_LOGI(...) __android_log_print(ANDROID_LOG_INFO,  "udg-mp4", __VA_ARGS__)
#define MP4_LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "udg-mp4", __VA_ARGS__)

#ifndef __NR_memfd_create
#if defined(__aarch64__)
#define __NR_memfd_create 279
#elif defined(__arm__)
#define __NR_memfd_create 385
#endif
#endif

static int create_mem_fd(const void *data, size_t size)
{
    int fd = -1;
#ifdef __NR_memfd_create
    fd = (int)syscall(__NR_memfd_create, "udg_mp4", 0);
#endif
    if (fd < 0) {
        char *pref = SDL_GetPrefPath("wheatleyinspace", "draeudg");
        std::string tmp = pref ? (std::string(pref) + "tmp_movie.mp4") : "/data/local/tmp/udg_tmp.mp4";
        if (pref) SDL_free(pref);
        fd = open(tmp.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0600);
        if (fd >= 0) unlink(tmp.c_str());
    }
    if (fd < 0) {
        MP4_LOGE("create_mem_fd failed: errno=%d", errno);
        return -1;
    }

    const uint8_t *p = (const uint8_t *)data;
    size_t rem = size;
    while (rem > 0) {
        ssize_t w = write(fd, p, rem);
        if (w <= 0) {
            if (w < 0 && errno == EINTR) continue;
            MP4_LOGE("write memfd failed: errno=%d", errno);
            close(fd);
            return -1;
        }
        p += w;
        rem -= (size_t)w;
    }
    lseek(fd, 0, SEEK_SET);
    return fd;
}

namespace {

struct PlayerState {
    int fd = -1;
    size_t file_size = 0;
    int audio_track_pref = 0;
    int volume = 100;
    int64_t audio_delay_us = 0;

    std::atomic<bool> stop_req{false};
    std::atomic<bool> paused{false};
    std::atomic<bool> video_done{false};
    std::atomic<bool> audio_done{false};
    std::atomic<bool> has_audio{false};

    // Master clock
    std::mutex audio_mtx;
    int audio_rate = 48000;
    int audio_channels = 2;
    int64_t audio_base_pts_us = 0;
    bool audio_clock_started = false;

    std::chrono::steady_clock::time_point wall_start;
    int64_t wall_paused_us = 0;
    std::chrono::steady_clock::time_point pause_begin;

    // Latest decoded frame (BGRA)
    std::mutex frame_mtx;
    std::vector<uint8_t> frame_bgra;
    int frame_w = 0;
    int frame_h = 0;
    bool frame_ready = false;

    std::thread video_thread;
    std::thread audio_thread;
};

static PlayerState *g_ps = nullptr;
static std::mutex g_api_mtx;

static inline uint8_t clamp_u8(int v)
{
    return (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
}

static void yuv420_to_bgra(
    const uint8_t *buf, size_t buf_sz,
    int color_fmt, int stride, int slice_h,
    int crop_l, int crop_t, int w, int h,
    std::vector<uint8_t> &out)
{
    if (stride <= 0) stride = w;
    if (slice_h <= 0) slice_h = h;
    out.resize((size_t)w * (size_t)h * 4);

    const uint8_t *y_plane = buf;
    bool is_planar = (color_fmt == 19 /* COLOR_FormatYUV420Planar */);

    const uint8_t *u_plane = nullptr;
    const uint8_t *v_plane = nullptr;
    const uint8_t *uv_plane = nullptr;

    size_t y_size = (size_t)stride * (size_t)slice_h;
    if (y_size >= buf_sz) return;

    if (is_planar) {
        int uv_stride = stride / 2;
        size_t uv_size = (size_t)uv_stride * (size_t)(slice_h / 2);
        u_plane = buf + y_size;
        v_plane = u_plane + uv_size;
        if (y_size + uv_size * 2 > buf_sz) return;
    } else {
        uv_plane = buf + y_size;
        if (y_size + (size_t)stride * (size_t)(slice_h / 2) > buf_sz) return;
    }

    for (int j = 0; j < h; ++j) {
        int sy = crop_t + j;
        const uint8_t *py = y_plane + (size_t)sy * stride + crop_l;
        uint8_t *dst = out.data() + (size_t)j * w * 4;
        int cy = sy >> 1;

        if (is_planar) {
            int uv_stride = stride / 2;
            const uint8_t *pu = u_plane + (size_t)cy * uv_stride + (crop_l >> 1);
            const uint8_t *pv = v_plane + (size_t)cy * uv_stride + (crop_l >> 1);
            int i = 0;
#ifdef __aarch64__
            int16x8_t v_16 = vdupq_n_s16(16);
            int16x8_t v_128 = vdupq_n_s16(128);
            int16x8_t v_298 = vdupq_n_s16(298);
            int16x8_t v_516 = vdupq_n_s16(516);
            int16x8_t v_100 = vdupq_n_s16(100);
            int16x8_t v_208 = vdupq_n_s16(208);
            int16x8_t v_409 = vdupq_n_s16(409);
            uint8x8_t v_a = vdup_n_u8(255);
            for (; i + 8 <= w; i += 8) {
                uint8x8_t y8 = vld1_u8(py + i);
                int16x8_t Y = vmaxq_s16(vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(y8)), v_16), vdupq_n_s16(0));

                uint32_t u32, v32;
                memcpy(&u32, pu + (i >> 1), 4);
                memcpy(&v32, pv + (i >> 1), 4);
                uint8x8_t u4 = vreinterpret_u8_u32(vdup_n_u32(u32));
                uint8x8_t v4 = vreinterpret_u8_u32(vdup_n_u32(v32));
                uint8x8x2_t uu = vzip_u8(u4, u4);
                uint8x8x2_t vv = vzip_u8(v4, v4);
                int16x8_t U = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(uu.val[0])), v_128);
                int16x8_t V = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vv.val[0])), v_128);

                int16x8_t C = vmulq_s16(v_298, Y);
                int16x8_t B = vshrq_n_s16(vaddq_s16(C, vmulq_s16(v_516, U)), 8);
                int16x8_t G = vshrq_n_s16(vsubq_s16(vsubq_s16(C, vmulq_s16(v_100, U)), vmulq_s16(v_208, V)), 8);
                int16x8_t R = vshrq_n_s16(vaddq_s16(C, vmulq_s16(v_409, V)), 8);

                uint8x8x4_t bgra;
                bgra.val[0] = vqmovun_s16(B);
                bgra.val[1] = vqmovun_s16(G);
                bgra.val[2] = vqmovun_s16(R);
                bgra.val[3] = v_a;
                vst4_u8(dst, bgra);
                dst += 32;
            }
#endif
            for (; i < w; ++i) {
                int cx = i >> 1;
                int Y = (int)py[i] - 16;
                int U = (int)pu[cx] - 128;
                int V = (int)pv[cx] - 128;
                int C = 298 * (Y < 0 ? 0 : Y);
                dst[0] = clamp_u8((C + 516 * U + 128) >> 8);           // B
                dst[1] = clamp_u8((C - 100 * U - 208 * V + 128) >> 8); // G
                dst[2] = clamp_u8((C + 409 * V + 128) >> 8);           // R
                dst[3] = 255;
                dst += 4;
            }
        } else {
            const uint8_t *puv = uv_plane + (size_t)cy * stride + ((crop_l >> 1) << 1);
            int i = 0;
#ifdef __aarch64__
            int16x8_t v_16 = vdupq_n_s16(16);
            int16x8_t v_128 = vdupq_n_s16(128);
            int16x8_t v_298 = vdupq_n_s16(298);
            int16x8_t v_516 = vdupq_n_s16(516);
            int16x8_t v_100 = vdupq_n_s16(100);
            int16x8_t v_208 = vdupq_n_s16(208);
            int16x8_t v_409 = vdupq_n_s16(409);
            uint8x8_t v_a = vdup_n_u8(255);
            for (; i + 8 <= w; i += 8) {
                uint8x8_t y8 = vld1_u8(py + i);
                int16x8_t Y = vmaxq_s16(vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(y8)), v_16), vdupq_n_s16(0));

                uint8x8_t uv8 = vld1_u8(puv + i);
                uint8x8x2_t uv = vuzp_u8(uv8, uv8);
                uint8x8x2_t uu = vzip_u8(uv.val[0], uv.val[0]);
                uint8x8x2_t vv = vzip_u8(uv.val[1], uv.val[1]);
                int16x8_t U = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(uu.val[0])), v_128);
                int16x8_t V = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vv.val[0])), v_128);

                int16x8_t C = vmulq_s16(v_298, Y);
                int16x8_t B = vshrq_n_s16(vaddq_s16(C, vmulq_s16(v_516, U)), 8);
                int16x8_t G = vshrq_n_s16(vsubq_s16(vsubq_s16(C, vmulq_s16(v_100, U)), vmulq_s16(v_208, V)), 8);
                int16x8_t R = vshrq_n_s16(vaddq_s16(C, vmulq_s16(v_409, V)), 8);

                uint8x8x4_t bgra;
                bgra.val[0] = vqmovun_s16(B);
                bgra.val[1] = vqmovun_s16(G);
                bgra.val[2] = vqmovun_s16(R);
                bgra.val[3] = v_a;
                vst4_u8(dst, bgra);
                dst += 32;
            }
#endif
            for (; i < w; ++i) {
                int cx = (i >> 1) << 1;
                int Y = (int)py[i] - 16;
                int U = (int)puv[cx] - 128;
                int V = (int)puv[cx + 1] - 128;
                int C = 298 * (Y < 0 ? 0 : Y);
                dst[0] = clamp_u8((C + 516 * U + 128) >> 8);           // B
                dst[1] = clamp_u8((C - 100 * U - 208 * V + 128) >> 8); // G
                dst[2] = clamp_u8((C + 409 * V + 128) >> 8);           // R
                dst[3] = 255;
                dst += 4;
            }
        }
    }
}

static int64_t get_master_clock_us(PlayerState *ps)
{
    if (ps->has_audio.load() && ps->audio_clock_started) {
        return ps->audio_base_pts_us + wasapi_movie_played_us();
    }
    auto now = std::chrono::steady_clock::now();
    int64_t elapsed = std::chrono::duration_cast<std::chrono::microseconds>(now - ps->wall_start).count();
    return elapsed - ps->wall_paused_us;
}

static void audio_worker(PlayerState *ps)
{
    AMediaExtractor *ex = AMediaExtractor_new();
    if (!ex) { ps->audio_done = true; return; }

    if (AMediaExtractor_setDataSourceFd(ex, ps->fd, 0, (off64_t)ps->file_size) != AMEDIA_OK) {
        AMediaExtractor_delete(ex);
        ps->audio_done = true;
        return;
    }

    size_t n_tracks = AMediaExtractor_getTrackCount(ex);
    std::vector<int> audio_tracks;
    for (size_t i = 0; i < n_tracks; ++i) {
        AMediaFormat *fmt = AMediaExtractor_getTrackFormat(ex, i);
        const char *mime = nullptr;
        if (fmt && AMediaFormat_getString(fmt, AMEDIAFORMAT_KEY_MIME, &mime) && mime) {
            if (strncmp(mime, "audio/", 6) == 0) {
                audio_tracks.push_back((int)i);
            }
        }
        if (fmt) AMediaFormat_delete(fmt);
    }

    if (audio_tracks.empty()) {
        AMediaExtractor_delete(ex);
        ps->audio_done = true;
        return;
    }

    int chosen_idx = (ps->audio_track_pref < (int)audio_tracks.size()) ? audio_tracks[ps->audio_track_pref] : audio_tracks[0];
    AMediaFormat *fmt = AMediaExtractor_getTrackFormat(ex, (size_t)chosen_idx);
    const char *mime = nullptr;
    AMediaFormat_getString(fmt, AMEDIAFORMAT_KEY_MIME, &mime);
    AMediaExtractor_selectTrack(ex, (size_t)chosen_idx);

    AMediaCodec *codec = mime ? AMediaCodec_createDecoderByType(mime) : nullptr;
    if (!codec || AMediaCodec_configure(codec, fmt, nullptr, nullptr, 0) != AMEDIA_OK ||
        AMediaCodec_start(codec) != AMEDIA_OK) {
        MP4_LOGE("Audio codec init failed (mime=%s)", mime ? mime : "?");
        if (codec) AMediaCodec_delete(codec);
        AMediaFormat_delete(fmt);
        AMediaExtractor_delete(ex);
        ps->audio_done = true;
        return;
    }
    AMediaFormat_delete(fmt);
    ps->has_audio = true;
    MP4_LOGI("Audio track %d started (%s)", chosen_idx, mime ? mime : "?");

    bool input_eos = false;
    bool output_eos = false;

    while (!ps->stop_req.load() && !output_eos) {
        if (ps->paused.load()) {
            usleep(10000);
            continue;
        }

        if (!input_eos) {
            ssize_t in_idx = AMediaCodec_dequeueInputBuffer(codec, 2000);
            if (in_idx >= 0) {
                size_t buf_sz = 0;
                uint8_t *in_buf = AMediaCodec_getInputBuffer(codec, (size_t)in_idx, &buf_sz);
                ssize_t sample_sz = AMediaExtractor_readSampleData(ex, in_buf, buf_sz);
                if (sample_sz < 0) {
                    AMediaCodec_queueInputBuffer(codec, (size_t)in_idx, 0, 0, 0, AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM);
                    input_eos = true;
                } else {
                    int64_t pts = AMediaExtractor_getSampleTime(ex);
                    AMediaCodec_queueInputBuffer(codec, (size_t)in_idx, 0, (size_t)sample_sz, (uint64_t)pts, 0);
                    AMediaExtractor_advance(ex);
                }
            }
        }

        AMediaCodecBufferInfo info{};
        ssize_t out_idx = AMediaCodec_dequeueOutputBuffer(codec, &info, 2000);
        if (out_idx == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
            AMediaFormat *ofmt = AMediaCodec_getOutputFormat(codec);
            int32_t rate = 48000, ch = 2;
            AMediaFormat_getInt32(ofmt, AMEDIAFORMAT_KEY_SAMPLE_RATE, &rate);
            AMediaFormat_getInt32(ofmt, AMEDIAFORMAT_KEY_CHANNEL_COUNT, &ch);
            AMediaFormat_delete(ofmt);

            ps->audio_rate = rate;
            ps->audio_channels = ch;
            wasapi_movie_start(rate);
            MP4_LOGI("Audio routed via wasapi_sdl: %d Hz, %d ch", rate, ch);
        } else if (out_idx >= 0) {
            if (info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) {
                output_eos = true;
            }
            if (info.size > 0 && ps->audio_channels > 0) {
                size_t out_sz = 0;
                uint8_t *out_buf = AMediaCodec_getOutputBuffer(codec, (size_t)out_idx, &out_sz);
                if (out_buf) {
                    const int16_t *pcm = (const int16_t *)(out_buf + info.offset);
                    int total_frames = (int)(info.size / (2 * ps->audio_channels));
                    std::vector<int16_t> scaled;
                    if (ps->volume < 100) {
                        size_t n = (size_t)total_frames * (size_t)ps->audio_channels;
                        scaled.resize(n);
                        int vol = std::max(0, ps->volume);
                        for (size_t i = 0; i < n; ++i) {
                            scaled[i] = (int16_t)(((int32_t)pcm[i] * vol) / 100);
                        }
                        pcm = scaled.data();
                    }

                    if (!ps->audio_clock_started) {
                        ps->audio_base_pts_us = info.presentationTimeUs;
                        ps->audio_clock_started = true;
                    }

                    int sent = 0;
                    while (!ps->stop_req.load() && sent < total_frames) {
                        if (ps->paused.load()) { usleep(10000); continue; }
                        int wrote = wasapi_movie_write(pcm + sent * ps->audio_channels, total_frames - sent, ps->audio_channels);
                        sent += wrote;
                        if (sent < total_frames) usleep(5000);
                    }
                }
            }
            AMediaCodec_releaseOutputBuffer(codec, (size_t)out_idx, false);
        }
    }

    while (!ps->stop_req.load() && wasapi_movie_queued_frames() > 0) {
        usleep(10000);
    }
    wasapi_movie_stop();

    AMediaCodec_stop(codec);
    AMediaCodec_delete(codec);
    AMediaExtractor_delete(ex);
    ps->audio_done = true;
}

static void video_worker(PlayerState *ps)
{
    AMediaExtractor *ex = AMediaExtractor_new();
    if (!ex) { ps->video_done = true; return; }

    if (AMediaExtractor_setDataSourceFd(ex, ps->fd, 0, (off64_t)ps->file_size) != AMEDIA_OK) {
        AMediaExtractor_delete(ex);
        ps->video_done = true;
        return;
    }

    size_t n_tracks = AMediaExtractor_getTrackCount(ex);
    int vid_track = -1;
    AMediaFormat *fmt = nullptr;
    const char *mime = nullptr;
    for (size_t i = 0; i < n_tracks; ++i) {
        AMediaFormat *f = AMediaExtractor_getTrackFormat(ex, i);
        const char *m = nullptr;
        if (f && AMediaFormat_getString(f, AMEDIAFORMAT_KEY_MIME, &m) && m && strncmp(m, "video/", 6) == 0) {
            vid_track = (int)i;
            fmt = f;
            mime = m;
            break;
        }
        if (f) AMediaFormat_delete(f);
    }

    if (vid_track < 0 || !fmt) {
        MP4_LOGE("No video track found");
        AMediaExtractor_delete(ex);
        ps->video_done = true;
        return;
    }

    AMediaExtractor_selectTrack(ex, (size_t)vid_track);
    AMediaCodec *codec = AMediaCodec_createDecoderByType(mime);
    if (!codec || AMediaCodec_configure(codec, fmt, nullptr, nullptr, 0) != AMEDIA_OK ||
        AMediaCodec_start(codec) != AMEDIA_OK) {
        MP4_LOGE("Video codec init failed (mime=%s)", mime ? mime : "?");
        if (codec) AMediaCodec_delete(codec);
        AMediaFormat_delete(fmt);
        AMediaExtractor_delete(ex);
        ps->video_done = true;
        return;
    }
    AMediaFormat_delete(fmt);

    int32_t vw = 0, vh = 0, stride = 0, slice_h = 0, color_fmt = 21;
    int32_t crop_l = 0, crop_t = 0, crop_r = 0, crop_b = 0;
    bool have_fmt = false;

    std::vector<uint8_t> tmp_bgra;
    bool input_eos = false;
    bool output_eos = false;

    while (!ps->stop_req.load() && !output_eos) {
        if (ps->paused.load()) {
            usleep(10000);
            continue;
        }

        if (!input_eos) {
            ssize_t in_idx = AMediaCodec_dequeueInputBuffer(codec, 2000);
            if (in_idx >= 0) {
                size_t buf_sz = 0;
                uint8_t *in_buf = AMediaCodec_getInputBuffer(codec, (size_t)in_idx, &buf_sz);
                ssize_t sample_sz = AMediaExtractor_readSampleData(ex, in_buf, buf_sz);
                if (sample_sz < 0) {
                    AMediaCodec_queueInputBuffer(codec, (size_t)in_idx, 0, 0, 0, AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM);
                    input_eos = true;
                } else {
                    int64_t pts = AMediaExtractor_getSampleTime(ex);
                    AMediaCodec_queueInputBuffer(codec, (size_t)in_idx, 0, (size_t)sample_sz, (uint64_t)pts, 0);
                    AMediaExtractor_advance(ex);
                }
            }
        }

        AMediaCodecBufferInfo info{};
        ssize_t out_idx = AMediaCodec_dequeueOutputBuffer(codec, &info, 2000);
        if (out_idx == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED || !have_fmt) {
            AMediaFormat *ofmt = AMediaCodec_getOutputFormat(codec);
            if (ofmt) {
                AMediaFormat_getInt32(ofmt, AMEDIAFORMAT_KEY_WIDTH, &vw);
                AMediaFormat_getInt32(ofmt, AMEDIAFORMAT_KEY_HEIGHT, &vh);
                AMediaFormat_getInt32(ofmt, AMEDIAFORMAT_KEY_STRIDE, &stride);
                AMediaFormat_getInt32(ofmt, "slice-height", &slice_h);
                AMediaFormat_getInt32(ofmt, AMEDIAFORMAT_KEY_COLOR_FORMAT, &color_fmt);
                if (AMediaFormat_getInt32(ofmt, "crop-left", &crop_l) &&
                    AMediaFormat_getInt32(ofmt, "crop-top", &crop_t) &&
                    AMediaFormat_getInt32(ofmt, "crop-right", &crop_r) &&
                    AMediaFormat_getInt32(ofmt, "crop-bottom", &crop_b)) {
                    vw = crop_r - crop_l + 1;
                    vh = crop_b - crop_t + 1;
                }
                AMediaFormat_delete(ofmt);
                if (vw > 0 && vh > 0) {
                    have_fmt = true;
                    MP4_LOGI("Video format: %dx%d stride=%d slice=%d fmt=%d", vw, vh, stride, slice_h, color_fmt);
                }
            }
        }
        if (out_idx >= 0) {
            if (info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) {
                output_eos = true;
            }
            if (info.size > 0 && vw > 0 && vh > 0) {
                size_t out_sz = 0;
                uint8_t *out_buf = AMediaCodec_getOutputBuffer(codec, (size_t)out_idx, &out_sz);
                if (out_buf) {
                    int64_t target_us = info.presentationTimeUs + ps->audio_delay_us;
                    int64_t now_us = get_master_clock_us(ps);
                    if (now_us - target_us < 50000) {
                        yuv420_to_bgra(
                            out_buf + info.offset,
                            (size_t)info.size,
                            color_fmt, stride, slice_h,
                            crop_l, crop_t, vw, vh,
                            tmp_bgra);

                        while (!ps->stop_req.load()) {
                            if (ps->paused.load()) { usleep(10000); continue; }
                            now_us = get_master_clock_us(ps);
                            int64_t diff = target_us - now_us;
                            if (diff <= 2000) break;
                            usleep((useconds_t)std::min<int64_t>(diff - 1000, 15000));
                        }

                        if (!ps->stop_req.load()) {
                            std::lock_guard<std::mutex> lk(ps->frame_mtx);
                            ps->frame_bgra.swap(tmp_bgra);
                            ps->frame_w = vw;
                            ps->frame_h = vh;
                            ps->frame_ready = true;
                        }
                    }
                }
            }
            AMediaCodec_releaseOutputBuffer(codec, (size_t)out_idx, false);
        }
    }

    AMediaCodec_stop(codec);
    AMediaCodec_delete(codec);
    AMediaExtractor_delete(ex);
    ps->video_done = true;
}

} // namespace

extern "C" {

int android_mp4_open_mem(const void *data, size_t size, int audio_track, int volume, int audio_delay_ms)
{
    android_mp4_close();

    if (!data || size == 0) return 0;
    int fd = create_mem_fd(data, size);
    if (fd < 0) return 0;

    std::lock_guard<std::mutex> lk(g_api_mtx);
    PlayerState *ps = new PlayerState();
    ps->fd = fd;
    ps->file_size = size;
    ps->audio_track_pref = audio_track;
    ps->volume = volume;
    ps->audio_delay_us = (int64_t)audio_delay_ms * 1000LL;
    ps->wall_start = std::chrono::steady_clock::now();

    g_ps = ps;
    ps->audio_thread = std::thread(audio_worker, ps);
    ps->video_thread = std::thread(video_worker, ps);
    MP4_LOGI("Opened MP4 memfd=%d size=%zu track=%d", fd, size, audio_track);
    return 1;
}

void android_mp4_close(void)
{
    PlayerState *ps = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_api_mtx);
        ps = g_ps;
        g_ps = nullptr;
    }
    if (!ps) return;

    ps->stop_req = true;
    wasapi_movie_stop();
    if (ps->video_thread.joinable()) ps->video_thread.join();
    if (ps->audio_thread.joinable()) ps->audio_thread.join();

    if (ps->fd >= 0) {
        close(ps->fd);
        ps->fd = -1;
    }
    delete ps;
    MP4_LOGI("Closed MP4 player");
}

void android_mp4_set_paused(int paused)
{
    std::lock_guard<std::mutex> lk(g_api_mtx);
    if (!g_ps) return;
    bool p = (paused != 0);
    if (p == g_ps->paused.load()) return;
    g_ps->paused = p;
    if (p) {
        g_ps->pause_begin = std::chrono::steady_clock::now();
    } else {
        auto dur = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - g_ps->pause_begin).count();
        g_ps->wall_paused_us += dur;
    }
    std::lock_guard<std::mutex> alk(g_ps->audio_mtx);
}

int android_mp4_has_frame(void)
{
    std::lock_guard<std::mutex> lk(g_api_mtx);
    if (!g_ps) return 0;
    std::lock_guard<std::mutex> flk(g_ps->frame_mtx);
    return g_ps->frame_ready ? 1 : 0;
}

int android_mp4_pop_frame(uint8_t *dst_bgra, uint32_t dst_pitch, int vw, int vh, int letterbox, int swap_rb)
{
    std::lock_guard<std::mutex> lk(g_api_mtx);
    if (!g_ps || !dst_bgra || !dst_pitch || vw <= 0 || vh <= 0) return 0;

    std::vector<uint8_t> src;
    int sw = 0, sh = 0;
    {
        std::lock_guard<std::mutex> flk(g_ps->frame_mtx);
        if (!g_ps->frame_ready || g_ps->frame_bgra.empty()) return 0;
        src.swap(g_ps->frame_bgra);
        sw = g_ps->frame_w;
        sh = g_ps->frame_h;
        g_ps->frame_ready = false;
    }

    int dw = vw, dh = vh, ox = 0, oy = 0;
    if (letterbox) {
        double s = std::min((double)vw / sw, (double)vh / sh);
        dw = std::max(1, (int)(sw * s + 0.5));
        dh = std::max(1, (int)(sh * s + 0.5));
        ox = (vw - dw) / 2;
        oy = (vh - dh) / 2;
    }

    if (sw == dw && sh == dh && ox == 0 && oy == 0 && !swap_rb) {
        for (int y = 0; y < vh; ++y) {
            memcpy(dst_bgra + (size_t)y * dst_pitch, src.data() + (size_t)y * sw * 4, (size_t)sw * 4);
        }
        return 1;
    }

    // Clear black bars if letterboxed
    if (ox > 0 || oy > 0) {
        for (int y = 0; y < vh; ++y) {
            memset(dst_bgra + (size_t)y * dst_pitch, 0, (size_t)vw * 4);
        }
    }

    // Fast nearest-neighbor / exact copy with optional R/B swap
    std::vector<int> xmap(dw);
    for (int x = 0; x < dw; ++x) {
        int sx = (x * sw) / dw;
        if (sx >= sw) sx = sw - 1;
        xmap[x] = sx * 4;
    }
    for (int y = 0; y < dh; ++y) {
        int sy = (y * sh) / dh;
        if (sy >= sh) sy = sh - 1;
        const uint8_t *srow = src.data() + (size_t)sy * sw * 4;
        uint8_t *drow = dst_bgra + (size_t)(y + oy) * dst_pitch + (size_t)ox * 4;
        if (!swap_rb && sw == dw) {
            memcpy(drow, srow, (size_t)dw * 4);
        } else if (!swap_rb) {
            for (int x = 0; x < dw; ++x) {
                const uint8_t *p = srow + xmap[x];
                drow[0] = p[0]; drow[1] = p[1]; drow[2] = p[2]; drow[3] = 255;
                drow += 4;
            }
        } else {
            for (int x = 0; x < dw; ++x) {
                const uint8_t *p = srow + xmap[x];
                drow[0] = p[2]; drow[1] = p[1]; drow[2] = p[0]; drow[3] = 255;
                drow += 4;
            }
        }
    }
    return 1;
}

int android_mp4_is_finished(void)
{
    std::lock_guard<std::mutex> lk(g_api_mtx);
    if (!g_ps) return 1;
    if (!g_ps->video_done.load()) return 0;
    if (g_ps->has_audio.load() && !g_ps->audio_done.load()) return 0;
    std::lock_guard<std::mutex> flk(g_ps->frame_mtx);
    return g_ps->frame_ready ? 0 : 1;
}

} // extern "C"
