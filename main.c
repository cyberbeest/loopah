#include "app.h"
#include <fcntl.h>
#include <sys/file.h>

static int name_ticks;

static gboolean tick(gpointer u) {
    (void)u;
    sync_outlines();
    engine_gc();
    log_engine_events();
    if (++name_ticks % 30 == 0)                    /* a renamed clip renames its track */
        for (int i = 0; i < ntracks; i++) {
            if (!trk[i].path[0] || !trk[i].label) continue;
            ClipMeta cm = clipmeta_read(trk[i].path);
            if (strcmp(cm.name, trk[i].name) != 0) { g_strlcpy(trk[i].name, cm.name, sizeof trk[i].name); track_set_label(i); }
        }
    for (int i = 0; i < ntracks; i++) {
        int p = engine_track_pending(i);
        if (p != trk[i].pend_seen && trk[i].label) { trk[i].pend_seen = p; track_show_label(i); }
    }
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

static void activate(GtkApplication *app, gpointer u) {
    (void)u;
    GList *open_windows = gtk_application_get_windows(app);
    if (open_windows) { gtk_window_present(GTK_WINDOW(open_windows->data)); return; }   /* a second launch only raises the window */
    {
        const char *music = g_get_user_special_dir(G_USER_DIRECTORY_MUSIC);
        char *base = music ? g_strdup(music) : g_build_filename(g_get_home_dir(), "Music", NULL);
        char *d = g_build_filename(base, "Loopah", NULL);
        g_strlcpy(clips_dir, d, sizeof clips_dir);
        g_free(d); g_free(base);
    }
    cliptable_set_dir(clips_dir);
    cliptable_set_preview(preview_start_cb, preview_stop_cb);
    recorder_set_clip_hook(on_clip_closed);
    GtkWidget *w = gtk_application_window_new(app);
    gtk_window_set_title(GTK_WINDOW(w), "Loopah");
    gtk_window_set_default_size(GTK_WINDOW(w), 960, 600);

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
    sp_pre = spin(0, 5000, 100, "How much audio is kept before the first sound of a clip, so a slow attack is not cut off.", G_CALLBACK(on_gate_changed));
    sp_tail = spin(0, 5000, 100, "How much audio is kept after the last sound of a clip, so a slow decay is not cut off.", G_CALLBACK(on_gate_changed));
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
    row(g, 7, "Keep before sound", sp_pre, "ms");
    row(g, 8, "Keep after sound", sp_tail, "ms");
    row(g, 9, "Tracks", sp_tracks, NULL);
    gtk_grid_attach(GTK_GRID(g), bar, 0, 10, 3, 1);
    gtk_grid_attach(GTK_GRID(g), status, 0, 11, 3, 1);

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
    ClipTableConfig ccfg = { .compact = FALSE, .max_rows = 0, .refresh_ticks = 300 };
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
    session_begin();
    cliptable_refresh(play_table);
    cliptable_refresh(clips_table);
    mirror_tick(NULL);
    g_timeout_add(500, mirror_tick, NULL);
    g_timeout_add(33, tick, NULL);
    gtk_notebook_set_current_page(GTK_NOTEBOOK(nb), 1);   /* open on Play */
}

/* One Loopah at a time: two would fight over the sound card and the clips folder. Starting it again
 * normally just raises the first window (GApplication does that over D-Bus). This lock is the second
 * line of defence, for when D-Bus is not there. It lives in the user's cache folder, so a test copy with
 * its own HOME has its own lock. */
static void on_startup(GApplication *app, gpointer u) {
    (void)app; (void)u;
    char *dir = g_build_filename(g_get_user_cache_dir(), "loopah", NULL);
    g_mkdir_with_parents(dir, 0700);
    char *path = g_build_filename(dir, "loopah.lock", NULL);
    int fd = open(path, O_CREAT | O_RDWR, 0600);
    g_free(path); g_free(dir);
    if (fd < 0 || flock(fd, LOCK_EX | LOCK_NB) != 0) {
        fprintf(stderr, "Loopah is already running.\n");
        exit(0);
    }                                                      /* the descriptor stays open as long as we run */
}

int main(int argc, char **argv) {
    /* LOOPAH_TEST lets a test copy run beside the real one (normally a second launch just raises the first) */
    GtkApplication *app = gtk_application_new("local.loopah", getenv("LOOPAH_TEST") ? G_APPLICATION_NON_UNIQUE : 0);
    g_signal_connect(app, "startup", G_CALLBACK(on_startup), NULL);
    g_signal_connect(app, "activate", G_CALLBACK(activate), NULL);
    int r = g_application_run(G_APPLICATION(app), argc, argv);
    sessionlog_write("session_stop", NULL, NULL, 0, 0);
    sessionlog_close();
    recorder_stop();
    engine_preview_stop();
    engine_transport_stop();
    engine_monitor_stop();
    engine_input_stop();
    return r;
}
