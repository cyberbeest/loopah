#include <gtk/gtk.h>
#include <glib/gstdio.h>
#include <string.h>
#include <time.h>
#include <math.h>
#include <stdio.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#include "engine.h"
#include "mixer.h"
#include "recorder.h"
#include "analyze.h"
#include "clipio.h"
#include "cliptable.h"

#define MAXDEV 32
#define DEF_OUT 30
#define DEF_IN 15
#define DEF_PRIME 30
#define DEF_TRACKS 4
#define CR_ROWS 8

static DevInfo srcs[MAXDEV], snks[MAXDEV];
static int nsrc, nsnk;
static GtkWidget *cin, *cout, *mon_btn, *cr_btn, *play_btn, *bar, *status;
static GtkWidget *sp_out, *sp_in, *sp_prime, *sp_sens, *sp_silence, *sp_tracks;
static GtkWidget *wave_area, *gain_scale, *vol_scale;
static ClipTable *play_table, *clips_table;      /* the same table module in both tabs */
static GtkWidget *tracks_rows, *giver_label;
static char clips_dir[512];
static char last_err[256];
static char saved_in[256], saved_out[256];
static gboolean loading;
static gboolean saved_monitor, want_monitor, saved_cr = TRUE, want_cr = TRUE;

/* ================= settings ================= */

typedef struct { char path[512], name[128]; double bpm, onset; int beats; GtkWidget *label, *mute, *vol; } Track;
static Track trk[ENGINE_MAX_TRACKS];
static int ntracks = DEF_TRACKS;

static char *cfg_path(void) {
    return g_build_filename(g_get_user_config_dir(), "loopah", "settings.ini", NULL);
}

static void save_settings(void) {
    if (loading || !mon_btn) return;
    GKeyFile *kf = g_key_file_new();
    g_key_file_set_boolean(kf, "audio", "monitor", want_monitor);
    int i = gtk_combo_box_get_active(GTK_COMBO_BOX(cin));
    int o = gtk_combo_box_get_active(GTK_COMBO_BOX(cout));
    if (i >= 0 && i < nsrc) g_key_file_set_string(kf, "audio", "input", srcs[i].name);
    if (o >= 0 && o < nsnk) g_key_file_set_string(kf, "audio", "output", snks[o].name);
    g_key_file_set_integer(kf, "latency", "output_buffer_ms", gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(sp_out)));
    g_key_file_set_integer(kf, "latency", "input_chunk_ms", gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(sp_in)));
    g_key_file_set_integer(kf, "latency", "startup_buffer_ms", gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(sp_prime)));
    g_key_file_set_boolean(kf, "recording", "continuous", want_cr);
    g_key_file_set_integer(kf, "recording", "gate_sensitivity_db", gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(sp_sens)));
    g_key_file_set_integer(kf, "recording", "silence_seconds", gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(sp_silence)));
    g_key_file_set_integer(kf, "tracks", "count", gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(sp_tracks)));
    if (trk[0].path[0]) {
        g_key_file_set_string(kf, "tempo_giver", "path", trk[0].path);
        g_key_file_set_double(kf, "tempo_giver", "bpm", trk[0].bpm);
        g_key_file_set_integer(kf, "tempo_giver", "beats", trk[0].beats);
        g_key_file_set_double(kf, "tempo_giver", "onset", trk[0].onset);
    }
    char *p = cfg_path(), *dir = g_path_get_dirname(p);
    g_mkdir_with_parents(dir, 0700);
    g_key_file_save_to_file(kf, p, NULL);
    g_free(dir); g_free(p); g_key_file_unref(kf);
}

static gboolean load_tempo_giver(const char *path, double bpm, int beats, double onset, gboolean quiet);

static void load_settings(void) {
    GKeyFile *kf = g_key_file_new();
    char *p = cfg_path();
    int out = DEF_OUT, in = DEF_IN, prime = DEF_PRIME, sens = 12, silence = 4, tracks = DEF_TRACKS;
    saved_in[0] = saved_out[0] = 0;
    if (g_key_file_load_from_file(kf, p, G_KEY_FILE_NONE, NULL)) {
        char *s;
        GError *e = NULL;
        if ((s = g_key_file_get_string(kf, "audio", "input", NULL)))  { g_strlcpy(saved_in, s, sizeof saved_in); g_free(s); }
        if ((s = g_key_file_get_string(kf, "audio", "output", NULL))) { g_strlcpy(saved_out, s, sizeof saved_out); g_free(s); }
        saved_monitor = want_monitor = g_key_file_get_boolean(kf, "audio", "monitor", NULL);
        saved_cr = want_cr = g_key_file_get_boolean(kf, "recording", "continuous", &e);
        if (e) { saved_cr = want_cr = TRUE; g_clear_error(&e); }
        out     = g_key_file_get_integer(kf, "latency", "output_buffer_ms", NULL) ?: DEF_OUT;
        in      = g_key_file_get_integer(kf, "latency", "input_chunk_ms", NULL) ?: DEF_IN;
        sens    = g_key_file_get_integer(kf, "recording", "gate_sensitivity_db", NULL) ?: 12;
        silence = g_key_file_get_integer(kf, "recording", "silence_seconds", NULL) ?: 4;
        tracks  = g_key_file_get_integer(kf, "tracks", "count", NULL) ?: DEF_TRACKS;
        int v = g_key_file_get_integer(kf, "latency", "startup_buffer_ms", &e);
        if (!e) prime = v;
        g_clear_error(&e);
        if ((s = g_key_file_get_string(kf, "tempo_giver", "path", NULL))) {
            g_strlcpy(trk[0].path, s, sizeof trk[0].path); g_free(s);
            trk[0].bpm = g_key_file_get_double(kf, "tempo_giver", "bpm", NULL);
            trk[0].beats = g_key_file_get_integer(kf, "tempo_giver", "beats", NULL);
            trk[0].onset = g_key_file_get_double(kf, "tempo_giver", "onset", NULL);
        }
    }
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(sp_out), out);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(sp_in), in);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(sp_prime), prime);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(sp_sens), sens);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(sp_silence), silence);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(sp_tracks), tracks);
    g_free(p); g_key_file_unref(kf);
}

static void fill(GtkWidget *combo, DevInfo *d, int n, const char *saved) {
    gtk_combo_box_text_remove_all(GTK_COMBO_BOX_TEXT(combo));
    int sel = -1, usb = 0;
    for (int i = 0; i < n; i++) {
        gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(combo), d[i].desc);
        if (saved[0] && !strcmp(d[i].name, saved)) sel = i;
        if (strstr(d[i].name, "usb")) usb = i;
    }
    gtk_combo_box_set_active(GTK_COMBO_BOX(combo), sel >= 0 ? sel : usb);
}

static void refresh(void) {
    nsrc = engine_list_sources(srcs, MAXDEV);
    nsnk = engine_list_sinks(snks, MAXDEV);
    fill(cin, srcs, nsrc, saved_in);
    fill(cout, snks, nsnk, saved_out);
}

/* ================= audio: input, monitor, transport, recorder ================= */

static int spin_i(GtkWidget *s) { return gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(s)); }
static gboolean is_on(GtkWidget *b) { return gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(b)); }
static void set_toggle_quiet(GtkWidget *b, gboolean on) {      /* change a toggle without saving or acting */
    gboolean was = loading; loading = TRUE;
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(b), on);
    loading = was;
}

/* Continuous recording follows its own toggle. start/stop are idempotent, so a
 * restart of the audio streams does not split a clip. */
static void sync_recorder(void) {
    if (is_on(cr_btn)) recorder_start(clips_dir);
    else recorder_stop();
}

static gboolean start_output_users(char *err, int errlen) {
    int o = gtk_combo_box_get_active(GTK_COMBO_BOX(cout));
    if (is_on(mon_btn)) {
        if (o < 0 || !engine_monitor_start(snks[o].name, spin_i(sp_out), spin_i(sp_prime), err, errlen)) {
            if (o < 0) g_strlcpy(err, "No output device selected", errlen);
            set_toggle_quiet(mon_btn, FALSE);
            gtk_button_set_label(GTK_BUTTON(mon_btn), "Monitor: off");
            return FALSE;
        }
    }
    if (is_on(play_btn)) {
        if (o < 0 || !engine_transport_start(snks[o].name, spin_i(sp_out), spin_i(sp_prime), err, errlen)) {
            if (o < 0) g_strlcpy(err, "No output device selected", errlen);
            set_toggle_quiet(play_btn, FALSE);
            gtk_button_set_label(GTK_BUTTON(play_btn), "Play");
            return FALSE;
        }
    }
    return TRUE;
}

/* (Re)starts the always-on input and whatever needs the output. */
static gboolean apply_audio(void) {
    char err[256] = "";
    int i = gtk_combo_box_get_active(GTK_COMBO_BOX(cin));
    engine_monitor_stop();
    engine_transport_stop();
    engine_input_stop();
    last_err[0] = 0;
    gboolean ok = TRUE;
    if (i < 0) { g_strlcpy(last_err, "No input device selected", sizeof last_err); ok = FALSE; }
    else if (!engine_input_start(srcs[i].name, spin_i(sp_in), err, sizeof err)) { g_strlcpy(last_err, err, sizeof last_err); ok = FALSE; }
    else if (!start_output_users(err, sizeof err)) { g_strlcpy(last_err, err, sizeof last_err); ok = FALSE; }
    sync_recorder();
    return ok;
}

static guint restart_timer;
static gboolean do_restart(gpointer u) { (void)u; restart_timer = 0; apply_audio(); return G_SOURCE_REMOVE; }

static void on_monitor_toggle(GtkToggleButton *b, gpointer u) {
    (void)u;
    gboolean on = gtk_toggle_button_get_active(b);
    gtk_button_set_label(GTK_BUTTON(mon_btn), on ? "Monitor: on" : "Monitor: off");
    if (loading) return;
    want_monitor = on;
    if (!on) engine_monitor_stop();
    else if (!engine_input_running()) apply_audio();
    else {
        char err[256] = "";
        int o = gtk_combo_box_get_active(GTK_COMBO_BOX(cout));
        if (o < 0 || !engine_monitor_start(snks[o].name, spin_i(sp_out), spin_i(sp_prime), err, sizeof err)) {
            g_strlcpy(last_err, o < 0 ? "No output device selected" : err, sizeof last_err);
            gtk_toggle_button_set_active(b, FALSE);
        } else last_err[0] = 0;
    }
    save_settings();
}

static void on_play_toggle(GtkToggleButton *b, gpointer u) {
    (void)u;
    gboolean on = gtk_toggle_button_get_active(b);
    gtk_button_set_label(GTK_BUTTON(play_btn), on ? "Stop" : "Play");
    if (loading) return;
    if (!on) engine_transport_stop();
    else {
        char err[256] = "";
        int o = gtk_combo_box_get_active(GTK_COMBO_BOX(cout));
        if (o < 0 || !engine_transport_start(snks[o].name, spin_i(sp_out), spin_i(sp_prime), err, sizeof err)) {
            g_strlcpy(last_err, o < 0 ? "No output device selected" : err, sizeof last_err);
            gtk_toggle_button_set_active(b, FALSE);
        } else last_err[0] = 0;
    }
}

static void on_cr_toggle(GtkToggleButton *b, gpointer u) {
    (void)u;
    gboolean on = gtk_toggle_button_get_active(b);
    gtk_button_set_label(GTK_BUTTON(cr_btn), on ? "On" : "Off");
    if (loading) return;
    want_cr = on;
    sync_recorder();
    save_settings();
}

/* ================= tracks ================= */

static void track_set_label(int i) {
    char t[300];
    if (!trk[i].path[0]) snprintf(t, sizeof t, "(empty)");
    else {
        char *base = g_path_get_basename(trk[i].path);
        ClipMeta m = clipmeta_read(trk[i].path);
        if (i == 0) snprintf(t, sizeof t, "%s — %.0f BPM, %d beats, loops the first bar",
                             m.name[0] ? m.name : base, trk[i].bpm, trk[i].beats);
        else snprintf(t, sizeof t, "%s", m.name[0] ? m.name : base);
        g_free(base);
    }
    gtk_label_set_text(GTK_LABEL(trk[i].label), t);
}

/* Track 1 is the tempo giver: its first bar loops. The bar starts where the music starts. */
static gboolean load_tempo_giver(const char *path, double bpm, int beats, double onset, gboolean quiet) {
    if (bpm < 30) bpm = 30;
    if (beats < 1) beats = 4;
    size_t frames = 0;
    float *pcm = clip_load_region(path, onset, beats * 60.0 / bpm, &frames);
    if (!pcm) {
        if (!quiet) g_strlcpy(last_err, "Could not read the clip for the tempo giver", sizeof last_err);
        return FALSE;
    }
    engine_track_set(0, pcm, frames);
    free(pcm);
    g_strlcpy(trk[0].path, path, sizeof trk[0].path);
    trk[0].bpm = bpm; trk[0].beats = beats; trk[0].onset = onset;
    if (trk[0].label) track_set_label(0);
    save_settings();
    return TRUE;
}

/* "Use as tempo giver" in the table's detail pane */
static void giver_cb(const char *path, double bpm, int beats, double onset, gpointer u) {
    (void)u;
    load_tempo_giver(path, bpm, beats, onset, FALSE);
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
    g_strlcpy(trk[i].path, clip, sizeof trk[i].path);         /* playback of tracks 2.. comes later */
    track_set_label(i);
}

static void on_track_mute(GtkToggleButton *b, gpointer u) { engine_track_set_mute(GPOINTER_TO_INT(u), gtk_toggle_button_get_active(b)); }
static void on_track_vol(GtkRange *r, gpointer u) { engine_track_set_volume(GPOINTER_TO_INT(u), (float)(gtk_range_get_value(r) / 100.0)); }
static gchar *fmt_pct(GtkScale *sc, gdouble v, gpointer u) { (void)sc; (void)u; return g_strdup_printf("%d%%", (int)v); }

static void rebuild_tracks(void) {
    GList *kids = gtk_container_get_children(GTK_CONTAINER(tracks_rows));
    for (GList *k = kids; k; k = k->next) gtk_widget_destroy(GTK_WIDGET(k->data));
    g_list_free(kids);
    ntracks = spin_i(sp_tracks);
    if (ntracks < 1) ntracks = 1;
    if (ntracks > ENGINE_MAX_TRACKS) ntracks = ENGINE_MAX_TRACKS;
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
        gtk_widget_set_tooltip_text(trk[i].mute, "Mute");
        g_signal_connect(trk[i].mute, "toggled", G_CALLBACK(on_track_mute), GINT_TO_POINTER(i));
        trk[i].vol = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 0, 100, 1);
        gtk_range_set_value(GTK_RANGE(trk[i].vol), 100);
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
        track_set_label(i);
    }
    gtk_widget_show_all(tracks_rows);
}

/* ================= status, waveform ================= */

static gboolean tick(gpointer u) {
    (void)u;
    if (play_table) cliptable_tick(play_table);
    if (clips_table) cliptable_tick(clips_table);
    gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(bar), engine_peak());
    char t[400];
    if (!engine_input_running()) snprintf(t, sizeof t, "%s", last_err[0] ? last_err : "No input");
    else if (engine_monitor_running())
        snprintf(t, sizeof t, "Listening, monitoring: estimated latency %.0f ms, dropouts %d", engine_latency_ms(), engine_underruns());
    else snprintf(t, sizeof t, "Listening%s%s", last_err[0] ? ". " : "", last_err);
    gtk_label_set_text(GTK_LABEL(status), t);
    if (wave_area && gtk_widget_get_mapped(wave_area)) gtk_widget_queue_draw(wave_area);
    return G_SOURCE_CONTINUE;
}

static gboolean draw_wave(GtkWidget *w, cairo_t *cr, gpointer u) {
    (void)u;
    int W = gtk_widget_get_allocated_width(w), H = gtk_widget_get_allocated_height(w);
    GtkStyleContext *sc = gtk_widget_get_style_context(w);
    GdkRGBA fg; gtk_style_context_get_color(sc, gtk_style_context_get_state(sc), &fg);
    int iw = W - 2;                               /* inside the border */
    int nowx = iw * 3 / 4;                        /* "now" sits 25% from the right; the rest is the future */
    double mid = H / 2.0, half = (H - 2) / 2.0;   /* top and bottom border = full scale */
    cairo_set_line_width(cr, 1);
    cairo_set_source_rgba(cr, fg.red, fg.green, fg.blue, 0.05);
    cairo_rectangle(cr, 1 + nowx, 1, iw - nowx, H - 2); cairo_fill(cr);
    cairo_set_source_rgba(cr, fg.red, fg.green, fg.blue, 0.25);
    cairo_move_to(cr, 1, mid); cairo_line_to(cr, W - 1, mid); cairo_stroke(cr);
    static const struct { double lin; const char *label; } th[] = { { 0.7079, "-3 dB" }, { 0.5012, "-6 dB" } };
    double dash[] = { 4, 4 };
    cairo_set_dash(cr, dash, 2, 0);
    cairo_set_source_rgba(cr, fg.red, fg.green, fg.blue, 0.2);
    cairo_select_font_face(cr, "sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
    cairo_set_font_size(cr, 10);
    for (int k = 0; k < 2; k++)
        for (int sgn = -1; sgn <= 1; sgn += 2) {
            double y = mid + sgn * th[k].lin * half + 0.5;
            cairo_move_to(cr, 1, y); cairo_line_to(cr, W - 1, y); cairo_stroke(cr);
        }
    cairo_set_dash(cr, NULL, 0, 0);
    cairo_set_source_rgba(cr, fg.red, fg.green, fg.blue, 0.45);
    for (int k = 0; k < 2; k++) {
        cairo_move_to(cr, 4, mid - th[k].lin * half - 2); cairo_show_text(cr, th[k].label);
        cairo_move_to(cr, 4, mid + th[k].lin * half + 11); cairo_show_text(cr, th[k].label);
    }
    /* gate: the level a clip starts at (RMS, shown as the equivalent sine peak) */
    if (is_on(cr_btn)) {
        double lin = pow(10.0, recorder_open_db() / 20.0) * 1.414;
        if (lin < 1) {
            cairo_set_source_rgba(cr, fg.red, fg.green, fg.blue, 0.35);
            for (int sgn = -1; sgn <= 1; sgn += 2) {
                double y = mid + sgn * lin * half + 0.5;
                cairo_move_to(cr, 1, y); cairo_line_to(cr, W - 1, y); cairo_stroke(cr);
            }
            cairo_move_to(cr, 4, mid - lin * half - 2); cairo_show_text(cr, "gate");
        }
    }
    gdk_cairo_set_source_rgba(cr, &fg);
    int64_t head = (int64_t)engine_wave_head();
    for (int x = 0; x < nowx; x++) {
        int64_t idx = head - nowx + x;
        if (idx < 0) continue;
        float mn, mx; engine_wave_get((uint64_t)idx, &mn, &mx);
        double y1 = mid - mx * half, y2 = mid - mn * half;
        if (y2 - y1 < 1) { y1 -= 0.5; y2 += 0.5; }
        cairo_move_to(cr, 1 + x + 0.5, y1); cairo_line_to(cr, 1 + x + 0.5, y2);
    }
    cairo_stroke(cr);
    cairo_set_source_rgba(cr, fg.red, fg.green, fg.blue, 0.6);
    cairo_rectangle(cr, 0.5, 0.5, W - 1, H - 1); cairo_stroke(cr);
    cairo_set_source_rgba(cr, fg.red, fg.green, fg.blue, 0.9);
    cairo_set_line_width(cr, 2);
    cairo_move_to(cr, 1 + nowx, 1); cairo_line_to(cr, 1 + nowx, H - 1); cairo_stroke(cr);
    if (recorder_recording()) {
        cairo_set_source_rgb(cr, 0.85, 0.12, 0.12);
        cairo_arc(cr, W - 44, 14, 5, 0, 6.2832); cairo_fill(cr);
        cairo_move_to(cr, W - 34, 18); cairo_show_text(cr, "REC");
    }
    return FALSE;
}

/* ================= mixer mirrors ================= */

/* The two sliders mirror the system mixer: the capture volume of the sound card's
 * active input (ALSA) and the volume of the selected output (PulseAudio). */
static gboolean mirroring;
static gint64 last_touch;

static int selected_in_card(void) {
    int i = gtk_combo_box_get_active(GTK_COMBO_BOX(cin));
    return i < 0 ? -1 : engine_source_alsa_card(srcs[i].name);
}
static const char *selected_sink(void) {
    int o = gtk_combo_box_get_active(GTK_COMBO_BOX(cout));
    return o < 0 ? NULL : snks[o].name;
}

static void on_gain(GtkRange *r, gpointer u) {
    (void)u;
    if (mirroring) return;
    last_touch = g_get_monotonic_time();
    int card = selected_in_card();
    if (card >= 0) mixer_input_set_pct(card, (int)gtk_range_get_value(r));
}
static void on_volume(GtkRange *r, gpointer u) {
    (void)u;
    if (mirroring) return;
    last_touch = g_get_monotonic_time();
    const char *sink = selected_sink();
    if (sink) engine_set_sink_volume_pct(sink, (int)gtk_range_get_value(r));
}

/* Follow changes made elsewhere (pavucontrol, alsamixer, keyboard volume keys). */
static gboolean mirror_tick(gpointer u) {
    (void)u;
    if (g_get_monotonic_time() - last_touch < 1500000) return G_SOURCE_CONTINUE;
    mirroring = TRUE;
    int card = selected_in_card();
    int v = card >= 0 ? mixer_input_get_pct(card) : -1;
    gtk_widget_set_sensitive(gain_scale, v >= 0);
    if (v >= 0 && v != (int)gtk_range_get_value(GTK_RANGE(gain_scale))) gtk_range_set_value(GTK_RANGE(gain_scale), v);
    const char *sink = selected_sink();
    v = sink ? engine_get_sink_volume_pct(sink) : -1;
    gtk_widget_set_sensitive(vol_scale, v >= 0);
    if (v >= 0 && v != (int)gtk_range_get_value(GTK_RANGE(vol_scale))) gtk_range_set_value(GTK_RANGE(vol_scale), v);
    mirroring = FALSE;
    return G_SOURCE_CONTINUE;
}

/* ================= settings callbacks and widget helpers ================= */

/* Any setting change is saved; the audio restarts (debounced). */
static void on_changed(GtkWidget *w, gpointer u) {
    (void)w; (void)u;
    save_settings();
    if (loading) return;
    if (restart_timer) g_source_remove(restart_timer);
    restart_timer = g_timeout_add(150, do_restart, NULL);
}

static void on_gate_changed(GtkWidget *w, gpointer u) {
    (void)w; (void)u;
    recorder_set_params((float)spin_i(sp_sens), (float)spin_i(sp_silence));
    save_settings();
}

static void on_tracks_changed(GtkWidget *w, gpointer u) {
    (void)w; (void)u;
    if (loading) return;
    rebuild_tracks();
    save_settings();
}

static GtkWidget *spin(int min, int max, int step, const char *tip, GCallback cb) {
    GtkWidget *s = gtk_spin_button_new_with_range(min, max, step);
    gtk_widget_set_tooltip_text(s, tip);
    g_signal_connect(s, "value-changed", cb, NULL);
    return s;
}

static void row(GtkWidget *g, int r, const char *label, GtkWidget *w, const char *unit) {
    GtkWidget *l = gtk_label_new(label);
    gtk_widget_set_halign(l, GTK_ALIGN_END);
    gtk_grid_attach(GTK_GRID(g), l, 0, r, 1, 1);
    gtk_grid_attach(GTK_GRID(g), w, 1, r, 1, 1);
    if (unit) { GtkWidget *u = gtk_label_new(unit); gtk_widget_set_halign(u, GTK_ALIGN_START); gtk_grid_attach(GTK_GRID(g), u, 2, r, 1, 1); }
}

static GtkWidget *scrolled(GtkWidget *child, int min_h) {
    GtkWidget *sw = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(sw), GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_min_content_height(GTK_SCROLLED_WINDOW(sw), min_h);
    gtk_scrolled_window_set_min_content_width(GTK_SCROLLED_WINDOW(sw), 300);
    gtk_container_add(GTK_CONTAINER(sw), child);
    return sw;
}

/* ================= window ================= */

/* preview of a clip from the tables (hold the play cell) */
static gboolean preview_start_cb(const char *path) {
    char err[256] = "";
    int o = gtk_combo_box_get_active(GTK_COMBO_BOX(cout));
    if (o < 0 || !engine_preview_start(path, snks[o].name, spin_i(sp_out), spin_i(sp_prime), err, sizeof err)) {
        g_strlcpy(last_err, o < 0 ? "No output device selected" : err, sizeof last_err);
        return FALSE;
    }
    return TRUE;
}
static void preview_stop_cb(void) { engine_preview_stop(); }

static GtkWidget *build_sidebar(void) {
    GtkWidget *side = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
    GtkWidget *head = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    GtkWidget *title = gtk_label_new(NULL);
    gtk_label_set_markup(GTK_LABEL(title), "<b>Continuous Recording</b>");
    gtk_widget_set_halign(title, GTK_ALIGN_START);
    gtk_widget_set_hexpand(title, TRUE);
    gtk_widget_set_tooltip_text(title, "Everything you play is cut into clips by a noise gate");
    cr_btn = gtk_toggle_button_new_with_label("Off");
    gtk_widget_set_tooltip_text(cr_btn, "Turn continuous recording on or off");
    gtk_box_pack_start(GTK_BOX(head), title, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(head), cr_btn, FALSE, FALSE, 0);
    ClipTableConfig cfg = { .compact = TRUE, .max_rows = CR_ROWS, .refresh_ticks = 30, .use_as_giver = giver_cb };
    play_table = cliptable_new(&cfg);
    gtk_box_pack_start(GTK_BOX(side), head, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(side), cliptable_widget(play_table), TRUE, TRUE, 0);
    gtk_widget_set_size_request(side, 290, -1);
    return side;
}

static GtkWidget *build_tracks(void) {
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
    GtkWidget *bar_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    play_btn = gtk_toggle_button_new_with_label("Play");
    gtk_widget_set_tooltip_text(play_btn, "Start and stop all tracks together");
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

static void activate(GtkApplication *app, gpointer u) {
    (void)u;
    {
        const char *music = g_get_user_special_dir(G_USER_DIRECTORY_MUSIC);
        char *base = music ? g_strdup(music) : g_build_filename(g_get_home_dir(), "Music", NULL);
        char *d = g_build_filename(base, "Loopah", NULL);
        g_strlcpy(clips_dir, d, sizeof clips_dir);
        g_free(d); g_free(base);
    }
    cliptable_set_dir(clips_dir);
    cliptable_set_preview(preview_start_cb, preview_stop_cb);
    GtkWidget *w = gtk_application_window_new(app);
    gtk_window_set_title(GTK_WINDOW(w), "Loopah");
    gtk_window_set_default_size(GTK_WINDOW(w), 960, 520);

    /* settings page */
    GtkWidget *g = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(g), 8); gtk_grid_set_column_spacing(GTK_GRID(g), 8);
    gtk_container_set_border_width(GTK_CONTAINER(g), 14);
    cin = gtk_combo_box_text_new(); cout = gtk_combo_box_text_new();
    gtk_widget_set_hexpand(cin, TRUE); gtk_widget_set_hexpand(cout, TRUE);
    g_signal_connect(cin, "changed", G_CALLBACK(on_changed), NULL);
    g_signal_connect(cout, "changed", G_CALLBACK(on_changed), NULL);
    sp_out = spin(5, 200, 5, "Length of the playback buffer. Smaller is faster but can crackle.", G_CALLBACK(on_changed));
    sp_in = spin(2, 100, 5, "Size of the chunks the input is captured in. Smaller is faster but uses more CPU.", G_CALLBACK(on_changed));
    sp_prime = spin(0, 80, 5, "Audio collected before the output starts. This is the main guard against crackling; 0 is the lowest latency.", G_CALLBACK(on_changed));
    sp_sens = spin(3, 30, 1, "How far above the room's noise level the signal must rise before a clip starts. Raise it if hiss starts clips, lower it for very soft playing.", G_CALLBACK(on_gate_changed));
    sp_silence = spin(2, 10, 1, "How long it must be quiet before a clip ends.", G_CALLBACK(on_gate_changed));
    sp_tracks = spin(1, ENGINE_MAX_TRACKS, 1, "How many tracks the Play tab shows.", G_CALLBACK(on_tracks_changed));
    bar = gtk_progress_bar_new();
    status = gtk_label_new("Stopped"); gtk_widget_set_halign(status, GTK_ALIGN_START);
    row(g, 0, "Input", cin, NULL);
    row(g, 1, "Output", cout, NULL);
    row(g, 2, "Output buffer", sp_out, "ms");
    row(g, 3, "Input chunk", sp_in, "ms");
    row(g, 4, "Startup buffer", sp_prime, "ms");
    row(g, 5, "Gate sensitivity", sp_sens, "dB above noise");
    row(g, 6, "Stop after silence", sp_silence, "s");
    row(g, 7, "Tracks", sp_tracks, NULL);
    gtk_grid_attach(GTK_GRID(g), bar, 0, 8, 3, 1);
    gtk_grid_attach(GTK_GRID(g), status, 0, 9, 3, 1);

    /* mixer mirrors and the monitor toggle sit in the tab row */
    gain_scale = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 0, 100, 1);
    vol_scale = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 0, 100, 1);
    GtkWidget *sc2[] = { gain_scale, vol_scale };
    for (int k = 0; k < 2; k++) {
        gtk_widget_set_size_request(sc2[k], 130, -1);
        gtk_scale_set_draw_value(GTK_SCALE(sc2[k]), TRUE);
        gtk_scale_set_value_pos(GTK_SCALE(sc2[k]), GTK_POS_RIGHT);
        g_signal_connect(sc2[k], "format-value", G_CALLBACK(fmt_pct), NULL);
    }
    gtk_widget_set_tooltip_text(gain_scale, "Input gain: the sound card's capture volume for the input it records from (same as the system mixer)");
    gtk_widget_set_tooltip_text(vol_scale, "Output volume of the selected output device (same as the system mixer)");
    g_signal_connect(gain_scale, "value-changed", G_CALLBACK(on_gain), NULL);
    g_signal_connect(vol_scale, "value-changed", G_CALLBACK(on_volume), NULL);
    mon_btn = gtk_toggle_button_new_with_label("Monitor: off");
    gtk_widget_set_tooltip_text(mon_btn, "Hear the input through the output");

    /* play page: waveform and continuous recording on top, tracks below */
    GtkWidget *play = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_container_set_border_width(GTK_CONTAINER(play), 6);
    GtkWidget *top = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    wave_area = gtk_drawing_area_new();
    gtk_widget_set_size_request(wave_area, 260, 120);
    gtk_widget_set_vexpand(wave_area, TRUE);
    g_signal_connect(wave_area, "draw", G_CALLBACK(draw_wave), NULL);
    gtk_box_pack_start(GTK_BOX(top), wave_area, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(top), build_sidebar(), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(play), top, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(play), build_tracks(), FALSE, FALSE, 0);

    /* clips page: the same table as the sidebar, without the tempo giver */
    ClipTableConfig ccfg = { .compact = FALSE, .max_rows = 0, .refresh_ticks = 90 };
    clips_table = cliptable_new(&ccfg);

    GtkWidget *nb = gtk_notebook_new();
    gtk_notebook_append_page(GTK_NOTEBOOK(nb), scrolled(g, 40), gtk_label_new("Settings"));
    gtk_notebook_append_page(GTK_NOTEBOOK(nb), scrolled(play, 40), gtk_label_new("Play"));
    gtk_notebook_append_page(GTK_NOTEBOOK(nb), scrolled(cliptable_widget(clips_table), 40), gtk_label_new("Clips"));
    GtkWidget *bx = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_box_pack_start(GTK_BOX(bx), gtk_label_new("In"), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(bx), gain_scale, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(bx), gtk_label_new("Out"), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(bx), vol_scale, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(bx), mon_btn, FALSE, FALSE, 0);
    gtk_widget_show_all(bx);
    gtk_notebook_set_action_widget(GTK_NOTEBOOK(nb), bx, GTK_PACK_END);
    gtk_container_add(GTK_CONTAINER(w), nb);

    g_signal_connect(mon_btn, "toggled", G_CALLBACK(on_monitor_toggle), NULL);
    g_signal_connect(cr_btn, "toggled", G_CALLBACK(on_cr_toggle), NULL);
    g_signal_connect(play_btn, "toggled", G_CALLBACK(on_play_toggle), NULL);

    loading = TRUE;
    load_settings();
    refresh();
    rebuild_tracks();
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(mon_btn), saved_monitor);
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(cr_btn), saved_cr);
    gtk_button_set_label(GTK_BUTTON(mon_btn), saved_monitor ? "Monitor: on" : "Monitor: off");
    gtk_button_set_label(GTK_BUTTON(cr_btn), saved_cr ? "On" : "Off");
    loading = FALSE;
    gtk_widget_show_all(w);
    on_gate_changed(NULL, NULL);
    save_settings();
    apply_audio();
    if (trk[0].path[0]) {
        gboolean was = loading; loading = TRUE;
        if (!load_tempo_giver(trk[0].path, trk[0].bpm, trk[0].beats, trk[0].onset, TRUE)) trk[0].path[0] = 0;
        loading = was;
        track_set_label(0);
    }
    cliptable_refresh(play_table);
    cliptable_refresh(clips_table);
    mirror_tick(NULL);
    g_timeout_add(500, mirror_tick, NULL);
    g_timeout_add(33, tick, NULL);
    gtk_notebook_set_current_page(GTK_NOTEBOOK(nb), 1);   /* open on Play */
}

int main(int argc, char **argv) {
    /* LOOPAH_TEST lets a test copy run beside the real one (normally a second launch just raises the first) */
    GtkApplication *app = gtk_application_new("local.loopah", getenv("LOOPAH_TEST") ? G_APPLICATION_NON_UNIQUE : 0);
    g_signal_connect(app, "activate", G_CALLBACK(activate), NULL);
    int r = g_application_run(G_APPLICATION(app), argc, argv);
    recorder_stop();
    engine_preview_stop();
    engine_transport_stop();
    engine_monitor_stop();
    engine_input_stop();
    return r;
}
