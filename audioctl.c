#include "app.h"

static gboolean do_restart(gpointer u);
static int selected_in_card(void);
static const char *selected_sink(void);
static void set_toggle_quiet(GtkWidget *b, gboolean on);
static gboolean start_output_users(char *err, int errlen);
static void sync_recorder(void);

/* The transport button shows the usual play / stop icons (text glyphs if the theme lacks them). */
void set_play_look(gboolean playing) {
    GtkIconTheme *th = gtk_icon_theme_get_default();
    const char *name = playing ? "media-playback-stop-symbolic" : "media-playback-start-symbolic";
    if (gtk_icon_theme_has_icon(th, name)) {
        gtk_button_set_label(GTK_BUTTON(play_btn), "");
        gtk_button_set_image(GTK_BUTTON(play_btn), gtk_image_new_from_icon_name(name, GTK_ICON_SIZE_BUTTON));
        gtk_button_set_always_show_image(GTK_BUTTON(play_btn), TRUE);
    } else {
        gtk_button_set_image(GTK_BUTTON(play_btn), NULL);
        gtk_button_set_label(GTK_BUTTON(play_btn), playing ? "\u25a0" : "\u25b6");
    }
    gtk_widget_set_tooltip_text(play_btn, playing ? "Stop all tracks" : "Play all tracks together");
}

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
            set_play_look(FALSE);
            return FALSE;
        }
    }
    return TRUE;
}

/* (Re)starts the always-on input and whatever needs the output. */
gboolean apply_audio(void) {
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
    if (i >= 0 && engine_input_running()) {
        g_strlcpy(cur_input_name, srcs[i].name, sizeof cur_input_name);
        g_strlcpy(cur_input_desc, srcs[i].desc, sizeof cur_input_desc);
    }
    sync_recorder();
    return ok;
}

static guint restart_timer;

static gboolean do_restart(gpointer u) { (void)u; restart_timer = 0; apply_audio(); return G_SOURCE_REMOVE; }

void sync_live_mute(void) {               /* track 0 is muted exactly when the monitor is off */
    if (!live_mute) return;
    g_signal_handlers_block_by_func(live_mute, on_live_mute, NULL);
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(live_mute), !is_on(mon_btn));
    g_signal_handlers_unblock_by_func(live_mute, on_live_mute, NULL);
}

void on_monitor_toggle(GtkToggleButton *b, gpointer u) {
    (void)u;
    gboolean on = gtk_toggle_button_get_active(b);
    gtk_button_set_label(GTK_BUTTON(mon_btn), on ? "Monitor: on" : "Monitor: off");
    sync_live_mute();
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
    session_log_f("monitor", "{\"on\":%s}", is_on(mon_btn) ? "true" : "false");
}

void on_play_toggle(GtkToggleButton *b, gpointer u) {
    (void)u;
    gboolean on = gtk_toggle_button_get_active(b);
    set_play_look(on);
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
    session_log_f("transport", "{\"action\":\"%s\"}", is_on(play_btn) ? "play" : "stop");
}

void on_live_mute(GtkToggleButton *b, gpointer u) {
    (void)u;
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(mon_btn), !gtk_toggle_button_get_active(b));   /* same as the Monitor switch */
}

void on_cr_toggle(GtkToggleButton *b, gpointer u) {
    (void)u;
    gboolean on = gtk_toggle_button_get_active(b);
    gtk_button_set_label(GTK_BUTTON(cr_btn), on ? "On" : "Off");
    if (loading) return;
    want_cr = on;
    sync_recorder();
    save_settings();
    session_log_f("recording", "{\"on\":%s}", on ? "true" : "false");
}

/* ================= the session log ================= */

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

void on_gain(GtkRange *r, gpointer u) {
    (void)u;
    if (mirroring) return;
    last_touch = g_get_monotonic_time();
    int card = selected_in_card();
    if (card >= 0) { mixer_input_set_pct(card, (int)gtk_range_get_value(r)); atomic_store(&cur_gain_pct, (int)gtk_range_get_value(r)); }
}

void on_volume(GtkRange *r, gpointer u) {
    (void)u;
    if (mirroring) return;
    last_touch = g_get_monotonic_time();
    const char *sink = selected_sink();
    if (sink) engine_set_sink_volume_pct(sink, (int)gtk_range_get_value(r));
}

/* Follow changes made elsewhere (pavucontrol, alsamixer, keyboard volume keys). */
gboolean mirror_tick(gpointer u) {
    (void)u;
    if (g_get_monotonic_time() - last_touch < 1500000) return G_SOURCE_CONTINUE;
    mirroring = TRUE;
    int card = selected_in_card();
    int v = card >= 0 ? mixer_input_get_pct(card) : -1;
    atomic_store(&cur_gain_pct, v);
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
void on_changed(GtkWidget *w, gpointer u) {
    (void)w; (void)u;
    save_settings();
    if (loading) return;
    if (restart_timer) g_source_remove(restart_timer);
    restart_timer = g_timeout_add(150, do_restart, NULL);
}

void on_gate_changed(GtkWidget *w, gpointer u) {
    (void)w; (void)u;
    recorder_set_params((float)spin_i(sp_sens), (float)spin_i(sp_silence), spin_i(sp_pre) / 1000.0f, spin_i(sp_tail) / 1000.0f);
    save_settings();
}

/* preview of a clip from the tables (hold the play cell) */
gboolean preview_start_cb(const char *path) {
    char err[256] = "";
    int o = gtk_combo_box_get_active(GTK_COMBO_BOX(cout));
    if (o < 0 || !engine_preview_start(path, snks[o].name, spin_i(sp_out), spin_i(sp_prime), err, sizeof err)) {
        g_strlcpy(last_err, o < 0 ? "No output device selected" : err, sizeof last_err);
        return FALSE;
    }
    return TRUE;
}

void preview_stop_cb(void) { engine_preview_stop(); }
