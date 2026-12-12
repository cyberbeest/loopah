#ifndef ENGINE_H
#define ENGINE_H
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

typedef struct { char name[256]; char desc[256]; } DevInfo;

/* Device lists (blocking until the server answered). Returns count. */
int  engine_list_sources(DevInfo *out, int max);
int  engine_list_sinks(DevInfo *out, int max);

/* Input: always-on capture. in_ms is the capture chunk size. */
bool engine_input_start(const char *source, int in_ms, char *err, int errlen);
void engine_input_stop(void);
bool engine_input_running(void);

/* Monitor: plays the captured input to the output. out_ms: playback buffer,
 * prime_ms: audio buffered before the output starts. Needs the input running. */
#define ENGINE_MAX_TRACKS 8

bool engine_monitor_start(const char *sink, int out_ms, int prime_ms, char *err, int errlen);
void engine_monitor_stop(void);
bool engine_monitor_running(void);

/* Transport: plays all tracks together; each track loops. The output stays open
 * while the monitor or the transport is on. */
bool engine_transport_start(const char *sink, int out_ms, int prime_ms, char *err, int errlen);
void engine_transport_stop(void);
bool engine_transport_running(void);
/* Preview: plays one clip from its start, independent of the tracks. */
bool engine_preview_start(const char *path, const char *sink, int out_ms, int prime_ms, char *err, int errlen);
void engine_preview_stop(void);
bool engine_preview_running(void);
bool engine_track_set(int idx, const float *pcm, size_t frames);   /* pcm NULL clears the track */
void engine_track_set_volume(int idx, float v);                   /* 0..1 */
void engine_track_set_mute(int idx, bool mute);

float  engine_peak(void);          /* input peak since last call, 0..1 */
double engine_latency_ms(void);    /* estimated delay while monitoring */
int    engine_underruns(void);

/* Waveform of the input: one column (min/max, -1..1) per WAVE_COL_MS. */
#define WAVE_COL_MS 10
uint64_t engine_wave_head(void);   /* number of columns produced so far */
void     engine_wave_get(uint64_t idx, float *mn, float *mx);
/* Mirrors of the system mixer. */
int  engine_get_sink_volume_pct(const char *sink);          /* -1 on failure */
bool engine_set_sink_volume_pct(const char *sink, int pct);
int  engine_source_alsa_card(const char *source);           /* -1 if unknown */
#endif
