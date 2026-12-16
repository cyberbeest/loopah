#include "app.h"

static char *cfg_path(void);
static void fill(GtkWidget *combo, DevInfo *d, int n, const char *saved);

static char *cfg_path(void) {
    return g_build_filename(g_get_user_config_dir(), "loopah", "settings.ini", NULL);
}

void save_settings(void) {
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
    g_key_file_set_integer(kf, "recording", "keep_before_ms", gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(sp_pre)));
    g_key_file_set_integer(kf, "recording", "keep_after_ms", gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(sp_tail)));
    g_key_file_set_integer(kf, "tracks", "count", gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(sp_tracks)));
    g_key_file_set_string(kf, "tracks", "live_name", live_name_text);
    g_key_file_set_double(kf, "tracks", "live_level", monitor_level);
    if (session_file[0]) g_key_file_set_string(kf, "session", "file", session_file);
    char *p = cfg_path(), *dir = g_path_get_dirname(p);
    g_mkdir_with_parents(dir, 0700);
    g_key_file_save_to_file(kf, p, NULL);
    g_free(dir); g_free(p); g_key_file_unref(kf);
}

void load_settings(void) {
    GKeyFile *kf = g_key_file_new();
    char *p = cfg_path();
    int out = DEF_OUT, in = DEF_IN, prime = DEF_PRIME, sens = 12, silence = 4, tracks = DEF_TRACKS, pre = 500, tail = 750;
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
        if (g_key_file_has_key(kf, "recording", "keep_before_ms", NULL)) pre = g_key_file_get_integer(kf, "recording", "keep_before_ms", NULL);
        if (g_key_file_has_key(kf, "recording", "keep_after_ms", NULL)) tail = g_key_file_get_integer(kf, "recording", "keep_after_ms", NULL);
        if ((s = g_key_file_get_string(kf, "tracks", "live_name", NULL))) { g_strlcpy(live_name_text, s, sizeof live_name_text); g_free(s); }
        if (g_key_file_has_key(kf, "tracks", "live_level", NULL)) monitor_level = g_key_file_get_double(kf, "tracks", "live_level", NULL);
        for (int i = 1; i < ENGINE_MAX_TRACKS; i++) {
            char key[16]; snprintf(key, sizeof key, "track%d", i + 1);
            if ((s = g_key_file_get_string(kf, "tracks", key, NULL))) { g_strlcpy(trk[i].path, s, sizeof trk[i].path); g_free(s); }
        }
        int v = g_key_file_get_integer(kf, "latency", "startup_buffer_ms", &e);
        if (!e) prime = v;
        g_clear_error(&e);
        if ((s = g_key_file_get_string(kf, "tempo_giver", "path", NULL))) {
            g_strlcpy(trk[0].path, s, sizeof trk[0].path); g_free(s);
            trk[0].bpm = g_key_file_get_double(kf, "tempo_giver", "bpm", NULL);
            trk[0].beats = g_key_file_get_integer(kf, "tempo_giver", "beats", NULL);
            trk[0].onset = g_key_file_get_double(kf, "tempo_giver", "onset", NULL);
        }
        if ((s = g_key_file_get_string(kf, "session", "file", NULL))) { g_strlcpy(session_file, s, sizeof session_file); g_free(s); }
    }
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(sp_out), out);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(sp_in), in);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(sp_prime), prime);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(sp_sens), sens);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(sp_silence), silence);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(sp_pre), pre);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(sp_tail), tail);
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

void refresh(void) {
    nsrc = engine_list_sources(srcs, MAXDEV);
    nsnk = engine_list_sinks(snks, MAXDEV);
    fill(cin, srcs, nsrc, saved_in);
    fill(cout, snks, nsnk, saved_out);
}

/* ================= audio: input, monitor, transport, recorder ================= */
