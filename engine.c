/* Audio engine on PulseAudio's threaded mainloop. Record and playback
 * callbacks both run on the mainloop thread, so the ring buffer needs no
 * locks; the GUI thread only reads atomics. */
#include "engine.h"
#include "recorder.h"
#include <pulse/pulseaudio.h>
#include <opusfile.h>
#include <pthread.h>
#include <unistd.h>
#include <time.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <stdlib.h>

#define RATE 48000
#define CH 2
#define FRAME (sizeof(float) * CH)
#define RING_FRAMES 16384
#define COL_FRAMES (RATE * WAVE_COL_MS / 1000)
#define WAVE_N 8192

static int64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}
int64_t engine_now_us(void) { return now_us(); }

static pa_threaded_mainloop *ml;
static bool test_mode;                  /* see engine_test_begin(): no sound server, the tests call the mixer */
#define LOCK()   do { if (ml) pa_threaded_mainloop_lock(ml); } while (0)
#define UNLOCK() do { if (ml) pa_threaded_mainloop_unlock(ml); } while (0)
static pa_context *ctx;
static pa_stream *rec, *play;
static _Atomic float peak;
static _Atomic double cur_lat_ms;
static _Atomic int underruns;
static size_t target_frames, max_frames;
static bool primed;
static _Atomic float mon_vol = 1.0f;     /* level of the live input in the mix */
static uint64_t cap_total;               /* frames captured since the input started */
static double cap_zero;                 /* monotonic time at which frame 0 reached the microphone (smoothed) */
static bool cap_zero_set;
static _Atomic int64_t lat_in_us, lat_out_us;

/* Transport runs: every time the tracks start playing (or restart), the moment their
 * loops begin to be HEARD, so a clip recorded meanwhile can be lined up with them. */
#define MAX_RUNS 128
static EngineRun runs[MAX_RUNS];
static uint64_t run_seq;
static bool run_open, run_pending;
static int track_tag[ENGINE_MAX_TRACKS];

static bool monitor_on;                 /* input is passed to the output (protected by the mainloop lock) */
static _Atomic bool transport_on;       /* the tracks are playing */
static bool preview_on;                 /* a clip is being previewed (protected by the mainloop lock) */

/* Preview: a thread decodes a clip from disk into a small ring; the output callback
 * mixes it in. Nothing is held in memory, so clips of any length work. */
#define PREV_FRAMES (RATE * 2)
static float prev_ring[PREV_FRAMES * CH];
static _Atomic uint64_t prev_wr, prev_rd;
static _Atomic bool prev_run;
static pthread_t prev_th;
static bool prev_th_on;
static char prev_path[512];

/* Tracks: each holds a loop (interleaved stereo float). The GUI thread builds a buffer and
 * swaps it in under the mainloop lock; the callbacks run under the same lock, so a swap never
 * overlaps a read and the old buffer can be freed right away. */
typedef struct {
    float *pcm; size_t frames, pos;               /* the clip that is playing */
    float *next_pcm; size_t next_frames; int next_tag;   /* a clip waiting for the next round */
    bool active, audible;                         /* playing; and the mute state that is in force */
    _Atomic size_t shown;
    _Atomic float vol;
    _Atomic bool want_audible;                    /* what was asked for: not muted */
    _Atomic bool playing_now;                     /* published: this track is making sound */
    _Atomic uint32_t gen;                         /* counts every time a different clip starts playing */
} Track;
static Track tracks[ENGINE_MAX_TRACKS] = {
    [0 ... ENGINE_MAX_TRACKS - 1] = { .vol = 1.0f, .want_audible = true, .audible = true }
};
static int pending_tag[ENGINE_MAX_TRACKS];
static float *grave[32];                          /* buffers retired by the audio thread; freed by engine_gc() */
static _Atomic int grave_n;
static void run_begin_locked(void);

/* events for the application, produced under the mainloop lock (callbacks and API calls alike) */
#define EVQ 256
static EngineEvent evq[EVQ];
static _Atomic uint32_t ev_w, ev_r;
static bool tp_event_pending;
static void ev_push(int type, int track, int64_t heard_us, int audible) {
    uint32_t w = atomic_load(&ev_w);
    if (w - atomic_load(&ev_r) >= EVQ) return;                /* nobody is listening: drop */
    evq[w % EVQ] = (EngineEvent){ type, track, audible, heard_us };
    atomic_store(&ev_w, w + 1);
}
int engine_events_poll(EngineEvent *out, int max) {
    int n = 0;
    uint32_t r = atomic_load(&ev_r), w = atomic_load(&ev_w);
    while (r != w && n < max) out[n++] = evq[r++ % EVQ];
    atomic_store(&ev_r, r);
    return n;
}
typedef struct { int type, track, off, audible; } MixEv;

static float ring[RING_FRAMES * CH];
static size_t rpos, wpos, fill; /* in frames */

/* waveform columns: min and max packed as two int16 */
static _Atomic uint32_t wave[WAVE_N];
static _Atomic uint64_t wave_head;
static float col_min = 1, col_max = -1;
static int col_n;

static void ring_push(const float *in, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (fill == RING_FRAMES) { rpos = (rpos + 1) % RING_FRAMES; fill--; }
        memcpy(&ring[wpos * CH], &in[i * CH], FRAME);
        wpos = (wpos + 1) % RING_FRAMES; fill++;
    }
    if (fill > max_frames) { /* clock drift: trim back to target */
        size_t drop = fill - target_frames;
        rpos = (rpos + drop) % RING_FRAMES; fill -= drop;
    }
}
static void ring_pop(float *out, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (fill) {
            memcpy(&out[i * CH], &ring[rpos * CH], FRAME);
            rpos = (rpos + 1) % RING_FRAMES; fill--;
        } else memset(&out[i * CH], 0, FRAME);
    }
}

/* Called for every captured block: input meter and waveform columns. */
static void analyse(const float *in, size_t frames) {
    float p = 0;
    for (size_t i = 0; i < frames; i++) {
        float l = in[i * CH], r = in[i * CH + 1], m = (l + r) * 0.5f;
        float a = fabsf(l) > fabsf(r) ? fabsf(l) : fabsf(r);
        if (a > p) p = a;
        if (m < col_min) col_min = m;
        if (m > col_max) col_max = m;
        if (++col_n == COL_FRAMES) {
            int16_t lo = (int16_t)(fmaxf(-1, fminf(1, col_min)) * 32767);
            int16_t hi = (int16_t)(fmaxf(-1, fminf(1, col_max)) * 32767);
            uint64_t h = atomic_load(&wave_head);
            atomic_store(&wave[h % WAVE_N], ((uint32_t)(uint16_t)lo << 16) | (uint16_t)hi);
            atomic_store(&wave_head, h + 1);
            col_min = 1; col_max = -1; col_n = 0;
        }
    }
    if (p > atomic_load(&peak)) atomic_store(&peak, p);
}

static void read_cb(pa_stream *s, size_t nbytes, void *u) {
    (void)u;
    pa_usec_t lc = 0; int neg = 0;
    if (pa_stream_get_latency(s, &lc, &neg) < 0 || neg) lc = 0;
    atomic_store(&lat_in_us, (int64_t)lc);
    /* when did frame 0 reach the microphone? now, minus the capture latency, minus what has been captured since */
    double est = (double)now_us() - (double)lc - (double)(cap_total + nbytes / FRAME) * 1e6 / RATE;
    if (!cap_zero_set) { cap_zero = est; cap_zero_set = true; } else cap_zero += (est - cap_zero) * 0.02;
    const void *data; size_t len;
    while (pa_stream_readable_size(s) > 0) {
        if (pa_stream_peek(s, &data, &len) < 0) return;
        if (!len) return;
        int64_t t_first = (int64_t)(cap_zero + (double)cap_total * 1e6 / RATE);
        cap_total += len / FRAME;
        if (data) {
            recorder_push(data, (int)(len / FRAME), t_first);
            analyse(data, len / FRAME);
            if (play && monitor_on) ring_push(data, len / FRAME);
        }
        pa_stream_drop(s);
    }
}

/* Adds every track to the output. Nothing ever changes in the middle of a clip: a clip that is
 * loaded, and a mute or unmute, take effect where the track's next round starts. A clip loaded into a
 * track that is not playing starts where the tempo giver's next round starts, so it stays in step.
 * Returns the frame offset at which a new tempo giver clip began (or -1), for the session log. */
static int mix_tracks(float *out, size_t frames, MixEv *ev, int *nev) {
    int swap_off = -1, g_off = -1;
    Track *g = &tracks[0];
    if (g->active && g->frames) {                         /* where the tempo giver's round starts in this block */
        if (g->pos == 0) g_off = 0;
        else if (g->frames - g->pos < frames) g_off = (int)(g->frames - g->pos);
    }
    for (int t = 0; t < ENGINE_MAX_TRACKS; t++) {
        Track *k = &tracks[t];
        size_t i = 0;
        while (i < frames) {
            if (!k->active) {                             /* waiting for its first round */
                if (!k->next_pcm) break;
                int b = (t == 0 || !(g->active && g->frames)) ? (int)i : g_off;
                if (b < (int)i) break;
                i = (size_t)b;
                k->pcm = k->next_pcm; k->frames = k->next_frames; k->next_pcm = NULL;
                track_tag[t] = k->next_tag;
                k->pos = 0; k->active = true; k->audible = atomic_load(&k->want_audible);
                atomic_fetch_add(&k->gen, 1);
                if (t == 0) swap_off = (int)i;
                if (*nev < 24) ev[(*nev)++] = (MixEv){ ENGINE_EV_CLIP_START, t, (int)i, k->audible };
            }
            size_t n = frames - i, rem = k->frames - k->pos;
            if (n > rem) n = rem;
            if (k->audible) {
                float v = atomic_load(&k->vol);
                for (size_t j = 0; j < n; j++) {
                    out[(i + j) * CH]     += k->pcm[(k->pos + j) * CH] * v;
                    out[(i + j) * CH + 1] += k->pcm[(k->pos + j) * CH + 1] * v;
                }
            }
            k->pos += n; i += n;
            if (k->pos == k->frames) {                    /* a round has ended: the next one starts here */
                k->pos = 0;
                bool was_audible = k->audible;
                k->audible = atomic_load(&k->want_audible);
                if (was_audible != k->audible && *nev < 24) ev[(*nev)++] = (MixEv){ ENGINE_EV_MUTE_APPLIED, t, (int)i, k->audible };
                int gn = atomic_load(&grave_n);
                if (k->next_pcm && gn < 32) {
                    grave[gn] = k->pcm; atomic_store(&grave_n, gn + 1);
                    k->pcm = k->next_pcm; k->frames = k->next_frames; k->next_pcm = NULL;
                    track_tag[t] = k->next_tag;
                    atomic_fetch_add(&k->gen, 1);
                    if (t == 0) swap_off = (int)i;
                    if (*nev < 24) ev[(*nev)++] = (MixEv){ ENGINE_EV_CLIP_START, t, (int)i, k->audible };
                }
            }
        }
        if (t == 0 && swap_off >= 0 && g_off < 0) g_off = swap_off;
        atomic_store(&k->shown, k->pos);
        atomic_store(&k->playing_now, k->active && k->audible && k->pcm != NULL);
    }
    return swap_off;
}

static void mix_preview(float *out, size_t frames) {
    uint64_t rd = atomic_load(&prev_rd), wr = atomic_load(&prev_wr);
    size_t avail = (size_t)(wr - rd);
    if (avail > frames) avail = frames;
    for (size_t i = 0; i < avail; i++) {
        out[i * CH]     += prev_ring[((rd + i) % PREV_FRAMES) * CH];
        out[i * CH + 1] += prev_ring[((rd + i) % PREV_FRAMES) * CH + 1];
    }
    atomic_store(&prev_rd, rd + avail);
}

static void write_cb(pa_stream *s, size_t nbytes, void *u) {
    (void)u;
    void *buf; size_t len = nbytes;
    if (pa_stream_begin_write(s, &buf, &len) < 0 || !len) return;
    size_t frames = len / FRAME;
    if (monitor_on) {
        if (!primed && fill >= target_frames) primed = true;
        if (primed && fill < frames) { primed = false; atomic_fetch_add(&underruns, 1); }
        if (primed) {
            ring_pop(buf, frames);
            float mv = atomic_load(&mon_vol);
            if (mv != 1.0f) for (size_t i = 0; i < frames * CH; i++) ((float *)buf)[i] *= mv;
        } else memset(buf, 0, frames * FRAME);
    } else memset(buf, 0, frames * FRAME);
    if (atomic_load(&transport_on)) {
        MixEv mev[24]; int nev = 0;
        int swapped = mix_tracks(buf, frames, mev, &nev), off = 0;
        if (swapped >= 0 && !run_pending) { run_begin_locked(); off = swapped; }   /* a new tempo giver clip began: a new run */
        if (run_pending) {                                  /* this block holds loop position 0 */
            pa_usec_t lp = 0; int ng = 0;
            if (pa_stream_get_latency(s, &lp, &ng) < 0 || ng) lp = 0;
            int64_t heard = now_us() + (int64_t)lp + (int64_t)(off * 1e6 / RATE);
            runs[(run_seq - 1) % MAX_RUNS].heard_start_us = heard;
            run_pending = false;
            if (tp_event_pending) { ev_push(ENGINE_EV_TRANSPORT_START, -1, heard, 1); tp_event_pending = false; }
        }
        if (nev) {                                          /* things that took effect in this block */
            pa_usec_t lp = 0; int ng = 0;
            if (pa_stream_get_latency(s, &lp, &ng) < 0 || ng) lp = 0;
            for (int j = 0; j < nev; j++) ev_push(mev[j].type, mev[j].track, now_us() + (int64_t)lp + (int64_t)(mev[j].off * 1e6 / RATE), mev[j].audible);
        }
    }
    if (preview_on) mix_preview(buf, frames);
    pa_stream_write(s, buf, frames * FRAME, NULL, 0, PA_SEEK_RELATIVE);
    pa_usec_t l1 = 0, l2 = 0; int neg;
    if (play && !pa_stream_get_latency(play, &l2, &neg)) atomic_store(&lat_out_us, (int64_t)l2);
    if (rec && play && !pa_stream_get_latency(rec, &l1, &neg) && !pa_stream_get_latency(play, &l2, &neg))
        atomic_store(&cur_lat_ms, (l1 + l2) / 1000.0 + fill * 1000.0 / RATE); /* plus our own buffer */
}

static void state_cb(pa_context *c, void *u) { (void)c; (void)u; pa_threaded_mainloop_signal(ml, 0); }
static void stream_state_cb(pa_stream *s, void *u) { (void)s; (void)u; pa_threaded_mainloop_signal(ml, 0); }

typedef struct { DevInfo *out; int max, n; bool done; } ListCtx;
static void src_cb(pa_context *c, const pa_source_info *i, int eol, void *u) {
    ListCtx *l = u; (void)c;
    if (eol) { l->done = true; pa_threaded_mainloop_signal(ml, 0); return; }
    if (i->monitor_of_sink != PA_INVALID_INDEX || l->n >= l->max) return;
    snprintf(l->out[l->n].name, 256, "%s", i->name);
    snprintf(l->out[l->n].desc, 256, "%s", i->description);
    l->n++;
}
static void sink_cb(pa_context *c, const pa_sink_info *i, int eol, void *u) {
    ListCtx *l = u; (void)c;
    if (eol) { l->done = true; pa_threaded_mainloop_signal(ml, 0); return; }
    if (l->n >= l->max) return;
    snprintf(l->out[l->n].name, 256, "%s", i->name);
    snprintf(l->out[l->n].desc, 256, "%s", i->description);
    l->n++;
}

static bool ensure_ctx(char *err, int errlen) {
    if (test_mode) return true;
    if (ml && ctx && pa_context_get_state(ctx) == PA_CONTEXT_READY) return true;
    if (!ml) { ml = pa_threaded_mainloop_new(); pa_threaded_mainloop_start(ml); }
    pa_threaded_mainloop_lock(ml);
    pa_proplist *pl = pa_proplist_new();
    pa_proplist_sets(pl, PA_PROP_APPLICATION_NAME, "Loopah");
    ctx = pa_context_new_with_proplist(pa_threaded_mainloop_get_api(ml), "Loopah", pl);
    pa_proplist_free(pl);
    pa_context_set_state_callback(ctx, state_cb, NULL);
    pa_context_connect(ctx, NULL, PA_CONTEXT_NOFLAGS, NULL);
    pa_context_state_t st;
    while ((st = pa_context_get_state(ctx)) != PA_CONTEXT_READY) {
        if (!PA_CONTEXT_IS_GOOD(st)) {
            if (err) snprintf(err, errlen, "Cannot connect to audio server");
            pa_threaded_mainloop_unlock(ml); return false;
        }
        pa_threaded_mainloop_wait(ml);
    }
    pa_threaded_mainloop_unlock(ml);
    return true;
}

static int list(bool sources, DevInfo *out, int max) {
    if (!ensure_ctx(NULL, 0)) return 0;
    ListCtx l = { out, max, 0, false };
    pa_threaded_mainloop_lock(ml);
    pa_operation *op = sources ? pa_context_get_source_info_list(ctx, src_cb, &l)
                               : pa_context_get_sink_info_list(ctx, sink_cb, &l);
    while (!l.done) pa_threaded_mainloop_wait(ml);
    pa_operation_unref(op);
    pa_threaded_mainloop_unlock(ml);
    return l.n;
}
int engine_list_sources(DevInfo *o, int m) { return list(true, o, m); }
int engine_list_sinks(DevInfo *o, int m)   { return list(false, o, m); }

/* ---- mirrors of the system mixer: Pulse sink volume, ALSA card of a source ---- */
typedef struct { int pct, ch, card; bool done, ok; } VolCtx;
static void sink_vol_cb(pa_context *c, const pa_sink_info *i, int eol, void *u) {
    VolCtx *v = u; (void)c;
    if (eol) { v->done = true; pa_threaded_mainloop_signal(ml, 0); return; }
    v->ok = true; v->ch = i->volume.channels;
    v->pct = (int)(((uint64_t)pa_cvolume_avg(&i->volume) * 100 + PA_VOLUME_NORM / 2) / PA_VOLUME_NORM);
}
static void src_card_cb(pa_context *c, const pa_source_info *i, int eol, void *u) {
    VolCtx *v = u; (void)c;
    if (eol) { v->done = true; pa_threaded_mainloop_signal(ml, 0); return; }
    const char *s = pa_proplist_gets(i->proplist, "alsa.card");
    if (s) { v->card = atoi(s); v->ok = true; }
}
static bool get_sink(const char *name, VolCtx *v) {
    if (!ensure_ctx(NULL, 0)) return false;
    pa_threaded_mainloop_lock(ml);
    pa_operation *op = pa_context_get_sink_info_by_name(ctx, name, sink_vol_cb, v);
    while (!v->done) pa_threaded_mainloop_wait(ml);
    pa_operation_unref(op);
    pa_threaded_mainloop_unlock(ml);
    return v->ok;
}
int engine_get_sink_volume_pct(const char *sink) { VolCtx v = {0}; return get_sink(sink, &v) ? v.pct : -1; }
bool engine_set_sink_volume_pct(const char *sink, int pct) {
    VolCtx v = {0};
    if (!get_sink(sink, &v)) return false;
    pa_cvolume cv;
    pa_cvolume_set(&cv, v.ch, (pa_volume_t)((uint64_t)pct * PA_VOLUME_NORM / 100));
    pa_threaded_mainloop_lock(ml);
    pa_operation *op = pa_context_set_sink_volume_by_name(ctx, sink, &cv, NULL, NULL);
    if (op) pa_operation_unref(op);
    pa_threaded_mainloop_unlock(ml);
    return true;
}
int engine_source_alsa_card(const char *source) {
    VolCtx v = { .card = -1 };
    if (!ensure_ctx(NULL, 0)) return -1;
    pa_threaded_mainloop_lock(ml);
    pa_operation *op = pa_context_get_source_info_by_name(ctx, source, src_card_cb, &v);
    while (!v.done) pa_threaded_mainloop_wait(ml);
    pa_operation_unref(op);
    pa_threaded_mainloop_unlock(ml);
    return v.ok ? v.card : -1;
}

/* record: ms is the capture chunk size; playback: ms is the buffer length */
static bool connect_stream(pa_stream **sp, bool record, const char *dev, int ms, char *err, int errlen) {
    pa_sample_spec ss = { PA_SAMPLE_FLOAT32LE, RATE, CH };
    pa_stream *s = pa_stream_new(ctx, record ? "Loopah in" : "Loopah out", &ss, NULL);
    pa_stream_set_state_callback(s, stream_state_cb, NULL);
    size_t bytes = pa_usec_to_bytes((pa_usec_t)ms * 1000, &ss);
    pa_buffer_attr ba = { .maxlength = (uint32_t)-1, .tlength = (uint32_t)bytes, .prebuf = 0,
                          .minreq = (uint32_t)(bytes / 4), .fragsize = (uint32_t)bytes };
    pa_stream_flags_t fl = PA_STREAM_ADJUST_LATENCY | PA_STREAM_INTERPOLATE_TIMING |
                           PA_STREAM_AUTO_TIMING_UPDATE;
    if (record) { pa_stream_set_read_callback(s, read_cb, NULL);  pa_stream_connect_record(s, dev, &ba, fl); }
    else        { pa_stream_set_write_callback(s, write_cb, NULL); pa_stream_connect_playback(s, dev, &ba, fl, NULL, NULL); }
    pa_stream_state_t st;
    while ((st = pa_stream_get_state(s)) != PA_STREAM_READY) {
        if (!PA_STREAM_IS_GOOD(st)) {
            snprintf(err, errlen, "%s stream failed: %s", record ? "Input" : "Output",
                     pa_strerror(pa_context_errno(ctx)));
            pa_stream_unref(s); return false;
        }
        pa_threaded_mainloop_wait(ml);
    }
    *sp = s; return true;
}

bool engine_input_start(const char *source, int in_ms, char *err, int errlen) {
    if (rec) return true;
    cap_total = 0; cap_zero_set = false;
    if (!ensure_ctx(err, errlen)) return false;
    pa_threaded_mainloop_lock(ml);
    atomic_store(&peak, 0);
    col_min = 1; col_max = -1; col_n = 0;
    bool ok = connect_stream(&rec, true, source, in_ms, err, errlen);
    pa_threaded_mainloop_unlock(ml);
    return ok;
}

void engine_input_stop(void) {
    if (!rec) return;
    pa_threaded_mainloop_lock(ml);
    pa_stream_disconnect(rec); pa_stream_unref(rec); rec = NULL;
    pa_threaded_mainloop_unlock(ml);
}
bool engine_input_running(void) { return rec != NULL; }

/* The output stream carries the monitor and the tracks; it is open while either is on. */
static bool output_open_locked(const char *sink, int out_ms, int prime_ms, char *err, int errlen) {
    if (play) return true;
    rpos = wpos = fill = 0; primed = false; atomic_store(&underruns, 0); atomic_store(&cur_lat_ms, 0);
    target_frames = (size_t)prime_ms * RATE / 1000;
    if (target_frames > RING_FRAMES / 4) target_frames = RING_FRAMES / 4;
    max_frames = target_frames * 3 + RATE / 50;
    pa_stream *s = NULL;
    bool ok = connect_stream(&s, false, sink, out_ms, err, errlen);
    if (ok) play = s;
    return ok;
}

static void run_end_locked(void) {
    if (!run_open) return;
    runs[(run_seq - 1) % MAX_RUNS].heard_stop_us = now_us();
    run_open = false; run_pending = false;
}
static void run_begin_locked(void) {
    run_end_locked();
    EngineRun *r = &runs[run_seq % MAX_RUNS];
    memset(r, 0, sizeof *r);
    for (int t = 0; t < ENGINE_MAX_TRACKS; t++) { r->loop_frames[t] = tracks[t].frames; r->tag[t] = track_tag[t]; }
    r->requested_us = now_us();
    run_seq++;
    run_open = true; run_pending = true;
}

static void output_close_locked(void);
static void output_close_if_idle_locked(void) {
    if (!monitor_on && !atomic_load(&transport_on) && !preview_on) output_close_locked();
}

static void output_close_locked(void) {
    if (!play) return;
    pa_stream_disconnect(play); pa_stream_unref(play); play = NULL;
}

bool engine_monitor_start(const char *sink, int out_ms, int prime_ms, char *err, int errlen) {
    if (monitor_on) return true;
    if (!rec) { snprintf(err, errlen, "No input running"); return false; }
    pa_threaded_mainloop_lock(ml);
    bool ok = output_open_locked(sink, out_ms, prime_ms, err, errlen);
    if (ok) { rpos = wpos = fill = 0; primed = false; monitor_on = true; }
    pa_threaded_mainloop_unlock(ml);
    return ok;
}

void engine_monitor_stop(void) {
    if (!ml) return;
    pa_threaded_mainloop_lock(ml);
    monitor_on = false;
    output_close_if_idle_locked();
    pa_threaded_mainloop_unlock(ml);
}
bool engine_monitor_running(void) { return monitor_on; }
void engine_monitor_set_volume(float v) { atomic_store(&mon_vol, v); }

/* All tracks start together, from their beginning; a clip that was waiting starts now. */
static void tracks_rewind_locked(void) {
    for (int t = 0; t < ENGINE_MAX_TRACKS; t++) {
        Track *k = &tracks[t];
        if (k->next_pcm) {
            free(k->pcm);
            k->pcm = k->next_pcm; k->frames = k->next_frames; k->next_pcm = NULL;
            track_tag[t] = k->next_tag;
            atomic_fetch_add(&k->gen, 1);
        }
        k->pos = 0; k->active = k->pcm && k->frames;
        k->audible = atomic_load(&k->want_audible);
        atomic_store(&k->shown, 0);
    }
}

bool engine_transport_start(const char *sink, int out_ms, int prime_ms, char *err, int errlen) {
    if (atomic_load(&transport_on)) return true;
    if (!ensure_ctx(err, errlen)) return false;
    LOCK();
    bool ok = output_open_locked(sink, out_ms, prime_ms, err, errlen);
    if (ok) {
        tracks_rewind_locked();
        atomic_store(&transport_on, true);
        tp_event_pending = true;
        run_begin_locked();
    }
    UNLOCK();
    return ok;
}

void engine_transport_stop(void) {
    if (!ml) return;
    LOCK();
    if (atomic_load(&transport_on)) ev_push(ENGINE_EV_TRANSPORT_STOP, -1, now_us(), 0);
    atomic_store(&transport_on, false);
    for (int t = 0; t < ENGINE_MAX_TRACKS; t++) atomic_store(&tracks[t].playing_now, false);
    run_end_locked();
    output_close_if_idle_locked();
    UNLOCK();
}
bool engine_transport_running(void) { return atomic_load(&transport_on); }

static void *prev_thread(void *arg) {
    (void)arg;
    int err = 0;
    OggOpusFile *of = op_open_file(prev_path, &err);
    if (!of) return NULL;
    static float buf[4096 * CH];
    while (atomic_load(&prev_run)) {
        uint64_t wr = atomic_load(&prev_wr), rd = atomic_load(&prev_rd);
        size_t space = PREV_FRAMES - (size_t)(wr - rd);
        if (space < 2048) { usleep(4000); continue; }
        size_t want = space < 4096 ? space : 4096;
        int n = op_read_float_stereo(of, buf, (int)(want * CH));
        if (n <= 0) break;                                 /* end of the clip */
        for (int i = 0; i < n; i++)
            memcpy(&prev_ring[((wr + i) % PREV_FRAMES) * CH], &buf[i * CH], FRAME);
        atomic_store(&prev_wr, wr + n);
    }
    op_free(of);
    return NULL;
}

void engine_preview_stop(void) {
    if (prev_th_on) { atomic_store(&prev_run, false); pthread_join(prev_th, NULL); prev_th_on = false; }
    if (!ml) return;
    LOCK();
    preview_on = false;
    output_close_if_idle_locked();
    UNLOCK();
}

/* Plays a clip from its start until engine_preview_stop() or the end of the clip. */
bool engine_preview_start(const char *path, const char *sink, int out_ms, int prime_ms, char *err, int errlen) {
    engine_preview_stop();
    if (!ensure_ctx(err, errlen)) return false;
    snprintf(prev_path, sizeof prev_path, "%s", path);
    atomic_store(&prev_rd, 0); atomic_store(&prev_wr, 0);
    atomic_store(&prev_run, true);
    if (pthread_create(&prev_th, NULL, prev_thread, NULL) != 0) { snprintf(err, errlen, "Cannot start the preview"); return false; }
    prev_th_on = true;
    LOCK();
    bool ok = output_open_locked(sink, out_ms, prime_ms, err, errlen);
    if (ok) preview_on = true;
    UNLOCK();
    if (!ok) engine_preview_stop();
    return ok;
}
bool engine_preview_running(void) { return preview_on; }

/* Hands a loop (interleaved stereo float, `frames` long) to a track; the engine takes its own copy.
 * While the tracks play, the new loop waits for the next round (see mix_tracks); otherwise it is in
 * place at once. pcm NULL empties the track at once. */
bool engine_track_set(int idx, const float *pcm, size_t frames) {
    if (idx < 0 || idx >= ENGINE_MAX_TRACKS) return false;
    float *copy = NULL;
    if (pcm && frames) {
        copy = malloc(frames * FRAME);
        if (!copy) return false;
        memcpy(copy, pcm, frames * FRAME);
    }
    if (!ensure_ctx(NULL, 0)) { free(copy); return false; }
    LOCK();
    Track *k = &tracks[idx];
    if (atomic_load(&transport_on) && copy) {
        free(k->next_pcm);                                     /* an older waiting clip is replaced */
        k->next_pcm = copy; k->next_frames = frames; k->next_tag = pending_tag[idx];
    } else {
        free(k->pcm); free(k->next_pcm);
        k->next_pcm = NULL;
        k->pcm = copy; k->frames = copy ? frames : 0; k->pos = 0;
        k->active = copy != NULL;
        k->audible = atomic_load(&k->want_audible);
        track_tag[idx] = pending_tag[idx];
        atomic_store(&k->shown, 0);
        atomic_store(&k->playing_now, false);
        atomic_fetch_add(&k->gen, 1);
    }
    UNLOCK();
    return true;
}

/* Frees buffers the audio thread has retired. Call now and then from a normal thread. */
void engine_gc(void) {
    if (!ml || atomic_load(&grave_n) == 0) return;
    LOCK();
    int n = atomic_load(&grave_n);
    for (int i = 0; i < n; i++) free(grave[i]);
    atomic_store(&grave_n, 0);
    UNLOCK();
}

uint32_t engine_track_generation(int idx) { return (idx >= 0 && idx < ENGINE_MAX_TRACKS) ? atomic_load(&tracks[idx].gen) : 0; }
bool engine_track_audible(int idx) { return idx >= 0 && idx < ENGINE_MAX_TRACKS && atomic_load(&tracks[idx].playing_now); }
int engine_track_pending(int idx) {
    if (idx < 0 || idx >= ENGINE_MAX_TRACKS) return 0;
    Track *k = &tracks[idx];
    int p = 0;
    if (k->next_pcm) p |= 1;
    if (atomic_load(&transport_on) && k->active && atomic_load(&k->want_audible) != k->audible) p |= 2;
    return p;
}
void engine_track_set_tag(int idx, int tag) { if (idx >= 0 && idx < ENGINE_MAX_TRACKS) pending_tag[idx] = tag; }
void engine_latencies(double *in_ms, double *out_ms) {
    if (in_ms) *in_ms = atomic_load(&lat_in_us) / 1000.0;
    if (out_ms) *out_ms = atomic_load(&lat_out_us) / 1000.0;
}
int engine_runs_copy(EngineRun *out, int max) {
    if (!ml) return 0;
    LOCK();
    int n = run_seq < MAX_RUNS ? (int)run_seq : MAX_RUNS;
    if (n > max) n = max;
    for (int i = 0; i < n; i++) out[i] = runs[(run_seq - n + i) % MAX_RUNS];     /* oldest first */
    UNLOCK();
    return n;
}
size_t engine_track_frames(int idx) {
    if (idx < 0 || idx >= ENGINE_MAX_TRACKS || !ml) return 0;
    LOCK();
    size_t n = tracks[idx].next_pcm ? tracks[idx].next_frames : tracks[idx].frames;
    UNLOCK();
    return n;
}
size_t engine_track_position(int idx) { return (idx >= 0 && idx < ENGINE_MAX_TRACKS) ? atomic_load(&tracks[idx].shown) : 0; }
void engine_track_set_volume(int idx, float v) { if (idx >= 0 && idx < ENGINE_MAX_TRACKS) atomic_store(&tracks[idx].vol, v); }
void engine_track_set_mute(int idx, bool mute) {
    if (idx < 0 || idx >= ENGINE_MAX_TRACKS) return;
    atomic_store(&tracks[idx].want_audible, !mute);
    if (!ml) return;
    LOCK();
    if (!atomic_load(&transport_on)) tracks[idx].audible = !mute;   /* while stopped it applies at once */
    UNLOCK();
}

int engine_underruns(void) { return atomic_load(&underruns); }
float engine_peak(void) { return atomic_exchange(&peak, 0); }
double engine_latency_ms(void) { return atomic_load(&cur_lat_ms); }

uint64_t engine_wave_head(void) { return atomic_load(&wave_head); }
void engine_wave_get(uint64_t idx, float *mn, float *mx) {
    uint32_t v = atomic_load(&wave[idx % WAVE_N]);
    *mn = (int16_t)(v >> 16) / 32767.0f;
    *mx = (int16_t)(v & 0xffff) / 32767.0f;
}


/* ---- for the tests: the track mixer without a sound server ---- */
static int64_t test_frame;
void engine_test_begin(void) {
    test_mode = true;
    test_frame = 0;
    tracks_rewind_locked();
    atomic_store(&transport_on, true);
}
/* Mixes `frames` frames of the tracks into out (replaced, not added). Events that happen are queued with
 * the frame (counted from engine_test_begin) at which they took effect in place of a time. */
void engine_test_mix(float *out, size_t frames) {
    memset(out, 0, frames * FRAME);
    MixEv ev[24]; int nev = 0;
    mix_tracks(out, frames, ev, &nev);
    for (int j = 0; j < nev; j++) ev_push(ev[j].type, ev[j].track, test_frame + ev[j].off, ev[j].audible);
    test_frame += (int64_t)frames;
}
