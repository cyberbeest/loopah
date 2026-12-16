/* The track scheduling in the engine: a loaded clip, a mute and an unmute all take effect at the start
 * of the next round, never in the middle of a clip. Driven by hand, no sound server needed. */
#include "../engine.h"
#include "test.h"
#include <stdlib.h>
#include <string.h>

#define R 48000
#define BLOCK 480

static float *loop_of(size_t frames, float v) {
    float *x = malloc(frames * 2 * sizeof *x);
    for (size_t i = 0; i < frames * 2; i++) x[i] = v;
    return x;
}

static int64_t frame_now;                               /* frames mixed so far */
/* mixes `frames` frames and reports, for each block, the level of the output */
static void run(int64_t until, float *log_level, int64_t *first_change_after) {
    (void)first_change_after;
    float out[BLOCK * 2];
    while (frame_now < until) {
        engine_test_mix(out, BLOCK);
        if (log_level) log_level[frame_now / BLOCK] = out[0];
        frame_now += BLOCK;
    }
}

int main(void) {
    float *giver = loop_of(R, 0.0f), *clipA = loop_of(2 * R, 0.3f), *clipB = loop_of(2 * R, 0.6f);
    static float lev[2000];                              /* level at the start of every 10 ms block */
    engine_track_set(0, giver, R);                       /* the tempo giver: silent, one second */
    engine_test_begin();

    run(R * 3 / 10, lev, NULL);                          /* 0.3 s */
    engine_track_set(1, clipA, 2 * R);                   /* load a clip while the tracks play */
    CHECK(engine_track_pending(1) & 1);                  /* it is waiting for the next round */
    run(R, lev, NULL);                                   /* up to the giver's next round at 1.0 s */
    for (int i = 0; i < 100; i++) CHECK(lev[i] == 0.0f); /* nothing was heard before that */
    run(R + BLOCK, lev, NULL);
    CHECK_NEAR(lev[100], 0.3, 1e-6);                     /* the clip starts exactly at 1.0 s */
    CHECK(!(engine_track_pending(1) & 1));
    CHECK(engine_track_audible(1));

    /* a mute asked for at 3.5 s: the clip's rounds are 1.0-3.0 s, 3.0-5.0 s, 5.0-7.0 s */
    run(R * 7 / 2, lev, NULL);
    CHECK_NEAR(lev[349], 0.3, 1e-6);
    engine_track_set_mute(1, true);
    CHECK(engine_track_pending(1) & 2);
    run(R * 5, lev, NULL);
    CHECK_NEAR(lev[499], 0.3, 1e-6);                     /* still sounding until the round ends */
    run(R * 5 + BLOCK, lev, NULL);
    CHECK_NEAR(lev[500], 0.0, 1e-6);                     /* silent from 5.0 s */
    CHECK(!engine_track_audible(1));

    /* an unmute asked for at 6.5 s takes effect at the next round start, 7.0 s */
    run(R * 13 / 2, lev, NULL);
    engine_track_set_mute(1, false);
    run(R * 7 - BLOCK, lev, NULL);
    CHECK_NEAR(lev[699 - 1], 0.0, 1e-6);
    run(R * 7 + BLOCK, lev, NULL);
    CHECK_NEAR(lev[700], 0.3, 1e-6);

    /* a clip loaded in place of a playing one waits for the end of its round (9.0 s) */
    run(R * 8, lev, NULL);
    engine_track_set(1, clipB, 2 * R);
    run(R * 9 - BLOCK, lev, NULL);
    CHECK_NEAR(lev[898], 0.3, 1e-6);                     /* the old clip plays to its end */
    run(R * 9 + BLOCK, lev, NULL);
    CHECK_NEAR(lev[900], 0.6, 1e-6);                     /* the new one starts on the round boundary */

    /* the engine reported what it did, with the frame at which it happened */
    EngineEvent ev[32];
    int n = engine_events_poll(ev, 32), starts = 0, mutes = 0;
    int64_t first_start = -1, first_mute = -1;
    for (int i = 0; i < n; i++) {
        if (ev[i].type == ENGINE_EV_CLIP_START && ev[i].track == 1) { if (!starts++) first_start = ev[i].heard_us; }
        if (ev[i].type == ENGINE_EV_MUTE_APPLIED && ev[i].track == 1 && !mutes++) first_mute = ev[i].heard_us;
    }
    CHECK(starts == 2);                                  /* clip A and clip B */
    CHECK(first_start == R);                             /* at 1.0 s */
    CHECK(first_mute == 5 * R);                          /* at 5.0 s */
    TEST_DONE("engine rounds");
}
