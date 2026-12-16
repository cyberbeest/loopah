/* Continuous recorder. The capture callback pushes audio into a ring; this
 * thread runs the noise gate and feeds the Opus encoder with a delay, which
 * gives every clip a pre-roll before the first sound and a short tail after
 * the last one without ever encoding the long silence in between.
 *
 * Gate: level = RMS of 10 ms blocks after a DC blocker. The noise floor is
 * learnt from the quiet parts. The gate opens at floor + sensitivity and the
 * clip ends after `silence` seconds below floor + sensitivity/2. */
#include "recorder.h"
#include <opusenc.h>
#include <pthread.h>
#include <stdatomic.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>

#define RATE 48000
#define CH 2
#define BLOCK 480                       /* 10 ms */
#define IN_RING (RATE * 4)
#define DELAY_RING (RATE * 24)
#define BITRATE 128000
#define MIN_ACTIVE_S 1.0                /* shorter takes (bumps, clicks) are dropped */
#define MAX_CLIP_S (30 * 60)            /* long takes are split into files */
#define ABS_MIN_DB -66.0f               /* never open below this, however quiet the room */
#define WARMUP_BLOCKS 200               /* 2 s to learn the first noise floor */

static float inbuf[IN_RING * CH];
static _Atomic uint64_t in_wr, in_rd;
static _Atomic bool running;
static pthread_t th;
static bool th_started;
static char outdir[512];
static void (*clip_hook)(const char *, int64_t, double);

/* Time anchors: for every pushed chunk, the monotonic time at which its first frame
 * reached the microphone. They turn a frame index into a time, which is how a clip
 * learns the exact moment it started. */
#define ANCHORS 4096
static int64_t anc_t[ANCHORS];
static uint64_t anc_f[ANCHORS];
static _Atomic uint64_t anc_n;

void recorder_set_clip_hook(void (*hook)(const char *, int64_t, double)) { clip_hook = hook; }

static _Atomic float p_sens = 12.0f, p_silence = 4.0f;
static _Atomic float p_pre = 0.5f, p_tail = 0.75f;      /* audio kept before the first sound / after the last one, in seconds */
static _Atomic float st_floor = -90.0f, st_open = ABS_MIN_DB;
static _Atomic bool st_rec;
static _Atomic float st_clip_s;

void recorder_set_params(float sens, float silence, float pre_s, float tail_s) {
    atomic_store(&p_sens, sens); atomic_store(&p_silence, silence);
    atomic_store(&p_pre, pre_s); atomic_store(&p_tail, tail_s);
}
float recorder_clip_seconds(void) { return atomic_load(&st_clip_s); }
bool recorder_recording(void) { return atomic_load(&st_rec); }
float recorder_floor_db(void) { return atomic_load(&st_floor); }
float recorder_open_db(void) { return atomic_load(&st_open); }

void recorder_push(const float *in, int frames, int64_t first_us) {
    if (!atomic_load(&running)) return;
    uint64_t wr = atomic_load(&in_wr), rd = atomic_load(&in_rd);
    if (wr - rd + (uint64_t)frames > IN_RING) return;      /* thread is behind: drop rather than block */
    uint64_t an = atomic_load(&anc_n);
    anc_t[an % ANCHORS] = first_us; anc_f[an % ANCHORS] = wr;
    atomic_store(&anc_n, an + 1);
    for (int i = 0; i < frames; i++)
        memcpy(&inbuf[((wr + i) % IN_RING) * CH], &in[i * CH], sizeof(float) * CH);
    atomic_store(&in_wr, wr + frames);
}

static void mkdir_p(const char *path) {
    char tmp[512];
    snprintf(tmp, sizeof tmp, "%s", path);
    for (char *p = tmp + 1; *p; p++)
        if (*p == '/') { *p = 0; mkdir(tmp, 0755); *p = '/'; }
    mkdir(tmp, 0755);
}

typedef struct {
    float *delay;
    uint64_t live;                      /* frames received so far */
    OggOpusEnc *enc;
    OggOpusComments *com;
    char path[640];
    uint64_t enc_pos, clip_start, first_active, last_active;
    int64_t start_us;                   /* when the clip's first frame reached the microphone */
} Rec;

static void feed(Rec *r, uint64_t upto) {          /* encode frames [enc_pos, upto) */
    static float tmp[BLOCK * CH];
    while (r->enc_pos + BLOCK <= upto) {
        for (int i = 0; i < BLOCK; i++)
            memcpy(&tmp[i * CH], &r->delay[((r->enc_pos + i) % DELAY_RING) * CH], sizeof(float) * CH);
        ope_encoder_write_float(r->enc, tmp, BLOCK);
        r->enc_pos += BLOCK;
    }
    if (r->enc_pos < upto) {                        /* final partial block */
        int n = (int)(upto - r->enc_pos);
        for (int i = 0; i < n; i++)
            memcpy(&tmp[i * CH], &r->delay[((r->enc_pos + i) % DELAY_RING) * CH], sizeof(float) * CH);
        ope_encoder_write_float(r->enc, tmp, n);
        r->enc_pos = upto;
    }
}

static bool clip_open(Rec *r, uint64_t start) {
    time_t t = time(NULL) - (time_t)((r->live - start) / RATE);
    struct tm tm; localtime_r(&t, &tm);
    char stamp[32]; strftime(stamp, sizeof stamp, "%Y-%m-%d_%H-%M-%S", &tm);
    snprintf(r->path, sizeof r->path, "%s/%s.opus", outdir, stamp);
    for (int n = 2; access(r->path, F_OK) == 0 && n < 100; n++)
        snprintf(r->path, sizeof r->path, "%s/%s-%d.opus", outdir, stamp, n);
    char date[32]; strftime(date, sizeof date, "%Y-%m-%d %H:%M:%S", &tm);
    r->com = ope_comments_create();
    ope_comments_add(r->com, "TITLE", "Loopah clip");
    ope_comments_add(r->com, "DATE", date);
    int err = 0;
    r->enc = ope_encoder_create_file(r->path, r->com, RATE, CH, 0, &err);
    if (!r->enc) { ope_comments_destroy(r->com); r->com = NULL; return false; }
    ope_encoder_ctl(r->enc, OPUS_SET_BITRATE(BITRATE));
    ope_encoder_ctl(r->enc, OPUS_SET_VBR(1));
    ope_encoder_ctl(r->enc, OPUS_SET_COMPLEXITY(6));
    r->enc_pos = r->clip_start = start;
    r->start_us = 0;
    uint64_t an = atomic_load(&anc_n);
    for (uint64_t i = 0; i < an && i < ANCHORS; i++) {         /* newest anchor at or before the clip's first frame */
        uint64_t k = (an - 1 - i) % ANCHORS;
        if (anc_f[k] <= start) { r->start_us = anc_t[k] + (int64_t)((start - anc_f[k]) * 1000000.0 / RATE); break; }
    }
    atomic_store(&st_rec, true);
    return true;
}

static void clip_close(Rec *r, bool discard) {
    if (!r->enc) return;
    ope_encoder_drain(r->enc);
    ope_encoder_destroy(r->enc);
    ope_comments_destroy(r->com);
    r->enc = NULL; r->com = NULL;
    if (discard) remove(r->path);
    else if (clip_hook && r->start_us) clip_hook(r->path, r->start_us, (double)(r->enc_pos - r->clip_start) / RATE);
    atomic_store(&st_rec, false);
}

static void *run(void *arg) {
    (void)arg;
    Rec r = { 0 };
    r.delay = calloc((size_t)DELAY_RING * CH, sizeof(float));
    if (!r.delay) return NULL;
    float blk[BLOCK * CH];
    float hp_x = 0, hp_y = 0, floor_db = 0;
    long blocks = 0, over = 0;

    while (atomic_load(&running)) {
        uint64_t rd = atomic_load(&in_rd), wr = atomic_load(&in_wr);
        if (wr - rd < BLOCK) { usleep(4000); continue; }
        for (int i = 0; i < BLOCK; i++) memcpy(&blk[i * CH], &inbuf[((rd + i) % IN_RING) * CH], sizeof(float) * CH);
        atomic_store(&in_rd, rd + BLOCK);
        for (int i = 0; i < BLOCK; i++) memcpy(&r.delay[((r.live + i) % DELAY_RING) * CH], &blk[i * CH], sizeof(float) * CH);
        r.live += BLOCK;
        blocks++;

        /* level of this block, DC removed */
        double sum = 0;
        for (int i = 0; i < BLOCK; i++) {
            float m = (blk[i * CH] + blk[i * CH + 1]) * 0.5f;
            float y = m - hp_x + 0.995f * hp_y;
            hp_x = m; hp_y = y; sum += (double)y * y;
        }
        float db = 20.0f * log10f(sqrtf((float)(sum / BLOCK)) + 1e-9f);
        if (db < -100) db = -100;

        float sens = atomic_load(&p_sens), silence = atomic_load(&p_silence);
        float open_thr = fmaxf(floor_db + sens, ABS_MIN_DB);
        float close_thr = fmaxf(floor_db + sens * 0.5f, ABS_MIN_DB - 3.0f);

        /* noise floor: quick to fall, slow to rise, and only while not recording */
        if (blocks <= WARMUP_BLOCKS) floor_db = blocks == 1 ? db : fminf(floor_db, db);
        else if (db < floor_db) floor_db += (db - floor_db) * 0.2f;
        else if (!r.enc && db < open_thr) floor_db += (db - floor_db) * 0.002f;
        if (floor_db < -90) floor_db = -90;
        atomic_store(&st_floor, floor_db);
        atomic_store(&st_open, open_thr);

        uint64_t pre = (uint64_t)(atomic_load(&p_pre) * RATE), tail = (uint64_t)(atomic_load(&p_tail) * RATE);
        uint64_t hold = (uint64_t)(silence * RATE);
        uint64_t hold_minus_tail = hold > tail ? hold - tail : 0;
        uint64_t lag = pre > hold_minus_tail ? pre : hold_minus_tail;   /* encoder runs this far behind live */
        if (lag > (uint64_t)DELAY_RING - RATE) lag = DELAY_RING - RATE;

        if (!r.enc) {
            over = (blocks > WARMUP_BLOCKS && db > open_thr) ? over + 1 : 0;
            if (over >= 3) {                                  /* 30 ms above the threshold */
                r.first_active = r.live - (uint64_t)over * BLOCK;
                r.last_active = r.live;
                uint64_t oldest = r.live > DELAY_RING - RATE ? r.live - (DELAY_RING - RATE) : 0;
                uint64_t start = r.first_active > pre ? r.first_active - pre : 0;
                if (start < oldest) start = oldest;
                if (!clip_open(&r, start)) over = 0;
            }
        } else {
            if (db > close_thr) r.last_active = r.live;
            if (r.live >= lag && r.enc_pos + BLOCK <= r.live - lag) feed(&r, r.live - lag);
            if (r.enc_pos - r.clip_start >= (uint64_t)MAX_CLIP_S * RATE) {   /* split very long takes */
                clip_close(&r, false);
                clip_open(&r, r.enc_pos);
            }
            if (r.live - r.last_active >= hold) {             /* long enough silence: end the clip */
                uint64_t end = r.last_active + tail;
                if (end > r.live) end = r.live;
                if (end > r.enc_pos) feed(&r, end);
                bool tiny = (r.last_active - r.first_active) < (uint64_t)(MIN_ACTIVE_S * RATE);
                clip_close(&r, tiny);
                over = 0;
            }
        }
        atomic_store(&st_clip_s, r.enc ? (float)((r.live - r.clip_start) / (double)RATE) : 0.0f);
    }
    if (r.enc) {                                              /* stopped while recording: keep everything */
        feed(&r, r.live);
        clip_close(&r, false);
    }
    free(r.delay);
    return NULL;
}

bool recorder_start(const char *dir) {
    if (th_started) return true;
    snprintf(outdir, sizeof outdir, "%s", dir);
    mkdir_p(outdir);
    atomic_store(&in_wr, 0); atomic_store(&in_rd, 0); atomic_store(&anc_n, 0);
    atomic_store(&running, true);
    if (pthread_create(&th, NULL, run, NULL) != 0) { atomic_store(&running, false); return false; }
    th_started = true;
    return true;
}

void recorder_stop(void) {
    if (!th_started) return;
    atomic_store(&running, false);
    pthread_join(th, NULL);
    th_started = false;
    atomic_store(&st_rec, false);
}
