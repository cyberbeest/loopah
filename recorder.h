#ifndef RECORDER_H
#define RECORDER_H
#include <stdbool.h>
#include <stdint.h>

/* Continuous recording with a smart noise gate. Audio is pushed from the
 * capture callback; a background thread detects when music starts and stops
 * and writes each take as a timestamped Opus file (128 kbps, stereo). */

bool recorder_start(const char *dir);       /* idempotent */
void recorder_stop(void);                   /* closes an open clip */
void recorder_push(const float *interleaved, int frames, int64_t first_us);   /* stereo, 48 kHz; real-time safe.
                                                                    first_us: when the first frame reached the microphone (CLOCK_MONOTONIC) */

/* Called from the recorder thread when a clip is complete: its file, the moment its first
 * frame reached the microphone (CLOCK_MONOTONIC, microseconds) and its length. */
void recorder_set_clip_hook(void (*hook)(const char *path, int64_t start_us, double duration_s));

/* sensitivity_db: how far above the noise floor the gate opens.
 * silence_s: how long it must stay quiet before the clip ends.
 * pre_s / tail_s: how much audio is kept before the first sound and after the last one. */
void recorder_set_params(float sensitivity_db, float silence_s, float pre_s, float tail_s);

/* Status for the GUI. */
float recorder_clip_seconds(void);     /* length of the open clip so far, including its pre-roll */
bool  recorder_recording(void);        /* a clip is open right now */
float recorder_floor_db(void);         /* estimated noise floor, dBFS */
float recorder_open_db(void);          /* level the gate opens at, dBFS */
#endif
