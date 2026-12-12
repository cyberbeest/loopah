/* Audio engine on PulseAudio's threaded mainloop. Record and playback
 * callbacks both run on the mainloop thread, so the ring buffer needs no
 * locks; the GUI thread only reads atomics. */
#include "engine.h"
#include <pulse/pulseaudio.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <string.h>

#define RATE 48000
#define CH 2
#define FRAME (sizeof(float) * CH)
#define RING_FRAMES 16384

static pa_threaded_mainloop *ml;
static pa_context *ctx;
static pa_stream *rec, *play;
static bool running;
static _Atomic float peak;
static _Atomic double cur_lat_ms;
static _Atomic int underruns;
static size_t target_frames, max_frames;
static bool primed;

static float ring[RING_FRAMES * CH];
static size_t rpos, wpos, fill; /* in frames */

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

/* Where loop logic will live later: in/out are interleaved float frames. */
static void process(float *buf, size_t frames) {
    float p = 0;
    for (size_t i = 0; i < frames * CH; i++) { float a = fabsf(buf[i]); if (a > p) p = a; }
    if (p > atomic_load(&peak)) atomic_store(&peak, p);
}

static void read_cb(pa_stream *s, size_t nbytes, void *u) {
    (void)nbytes; (void)u;
    const void *data; size_t len;
    while (pa_stream_readable_size(s) > 0) {
        if (pa_stream_peek(s, &data, &len) < 0) return;
        if (!len) return;
        if (data) ring_push(data, len / FRAME);
        else ring_push((float[CH]){0}, 1); /* hole */
        pa_stream_drop(s);
    }
}

static void write_cb(pa_stream *s, size_t nbytes, void *u) {
    (void)u;
    void *buf; size_t len = nbytes;
    if (pa_stream_begin_write(s, &buf, &len) < 0 || !len) return;
    size_t frames = len / FRAME;
    if (!primed && fill >= target_frames) primed = true;
    if (primed && fill < frames) { primed = false; atomic_fetch_add(&underruns, 1); }
    if (primed) ring_pop(buf, frames); else memset(buf, 0, frames * FRAME);
    process(buf, frames);
    pa_stream_write(s, buf, frames * FRAME, NULL, 0, PA_SEEK_RELATIVE);
    pa_usec_t l1 = 0, l2 = 0; int neg;
    if (rec && play && !pa_stream_get_latency(rec, &l1, &neg) && !pa_stream_get_latency(play, &l2, &neg))
        atomic_store(&cur_lat_ms, (l1 + l2) / 1000.0);
}

static void state_cb(pa_context *c, void *u) { (void)c; (void)u; pa_threaded_mainloop_signal(ml, 0); }
static void stream_state_cb(pa_stream *s, void *u) { (void)s; (void)u; pa_threaded_mainloop_signal(ml, 0); }

/* Connect a short-lived context for enumeration. */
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

static bool connect_stream(pa_stream **sp, bool record, const char *dev, int lat_ms, char *err, int errlen) {
    pa_sample_spec ss = { PA_SAMPLE_FLOAT32LE, RATE, CH };
    pa_stream *s = pa_stream_new(ctx, record ? "Loopah in" : "Loopah out", &ss, NULL);
    pa_stream_set_state_callback(s, stream_state_cb, NULL);
    size_t bytes = pa_usec_to_bytes((pa_usec_t)lat_ms * 1000, &ss);
    /* record: ms is the fragment (capture chunk) size; playback: ms is the buffer length */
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

bool engine_start(const char *source, const char *sink, int out_ms, int in_ms, int prime_ms, char *err, int errlen) {
    if (running) return true;
    if (!ensure_ctx(err, errlen)) return false;
    pa_threaded_mainloop_lock(ml);
    rpos = wpos = fill = 0; primed = false; atomic_store(&underruns, 0);
    target_frames = (size_t)prime_ms * RATE / 1000; if (target_frames > RING_FRAMES / 4) target_frames = RING_FRAMES / 4;
    max_frames = target_frames * 3 + RATE / 50; atomic_store(&peak, 0); atomic_store(&cur_lat_ms, 0);
    bool ok = connect_stream(&rec, true, source, in_ms, err, errlen) &&
              connect_stream(&play, false, sink, out_ms, err, errlen);
    if (!ok) {
        if (rec)  { pa_stream_disconnect(rec);  pa_stream_unref(rec);  rec = NULL; }
        if (play) { pa_stream_disconnect(play); pa_stream_unref(play); play = NULL; }
    } else running = true;
    pa_threaded_mainloop_unlock(ml);
    return ok;
}

void engine_stop(void) {
    if (!running) return;
    pa_threaded_mainloop_lock(ml);
    pa_stream_disconnect(rec);  pa_stream_unref(rec);  rec = NULL;
    pa_stream_disconnect(play); pa_stream_unref(play); play = NULL;
    running = false;
    pa_threaded_mainloop_unlock(ml);
}
int engine_underruns(void) { return atomic_load(&underruns); }
bool engine_running(void) { return running; }
float engine_peak(void) { return atomic_exchange(&peak, 0); }
double engine_latency_ms(void) { return atomic_load(&cur_lat_ms); }
