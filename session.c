#include "app.h"

static char *detail_fmt(const char *fmt, ...) G_GNUC_PRINTF(1, 2);
static void json_track(GString *g, int i);
static void legacy_restore(void);
static gboolean log_clip_recorded(gpointer p);
static gboolean log_live(gpointer u);
static gboolean log_track_volume(gpointer u);
static void restore_state(const JVal *st);
static void schedule_once(guint *timer, GSourceFunc fn, gpointer arg);
static void session_log(const char *kind, const char *detail);
static void session_log_at(const char *kind, const char *detail, int64_t unix_us, int64_t mono_us);
static GString *session_state_json(void);

/* The complete playback state as a JSON object: what a session needs to be played back or continued. */
static void json_track(GString *g, int i) {
    const Track *t = &trk[i];
    char *base = t->path[0] ? g_path_get_basename(t->path) : g_strdup("");
    g_string_append_printf(g, "{\"n\":%d,\"role\":\"%s\",\"clip\":", i + 1, !t->path[0] ? "empty" : i == 0 ? "tempo_giver" : "clip");
    json_escape_to(g, base);
    if (i == 0) g_string_append_printf(g, ",\"bpm\":%.4f,\"beats\":%d,\"onset_s\":%.6f", t->bpm, t->beats, t->onset);
    else g_string_append_printf(g, ",\"t0_s\":%.6f,\"frames\":%zu", t->t0, t->region_frames);
    g_string_append_printf(g, ",\"muted\":%s,\"volume\":%.0f}", track_muted[i] ? "true" : "false", track_vol[i]);
    g_free(base);
}

static GString *session_state_json(void) {
    GString *g = g_string_new("{\"transport\":{\"playing\":");
    g_string_append(g, is_on(play_btn) ? "true" : "false");
    g_string_append(g, "},\"live\":{\"name\":");
    json_escape_to(g, live_name_text);
    g_string_append_printf(g, ",\"monitor\":%s,\"level\":%.0f,\"input\":", is_on(mon_btn) ? "true" : "false", monitor_level);
    json_escape_to(g, cur_input_desc);
    g_string_append(g, ",\"input_id\":");
    json_escape_to(g, cur_input_name);
    g_string_append_printf(g, "},\"track_count\":%d,\"tracks\":[", ntracks);
    for (int i = 0; i < ntracks; i++) { if (i) g_string_append_c(g, ','); json_track(g, i); }
    g_string_append(g, "]}");
    return g;
}

/* Writes one event with the full new state. Does nothing while the state is being restored. */
static void session_log_at(const char *kind, const char *detail, int64_t unix_us, int64_t mono_us) {
    if (loading || !sessionlog_path()[0]) return;
    GString *st = session_state_json();
    sessionlog_write(kind, detail, st->str, unix_us, mono_us);
    g_string_free(st, TRUE);
}

static void session_log(const char *kind, const char *detail) { session_log_at(kind, detail, 0, 0); }

static char *detail_fmt(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    char *r = g_strdup_vprintf(fmt, ap);
    va_end(ap);
    return r;
}

void session_log_f(const char *kind, const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    char *d = g_strdup_vprintf(fmt, ap);
    va_end(ap);
    session_log(kind, d);
    g_free(d);
}

char *jq(const char *s) {                         /* a JSON string literal, to put in a detail */
    GString *g = g_string_new(NULL);
    json_escape_to(g, s);
    return g_string_free(g, FALSE);
}

/* Slider drags are logged once, shortly after they stop. */
static guint vol_log_timer[ENGINE_MAX_TRACKS];

static guint live_log_timer[2];

static gboolean log_track_volume(gpointer u) {
    int i = GPOINTER_TO_INT(u);
    vol_log_timer[i] = 0;
    session_log_f("volume", "{\"track\":%d,\"volume\":%.0f}", i + 1, track_vol[i]);
    return G_SOURCE_REMOVE;
}

static gboolean log_live(gpointer u) {
    int k = GPOINTER_TO_INT(u);
    live_log_timer[k] = 0;
    if (k == 0) session_log_f("live_level", "{\"level\":%.0f}", monitor_level);
    else { char *q = jq(live_name_text); session_log_f("live_name", "{\"name\":%s}", q); g_free(q); }
    return G_SOURCE_REMOVE;
}

static void schedule_once(guint *timer, GSourceFunc fn, gpointer arg) {
    if (*timer) g_source_remove(*timer);
    *timer = g_timeout_add(600, fn, arg);
}

/* what the engine did, and when it was heard: a clip that was asked for may start a bar later */
void session_schedule_volume_log(int i) { schedule_once(&vol_log_timer[i], log_track_volume, GINT_TO_POINTER(i)); }
void session_schedule_live_log(int k) { schedule_once(&live_log_timer[k], log_live, GINT_TO_POINTER(k)); }

void log_engine_events(void) {
    EngineEvent ev[16];
    int n = engine_events_poll(ev, 16);
    static const char *kinds[] = { "", "applied_play", "applied_stop", "applied_clip_start", "applied_mute" };
    for (int i = 0; i < n; i++) {
        if (ev[i].type < 1 || ev[i].type > 4) continue;
        char *d = ev[i].track >= 0 ? detail_fmt("{\"track\":%d,\"audible\":%s}", ev[i].track + 1, ev[i].audible ? "true" : "false") : g_strdup("{}");
        session_log_at(kinds[ev[i].type], d, ev[i].heard_us + wall_off_us, ev[i].heard_us);
        g_free(d);
    }
}

/* a clip the recorder has finished: part of the session's timeline */
typedef struct { char path[512], input[256], live[128]; int64_t start_us; double dur; } ClipInfo;

static gboolean log_clip_recorded(gpointer p) {
    ClipInfo *c = p;
    char *base = g_path_get_basename(c->path);
    char *b = jq(base), *in = jq(c->input), *lv = jq(c->live);
    session_log_at("clip_recorded", detail_fmt("{\"clip\":%s,\"start_mono_us\":%lld,\"duration_s\":%.3f,\"input\":%s,\"live_name\":%s}", b, (long long)c->start_us, c->dur, in, lv),
                   c->start_us + wall_off_us, c->start_us);
    g_free(b); g_free(in); g_free(lv); g_free(base); g_free(c);
    return G_SOURCE_REMOVE;
}

/* ================= how a clip was recorded ================= */

/* Called from the recorder thread when a clip is complete. Writes which tracks were playing
 * while it was recorded, and at which moment, into the clip's meta file:
 *   start_s    when the loop's position 0 was heard, in seconds from the clip's first sample
 *              (negative: it began before the clip did)
 *   phase_at_clip_start_s   how far into the loop it was at the clip's first sample
 * Both already include the output and input latency, so a note played in time with the loop
 * lands at the right place in the clip. */
void on_clip_closed(const char *path, int64_t start_us, double duration_s) {
    EngineRun run[64];
    int n = engine_runs_copy(run, 64);
    double lin = 0, lout = 0;
    engine_latencies(&lin, &lout);
    GKeyFile *kf = g_key_file_new();
    g_key_file_set_integer(kf, "session", "version", 1);
    g_key_file_set_int64(kf, "session", "clip_start_monotonic_us", start_us);
    g_key_file_set_double(kf, "session", "capture_latency_ms", lin);
    g_key_file_set_double(kf, "session", "playback_latency_ms", lout);
    char live[128];                                                   /* what track 0 was called: it says what was recorded */
    g_strlcpy(live, live_name_text, sizeof live);
    g_key_file_set_string(kf, "session", "live_name", live);
    if (cur_input_desc[0]) {                                          /* how it was recorded: to compare the quality of inputs later */
        char dev[256], id[256];
        g_strlcpy(dev, cur_input_desc, sizeof dev); g_strlcpy(id, cur_input_name, sizeof id);
        g_key_file_set_string(kf, "session", "input_device", dev);
        g_key_file_set_string(kf, "session", "input_device_id", id);
    }
    int gain = atomic_load(&cur_gain_pct);
    if (gain >= 0) g_key_file_set_integer(kf, "session", "input_volume_pct", gain);
    int k = 0;
    for (int i = 0; i < n; i++) {
        if (!run[i].heard_start_us) continue;                         /* never reached the speakers */
        double a = (double)(run[i].heard_start_us - start_us) / 1e6;
        double b = run[i].heard_stop_us ? (double)(run[i].heard_stop_us - start_us) / 1e6 : 1e12;
        if (b < 0 || a > duration_s) continue;                        /* did not overlap the clip */
        char g[32]; snprintf(g, sizeof g, "session.run%d", k++);
        g_key_file_set_double(kf, g, "start_s", a);
        g_key_file_set_int64(kf, g, "heard_start_monotonic_us", run[i].heard_start_us);
        if (run[i].heard_stop_us) g_key_file_set_double(kf, g, "stop_s", b);
        for (int t = 0; t < ENGINE_MAX_TRACKS; t++) {
            if (!run[i].loop_frames[t]) continue;
            char key[48]; double loop_s = run[i].loop_frames[t] / 48000.0;
            snprintf(key, sizeof key, "track%d_loop_s", t + 1);
            g_key_file_set_double(kf, g, key, loop_s);
            {   /* which clip this track held, and what it was called */
                const GiverLog *gl = &giver_log[(unsigned)run[i].tag[t] % 256];
                if (gl->path[0]) {
                    char *base = g_path_get_basename(gl->path);
                    ClipMeta cm = clipmeta_read(gl->path);
                    snprintf(key, sizeof key, "track%d_clip", t + 1);
                    g_key_file_set_string(kf, g, key, base);
                    snprintf(key, sizeof key, "track%d_name", t + 1);
                    g_key_file_set_string(kf, g, key, cm.name[0] ? cm.name : base);
                    if (t > 0) { snprintf(key, sizeof key, "track%d_path", t + 1); g_key_file_set_string(kf, g, key, gl->path); }
                    g_free(base);
                }
            }
            if (t == 0) {                                             /* the tempo giver */
                const GiverLog *gl = &giver_log[(unsigned)run[i].tag[0] % 256];
                g_key_file_set_string(kf, g, "track1_path", gl->path);
                g_key_file_set_double(kf, g, "track1_bpm", gl->bpm);
                g_key_file_set_integer(kf, g, "track1_beats", gl->beats);
                g_key_file_set_double(kf, g, "track1_onset_s", gl->onset);
            }
            if (a <= 0 && b >= 0) {                                   /* playing at the clip's first sample */
                snprintf(key, sizeof key, "track%d_phase_at_clip_start_s", t + 1);
                g_key_file_set_double(kf, g, t == 0 ? "phase_at_clip_start_s" : key, fmod(-a, loop_s));
            }
        }
    }
    g_key_file_set_integer(kf, "session", "runs", k);
    clipmeta_set_session(path, kf);
    clipstore_forget(path, TRUE);                                     /* it is finished: its length is now final */
    g_key_file_unref(kf);
    ClipInfo *ci = g_new0(ClipInfo, 1);
    g_strlcpy(ci->path, path, sizeof ci->path); g_strlcpy(ci->input, cur_input_desc, sizeof ci->input); g_strlcpy(ci->live, live_name_text, sizeof ci->live);
    ci->start_us = start_us; ci->dur = duration_s;
    g_idle_add(log_clip_recorded, ci);
}

/* ================= tracks ================= */

/* The playback state in the last line of the log that has one: put the session back as it was. */
static void restore_state(const JVal *st) {
    gboolean was = loading; loading = TRUE;
    const JVal *live = json_get(st, "live");
    if (live) {
        g_strlcpy(live_name_text, json_str(json_get(live, "name"), live_name_text), sizeof live_name_text);
        monitor_level = json_num(json_get(live, "level"), monitor_level);
    }
    int count = (int)json_num(json_get(st, "track_count"), ntracks);
    const JVal *tr = json_get(st, "tracks");
    for (int k = 0; k < json_len(tr); k++) {
        const JVal *t = json_at(tr, k);
        int n = (int)json_num(json_get(t, "n"), 0) - 1;
        if (n < 0 || n >= ENGINE_MAX_TRACKS) continue;
        track_muted[n] = json_bool(json_get(t, "muted"), FALSE);
        track_vol[n] = json_num(json_get(t, "volume"), 100);
    }
    if (count >= 1 && count <= ENGINE_MAX_TRACKS) gtk_spin_button_set_value(GTK_SPIN_BUTTON(sp_tracks), count);
    gtk_entry_set_text(GTK_ENTRY(live_name), live_name_text);
    rebuild_tracks();
    gtk_range_set_value(GTK_RANGE(live_vol), monitor_level);
    for (int k = 0; k < json_len(tr); k++) {                     /* the clips, exactly as they were cut and lined up */
        const JVal *t = json_at(tr, k);
        int n = (int)json_num(json_get(t, "n"), 0) - 1;
        const char *clip = json_str(json_get(t, "clip"), "");
        if (n < 0 || n >= ntracks || !clip[0]) continue;
        char *path = g_build_filename(clips_dir, clip, NULL);
        if (n == 0) {
            if (!load_tempo_giver(path, json_num(json_get(t, "bpm"), 100), (int)json_num(json_get(t, "beats"), 4), json_num(json_get(t, "onset_s"), 0), TRUE)) trk[0].path[0] = 0;
        } else {
            if (!load_track_exact(n, path, json_num(json_get(t, "t0_s"), 0), (size_t)json_num(json_get(t, "frames"), 0), "", TRUE)) trk[n].path[0] = 0;
        }
        g_free(path);
    }
    loading = was;
}

static void legacy_restore(void) {                           /* from before there was a session log: the settings file */
    gboolean was = loading; loading = TRUE;
    if (trk[0].path[0] && !load_tempo_giver(trk[0].path, trk[0].bpm, trk[0].beats, trk[0].onset, TRUE)) trk[0].path[0] = 0;
    for (int i = 1; i < ntracks; i++) {
        if (!trk[i].path[0]) continue;
        char p[512]; g_strlcpy(p, trk[i].path, sizeof p);
        load_track_clip(i, p, TRUE);
    }
    loading = was;
    for (int i = 0; i < ntracks; i++) track_set_label(i);
}

void session_begin(void) {
    wall_off_us = sessionlog_unix_now_us() - g_get_monotonic_time();
    char *dir = g_build_filename(clips_dir, "sessions", NULL);
    if (!session_file[0] || !g_file_test(session_file, G_FILE_TEST_EXISTS)) {
        time_t now = time(NULL); struct tm tm; localtime_r(&now, &tm);
        char stamp[40]; strftime(stamp, sizeof stamp, "session_%Y-%m-%d_%H-%M-%S.jsonl", &tm);
        char *f = g_build_filename(dir, stamp, NULL);
        g_strlcpy(session_file, f, sizeof session_file);
        g_free(f);
    }
    g_free(dir);
    gboolean restored = FALSE, was_playing = FALSE;
    char *line = sessionlog_last_state_line(session_file);
    if (line) {
        JVal *v = json_parse(line);
        const JVal *st = json_get(v, "state");
        if (st) {
            was_playing = json_bool(json_get(json_get(st, "transport"), "playing"), FALSE);
            restore_state(st);
            restored = TRUE;
        }
        json_free(v);
        g_free(line);
    }
    if (!restored) legacy_restore();
    sessionlog_open(session_file);
    session_log_f("session_start", "{\"restored\":%s,\"was_playing\":%s}", restored ? "true" : "false", was_playing ? "true" : "false");
    save_settings();
}
