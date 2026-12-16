#include "app.h"

static void on_live_name(GtkEditable *e, gpointer u);
static void on_live_vol(GtkRange *r, gpointer u);
static void on_track_load(GtkWidget *w, gpointer u);
static void on_track_mute(GtkToggleButton *b, gpointer u);
static void on_track_vol(GtkRange *r, gpointer u);
static void outline_clear(int idx);
static void outline_stage(int idx, const float *pcm, size_t frames);

static void outline_build(Outline *o, const float *pcm, size_t frames) {
    free(o->mn); free(o->mx);
    o->mn = o->mx = NULL; o->n = 0;
    size_t per = 48 * WAVE_COL_MS;                       /* frames per column at 48 kHz */
    int n = (int)(frames / per);
    if (!pcm || n < 1) return;
    o->mn = malloc(n * sizeof(float)); o->mx = malloc(n * sizeof(float));
    if (!o->mn || !o->mx) { free(o->mn); free(o->mx); o->mn = o->mx = NULL; return; }
    for (int c = 0; c < n; c++) {
        float lo = 1, hi = -1;
        for (size_t i = 0; i < per; i++) {
            float m = (pcm[(c * per + i) * 2] + pcm[(c * per + i) * 2 + 1]) * 0.5f;
            if (m < lo) lo = m;
            if (m > hi) hi = m;
        }
        o->mn[c] = lo; o->mx[c] = hi;
    }
    o->n = n;
}

/* A loaded clip may have to wait for the next round, so its outline waits too: it is staged here and
 * moves into use when the engine reports that a different clip has started (see sync_outlines). */
static Outline staged[ENGINE_MAX_TRACKS];

static gboolean staged_valid[ENGINE_MAX_TRACKS];

static unsigned seen_gen[ENGINE_MAX_TRACKS];

static void outline_stage(int idx, const float *pcm, size_t frames) {
    outline_build(&staged[idx], pcm, frames);
    staged_valid[idx] = TRUE;
}

static void outline_clear(int idx) {
    outline_build(&outline[idx], NULL, 0);
    outline_build(&staged[idx], NULL, 0);
    staged_valid[idx] = FALSE;
}

void sync_outlines(void) {
    for (int i = 0; i < ENGINE_MAX_TRACKS; i++) {
        unsigned g = engine_track_generation(i);
        if (g == seen_gen[i]) continue;
        seen_gen[i] = g;
        if (staged_valid[i]) {
            free(outline[i].mn); free(outline[i].mx);
            outline[i] = staged[i];
            staged[i].mn = staged[i].mx = NULL; staged[i].n = 0;
            staged_valid[i] = FALSE;
        } else if (engine_track_frames(i) == 0) outline_build(&outline[i], NULL, 0);
    }
}

/* The label, plus a note while a change waits for the track's next round. */
void track_show_label(int i) {
    const char *sfx = "";
    if (trk[i].pend_seen & 1) sfx = " \u2014 waiting for the next round";
    else if (trk[i].pend_seen & 2)
        sfx = (trk[i].mute && gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(trk[i].mute))) ? " \u2014 muting at the next round" : " \u2014 unmuting at the next round";
    char t[460];
    snprintf(t, sizeof t, "%s%s", trk[i].base, sfx);
    gtk_label_set_text(GTK_LABEL(trk[i].label), t);
}

void track_set_label(int i) {
    char t[300];
    if (!trk[i].path[0]) snprintf(t, sizeof t, "(empty)");
    else {
        char *base = g_path_get_basename(trk[i].path);
        ClipMeta m = clipmeta_read(trk[i].path);
        if (i == 0) snprintf(t, sizeof t, "%s — %.0f BPM, %d beats, loops the first bar",
                             m.name[0] ? m.name : base, trk[i].bpm, trk[i].beats);
        else if (trk[i].note[0]) snprintf(t, sizeof t, "%s \u2014 %s", m.name[0] ? m.name : base, trk[i].note);
        else snprintf(t, sizeof t, "%s", m.name[0] ? m.name : base);
        g_free(base);
    }
    g_strlcpy(trk[i].base, t, sizeof trk[i].base);
    track_show_label(i);
    if (!trk[i].path[0]) snprintf(trk[i].lane, sizeof trk[i].lane, "%d", i + 1);
    else {
        char *base = g_path_get_basename(trk[i].path);
        ClipMeta m = clipmeta_read(trk[i].path);
        snprintf(trk[i].lane, sizeof trk[i].lane, "%d%s  %s", i + 1, i == 0 ? " \u2669" : "", m.name[0] ? m.name : base);
        g_free(base);
    }
}

/* Track 1 is the tempo giver: its first bar loops. The bar starts where the music starts. */
gboolean load_tempo_giver(const char *path, double bpm, int beats, double onset, gboolean quiet) {
    if (bpm < 30) bpm = 30;
    if (beats < 1) beats = 4;
    size_t frames = 0;
    float *pcm = clip_load_region(path, onset, beats * 60.0 / bpm, &frames);
    if (!pcm) {
        if (!quiet) g_strlcpy(last_err, "Could not read the clip for the tempo giver", sizeof last_err);
        return FALSE;
    }
    {   GiverLog *gl = &giver_log[giver_logged % 256];
        g_strlcpy(gl->path, path, sizeof gl->path);
        gl->bpm = bpm; gl->beats = beats; gl->onset = onset;
        engine_track_set_tag(0, (int)giver_logged);
        giver_logged++;
    }
    engine_track_set(0, pcm, frames);
    outline_stage(0, pcm, frames);
    free(pcm);
    g_strlcpy(trk[0].path, path, sizeof trk[0].path);
    trk[0].bpm = bpm; trk[0].beats = beats; trk[0].onset = onset;
    if (trk[0].label) track_set_label(0);
    save_settings();
    {   char *base = g_path_get_basename(path), *q = jq(base);
        session_log_f("load", "{\"track\":1,\"role\":\"tempo_giver\",\"clip\":%s,\"bpm\":%.4f,\"beats\":%d,\"onset_s\":%.6f}", q, bpm, beats, onset);
        g_free(q); g_free(base); }
    return TRUE;
}

/* "Use as tempo giver" in the table's detail pane */
void giver_cb(const char *path, double bpm, int beats, double onset, gpointer u) {
    (void)u;
    load_tempo_giver(path, bpm, beats, onset, FALSE);
}

/* Tracks 2.. hold a recorded clip, lined up with the tempo giver (track 1) by the notes made while it
 * was recorded: the clip's start is moved so that its position matches the tempo giver's loop. Played
 * as a loop of whole bars, so it stays in step. A clip recorded without the tempo giver cannot be lined
 * up: it starts at its first note. */
/* Loads exactly this part of a clip into a track: from t0 seconds, `frames` long (padded with silence). */
gboolean load_track_exact(int i, const char *path, double t0, size_t frames, const char *note, gboolean quiet) {
    size_t got = 0;
    float *pcm = clip_load_region(path, t0, frames / 48000.0, &got);
    if (!pcm) { if (!quiet) g_strlcpy(last_err, "Could not read the clip", sizeof last_err); trk[i].path[0] = 0; return FALSE; }
    float *buf = calloc(frames * 2, sizeof(float));              /* a clip that ends early is padded with silence */
    if (!buf) { free(pcm); return FALSE; }
    memcpy(buf, pcm, (got < frames ? got : frames) * 2 * sizeof(float));
    free(pcm);
    {   GiverLog *gl = &giver_log[giver_logged % 256];            /* so a run can be traced back to this clip */
        g_strlcpy(gl->path, path, sizeof gl->path);
        gl->bpm = 0; gl->beats = 0; gl->onset = t0;
        engine_track_set_tag(i, (int)giver_logged);
        giver_logged++;
    }
    engine_track_set(i, buf, frames);
    outline_stage(i, buf, frames);
    free(buf);
    g_strlcpy(trk[i].path, path, sizeof trk[i].path);
    g_strlcpy(trk[i].note, note ? note : "", sizeof trk[i].note);
    trk[i].t0 = t0; trk[i].region_frames = frames;
    if (trk[i].label) track_set_label(i);
    return TRUE;
}

void load_track_clip(int i, const char *path, gboolean quiet) {
    ClipMeta m = clipmeta_read(path);
    double dur = clip_duration_s(path);
    if (dur < 0.2) {
        if (!quiet) g_strlcpy(last_err, "Could not read the clip", sizeof last_err);
        trk[i].path[0] = 0;
        return;
    }
    size_t gf = engine_track_frames(0);                        /* the tempo giver's bar, in frames */
    double Lcur = gf ? gf / 48000.0 : 0, Lrec = m.sync_valid ? m.sync_loop_s : 0;
    double L = Lcur > 0 ? Lcur : Lrec, t0;
    char note[120];
    if (m.sync_valid && Lrec > 0) {
        t0 = fmod(fmod(m.sync_start_s, Lrec) + Lrec, Lrec);    /* the clip time at which the loop is at its start */
        if (Lcur > 0 && fabs(Lrec - Lcur) / Lcur > 0.015) snprintf(note, sizeof note, "lined up, but recorded against a different tempo giver");
        else if (Lcur > 0) note[0] = 0;                          /* in sync: nothing to report */
        else snprintf(note, sizeof note, "lined up; load the tempo giver to hear them together");
    } else {
        t0 = m.analysed ? m.onset : 0;
        snprintf(note, sizeof note, "not synced: recorded without the tempo giver playing");
    }
    size_t lf = gf ? gf : (L > 0 ? (size_t)(L * 48000 + 0.5) : 0), frames;
    if (lf) { int bars = (int)floor((dur - t0) / (lf / 48000.0)); if (bars < 1) bars = 1; frames = (size_t)bars * lf; }
    else frames = (size_t)((dur - t0) * 48000);
    if (load_track_exact(i, path, t0, frames, note, quiet)) {
        char *base = g_path_get_basename(path), *q = jq(base);
        session_log_f("load", "{\"track\":%d,\"clip\":%s,\"t0_s\":%.6f,\"frames\":%zu}", i + 1, q, t0, frames);
        g_free(q); g_free(base);
    }
}

static void on_track_load(GtkWidget *w, gpointer u) {
    (void)w;
    int i = GPOINTER_TO_INT(u);
    const char *clip = cliptable_selected(play_table);
    if (!clip[0]) return;
    if (i == 0) {
        double bpm, onset; int beats;
        if (cliptable_selected_tempo(play_table, &bpm, &beats, &onset)) load_tempo_giver(clip, bpm, beats, onset, FALSE);
        return;
    }
    load_track_clip(i, clip, FALSE);
}

static void on_track_mute(GtkToggleButton *b, gpointer u) {
    int i = GPOINTER_TO_INT(u);
    track_muted[i] = gtk_toggle_button_get_active(b);
    engine_track_set_mute(i, track_muted[i]);
    session_log_f("mute", "{\"track\":%d,\"muted\":%s}", i + 1, track_muted[i] ? "true" : "false");
}

static void on_track_vol(GtkRange *r, gpointer u) {
    int i = GPOINTER_TO_INT(u);
    track_vol[i] = gtk_range_get_value(r);
    engine_track_set_volume(i, (float)(track_vol[i] / 100.0));
    if (!loading) session_schedule_volume_log(i);
}

gchar *fmt_pct(GtkScale *sc, gdouble v, gpointer u) { (void)sc; (void)u; return g_strdup_printf("%d%%", (int)v); }

static void on_live_name(GtkEditable *e, gpointer u) {
    (void)u;
    g_strlcpy(live_name_text, gtk_entry_get_text(GTK_ENTRY(e)), sizeof live_name_text);
    save_settings();
    if (!loading) session_schedule_live_log(1);
}

static void on_live_vol(GtkRange *r, gpointer u) {
    (void)u;
    monitor_level = gtk_range_get_value(r);
    engine_monitor_set_volume((float)(monitor_level / 100.0));
    save_settings();
    if (!loading) session_schedule_live_log(0);
}

void rebuild_tracks(void) {
    GList *kids = gtk_container_get_children(GTK_CONTAINER(tracks_rows));
    for (GList *k = kids; k; k = k->next) gtk_widget_destroy(GTK_WIDGET(k->data));
    g_list_free(kids);
    ntracks = spin_i(sp_tracks);
    if (ntracks < 1) ntracks = 1;
    if (ntracks > ENGINE_MAX_TRACKS) ntracks = ENGINE_MAX_TRACKS;
    for (int i = ntracks; i < ENGINE_MAX_TRACKS; i++) {          /* a track that is no longer shown stops playing */
        if (i == 0 || !trk[i].path[0]) continue;
        engine_track_set(i, NULL, 0); outline_clear(i);
        trk[i].path[0] = 0; trk[i].note[0] = 0;
    }
    {   /* track 0: the live input */
        GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
        GtkWidget *num = gtk_label_new("0");
        gtk_widget_set_size_request(num, 26, -1);
        gtk_widget_set_tooltip_text(num, "Track 0 is the live input");
        live_name = gtk_entry_new();
        gtk_entry_set_text(GTK_ENTRY(live_name), live_name_text);
        gtk_entry_set_placeholder_text(GTK_ENTRY(live_name), "Name of the live input");
        gtk_widget_set_hexpand(live_name, TRUE);
        g_signal_connect(live_name, "changed", G_CALLBACK(on_live_name), NULL);
        GtkWidget *kind = gtk_label_new("live input");
        gtk_widget_set_size_request(kind, 125, -1);
        live_mute = gtk_toggle_button_new_with_label("M");
        gtk_widget_set_tooltip_text(live_mute, "Mute: stops monitoring (same as the Monitor switch)");
        g_signal_connect(live_mute, "toggled", G_CALLBACK(on_live_mute), NULL);
        live_vol = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 0, 100, 1);
        gtk_range_set_value(GTK_RANGE(live_vol), monitor_level);
        gtk_scale_set_value_pos(GTK_SCALE(live_vol), GTK_POS_RIGHT);
        gtk_widget_set_size_request(live_vol, 150, -1);
        g_signal_connect(live_vol, "format-value", G_CALLBACK(fmt_pct), NULL);
        g_signal_connect(live_vol, "value-changed", G_CALLBACK(on_live_vol), NULL);
        gtk_box_pack_start(GTK_BOX(row), num, FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(row), live_name, TRUE, TRUE, 0);
        gtk_box_pack_start(GTK_BOX(row), kind, FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(row), live_mute, FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(row), live_vol, FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(tracks_rows), row, FALSE, FALSE, 0);
        engine_monitor_set_volume((float)(monitor_level / 100.0));
    }
    for (int i = 0; i < ntracks; i++) {
        GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
        char nm[24]; snprintf(nm, sizeof nm, i == 0 ? "1 ♩" : "%d", i + 1);
        GtkWidget *num = gtk_label_new(nm);
        gtk_widget_set_size_request(num, 26, -1);
        if (i == 0) gtk_widget_set_tooltip_text(num, "Track 1 is the tempo giver: it sets the tempo for everything");
        trk[i].label = gtk_label_new("");
        gtk_widget_set_halign(trk[i].label, GTK_ALIGN_START);
        gtk_widget_set_hexpand(trk[i].label, TRUE);
        gtk_label_set_ellipsize(GTK_LABEL(trk[i].label), PANGO_ELLIPSIZE_END);
        GtkWidget *load = gtk_button_new_with_label(i == 0 ? "Load selected" : "Load selected");
        gtk_widget_set_tooltip_text(load, "Load the clip selected in the list into this track");
        g_signal_connect(load, "clicked", G_CALLBACK(on_track_load), GINT_TO_POINTER(i));
        trk[i].mute = gtk_toggle_button_new_with_label("M");
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(trk[i].mute), track_muted[i]);
        gtk_widget_set_tooltip_text(trk[i].mute, "Mute");
        g_signal_connect(trk[i].mute, "toggled", G_CALLBACK(on_track_mute), GINT_TO_POINTER(i));
        trk[i].vol = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 0, 100, 1);
        gtk_range_set_value(GTK_RANGE(trk[i].vol), track_vol[i]);
        gtk_scale_set_value_pos(GTK_SCALE(trk[i].vol), GTK_POS_RIGHT);
        gtk_widget_set_size_request(trk[i].vol, 150, -1);
        g_signal_connect(trk[i].vol, "format-value", G_CALLBACK(fmt_pct), NULL);
        g_signal_connect(trk[i].vol, "value-changed", G_CALLBACK(on_track_vol), GINT_TO_POINTER(i));
        gtk_box_pack_start(GTK_BOX(row), num, FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(row), trk[i].label, TRUE, TRUE, 0);
        gtk_box_pack_start(GTK_BOX(row), load, FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(row), trk[i].mute, FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(row), trk[i].vol, FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(tracks_rows), row, FALSE, FALSE, 0);
        engine_track_set_volume(i, (float)(track_vol[i] / 100.0)); engine_track_set_mute(i, track_muted[i]);
        track_set_label(i);
    }
    gtk_widget_show_all(tracks_rows);
    sync_live_mute();
}

/* ================= status, waveform ================= */

void on_tracks_changed(GtkWidget *w, gpointer u) {
    (void)w; (void)u;
    if (loading) return;
    rebuild_tracks();
    save_settings();
    session_log_f("track_count", "{\"count\":%d}", ntracks);
}

GtkWidget *build_tracks(void) {
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
    GtkWidget *bar_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    play_btn = gtk_toggle_button_new();
    set_play_look(FALSE);
    giver_label = gtk_label_new("Tracks");
    gtk_widget_set_halign(giver_label, GTK_ALIGN_START);
    gtk_box_pack_start(GTK_BOX(bar_row), play_btn, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(bar_row), giver_label, FALSE, FALSE, 0);
    tracks_rows = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    gtk_box_pack_start(GTK_BOX(box), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), bar_row, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), tracks_rows, FALSE, FALSE, 0);
    return box;
}
