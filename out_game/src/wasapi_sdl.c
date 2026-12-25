#include "wasapi_sdl.h"
#include <SDL.h>
#include <pthread.h>
#include <unistd.h>
#include <android/log.h>

#define WASAPI_LOGI(...) __android_log_print(ANDROID_LOG_INFO,  "pcrecomp-audio", __VA_ARGS__)
#define WASAPI_LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "pcrecomp-audio", __VA_ARGS__)

#define ARG1(c) ((c)->rcx)
#define ARG2(c) ((c)->rdx)
#define ARG3(c) ((c)->r8)
#define ARG4(c) ((c)->r9)
#define ARG5(c) rd64((c)->rsp + 0x28ull)
#define ARG6(c) rd64((c)->rsp + 0x30ull)
#define ARG7(c) rd64((c)->rsp + 0x38ull)
#define RET64(c, v) ((c)->rax = (uint64_t)(v))

extern void hle_signal_event(uint64_t h);

static struct { uint64_t vtbl[8];  } g_mm_enum_vtbl, g_mm_dev_vtbl, g_render_vtbl;
static struct { uint64_t vtbl[16]; } g_client_vtbl;
static struct { uint64_t *vptr; } g_mm_enum, g_mm_dev, g_audio_client, g_render_client;

static SDL_AudioDeviceID g_audio_dev = 0;
static pthread_mutex_t g_dev_mtx = PTHREAD_MUTEX_INITIALIZER;
static uint32_t g_audio_rate = 48000;
static int      g_audio_is_float = 0;
static uint32_t g_frame_bytes = 8;
static uint32_t g_buffer_frames = 2048;
static uint8_t *g_scratch_buf = NULL;
static uint32_t g_scratch_cap = 0;
static uint64_t g_audio_event = 0;
static volatile int g_pump_running = 0;
static volatile int g_audio_started = 0;

/* Movie audio ring buffer (stereo S16 at movie's native sample rate) */
#define MOVIE_RING_FRAMES (48000 * 2) /* 2 seconds */
static pthread_mutex_t g_mov_mtx = PTHREAD_MUTEX_INITIALIZER;
static int16_t  g_mov_ring[MOVIE_RING_FRAMES * 2];
static uint32_t g_mov_rpos = 0;
static uint32_t g_mov_wpos = 0;
static uint32_t g_mov_count = 0;
static uint32_t g_mov_src_rate = 48000;
static uint64_t g_mov_played_out_frames = 0;
static double   g_mov_resamp_pos = 0.0;
static volatile int g_mov_active = 0;
static volatile int g_mov_paused = 0;

void wasapi_movie_start(int src_rate)
{
    pthread_mutex_lock(&g_mov_mtx);
    g_mov_rpos = 0;
    g_mov_wpos = 0;
    g_mov_count = 0;
    g_mov_src_rate = (src_rate > 0) ? (uint32_t)src_rate : 48000;
    g_mov_played_out_frames = 0;
    g_mov_resamp_pos = 0.0;
    g_mov_paused = 0;
    g_mov_active = 1;
    pthread_mutex_unlock(&g_mov_mtx);
}

void wasapi_movie_set_paused(int paused)
{
    pthread_mutex_lock(&g_mov_mtx);
    g_mov_paused = paused ? 1 : 0;
    pthread_mutex_unlock(&g_mov_mtx);
}

void wasapi_movie_stop(void)
{
    pthread_mutex_lock(&g_mov_mtx);
    g_mov_active = 0;
    g_mov_paused = 0;
    g_mov_count = 0;
    pthread_mutex_unlock(&g_mov_mtx);
}

uint32_t wasapi_movie_queued_frames(void)
{
    pthread_mutex_lock(&g_mov_mtx);
    uint32_t c = g_mov_count;
    pthread_mutex_unlock(&g_mov_mtx);
    return c;
}

int64_t wasapi_movie_played_us(void)
{
    pthread_mutex_lock(&g_mov_mtx);
    uint64_t f = g_mov_played_out_frames;
    uint32_t r = g_audio_rate ? g_audio_rate : 48000;
    pthread_mutex_unlock(&g_mov_mtx);
    return (int64_t)((f * 1000000ULL) / r);
}

int wasapi_movie_write(const int16_t *pcm, int frames, int channels)
{
    if (!pcm || frames <= 0) return 0;
    pthread_mutex_lock(&g_mov_mtx);
    if (!g_mov_active) {
        pthread_mutex_unlock(&g_mov_mtx);
        return 0;
    }
    uint32_t space = MOVIE_RING_FRAMES - g_mov_count;
    uint32_t n = ((uint32_t)frames < space) ? (uint32_t)frames : space;
    for (uint32_t i = 0; i < n; i++) {
        int16_t l = (channels == 1) ? pcm[i] : pcm[i * channels + 0];
        int16_t r = (channels == 1) ? pcm[i] : pcm[i * channels + 1];
        uint32_t idx = (g_mov_wpos + i) % MOVIE_RING_FRAMES;
        g_mov_ring[idx * 2 + 0] = l;
        g_mov_ring[idx * 2 + 1] = r;
    }
    g_mov_wpos = (g_mov_wpos + n) % MOVIE_RING_FRAMES;
    g_mov_count += n;
    pthread_mutex_unlock(&g_mov_mtx);
    return (int)n;
}

static void *wasapi_pump_thread(void *arg)
{
    (void)arg;
    while (g_pump_running) {
        uint64_t ev = 0;
        pthread_mutex_lock(&g_dev_mtx);
        if (g_audio_started && g_audio_event && g_audio_dev) {
            uint32_t q = SDL_GetQueuedAudioSize(g_audio_dev);
            uint32_t max_bytes = g_buffer_frames * g_frame_bytes;
            if (q < max_bytes) ev = g_audio_event;
        }
        pthread_mutex_unlock(&g_dev_mtx);
        if (ev) hle_signal_event(ev);
        usleep(5000); /* 5 ms */
    }
    return NULL;
}

/* CLSID_MMDeviceEnumerator: {BCDE0395-E52F-467C-8E3D-C4579291692E} */
static const uint8_t CLSID_MMDeviceEnumerator_bytes[16] = {
    0x95, 0x03, 0xDE, 0xBC, 0x2F, 0xE5, 0x7C, 0x46,
    0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E
};

void wasapi_CoCreateInstance(CPU *c)
{
    uint64_t rclsid = ARG1(c);
    uint64_t ppv    = ARG5(c);
    if (rclsid && memcmp((const void *)(uintptr_t)rclsid, CLSID_MMDeviceEnumerator_bytes, 16) == 0) {
        if (ppv) wr64(ppv, (uint64_t)(uintptr_t)&g_mm_enum);
        WASAPI_LOGI("CoCreateInstance(MMDeviceEnumerator) -> S_OK");
        RET64(c, 0);
        return;
    }
    if (ppv) wr64(ppv, 0);
    RET64(c, 0x80004002u); /* E_NOINTERFACE */
}

static void mm_enum_get_default(CPU *c)
{
    uint32_t data_flow = (uint32_t)ARG2(c);
    uint64_t pp_dev    = ARG4(c);
    if (data_flow != 0) { /* eRender = 0; reject capture */
        if (pp_dev) wr64(pp_dev, 0);
        RET64(c, 0x80070490u); /* ERROR_NOT_FOUND */
        return;
    }
    if (pp_dev) wr64(pp_dev, (uint64_t)(uintptr_t)&g_mm_dev);
    RET64(c, 0);
}

static void mm_dev_activate(CPU *c)
{
    uint64_t ppv = ARG5(c);
    if (ppv) wr64(ppv, (uint64_t)(uintptr_t)&g_audio_client);
    RET64(c, 0);
}

static void mm_dev_get_state(CPU *c)
{
    if (ARG2(c)) wr32(ARG2(c), 1); /* DEVICE_STATE_ACTIVE */
    RET64(c, 0);
}

static void ac_initialize(CPU *c)
{
    uint64_t hns_buf = ARG4(c);
    uint64_t p_fmt   = ARG6(c);
    if (!p_fmt) { RET64(c, 0x80070057u); return; }

    uint16_t tag      = rd16(p_fmt + 0);
    uint16_t channels = rd16(p_fmt + 2);
    uint32_t rate     = rd32(p_fmt + 4);
    uint16_t blk      = rd16(p_fmt + 12);
    uint16_t bits     = rd16(p_fmt + 14);
    int is_float = (tag == 3);
    if (tag == 0xFFFE) {
        uint32_t sub_d1 = rd32(p_fmt + 24);
        is_float = (sub_d1 == 3);
    }

    if (!(SDL_WasInit(SDL_INIT_AUDIO) & SDL_INIT_AUDIO)) {
        SDL_InitSubSystem(SDL_INIT_AUDIO);
    }
    pthread_mutex_lock(&g_dev_mtx);
    if (g_audio_dev) {
        SDL_CloseAudioDevice(g_audio_dev);
        g_audio_dev = 0;
    }
    pthread_mutex_unlock(&g_dev_mtx);

    SDL_AudioSpec want = {0}, have = {0};
    want.freq     = (int)rate;
    want.channels = (Uint8)channels;
    want.samples  = 1024;
    if (is_float && bits == 32) want.format = AUDIO_F32LSB;
    else if (bits == 16)        want.format = AUDIO_S16LSB;
    else if (bits == 32)        want.format = AUDIO_S32LSB;
    else                        want.format = AUDIO_S16LSB;

    g_audio_dev = SDL_OpenAudioDevice(NULL, 0, &want, &have, 0);
    if (!g_audio_dev) {
        WASAPI_LOGE("SDL_OpenAudioDevice failed: %s", SDL_GetError());
        RET64(c, 0x80004005u);
        return;
    }

    g_audio_rate = (uint32_t)have.freq;
    g_audio_is_float = (have.format == AUDIO_F32LSB) ? 1 : 0;
    g_frame_bytes = blk ? blk : (uint32_t)(channels * (bits / 8));
    if (g_frame_bytes == 0) g_frame_bytes = 8;

    uint32_t frames = hns_buf ? (uint32_t)((hns_buf * rate) / 10000000ULL) : 2048;
    if (frames < 1024) frames = 1024;
    if (frames > 16384) frames = 16384;
    g_buffer_frames = frames;

    uint32_t need = g_buffer_frames * g_frame_bytes;
    if (need > g_scratch_cap) {
        free(g_scratch_buf);
        g_scratch_buf = (uint8_t *)calloc(1, need);
        g_scratch_cap = need;
    }

    WASAPI_LOGI("Initialize: %u Hz, %u ch, %u-bit (%s), buf=%u frames (dev=%u)",
                rate, channels, bits, is_float ? "float" : "pcm", g_buffer_frames, g_audio_dev);
    RET64(c, 0);
}

static void ac_get_buffer_size(CPU *c)
{
    if (ARG2(c)) wr32(ARG2(c), g_buffer_frames);
    RET64(c, 0);
}

static void ac_get_stream_latency(CPU *c)
{
    if (ARG2(c)) wr64(ARG2(c), 100000ULL);
    RET64(c, 0);
}

static void ac_get_current_padding(CPU *c)
{
    uint32_t queued = g_audio_dev ? SDL_GetQueuedAudioSize(g_audio_dev) : 0;
    uint32_t frames = g_frame_bytes ? (queued / g_frame_bytes) : 0;
    if (frames > g_buffer_frames) frames = g_buffer_frames;
    if (ARG2(c)) wr32(ARG2(c), frames);
    RET64(c, 0);
}

static void ac_is_format_supported(CPU *c)
{
    if (ARG4(c)) wr64(ARG4(c), 0);
    RET64(c, 0); /* S_OK */
}

static void ac_get_mix_format(CPU *c)
{
    uint8_t *wf = (uint8_t *)calloc(1, 40);
    if (!wf) { RET64(c, 0x8007000Eu); return; }
    uint64_t p = (uint64_t)(uintptr_t)wf;
    wr16(p + 0,  1);            /* WAVE_FORMAT_PCM */
    wr16(p + 2,  2);            /* nChannels */
    wr32(p + 4,  48000);        /* nSamplesPerSec */
    wr32(p + 8,  48000 * 4);    /* nAvgBytesPerSec */
    wr16(p + 12, 4);            /* nBlockAlign */
    wr16(p + 14, 16);           /* wBitsPerSample */
    wr16(p + 16, 0);            /* cbSize */
    if (ARG2(c)) wr64(ARG2(c), p);
    RET64(c, 0);
}

static void ac_get_device_period(CPU *c)
{
    if (ARG2(c)) wr64(ARG2(c), 100000ULL);
    if (ARG3(c)) wr64(ARG3(c), 100000ULL);
    RET64(c, 0);
}

static void ac_start(CPU *c)
{
    (void)c;
    g_audio_started = 1;
    if (g_audio_dev) SDL_PauseAudioDevice(g_audio_dev, 0);
    if (g_audio_event && !g_pump_running) {
        g_pump_running = 1;
        pthread_t th;
        if (pthread_create(&th, NULL, wasapi_pump_thread, NULL) == 0) pthread_detach(th);
    }
    WASAPI_LOGI("AudioClient::Start()");
    RET64(c, 0);
}

static void ac_stop(CPU *c)
{
    g_audio_started = 0;
    if (g_audio_dev) SDL_PauseAudioDevice(g_audio_dev, 1);
    RET64(c, 0);
}

static void ac_reset(CPU *c)
{
    if (g_audio_dev) SDL_ClearQueuedAudio(g_audio_dev);
    RET64(c, 0);
}

static void ac_set_event_handle(CPU *c)
{
    g_audio_event = ARG2(c);
    RET64(c, 0);
}

static void ac_get_service(CPU *c)
{
    if (ARG3(c)) wr64(ARG3(c), (uint64_t)(uintptr_t)&g_render_client);
    RET64(c, 0);
}

static void rc_get_buffer(CPU *c)
{
    uint32_t frames = (uint32_t)ARG2(c);
    uint32_t need = frames * g_frame_bytes;
    if (need > g_scratch_cap) {
        free(g_scratch_buf);
        g_scratch_buf = (uint8_t *)calloc(1, need);
        g_scratch_cap = need;
    }
    if (ARG3(c)) wr64(ARG3(c), (uint64_t)(uintptr_t)g_scratch_buf);
    RET64(c, 0);
}

static void rc_release_buffer(CPU *c)
{
    uint32_t frames = (uint32_t)ARG2(c);
    uint32_t flags  = (uint32_t)ARG3(c);
    if (frames > 0 && g_audio_dev && g_scratch_buf && g_frame_bytes > 0) {
        uint32_t max_frames = g_scratch_cap / g_frame_bytes;
        if (frames > max_frames) frames = max_frames;
        uint32_t bytes = frames * g_frame_bytes;
        if (flags & 2u) memset(g_scratch_buf, 0, bytes);

        if (g_mov_active && !g_mov_paused) {
            pthread_mutex_lock(&g_mov_mtx);
            if (g_mov_active && !g_mov_paused && g_mov_count > 0) {
                double step = (double)g_mov_src_rate / (double)(g_audio_rate ? g_audio_rate : 48000);
                uint32_t mixed_frames = 0;
                for (uint32_t i = 0; i < frames; i++) {
                    uint32_t idx = (uint32_t)g_mov_resamp_pos;
                    if (idx >= g_mov_count) break;
                    double frac = g_mov_resamp_pos - (double)idx;
                    uint32_t r0 = (g_mov_rpos + idx) % MOVIE_RING_FRAMES;
                    uint32_t r1 = (idx + 1 < g_mov_count) ? ((g_mov_rpos + idx + 1) % MOVIE_RING_FRAMES) : r0;
                    int32_t ml = (int32_t)((double)g_mov_ring[r0 * 2 + 0] * (1.0 - frac) + (double)g_mov_ring[r1 * 2 + 0] * frac);
                    int32_t mr = (int32_t)((double)g_mov_ring[r0 * 2 + 1] * (1.0 - frac) + (double)g_mov_ring[r1 * 2 + 1] * frac);
                    if (g_audio_is_float && g_frame_bytes == 8) {
                        float *fbuf = (float *)g_scratch_buf;
                        fbuf[i * 2 + 0] += (float)ml / 32768.0f;
                        fbuf[i * 2 + 1] += (float)mr / 32768.0f;
                    } else if (g_frame_bytes == 4) {
                        int16_t *sbuf = (int16_t *)g_scratch_buf;
                        int32_t l = (int32_t)sbuf[i * 2 + 0] + ml;
                        int32_t r = (int32_t)sbuf[i * 2 + 1] + mr;
                        if (l > 32767) l = 32767; else if (l < -32768) l = -32768;
                        if (r > 32767) r = 32767; else if (r < -32768) r = -32768;
                        sbuf[i * 2 + 0] = (int16_t)l;
                        sbuf[i * 2 + 1] = (int16_t)r;
                    }
                    g_mov_resamp_pos += step;
                    mixed_frames++;
                }
                uint32_t consumed = (uint32_t)g_mov_resamp_pos;
                if (consumed > g_mov_count) consumed = g_mov_count;
                g_mov_rpos = (g_mov_rpos + consumed) % MOVIE_RING_FRAMES;
                g_mov_count -= consumed;
                g_mov_resamp_pos -= (double)consumed;
                g_mov_played_out_frames += mixed_frames;
            }
            pthread_mutex_unlock(&g_mov_mtx);
        }

        SDL_QueueAudio(g_audio_dev, g_scratch_buf, bytes);
    }
    RET64(c, 0);
}

void wasapi_init(wasapi_alloc_dyn_fn alloc_fn, uint64_t d_ok, uint64_t d_addref, uint64_t d_release)
{
    for (int i = 0; i < 8; i++) {
        g_mm_enum_vtbl.vtbl[i] = d_ok;
        g_mm_dev_vtbl.vtbl[i]  = d_ok;
        g_render_vtbl.vtbl[i]  = d_ok;
    }
    for (int i = 0; i < 16; i++) g_client_vtbl.vtbl[i] = d_ok;

    uint64_t *vts[] = { g_mm_enum_vtbl.vtbl, g_mm_dev_vtbl.vtbl, g_client_vtbl.vtbl, g_render_vtbl.vtbl };
    for (int k = 0; k < 4; k++) { vts[k][1] = d_addref; vts[k][2] = d_release; }

    g_mm_enum_vtbl.vtbl[4] = alloc_fn("mm_enum_def",   mm_enum_get_default);
    g_mm_dev_vtbl.vtbl[3]  = alloc_fn("mm_dev_act",    mm_dev_activate);
    g_mm_dev_vtbl.vtbl[6]  = alloc_fn("mm_dev_state",  mm_dev_get_state);

    g_client_vtbl.vtbl[3]  = alloc_fn("ac_init",       ac_initialize);
    g_client_vtbl.vtbl[4]  = alloc_fn("ac_bufsz",      ac_get_buffer_size);
    g_client_vtbl.vtbl[5]  = alloc_fn("ac_latency",    ac_get_stream_latency);
    g_client_vtbl.vtbl[6]  = alloc_fn("ac_padding",    ac_get_current_padding);
    g_client_vtbl.vtbl[7]  = alloc_fn("ac_issup",      ac_is_format_supported);
    g_client_vtbl.vtbl[8]  = alloc_fn("ac_mixfmt",     ac_get_mix_format);
    g_client_vtbl.vtbl[9]  = alloc_fn("ac_period",     ac_get_device_period);
    g_client_vtbl.vtbl[10] = alloc_fn("ac_start",      ac_start);
    g_client_vtbl.vtbl[11] = alloc_fn("ac_stop",       ac_stop);
    g_client_vtbl.vtbl[12] = alloc_fn("ac_reset",      ac_reset);
    g_client_vtbl.vtbl[13] = alloc_fn("ac_setevt",     ac_set_event_handle);
    g_client_vtbl.vtbl[14] = alloc_fn("ac_getsrv",     ac_get_service);

    g_render_vtbl.vtbl[3]  = alloc_fn("rc_getbuf",     rc_get_buffer);
    g_render_vtbl.vtbl[4]  = alloc_fn("rc_relbuf",     rc_release_buffer);

    g_mm_enum.vptr      = g_mm_enum_vtbl.vtbl;
    g_mm_dev.vptr       = g_mm_dev_vtbl.vtbl;
    g_audio_client.vptr = g_client_vtbl.vtbl;
    g_render_client.vptr= g_render_vtbl.vtbl;
}
