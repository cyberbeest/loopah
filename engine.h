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
void engine_monitor_set_volume(float v);     /* 0..1: how loud the live input is in the mix */

/* Transport: plays all tracks together; each track loops. The output stays open
 * while the monitor or the transport is on. */
bool engine_transport_start(const char *sink, int out_ms, int prime_ms, char *err, int errlen);
void engine_transport_stop(void);
bool engine_transport_running(void);
/* Preview: plays one clip from its start, independent of the tracks. */
bool engine_preview_start(const char *path, const char *sink, int out_ms, int prime_ms, char *err, int errlen);
void engine_preview_stop(void);
bool engine_preview_running(void);
/* A log of when the tracks were heard playing. Times are CLOCK_MONOTONIC microseconds, the
 * moment the loop's position 0 reached the speakers (output latency included). A run ends
 * when the transport stops or a loop is replaced. tag[] is whatever the application passed to
 * engine_track_set_tag() for that track, so it can tell which clip a loop came from. */
typedef struct {
    int64_t heard_start_us, heard_stop_us;       /* stop is 0 while the run is still going */
    int64_t requested_us;                        /* when the start was asked for (for diagnosis) */
    size_t loop_frames[ENGINE_MAX_TRACKS];       /* 0: that track was empty */
    int tag[ENGINE_MAX_TRACKS];
} EngineRun;
int  engine_runs_copy(EngineRun *out, int max);  /* the latest runs, oldest first */
void engine_track_set_tag(int idx, int tag);     /* call before engine_track_set */
void engine_latencies(double *in_ms, double *out_ms);   /* capture and playback latency, as measured by Pulse */
int64_t engine_now_us(void);
/* What the engine actually did, with the moment it was HEARD (CLOCK_MONOTONIC microseconds, output
 * latency included). A request (a mute, a new clip) takes effect at the start of a round, so the
 * moment it happened is not the moment it was asked for. Poll these from a normal thread. */
enum { ENGINE_EV_TRANSPORT_START = 1, ENGINE_EV_TRANSPORT_STOP, ENGINE_EV_CLIP_START, ENGINE_EV_MUTE_APPLIED };
typedef struct { int type, track, audible; int64_t heard_us; } EngineEvent;
int engine_events_poll(EngineEvent *out, int max);        /* returns how many were copied */
bool engine_track_set(int idx, const float *pcm, size_t frames);   /* pcm NULL clears the track */
size_t engine_track_frames(int idx);                              /* length of a track's loop, 0 if empty */
size_t engine_track_position(int idx);                            /* frames into the loop, as last written to the output */
void engine_track_set_volume(int idx, float v);                   /* 0..1 */
void engine_track_set_mute(int idx, bool mute);                   /* while playing, applies at the start of the track's next round */
uint32_t engine_track_generation(int idx);                        /* changes whenever a different clip starts playing in the track */
bool engine_track_audible(int idx);                               /* the track is making sound right now */
int  engine_track_pending(int idx);                               /* 1: a clip waits for the next round; 2: a mute change waits */
void engine_gc(void);                                             /* frees retired buffers; call from time to time */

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
/* For the tests only: drive the track mixer by hand, with no sound server. */
void engine_test_begin(void);
void engine_test_mix(float *out, size_t frames);
#endif
