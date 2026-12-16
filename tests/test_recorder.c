/* The continuous recorder: music cuts clips out of silence, a bump is dropped, and each clip knows
 * the moment its first sample reached the microphone. Synthetic audio, real encoder, real files. */
#include "../recorder.h"
#include "test.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <glib.h>
#include <glib/gstdio.h>

#define RATE 48000
static const char *dir;
static struct { char path[512]; int64_t start_us; double dur; } clip[8];
static int nclips;
static void on_clip(const char *path, int64_t start_us, double dur) {
    if (nclips < 8) { snprintf(clip[nclips].path, sizeof clip[nclips].path, "%s", path); clip[nclips].start_us = start_us; clip[nclips].dur = dur; nclips++; }
}

static int64_t t0_us = 5000000000LL;                    /* an arbitrary clock for the audio */
static int64_t frame_total;
static void feed(double seconds, double amp) {          /* hiss, a small DC offset, and a tone of the given amplitude */
    static double ph;
    int total = (int)(seconds * RATE);
    float buf[480 * 2];
    for (int done = 0; done < total; done += 480) {
        for (int i = 0; i < 480; i++) {
            double n = ((rand() / (double)RAND_MAX) - 0.5) * 0.001;
            double s = n + 0.19 + amp * sin(ph); ph += 2 * M_PI * 220 / RATE;
            buf[i * 2] = buf[i * 2 + 1] = (float)s;
        }
        recorder_push(buf, 480, t0_us + (int64_t)(frame_total * 1e6 / RATE));
        frame_total += 480;
        usleep(1500);                                   /* several times faster than real time */
    }
}

int main(void) {
    char *tmp = g_dir_make_tmp("loopah-rec-XXXXXX", NULL);
    dir = tmp;
    recorder_set_clip_hook(on_clip);
    recorder_set_params(12, 2, 0.5f, 0.75f);            /* 12 dB above the noise, 2 s of silence ends a clip, keep 0.5 s / 0.75 s */
    CHECK(recorder_start(dir));
    feed(3, 0);                                         /* silence: the noise floor is learnt */
    int64_t tone1 = frame_total;
    feed(2, 0.1);                                       /* clip 1: 2 s of music */
    feed(4, 0);
    feed(0.4, 0.3);                                     /* a bump: too short, dropped */
    feed(4, 0);
    int64_t tone2 = frame_total;
    feed(1.5, 0.1);                                     /* clip 2 */
    feed(5, 0);
    recorder_stop();

    CHECK(nclips == 2);                                 /* the bump made no clip */
    if (nclips == 2) {
        CHECK_NEAR(clip[0].dur, 0.5 + 2 + 0.75, 0.15);  /* pre-roll, the music, tail */
        CHECK_NEAR(clip[1].dur, 0.5 + 1.5 + 0.75, 0.15);
        /* each clip started 0.5 s before its music: that is when its first sample reached the microphone */
        CHECK_NEAR(clip[0].start_us - t0_us, tone1 * 1e6 / RATE - 500000, 30000);
        CHECK_NEAR(clip[1].start_us - t0_us, tone2 * 1e6 / RATE - 500000, 30000);
        CHECK(g_file_test(clip[0].path, G_FILE_TEST_EXISTS) && g_file_test(clip[1].path, G_FILE_TEST_EXISTS));
    }
    for (int i = 0; i < nclips; i++) g_remove(clip[i].path);
    g_rmdir(tmp); g_free(tmp);
    TEST_DONE("recorder");
}
