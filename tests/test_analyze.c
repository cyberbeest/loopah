/* Tempo analysis: a steady pulse is found with a sensible confidence; music-less sound is not trusted. */
#include "../analyze.h"
#include "test.h"
#include <math.h>
#include <opusenc.h>
#include <stdlib.h>
#include <glib.h>
#include <glib/gstdio.h>

#define RATE 48000
static void write_opus(const char *path, const float *mono, int frames) {
    OggOpusComments *c = ope_comments_create();
    int err = 0;
    OggOpusEnc *enc = ope_encoder_create_file(path, c, RATE, 2, 0, &err);
    float *st = malloc((size_t)frames * 2 * sizeof *st);
    for (int i = 0; i < frames; i++) st[2 * i] = st[2 * i + 1] = mono[i];
    ope_encoder_write_float(enc, st, frames);
    ope_encoder_drain(enc);
    ope_encoder_destroy(enc); ope_comments_destroy(c); free(st);
}

int main(void) {
    char *dir = g_dir_make_tmp("loopah-an-XXXXXX", NULL);
    int n = 14 * RATE;
    float *x = calloc(n, sizeof *x);
    double beat = 60.0 / 100;                           /* 100 BPM, a kick on every beat */
    for (double t = 0.3; t < 13.5; t += beat)
        for (int i = 0; i < RATE / 4; i++) {
            int k = (int)(t * RATE) + i;
            if (k < n) x[k] += (float)(0.8 * sin(2 * M_PI * 60 * i / (double)RATE) * exp(-i / (0.05 * RATE)));
        }
    for (int i = 0; i < n; i++) x[i] += (float)(((rand() / (double)RAND_MAX) - 0.5) * 0.001);
    char *pulse = g_build_filename(dir, "pulse.opus", NULL);
    write_opus(pulse, x, n);

    Analysis a;
    CHECK(analyze_clip(pulse, &a));
    CHECK(a.ok);
    CHECK_NEAR(a.bpm, 100, 4);                          /* the tempo, within 4 % */
    CHECK(a.confidence >= 0.5);
    CHECK_NEAR(a.first_onset_s, 0.3, 0.1);              /* where the music starts */
    CHECK(a.duration_s > 13.9 && a.duration_s < 14.1);

    for (int i = 0; i < n; i++) x[i] = (float)(0.15 * sin(2 * M_PI * 220 * i / (double)RATE) * (0.6 + 0.4 * sin(2 * M_PI * 0.07 * i / (double)RATE)));
    char *pad = g_build_filename(dir, "pad.opus", NULL);   /* a sustained sound with no rhythm */
    write_opus(pad, x, n);
    CHECK(analyze_clip(pad, &a));
    CHECK(a.confidence < 0.45);                         /* a guess is made but not trusted */

    CHECK(!analyze_clip("/nonexistent.opus", &a));      /* unreadable input fails cleanly */
    char *tiny = g_build_filename(dir, "tiny.opus", NULL);
    write_opus(tiny, x, RATE);                          /* one second: too short to judge */
    CHECK(!analyze_clip(tiny, &a));

    if (!getenv("KEEP")) { g_remove(pulse); g_remove(pad); } g_remove(tiny); g_rmdir(dir);
    g_free(pulse); g_free(pad); g_free(tiny); g_free(dir); free(x);
    TEST_DONE("tempo analysis");
}
