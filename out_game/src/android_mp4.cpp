#include "android_mp4.h"
#include "srt_renderer.hpp"

#include <SDL.h>
#include <android/log.h>
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaExtractor.h>
#include <media/NdkMediaFormat.h>

#ifdef __aarch64__
#include <arm_neon.h>
#endif

extern "C" {
void     hle_resolve_path(const char *rel, char *out, size_t n);
void     wasapi_movie_start(int src_rate);
void     wasapi_movie_set_paused(int paused);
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
    int audio_fd = -1;
    off64_t file_offset = 0;
    size_t file_size = 0;
    int audio_track_pref = 0;
    int volume = 100;
    int64_t audio_delay_us = 0;

    std::atomic<bool> stop_req{false};
    std::atomic<bool> paused{false};
    std::atomic<bool> video_done{false};
    std::atomic<bool> audio_done{false};
    std::atomic<bool> audio_init_done{false};
    std::atomic<bool> has_audio{false};

    // Master clock (protected by audio_mtx)
    std::mutex audio_mtx;
    int audio_rate = 48000;
    int audio_channels = 2;
    int64_t audio_base_pts_us = 0;
    int64_t audio_tail_offset_us = 0;
    bool audio_clock_started = false;

    std::chrono::steady_clock::time_point wall_start;
    int64_t wall_paused_us = 0;
    std::chrono::steady_clock::time_point pause_begin;

    // Latest decoded frame (BGRA)
    std::mutex frame_mtx;
    std::mutex extractor_init_mtx;
    std::vector<uint8_t> frame_bgra;
    int frame_w = 0;
    int frame_h = 0;
    bool frame_ready = false;

    std::thread video_thread;
    std::thread audio_thread;

    // Subtitles (SRT)
    std::mutex srt_mtx;
    std::vector<srt::Cue> subtitles;
    srt::SubtitleConfig sub_cfg;
};

static srt::FontRenderer g_srt_font;
static std::mutex g_font_mtx;

static PlayerState *g_ps = nullptr;
static std::mutex g_api_mtx;

static inline uint8_t clamp_u8(int v)
{
    return (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
}

#ifdef __aarch64__
static inline void neon_yuv8_to_bgra(int16x8_t Y, int16x8_t U, int16x8_t V, uint8_t *dst)
{
    int16x4_t v_298 = vdup_n_s16(298);
    int16x4_t v_516 = vdup_n_s16(516);
    int16x4_t v_100 = vdup_n_s16(100);
    int16x4_t v_208 = vdup_n_s16(208);
    int16x4_t v_409 = vdup_n_s16(409);
    int32x4_t v_128 = vdupq_n_s32(128);

    int16x4_t Y_lo = vget_low_s16(Y),  Y_hi = vget_high_s16(Y);
    int16x4_t U_lo = vget_low_s16(U),  U_hi = vget_high_s16(U);
    int16x4_t V_lo = vget_low_s16(V),  V_hi = vget_high_s16(V);

    int32x4_t C_lo = vaddq_s32(vmull_s16(Y_lo, v_298), v_128);
    int32x4_t C_hi = vaddq_s32(vmull_s16(Y_hi, v_298), v_128);

    int32x4_t B_lo = vshrq_n_s32(vmlal_s16(C_lo, U_lo, v_516), 8);
    int32x4_t B_hi = vshrq_n_s32(vmlal_s16(C_hi, U_hi, v_516), 8);

    int32x4_t G_lo = vshrq_n_s32(vmlsl_s16(vmlsl_s16(C_lo, U_lo, v_100), V_lo, v_208), 8);
    int32x4_t G_hi = vshrq_n_s32(vmlsl_s16(vmlsl_s16(C_hi, U_hi, v_100), V_hi, v_208), 8);

    int32x4_t R_lo = vshrq_n_s32(vmlal_s16(C_lo, V_lo, v_409), 8);
    int32x4_t R_hi = vshrq_n_s32(vmlal_s16(C_hi, V_hi, v_409), 8);

    int16x8_t B16 = vcombine_s16(vqmovn_s32(B_lo), vqmovn_s32(B_hi));
    int16x8_t G16 = vcombine_s16(vqmovn_s32(G_lo), vqmovn_s32(G_hi));
    int16x8_t R16 = vcombine_s16(vqmovn_s32(R_lo), vqmovn_s32(R_hi));

    uint8x8x4_t bgra;
    bgra.val[0] = vqmovun_s16(B16);
    bgra.val[1] = vqmovun_s16(G16);
    bgra.val[2] = vqmovun_s16(R16);
    bgra.val[3] = vdup_n_u8(255);
    vst4_u8(dst, bgra);
}
#endif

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
    if (y_size >= buf_sz) {
        MP4_LOGE("yuv420_to_bgra skip: y_size=%zu >= buf_sz=%zu (stride=%d slice_h=%d)", y_size, buf_sz, stride, slice_h);
        return;
    }

    size_t req_uv_rows = (size_t)(((crop_t + h - 1) >> 1) + 1);
    if (is_planar) {
        int uv_stride = stride / 2;
        size_t uv_size = (size_t)uv_stride * (size_t)(slice_h / 2);
        u_plane = buf + y_size;
        v_plane = u_plane + uv_size;
        size_t min_uv_need = (req_uv_rows > 0) ? ((req_uv_rows - 1) * (size_t)uv_stride + (size_t)((crop_l + w + 1) >> 1)) : 0;
        if (y_size + uv_size + min_uv_need > buf_sz) {
            MP4_LOGE("yuv420_to_bgra planar skip: need=%zu > buf_sz=%zu", y_size + uv_size + min_uv_need, buf_sz);
            return;
        }
    } else {
        uv_plane = buf + y_size;
        size_t min_uv_need = (req_uv_rows > 0) ? ((req_uv_rows - 1) * (size_t)stride + (size_t)((crop_l + w + 1) & ~1)) : 0;
        if (y_size + min_uv_need > buf_sz) {
            MP4_LOGE("yuv420_to_bgra semi-planar skip: need=%zu > buf_sz=%zu", y_size + min_uv_need, buf_sz);
            return;
        }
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

                neon_yuv8_to_bgra(Y, U, V, dst);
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
            for (; i + 8 <= w; i += 8) {
                uint8x8_t y8 = vld1_u8(py + i);
                int16x8_t Y = vmaxq_s16(vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(y8)), v_16), vdupq_n_s16(0));

                uint8x8_t uv8 = vld1_u8(puv + i);
                uint8x8x2_t uv = vuzp_u8(uv8, uv8);
                uint8x8x2_t uu = vzip_u8(uv.val[0], uv.val[0]);
                uint8x8x2_t vv = vzip_u8(uv.val[1], uv.val[1]);
                int16x8_t U = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(uu.val[0])), v_128);
                int16x8_t V = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vv.val[0])), v_128);

                neon_yuv8_to_bgra(Y, U, V, dst);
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
    std::lock_guard<std::mutex> alk(ps->audio_mtx);
    if (ps->has_audio.load() && ps->audio_clock_started && !ps->audio_done.load()) {
        return ps->audio_base_pts_us + wasapi_movie_played_us();
    }
    auto now = std::chrono::steady_clock::now();
    int64_t elapsed = std::chrono::duration_cast<std::chrono::microseconds>(now - ps->wall_start).count();
    return elapsed - ps->wall_paused_us + ps->audio_tail_offset_us;
}

static void audio_worker(PlayerState *ps)
{
    AMediaExtractor *ex = AMediaExtractor_new();
    if (!ex) { ps->audio_init_done = true; ps->audio_done = true; return; }

    int afd = (ps->audio_fd >= 0) ? ps->audio_fd : ps->fd;
    size_t n_tracks = 0;
    {
        std::lock_guard<std::mutex> ilk(ps->extractor_init_mtx);
        if (AMediaExtractor_setDataSourceFd(ex, afd, ps->file_offset, (off64_t)ps->file_size) != AMEDIA_OK) {
            MP4_LOGE("Audio setDataSourceFd failed (fd=%d off=%lld sz=%zu)", afd, (long long)ps->file_offset, ps->file_size);
            AMediaExtractor_delete(ex);
            ps->audio_init_done = true;
            ps->audio_done = true;
            return;
        }
        n_tracks = AMediaExtractor_getTrackCount(ex);
    }
    std::vector<int> audio_tracks;
    std::vector<std::string> audio_langs;
    for (size_t i = 0; i < n_tracks; ++i) {
        AMediaFormat *fmt = AMediaExtractor_getTrackFormat(ex, i);
        const char *mime = nullptr;
        if (fmt && AMediaFormat_getString(fmt, AMEDIAFORMAT_KEY_MIME, &mime) && mime) {
            if (strncmp(mime, "audio/", 6) == 0) {
                audio_tracks.push_back((int)i);
                const char *lang = nullptr;
                AMediaFormat_getString(fmt, AMEDIAFORMAT_KEY_LANGUAGE, &lang);
                audio_langs.push_back(lang ? lang : "");
            }
        }
        if (fmt) AMediaFormat_delete(fmt);
    }

    if (audio_tracks.empty()) {
        AMediaExtractor_delete(ex);
        ps->audio_init_done = true;
        ps->audio_done = true;
        return;
    }

    int chosen_slot = (ps->audio_track_pref < (int)audio_tracks.size()) ? ps->audio_track_pref : 0;
    for (size_t s = 0; s < audio_langs.size(); ++s) {
        const std::string &lg = audio_langs[s];
        if (ps->audio_track_pref == 1 && (strncasecmp(lg.c_str(), "jpn", 3) == 0 || strcasecmp(lg.c_str(), "ja") == 0)) {
            chosen_slot = (int)s;
            break;
        }
        if (ps->audio_track_pref == 0 && (strncasecmp(lg.c_str(), "eng", 3) == 0 || strcasecmp(lg.c_str(), "en") == 0)) {
            chosen_slot = (int)s;
            break;
        }
    }
    int chosen_idx = audio_tracks[chosen_slot];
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
        ps->audio_init_done = true;
        ps->audio_done = true;
        return;
    }
    MP4_LOGI("Audio track %d started (%s, lang=%s, pref=%d)", chosen_idx, mime ? mime : "?",
             audio_langs[chosen_slot].empty() ? "?" : audio_langs[chosen_slot].c_str(), ps->audio_track_pref);
    AMediaFormat_delete(fmt);
    ps->has_audio = true;
    ps->audio_init_done = true;

    bool decoded_first_frame = false;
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

                    {
                        std::lock_guard<std::mutex> alk(ps->audio_mtx);
                        if (!ps->audio_clock_started) {
                            ps->audio_base_pts_us = info.presentationTimeUs;
                            ps->audio_clock_started = true;
                        }
                    }

                    int sent = 0;
                    int zero_writes = 0;
                    while (!ps->stop_req.load() && sent < total_frames) {
                        if (ps->paused.load()) { usleep(10000); continue; }
                        int wrote = wasapi_movie_write(pcm + sent * ps->audio_channels, total_frames - sent, ps->audio_channels);
                        if (wrote > 0) {
                            sent += wrote;
                            zero_writes = 0;
                        } else if (++zero_writes > 400) {
                            MP4_LOGE("wasapi_movie_write stalled, dropping audio buffer");
                            break;
                        }
                        if (sent < total_frames) usleep(5000);
                    }
                }
            }
            AMediaCodec_releaseOutputBuffer(codec, (size_t)out_idx, false);
        }
    }

    int drain_waits = 0;
    while (!ps->stop_req.load() && wasapi_movie_queued_frames() > 0) {
        if (!ps->paused.load() && ++drain_waits > 300) break; /* max 3s tail drain */
        usleep(10000);
    }
    {
        std::lock_guard<std::mutex> alk(ps->audio_mtx);
        if (ps->has_audio.load() && ps->audio_clock_started) {
            int64_t played = ps->audio_base_pts_us + wasapi_movie_played_us();
            auto now = std::chrono::steady_clock::now();
            int64_t wall_now = std::chrono::duration_cast<std::chrono::microseconds>(now - ps->wall_start).count() - ps->wall_paused_us;
            ps->audio_tail_offset_us = played - wall_now;
        }
        ps->audio_done = true;
    }
    wasapi_movie_stop();

    AMediaCodec_stop(codec);
    AMediaCodec_delete(codec);
    AMediaExtractor_delete(ex);
    MP4_LOGI("Audio worker finished");
}

static void video_worker(PlayerState *ps)
{
    AMediaExtractor *ex = AMediaExtractor_new();
    if (!ex) { ps->video_done = true; return; }

    size_t n_tracks = 0;
    {
        std::lock_guard<std::mutex> ilk(ps->extractor_init_mtx);
        if (AMediaExtractor_setDataSourceFd(ex, ps->fd, ps->file_offset, (off64_t)ps->file_size) != AMEDIA_OK) {
            MP4_LOGE("Video setDataSourceFd failed (fd=%d off=%lld sz=%zu)", ps->fd, (long long)ps->file_offset, ps->file_size);
            AMediaExtractor_delete(ex);
            ps->video_done = true;
            return;
        }
        n_tracks = AMediaExtractor_getTrackCount(ex);
    }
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
    bool decoded_first_frame = false;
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
                    if (!decoded_first_frame || (now_us - target_us < 50000)) {
                        size_t avail_sz = (out_sz > (size_t)info.offset) ? (out_sz - (size_t)info.offset) : (size_t)info.size;
                        yuv420_to_bgra(
                            out_buf + info.offset,
                            avail_sz,
                            color_fmt, stride, slice_h,
                            crop_l, crop_t, vw, vh,
                            tmp_bgra);
                        decoded_first_frame = true;

                        {
                            std::lock_guard<std::mutex> slk(ps->srt_mtx);
                            if (!ps->subtitles.empty() && ps->sub_cfg.enabled) {
                                std::lock_guard<std::mutex> flk(g_font_mtx);
                                char custom_font[512] = {};
                                if (!ps->sub_cfg.font.empty()) {
                                    char font_rel[256];
                                    snprintf(font_rel, sizeof(font_rel), "%s.ttf", ps->sub_cfg.font.c_str());
                                    hle_resolve_path(font_rel, custom_font, sizeof(custom_font));
                                    if (!custom_font[0] || access(custom_font, R_OK) != 0) {
                                        snprintf(font_rel, sizeof(font_rel), "subs/%s.ttf", ps->sub_cfg.font.c_str());
                                        hle_resolve_path(font_rel, custom_font, sizeof(custom_font));
                                    }
                                }
                                if (!custom_font[0] || access(custom_font, R_OK) != 0) {
                                    hle_resolve_path("font.ttf", custom_font, sizeof(custom_font));
                                }
                                if (g_srt_font.init(custom_font[0] ? custom_font : nullptr)) {
                                    g_srt_font.render(tmp_bgra.data(), vw, vh, ps->subtitles, info.presentationTimeUs, ps->sub_cfg);
                                }
                            }
                        }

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
    MP4_LOGI("Video worker finished");
}

} // namespace

// ---- Direct CRI CPK zero-copy MP4 lookup ----
namespace {

static inline uint16_t rd_be16(const uint8_t *p) { return (uint16_t)((p[0] << 8) | p[1]); }
static inline uint32_t rd_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}
static inline uint64_t rd_be64(const uint8_t *p) {
    return ((uint64_t)rd_be32(p) << 32) | rd_be32(p + 4);
}
static inline uint64_t rd_le64(const uint8_t *p) {
    uint64_t v = 0;
    for (int i = 7; i >= 0; --i) v = (v << 8) | p[i];
    return v;
}

static size_t utf_type_size(uint8_t t) {
    switch (t) {
        case 0: case 1: return 1;
        case 2: case 3: return 2;
        case 4: case 5: case 8: case 10: return 4;
        case 6: case 7: case 9: case 11: return 8;
        default: return 0;
    }
}

static uint64_t utf_read_int(const uint8_t *p, uint8_t t) {
    switch (t) {
        case 0: case 1: return p[0];
        case 2: case 3: return rd_be16(p);
        case 4: case 5: case 10: return rd_be32(p);
        case 6: case 7: return rd_be64(p);
        default: return 0;
    }
}

struct UtfCol {
    std::string name;
    uint8_t storage;
    uint8_t type;
    uint64_t const_val;
    size_t row_off;
};

struct UtfTable {
    std::vector<UtfCol> cols;
    const uint8_t *rows = nullptr;
    const char *strings = nullptr;
    size_t strings_sz = 0;
    uint16_t row_len = 0;
    uint32_t num_rows = 0;

    bool parse(const uint8_t *buf, size_t sz) {
        if (sz < 0x20 || memcmp(buf, "@UTF", 4) != 0) return false;
        uint32_t table_sz = rd_be32(buf + 4);
        if (8ull + table_sz > sz) return false;
        uint32_t rows_off = rd_be32(buf + 8) + 8;
        uint32_t str_off  = rd_be32(buf + 12) + 8;
        uint32_t data_off = rd_be32(buf + 16) + 8;
        if (str_off > sz || data_off > sz || rows_off > sz) return false;

        uint16_t num_cols = rd_be16(buf + 24);
        row_len = rd_be16(buf + 26);
        num_rows = rd_be32(buf + 28);
        strings = (const char *)(buf + str_off);
        strings_sz = (data_off > str_off) ? (data_off - str_off) : (sz - str_off);
        rows = buf + rows_off;
        if ((uint64_t)rows_off + (uint64_t)num_rows * row_len > sz) return false;

        size_t p = 32;
        size_t roff = 0;
        cols.clear();
        cols.reserve(num_cols);
        for (uint16_t i = 0; i < num_cols; ++i) {
            if (p + 5 > sz) return false;
            uint8_t fl = buf[p];
            uint32_t noff = rd_be32(buf + p + 1);
            p += 5;
            UtfCol c{};
            c.storage = fl & 0xF0;
            c.type = fl & 0x0F;
            c.const_val = 0;
            c.row_off = 0;
            if (noff < strings_sz) c.name = strings + noff;
            size_t tsz = utf_type_size(c.type);
            if (c.storage == 0x30) {
                if (p + tsz > sz) return false;
                c.const_val = utf_read_int(buf + p, c.type);
                p += tsz;
            } else if (c.storage == 0x50) {
                c.row_off = roff;
                roff += tsz;
            }
            cols.push_back(std::move(c));
        }
        return true;
    }

    int find_col(const char *name) const {
        for (size_t i = 0; i < cols.size(); ++i) {
            if (cols[i].name == name) return (int)i;
        }
        return -1;
    }

    uint64_t get_u64(uint32_t row, int col_idx) const {
        if (col_idx < 0 || row >= num_rows) return 0;
        const UtfCol &c = cols[col_idx];
        if (c.storage == 0x30) return c.const_val;
        if (c.storage == 0x50) return utf_read_int(rows + (size_t)row * row_len + c.row_off, c.type);
        return 0;
    }

    const char *get_str(uint32_t row, int col_idx) const {
        uint64_t off = get_u64(row, col_idx);
        return (off < strings_sz) ? (strings + off) : "";
    }
};

static bool check_mp4_ftyp(int fd, off64_t off) {
    uint8_t hdr[12] = {};
    if (pread(fd, hdr, sizeof(hdr), off) != (ssize_t)sizeof(hdr)) return false;
    if (memcmp(hdr, "CRILAYLA", 8) == 0) return false;
    return memcmp(hdr + 4, "ftyp", 4) == 0;
}

static bool find_mp4_in_cpk(const char *cpk_path, const char *entry_path, int *out_fd, off64_t *out_off, size_t *out_sz) {
    int fd = open(cpk_path, O_RDONLY);
    if (fd < 0) return false;

    uint8_t hdr[32] = {};
    if (pread(fd, hdr, sizeof(hdr), 0) != (ssize_t)sizeof(hdr) || memcmp(hdr, "CPK ", 4) != 0) {
        MP4_LOGI("CPK %s: bad magic", cpk_path);
        close(fd);
        return false;
    }
    uint64_t utf_sz = rd_le64(hdr + 8);
    if (utf_sz < 32 || utf_sz > 1024 * 1024) {
        MP4_LOGI("CPK %s: bad utf_sz=%llu", cpk_path, (unsigned long long)utf_sz);
        close(fd);
        return false;
    }

    std::vector<uint8_t> hbuf((size_t)utf_sz);
    if (pread(fd, hbuf.data(), (size_t)utf_sz, 16) != (ssize_t)utf_sz) { close(fd); return false; }

    UtfTable htbl;
    if (!htbl.parse(hbuf.data(), hbuf.size()) || htbl.num_rows == 0) {
        MP4_LOGI("CPK %s: htbl parse failed", cpk_path);
        close(fd);
        return false;
    }

    uint64_t toc_off = htbl.get_u64(0, htbl.find_col("TocOffset"));
    uint64_t toc_sz  = htbl.get_u64(0, htbl.find_col("TocSize"));
    uint64_t cnt_off = htbl.get_u64(0, htbl.find_col("ContentOffset"));
    if (toc_off == 0 || toc_sz < 32 || toc_sz > 32 * 1024 * 1024) {
        MP4_LOGI("CPK %s: bad toc_off=%llu toc_sz=%llu", cpk_path, (unsigned long long)toc_off, (unsigned long long)toc_sz);
        close(fd);
        return false;
    }

    std::vector<uint8_t> tbuf((size_t)toc_sz);
    if (pread(fd, tbuf.data(), (size_t)toc_sz, (off64_t)toc_off) != (ssize_t)toc_sz) { close(fd); return false; }
    size_t utf_off = (tbuf.size() >= 20 && memcmp(tbuf.data(), "TOC ", 4) == 0) ? 16 : 0;

    UtfTable toc;
    if (!toc.parse(tbuf.data() + utf_off, tbuf.size() - utf_off)) {
        MP4_LOGI("CPK %s: toc parse failed (utf_off=%zu)", cpk_path, utf_off);
        close(fd);
        return false;
    }

    int c_dir  = toc.find_col("DirName");
    int c_file = toc.find_col("FileName");
    int c_fsz  = toc.find_col("FileSize");
    int c_esz  = toc.find_col("ExtractSize");
    int c_off  = toc.find_col("FileOffset");
    if (c_file < 0 || c_fsz < 0 || c_off < 0) { close(fd); return false; }

    for (uint32_t r = 0; r < toc.num_rows; ++r) {
        const char *dn = (c_dir >= 0) ? toc.get_str(r, c_dir) : "";
        const char *fn = toc.get_str(r, c_file);
        char full[256];
        if (dn && dn[0]) snprintf(full, sizeof(full), "%s/%s", dn, fn);
        else snprintf(full, sizeof(full), "%s", fn);
        if (strcasecmp(full, entry_path) != 0) continue;

        uint64_t fsz = toc.get_u64(r, c_fsz);
        uint64_t esz = (c_esz >= 0) ? toc.get_u64(r, c_esz) : fsz;
        uint64_t foff = toc.get_u64(r, c_off);
        if (fsz == 0 || fsz != esz) {
            MP4_LOGI("CPK %s: %s compressed (fsz=%llu esz=%llu)", cpk_path, full, (unsigned long long)fsz, (unsigned long long)esz);
            close(fd);
            return false;
        }

        uint64_t base1 = (cnt_off < toc_off) ? cnt_off : toc_off;
        uint64_t base2 = cnt_off;
        off64_t cand[2] = { (off64_t)(base1 + foff), (off64_t)(base2 + foff) };
        for (int k = 0; k < 2; ++k) {
            if (k == 1 && cand[1] == cand[0]) continue;
            if (check_mp4_ftyp(fd, cand[k])) {
                *out_fd = fd;
                *out_off = cand[k];
                *out_sz = (size_t)fsz;
                return true;
            }
        }
        MP4_LOGI("CPK %s: %s ftyp mismatch (toc=%llu cnt=%llu foff=%llu)", cpk_path, full,
                 (unsigned long long)toc_off, (unsigned long long)cnt_off, (unsigned long long)foff);
        close(fd);
        return false;
    }

    close(fd);
    return false;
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
    ps->audio_fd = -1;
    ps->file_offset = 0;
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

int android_mp4_open_cpk(const char *cpk_entry_path, int audio_track, int volume, int audio_delay_ms)
{
    android_mp4_close();
    if (!cpk_entry_path || !*cpk_entry_path) return 0;

    static const char *const kCpkPaths[] = {
        "en/a5.cpk", "en/a4.cpk", "en/a3.cpk", "en/a2.cpk", "en/a1.cpk",
        "a5.cpk", "a4.cpk", "a3.cpk", "a2.cpk", "a1.cpk"
    };
    int fd = -1;
    off64_t off = 0;
    size_t sz = 0;
    char found_cpk[512] = {};
    for (size_t i = 0; i < sizeof(kCpkPaths) / sizeof(kCpkPaths[0]); ++i) {
        char resolved[512] = {};
        hle_resolve_path(kCpkPaths[i], resolved, sizeof(resolved));
        if (resolved[0] && find_mp4_in_cpk(resolved, cpk_entry_path, &fd, &off, &sz)) {
            snprintf(found_cpk, sizeof(found_cpk), "%s", resolved);
            break;
        }
        if (find_mp4_in_cpk(kCpkPaths[i], cpk_entry_path, &fd, &off, &sz)) {
            snprintf(found_cpk, sizeof(found_cpk), "%s", kCpkPaths[i]);
            break;
        }
    }
    if (fd < 0) return 0;

    int afd = open(found_cpk, O_RDONLY);
    if (afd < 0) {
        char proc_fd[64];
        snprintf(proc_fd, sizeof(proc_fd), "/proc/self/fd/%d", fd);
        afd = open(proc_fd, O_RDONLY);
    }
    if (afd < 0) {
        close(fd);
        return 0;
    }

    std::lock_guard<std::mutex> lk(g_api_mtx);
    PlayerState *ps = new PlayerState();
    ps->fd = fd;
    ps->audio_fd = afd;
    ps->file_offset = off;
    ps->file_size = sz;
    ps->audio_track_pref = audio_track;
    ps->volume = volume;
    ps->audio_delay_us = (int64_t)audio_delay_ms * 1000LL;
    ps->wall_start = std::chrono::steady_clock::now();

    g_ps = ps;
    ps->audio_thread = std::thread(audio_worker, ps);
    ps->video_thread = std::thread(video_worker, ps);
    MP4_LOGI("Opened MP4 direct from %s (%s off=%lld size=%zu track=%d)",
             found_cpk, cpk_entry_path, (long long)off, sz, audio_track);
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

    if (ps->audio_fd >= 0) {
        close(ps->audio_fd);
        ps->audio_fd = -1;
    }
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
    wasapi_movie_set_paused(p ? 1 : 0);
    std::lock_guard<std::mutex> alk(g_ps->audio_mtx);
    if (p) {
        g_ps->pause_begin = std::chrono::steady_clock::now();
    } else {
        auto dur = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - g_ps->pause_begin).count();
        g_ps->wall_paused_us += dur;
    }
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
    if (!dst_bgra || !dst_pitch || vw <= 0 || vh <= 0) return 0;

    std::vector<uint8_t> src;
    int sw = 0, sh = 0;
    {
        std::lock_guard<std::mutex> lk(g_api_mtx);
        if (!g_ps) return 0;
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
    if (!g_ps->audio_init_done.load()) return 0;
    if (g_ps->has_audio.load() && !g_ps->audio_done.load()) return 0;
    std::lock_guard<std::mutex> flk(g_ps->frame_mtx);
    return g_ps->frame_ready ? 0 : 1;
}

int android_mp4_load_srt_mem(const void *data, size_t size)
{
    if (!data || size == 0 || size > 8 * 1024 * 1024) return 0;
    std::vector<srt::Cue> parsed = srt::parse_srt((const uint8_t *)data, size);
    if (parsed.empty()) return 0;

    srt::SubtitleConfig cfg;
    char ini_path[512] = {};
    hle_resolve_path("udg_movie.ini", ini_path, sizeof(ini_path));
    if (ini_path[0] && access(ini_path, R_OK) == 0) {
        srt::load_subtitle_config(ini_path, cfg);
    } else {
        hle_resolve_path("en/udg_movie.ini", ini_path, sizeof(ini_path));
        if (ini_path[0] && access(ini_path, R_OK) == 0) {
            srt::load_subtitle_config(ini_path, cfg);
        }
    }

    std::lock_guard<std::mutex> lk(g_api_mtx);
    if (!g_ps) return 0;
    size_t count = parsed.size();
    {
        std::lock_guard<std::mutex> slk(g_ps->srt_mtx);
        g_ps->subtitles.swap(parsed);
        g_ps->sub_cfg = cfg;
    }
    MP4_LOGI("Loaded %zu SRT cues from memory", count);
    return 1;
}

int android_mp4_load_srt_file(const char *path)
{
    if (!path || !*path) return 0;
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;

    off_t fsz = lseek(fd, 0, SEEK_END);
    if (fsz <= 0 || fsz > 8 * 1024 * 1024) {
        close(fd);
        return 0;
    }
    lseek(fd, 0, SEEK_SET);
    std::vector<char> buf((size_t)fsz);
    size_t got = 0;
    while (got < (size_t)fsz) {
        ssize_t r = read(fd, buf.data() + got, (size_t)fsz - got);
        if (r < 0) {
            if (errno == EINTR) continue;
            close(fd);
            return 0;
        }
        if (r == 0) break;
        got += (size_t)r;
    }
    close(fd);
    if (got == 0) return 0;
    return android_mp4_load_srt_mem(buf.data(), got);
}

} // extern "C"
