#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

int  android_mp4_open_mem(const void *data, size_t size, int audio_track, int volume, int audio_delay_ms);
int  android_mp4_open_cpk(const char *cpk_entry_path, int audio_track, int volume, int audio_delay_ms);
void android_mp4_close(void);
void android_mp4_set_paused(int paused);
int  android_mp4_has_frame(void);
int  android_mp4_pop_frame(uint8_t *dst_bgra, uint32_t dst_pitch, int vw, int vh, int letterbox, int swap_rb);
int  android_mp4_is_finished(void);
int  android_mp4_load_srt_mem(const void *data, size_t size);
int  android_mp4_load_srt_file(const char *path);

#ifdef __cplusplus
}
#endif
