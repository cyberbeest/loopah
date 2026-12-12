#include <gtk/gtk.h>
#include <glib/gstdio.h>
#include <string.h>
#include <time.h>
#include <math.h>
#include <stdio.h>
#include "engine.h"
#include "mixer.h"
#include "recorder.h"

#define MAXDEV 32
#define DEF_OUT 30
#define DEF_IN 15
#define DEF_PRIME 30

static DevInfo srcs[MAXDEV], snks[MAXDEV];
static int nsrc, nsnk;
static GtkWidget *cin, *cout, *btn, *bar, *status, *sp_out, *sp_in, *sp_prime, *wave_area, *gain_scale, *vol_scale, *sp_sens, *sp_silence;
static GtkListStore *clips_store, *cr_store;
static GtkWidget *cr_view;
static int cr_ticks;
static GtkWidget *clips_view;
static char clips_dir[512];
static int clips_ticks;
static char last_err[256];
static char saved_in[256], saved_out[256];
static gboolean loading, saved_monitor, want_monitor; /* want_monitor: what the user last chose */

static char *cfg_path(void) {
    return g_build_filename(g_get_user_config_dir(), "loopah", "settings.ini", NULL);
}

static void save_settings(void) {
    if (loading || !btn) return;
    GKeyFile *kf = g_key_file_new();
    g_key_file_set_boolean(kf, "audio", "monitor", want_monitor);
    int i = gtk_combo_box_get_active(GTK_COMBO_BOX(cin));
    int o = gtk_combo_box_get_active(GTK_COMBO_BOX(cout));
    if (i >= 0 && i < nsrc) g_key_file_set_string(kf, "audio", "input", srcs[i].name);
    if (o >= 0 && o < nsnk) g_key_file_set_string(kf, "audio", "output", snks[o].name);
    g_key_file_set_integer(kf, "latency", "output_buffer_ms", gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(sp_out)));
    g_key_file_set_integer(kf, "latency", "input_chunk_ms", gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(sp_in)));
    g_key_file_set_integer(kf, "latency", "startup_buffer_ms", gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(sp_prime)));
    g_key_file_set_integer(kf, "recording", "gate_sensitivity_db", gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(sp_sens)));
    g_key_file_set_integer(kf, "recording", "silence_seconds", gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(sp_silence)));
    char *p = cfg_path(), *dir = g_path_get_dirname(p);
    g_mkdir_with_parents(dir, 0700);
    g_key_file_save_to_file(kf, p, NULL);
    g_free(dir); g_free(p); g_key_file_unref(kf);
}

static void load_settings(void) {
    GKeyFile *kf = g_key_file_new();
    char *p = cfg_path();
    int out = DEF_OUT, in = DEF_IN, prime = DEF_PRIME, sens = 12, silence = 4;
    saved_in[0] = saved_out[0] = 0;
    if (g_key_file_load_from_file(kf, p, G_KEY_FILE_NONE, NULL)) {
        char *s;
        if ((s = g_key_file_get_string(kf, "audio", "input", NULL)))  { g_strlcpy(saved_in, s, sizeof saved_in); g_free(s); }
        if ((s = g_key_file_get_string(kf, "audio", "output", NULL))) { g_strlcpy(saved_out, s, sizeof saved_out); g_free(s); }
        saved_monitor = want_monitor = g_key_file_get_boolean(kf, "audio", "monitor", NULL);
        out   = g_key_file_get_integer(kf, "latency", "output_buffer_ms", NULL) ?: DEF_OUT;
        in    = g_key_file_get_integer(kf, "latency", "input_chunk_ms", NULL) ?: DEF_IN;
        sens    = g_key_file_get_integer(kf, "recording", "gate_sensitivity_db", NULL) ?: 12;
        silence = g_key_file_get_integer(kf, "recording", "silence_seconds", NULL) ?: 4;
        GError *e = NULL; int v = g_key_file_get_integer(kf, "latency", "startup_buffer_ms", &e);
        if (!e) prime = v;
        g_clear_error(&e);
    }
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(sp_out), out);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(sp_in), in);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(sp_prime), prime);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(sp_sens), sens);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(sp_silence), silence);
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

/* (Re)starts the always-on input and, if wanted, the monitor. */
static gboolean apply_audio_inner(void) {
    char err[256] = "";
    int i = gtk_combo_box_get_active(GTK_COMBO_BOX(cin));
    int o = gtk_combo_box_get_active(GTK_COMBO_BOX(cout));
    gboolean mon = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(btn));
    engine_monitor_stop();
    engine_input_stop();
    last_err[0] = 0;
    if (i < 0) { g_strlcpy(last_err, "No input device selected", sizeof last_err); return FALSE; }
    if (!engine_input_start(srcs[i].name, gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(sp_in)), err, sizeof err)) {
        g_strlcpy(last_err, err, sizeof last_err); return FALSE;
    }
    if (mon) {
        if (o < 0 || !engine_monitor_start(snks[o].name,
                gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(sp_out)),
                gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(sp_prime)), err, sizeof err)) {
            g_strlcpy(last_err, o < 0 ? "No output device selected" : err, sizeof last_err);
            gboolean was = loading; loading = TRUE; /* a failed start must not overwrite the saved choice */
            gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(btn), FALSE);
            loading = was;
            return FALSE;
        }
    }
    return TRUE;
}

/* Recording runs whenever the monitor does. start/stop are idempotent, so a
 * restart of the audio streams does not split a clip. */
static void sync_recorder(void) {
    if (engine_monitor_running()) recorder_start(clips_dir);
    else recorder_stop();
}

static gboolean apply_audio(void) {
    gboolean ok = apply_audio_inner();
    sync_recorder();
    return ok;
}

static guint restart_timer;
static gboolean do_restart(gpointer u) {
    (void)u; restart_timer = 0;
    apply_audio();
    return G_SOURCE_REMOVE;
}

static void on_toggle(GtkToggleButton *b, gpointer u) {
    (void)u;
    gboolean on = gtk_toggle_button_get_active(b);
    gtk_button_set_label(GTK_BUTTON(btn), on ? "Monitor: on" : "Monitor: off");
    if (loading) return;
    want_monitor = on;
    if (!on) engine_monitor_stop();
    else if (!engine_monitor_running()) {
        if (!engine_input_running()) apply_audio();
        else {
            char err[256] = "";
            int o = gtk_combo_box_get_active(GTK_COMBO_BOX(cout));
            if (o < 0 || !engine_monitor_start(snks[o].name,
                    gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(sp_out)),
                    gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(sp_prime)), err, sizeof err)) {
                g_strlcpy(last_err, o < 0 ? "No output device selected" : err, sizeof last_err);
                gtk_toggle_button_set_active(b, FALSE);
            } else last_err[0] = 0;
        }
    }
    sync_recorder();
    save_settings();
}

/* ---- clip list ---- */
static double ogg_opus_seconds(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    unsigned char head[64];
    if (fread(head, 1, 64, f) < 48 || memcmp(head, "OggS", 4) || memcmp(head + 28, "OpusHead", 8)) { fclose(f); return -1; }
    int preskip = head[38] | (head[39] << 8);
    fseek(f, 0, SEEK_END);
    long sz = ftell(f), from = sz > 65536 ? sz - 65536 : 0;
    fseek(f, from, SEEK_SET);
    unsigned char *buf = g_malloc(sz - from);
    size_t n = fread(buf, 1, sz - from, f);
    fclose(f);
    guint64 gp = 0;
    for (long i = (long)n - 27; i >= 0; i--)
        if (!memcmp(buf + i, "OggS", 4)) { for (int k = 7; k >= 0; k--) gp = (gp << 8) | buf[i + 6 + k]; break; }
    g_free(buf);
    if (gp == 0 || gp == (guint64)-1 || (long long)gp <= preskip) return -1;
    return (double)(gp - preskip) / 48000.0;
}

static gint cmp_desc(gconstpointer a, gconstpointer b) { return strcmp(*(char *const *)b, *(char *const *)a); }

static void clips_refresh(void) {
    GDir *d = g_dir_open(clips_dir, 0, NULL);
    GPtrArray *names = g_ptr_array_new_with_free_func(g_free);
    if (d) {
        const char *n;
        while ((n = g_dir_read_name(d))) if (g_str_has_suffix(n, ".opus")) g_ptr_array_add(names, g_strdup(n));
        g_dir_close(d);
    }
    g_ptr_array_sort(names, cmp_desc);
    gtk_list_store_clear(clips_store);
    for (guint i = 0; i < names->len; i++) {
        const char *n = g_ptr_array_index(names, i);
        char *path = g_build_filename(clips_dir, n, NULL);
        char when[32] = "", len[16] = "", size[24] = "";
        if (strlen(n) >= 19) snprintf(when, sizeof when, "%.10s %c%c:%c%c:%c%c", n, n[11], n[12], n[14], n[15], n[17], n[18]);
        double sec = ogg_opus_seconds(path);
        if (sec >= 0) snprintf(len, sizeof len, "%d:%02d", (int)sec / 60, (int)sec % 60);
        GStatBuf st;
        if (g_stat(path, &st) == 0) {
            if (st.st_size >= 1048576) snprintf(size, sizeof size, "%.1f MB", st.st_size / 1048576.0);
            else snprintf(size, sizeof size, "%ld KB", (long)(st.st_size / 1024));
        }
        GtkTreeIter it;
        gtk_list_store_append(clips_store, &it);
        gtk_list_store_set(clips_store, &it, 0, when, 1, len, 2, size, 3, path, -1);
        g_free(path);
    }
    g_ptr_array_free(names, TRUE);
}

/* ---- CR sidebar: the last few clips; the one being recorded counts up ---- */
#define CR_ROWS 8
static void cr_refresh(void) {
    GDir *d = g_dir_open(clips_dir, 0, NULL);
    GPtrArray *names = g_ptr_array_new_with_free_func(g_free);
    if (d) {
        const char *n;
        while ((n = g_dir_read_name(d))) if (g_str_has_suffix(n, ".opus") && strlen(n) >= 19) g_ptr_array_add(names, g_strdup(n));
        g_dir_close(d);
    }
    g_ptr_array_sort(names, cmp_desc);
    gtk_list_store_clear(cr_store);
    char today[16];
    time_t now = time(NULL); struct tm tm; localtime_r(&now, &tm);
    strftime(today, sizeof today, "%Y-%m-%d", &tm);
    gboolean rec = recorder_recording();
    for (guint i = 0; i < names->len && i < CR_ROWS; i++) {
        const char *n = g_ptr_array_index(names, i);
        char when[48], len[16] = "";
        gboolean is_today = strncmp(n, today, 10) == 0;
        if (is_today) snprintf(when, sizeof when, "%c%c:%c%c:%c%c", n[11], n[12], n[14], n[15], n[17], n[18]);
        else snprintf(when, sizeof when, "%c%c-%c%c %c%c:%c%c", n[5], n[6], n[8], n[9], n[11], n[12], n[14], n[15]);
        double sec;
        gboolean live = rec && i == 0;                 /* the newest file is the one being written */
        if (live) sec = recorder_clip_seconds();
        else { char *path = g_build_filename(clips_dir, n, NULL); sec = ogg_opus_seconds(path); g_free(path); }
        if (sec >= 0) snprintf(len, sizeof len, "%d:%02d", (int)sec / 60, (int)sec % 60);
        char *markup = live ? g_strdup_printf("<span foreground='#d91f1f'>\u25cf</span> %s", when) : g_strdup(when);
        GtkTreeIter it;
        gtk_list_store_append(cr_store, &it);
        gtk_list_store_set(cr_store, &it, 0, markup, 1, len, -1);
        g_free(markup);
    }
    g_ptr_array_free(names, TRUE);
}

static gboolean tick(gpointer u) {
    (void)u;
    if (++cr_ticks % 30 == 0 && cr_view && gtk_widget_get_mapped(cr_view)) cr_refresh();
    if (++clips_ticks % 90 == 0 && clips_view && gtk_widget_get_mapped(clips_view)) clips_refresh();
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
    /* the future, tinted slightly */
    cairo_set_source_rgba(cr, fg.red, fg.green, fg.blue, 0.05);
    cairo_rectangle(cr, 1 + nowx, 1, iw - nowx, H - 2); cairo_fill(cr);
    /* centre line and -3 dB / -6 dB threshold lines */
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
    if (engine_monitor_running()) {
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
    /* waveform: one column per pixel, newest at the "now" marker */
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
    /* border, and the current-time marker */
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
static gchar *fmt_pct(GtkScale *sc, gdouble v, gpointer u) { (void)sc; (void)u; return g_strdup_printf("%d%%", (int)v); }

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

/* Any setting change is saved; while looping it restarts the stream (debounced). */
static void on_changed(GtkWidget *w, gpointer u) {
    (void)w; (void)u;
    save_settings();
    if (loading) return;
    if (restart_timer) g_source_remove(restart_timer);
    restart_timer = g_timeout_add(150, do_restart, NULL);
}

static void on_gate_changed(GtkWidget *w, gpointer u) {
    (void)w; (void)u;
    recorder_set_params((float)gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(sp_sens)),
                        (float)gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(sp_silence)));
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

static void activate(GtkApplication *app, gpointer u) {
    (void)u;
    GtkWidget *w = gtk_application_window_new(app);
    gtk_window_set_title(GTK_WINDOW(w), "Loopah");
    gtk_window_set_default_size(GTK_WINDOW(w), 800, 306);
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
    GtkWidget *mon = gtk_toggle_button_new_with_label("Monitor: off");
    gtk_widget_set_tooltip_text(mon, "Hear the input through the output");
    bar = gtk_progress_bar_new();
    status = gtk_label_new("Stopped"); gtk_widget_set_halign(status, GTK_ALIGN_START);
    row(g, 0, "Input", cin, NULL);
    row(g, 1, "Output", cout, NULL);
    row(g, 2, "Output buffer", sp_out, "ms");
    row(g, 3, "Input chunk", sp_in, "ms");
    row(g, 4, "Startup buffer", sp_prime, "ms");
    row(g, 5, "Gate sensitivity", sp_sens, "dB above noise");
    row(g, 6, "Stop after silence", sp_silence, "s");
    gtk_grid_attach(GTK_GRID(g), bar, 0, 7, 3, 1);
    gtk_grid_attach(GTK_GRID(g), status, 0, 8, 3, 1);
    GtkWidget *nb = gtk_notebook_new();
    GtkWidget *play = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_container_set_border_width(GTK_CONTAINER(play), 6);
    wave_area = gtk_drawing_area_new();
    gtk_widget_set_size_request(wave_area, 300, 40);
    gtk_widget_set_vexpand(wave_area, TRUE);
    g_signal_connect(wave_area, "draw", G_CALLBACK(draw_wave), NULL);
    gtk_box_pack_start(GTK_BOX(play), wave_area, TRUE, TRUE, 0);
    GtkWidget *side = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
    GtkWidget *cr_head = gtk_label_new(NULL);
    gtk_label_set_markup(GTK_LABEL(cr_head), "<b>CR</b>");
    gtk_widget_set_halign(cr_head, GTK_ALIGN_START);
    gtk_widget_set_tooltip_text(cr_head, "Continuous recording: the latest clips, newest first");
    cr_store = gtk_list_store_new(2, G_TYPE_STRING, G_TYPE_STRING);
    cr_view = gtk_tree_view_new_with_model(GTK_TREE_MODEL(cr_store));
    gtk_tree_view_set_headers_visible(GTK_TREE_VIEW(cr_view), FALSE);
    gtk_tree_view_set_hover_selection(GTK_TREE_VIEW(cr_view), FALSE);
    GtkCellRenderer *c1 = gtk_cell_renderer_text_new(), *c2 = gtk_cell_renderer_text_new();
    g_object_set(c2, "xalign", 1.0, NULL);
    GtkTreeViewColumn *col1 = gtk_tree_view_column_new_with_attributes("Recorded", c1, "markup", 0, NULL);
    gtk_tree_view_column_set_expand(col1, TRUE);
    gtk_tree_view_append_column(GTK_TREE_VIEW(cr_view), col1);
    gtk_tree_view_append_column(GTK_TREE_VIEW(cr_view), gtk_tree_view_column_new_with_attributes("Length", c2, "text", 1, NULL));
    GtkWidget *crsw = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(crsw), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_min_content_height(GTK_SCROLLED_WINDOW(crsw), 20);
    gtk_container_add(GTK_CONTAINER(crsw), cr_view);
    gtk_box_pack_start(GTK_BOX(side), cr_head, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(side), crsw, TRUE, TRUE, 0);
    gtk_widget_set_size_request(side, 190, -1);
    gtk_box_pack_start(GTK_BOX(play), side, FALSE, FALSE, 0);
    GtkWidget *sw = gtk_scrolled_window_new(NULL, NULL);   /* lets the window shrink below the settings' height */
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(sw), GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_min_content_height(GTK_SCROLLED_WINDOW(sw), 40);
    gtk_scrolled_window_set_min_content_width(GTK_SCROLLED_WINDOW(sw), 300);
    gtk_container_add(GTK_CONTAINER(sw), g);
    gtk_notebook_append_page(GTK_NOTEBOOK(nb), sw, gtk_label_new("Settings"));
    gtk_notebook_append_page(GTK_NOTEBOOK(nb), play, gtk_label_new("Play"));
    clips_store = gtk_list_store_new(4, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING);
    clips_view = gtk_tree_view_new_with_model(GTK_TREE_MODEL(clips_store));
    const char *cols[] = { "Recorded", "Length", "Size" };
    for (int k = 0; k < 3; k++)
        gtk_tree_view_append_column(GTK_TREE_VIEW(clips_view),
            gtk_tree_view_column_new_with_attributes(cols[k], gtk_cell_renderer_text_new(), "text", k, NULL));
    GtkWidget *csw = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_min_content_height(GTK_SCROLLED_WINDOW(csw), 40);
    gtk_container_add(GTK_CONTAINER(csw), clips_view);
    gtk_notebook_append_page(GTK_NOTEBOOK(nb), csw, gtk_label_new("Clips"));
    GtkWidget *bx = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_box_pack_start(GTK_BOX(bx), gtk_label_new("In"), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(bx), gain_scale, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(bx), gtk_label_new("Out"), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(bx), vol_scale, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(bx), mon, FALSE, FALSE, 0);
    gtk_widget_show_all(bx);
    gtk_notebook_set_action_widget(GTK_NOTEBOOK(nb), bx, GTK_PACK_END); /* right end of the tab row */
    gtk_container_add(GTK_CONTAINER(w), nb);
    btn = mon;
    g_signal_connect(btn, "toggled", G_CALLBACK(on_toggle), NULL);
    loading = TRUE;
    load_settings();
    refresh();
    loading = TRUE;   /* restore the monitor state without saving or starting yet */
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(btn), saved_monitor);
    loading = FALSE;
    {
        const char *music = g_get_user_special_dir(G_USER_DIRECTORY_MUSIC);
        char *base = music ? g_strdup(music) : g_build_filename(g_get_home_dir(), "Music", NULL);
        char *d = g_build_filename(base, "Loopah", NULL);
        g_strlcpy(clips_dir, d, sizeof clips_dir);
        g_free(d); g_free(base);
    }
    on_gate_changed(NULL, NULL);
    save_settings();
    apply_audio();
    clips_refresh();
    cr_refresh();
    mirror_tick(NULL);
    g_timeout_add(500, mirror_tick, NULL);
    gtk_widget_show_all(w);
    gtk_notebook_set_current_page(GTK_NOTEBOOK(nb), 1);   /* open on Play */
    g_timeout_add(33, tick, NULL);
    gtk_widget_show_all(w);
}

int main(int argc, char **argv) {
    GtkApplication *app = gtk_application_new("local.loopah", 0);
    g_signal_connect(app, "activate", G_CALLBACK(activate), NULL);
    int r = g_application_run(G_APPLICATION(app), argc, argv);
    recorder_stop();
    engine_monitor_stop();
    engine_input_stop();
    return r;
}
