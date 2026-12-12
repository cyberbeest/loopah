/* Audio engine on PulseAudio's threaded mainloop. Record and playback
 * callbacks both run on the mainloop thread, so the ring buffer needs no
 * locks; the GUI thread only reads atomics. */
#include "engine.h"
#include "recorder.h"
#include <pulse/pulseaudio.h>
#include <opusfile.h>
#include <pthread.h>
#include <unistd.h>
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

static pa_threaded_mainloop *ml;
static pa_context *ctx;
static pa_stream *rec, *play;
static _Atomic float peak;
static _Atomic double cur_lat_ms;
static _Atomic int underruns;
static size_t target_frames, max_frames;
static bool primed;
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
typedef struct { float *pcm; size_t frames, pos; _Atomic float vol; _Atomic bool mute; } Track;
static Track tracks[ENGINE_MAX_TRACKS] = {
    [0 ... ENGINE_MAX_TRACKS - 1] = { .vol = 1.0f }
};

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
    (void)nbytes; (void)u;
    const void *data; size_t len;
    while (pa_stream_readable_size(s) > 0) {
        if (pa_stream_peek(s, &data, &len) < 0) return;
        if (!len) return;
        if (data) {
            recorder_push(data, (int)(len / FRAME));
            analyse(data, len / FRAME);
            if (play && monitor_on) ring_push(data, len / FRAME);
        }
        pa_stream_drop(s);
    }
}

/* Adds every track's loop to the output; positions advance even when muted so tracks stay in sync. */
static void mix_tracks(float *out, size_t frames) {
    for (int t = 0; t < ENGINE_MAX_TRACKS; t++) {
        Track *k = &tracks[t];
        if (!k->pcm || !k->frames) continue;
        float v = atomic_load(&k->mute) ? 0.0f : atomic_load(&k->vol);
        size_t pos = k->pos;
        for (size_t i = 0; i < frames; i++) {
            out[i * CH]     += k->pcm[pos * CH] * v;
            out[i * CH + 1] += k->pcm[pos * CH + 1] * v;
            if (++pos == k->frames) pos = 0;
        }
        k->pos = pos;
    }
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
        if (primed) ring_pop(buf, frames); else memset(buf, 0, frames * FRAME);
    } else memset(buf, 0, frames * FRAME);
    if (atomic_load(&transport_on)) mix_tracks(buf, frames);
    if (preview_on) mix_preview(buf, frames);
    pa_stream_write(s, buf, frames * FRAME, NULL, 0, PA_SEEK_RELATIVE);
    pa_usec_t l1 = 0, l2 = 0; int neg;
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

bool engine_transport_start(const char *sink, int out_ms, int prime_ms, char *err, int errlen) {
    if (atomic_load(&transport_on)) return true;
    if (!ensure_ctx(err, errlen)) return false;
    pa_threaded_mainloop_lock(ml);
    bool ok = output_open_locked(sink, out_ms, prime_ms, err, errlen);
    if (ok) {
        for (int t = 0; t < ENGINE_MAX_TRACKS; t++) tracks[t].pos = 0;   /* all tracks start together */
        atomic_store(&transport_on, true);
    }
    pa_threaded_mainloop_unlock(ml);
    return ok;
}

void engine_transport_stop(void) {
    if (!ml) return;
    pa_threaded_mainloop_lock(ml);
    atomic_store(&transport_on, false);
    output_close_if_idle_locked();
    pa_threaded_mainloop_unlock(ml);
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
    pa_threaded_mainloop_lock(ml);
    preview_on = false;
    output_close_if_idle_locked();
    pa_threaded_mainloop_unlock(ml);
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
    pa_threaded_mainloop_lock(ml);
    bool ok = output_open_locked(sink, out_ms, prime_ms, err, errlen);
    if (ok) preview_on = true;
    pa_threaded_mainloop_unlock(ml);
    if (!ok) engine_preview_stop();
    return ok;
}
bool engine_preview_running(void) { return preview_on; }

/* Hands a loop (interleaved stereo float, `frames` long) to a track; the engine takes its own copy. */
bool engine_track_set(int idx, const float *pcm, size_t frames) {
    if (idx < 0 || idx >= ENGINE_MAX_TRACKS) return false;
    float *copy = NULL;
    if (pcm && frames) {
        copy = malloc(frames * FRAME);
        if (!copy) return false;
        memcpy(copy, pcm, frames * FRAME);
    }
    if (!ensure_ctx(NULL, 0)) { free(copy); return false; }
    pa_threaded_mainloop_lock(ml);
    float *old = tracks[idx].pcm;
    tracks[idx].pcm = copy; tracks[idx].frames = copy ? frames : 0; tracks[idx].pos = 0;
    pa_threaded_mainloop_unlock(ml);
    free(old);
    return true;
}
void engine_track_set_volume(int idx, float v) { if (idx >= 0 && idx < ENGINE_MAX_TRACKS) atomic_store(&tracks[idx].vol, v); }
void engine_track_set_mute(int idx, bool m)    { if (idx >= 0 && idx < ENGINE_MAX_TRACKS) atomic_store(&tracks[idx].mute, m); }

int engine_underruns(void) { return atomic_load(&underruns); }
float engine_peak(void) { return atomic_exchange(&peak, 0); }
double engine_latency_ms(void) { return atomic_load(&cur_lat_ms); }

uint64_t engine_wave_head(void) { return atomic_load(&wave_head); }
void engine_wave_get(uint64_t idx, float *mn, float *mx) {
    uint32_t v = atomic_load(&wave[idx % WAVE_N]);
    *mn = (int16_t)(v >> 16) / 32767.0f;
    *mx = (int16_t)(v & 0xffff) / 32767.0f;
}

