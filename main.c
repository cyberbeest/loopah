#include <gtk/gtk.h>
#include <string.h>
#include "engine.h"

#define MAXDEV 32
#define DEF_OUT 30
#define DEF_IN 15
#define DEF_PRIME 30

static DevInfo srcs[MAXDEV], snks[MAXDEV];
static int nsrc, nsnk;
static GtkWidget *cin, *cout, *btn, *bar, *status, *sp_out, *sp_in, *sp_prime;
static char saved_in[256], saved_out[256];
static gboolean loading;

static char *cfg_path(void) {
    return g_build_filename(g_get_user_config_dir(), "loopah", "settings.ini", NULL);
}

static void save_settings(void) {
    if (loading) return;
    GKeyFile *kf = g_key_file_new();
    int i = gtk_combo_box_get_active(GTK_COMBO_BOX(cin));
    int o = gtk_combo_box_get_active(GTK_COMBO_BOX(cout));
    if (i >= 0 && i < nsrc) g_key_file_set_string(kf, "audio", "input", srcs[i].name);
    if (o >= 0 && o < nsnk) g_key_file_set_string(kf, "audio", "output", snks[o].name);
    g_key_file_set_integer(kf, "latency", "output_buffer_ms", gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(sp_out)));
    g_key_file_set_integer(kf, "latency", "input_chunk_ms", gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(sp_in)));
    g_key_file_set_integer(kf, "latency", "startup_buffer_ms", gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(sp_prime)));
    char *p = cfg_path(), *dir = g_path_get_dirname(p);
    g_mkdir_with_parents(dir, 0700);
    g_key_file_save_to_file(kf, p, NULL);
    g_free(dir); g_free(p); g_key_file_unref(kf);
}

static void load_settings(void) {
    GKeyFile *kf = g_key_file_new();
    char *p = cfg_path();
    int out = DEF_OUT, in = DEF_IN, prime = DEF_PRIME;
    saved_in[0] = saved_out[0] = 0;
    if (g_key_file_load_from_file(kf, p, G_KEY_FILE_NONE, NULL)) {
        char *s;
        if ((s = g_key_file_get_string(kf, "audio", "input", NULL)))  { g_strlcpy(saved_in, s, sizeof saved_in); g_free(s); }
        if ((s = g_key_file_get_string(kf, "audio", "output", NULL))) { g_strlcpy(saved_out, s, sizeof saved_out); g_free(s); }
        out   = g_key_file_get_integer(kf, "latency", "output_buffer_ms", NULL) ?: DEF_OUT;
        in    = g_key_file_get_integer(kf, "latency", "input_chunk_ms", NULL) ?: DEF_IN;
        GError *e = NULL; int v = g_key_file_get_integer(kf, "latency", "startup_buffer_ms", &e);
        if (!e) prime = v;
        g_clear_error(&e);
    }
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(sp_out), out);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(sp_in), in);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(sp_prime), prime);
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

static void set_locked(gboolean run) {
    GtkWidget *w[] = { cin, cout, sp_out, sp_in, sp_prime };
    for (int i = 0; i < 5; i++) gtk_widget_set_sensitive(w[i], !run);
}

static void on_toggle(GtkToggleButton *b, gpointer u) {
    (void)u;
    if (gtk_toggle_button_get_active(b)) {
        int i = gtk_combo_box_get_active(GTK_COMBO_BOX(cin));
        int o = gtk_combo_box_get_active(GTK_COMBO_BOX(cout));
        char err[256] = "";
        if (i < 0 || o < 0 || !engine_start(srcs[i].name, snks[o].name,
                gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(sp_out)),
                gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(sp_in)),
                gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(sp_prime)), err, sizeof err)) {
            gtk_toggle_button_set_active(b, FALSE);
            gtk_label_set_text(GTK_LABEL(status), err[0] ? err : "No device selected");
            return;
        }
        gtk_button_set_label(GTK_BUTTON(btn), "Stop");
    } else {
        engine_stop();
        gtk_button_set_label(GTK_BUTTON(btn), "Loop input to output");
        gtk_label_set_text(GTK_LABEL(status), "Stopped");
        gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(bar), 0);
    }
    set_locked(engine_running());
}

static gboolean tick(gpointer u) {
    (void)u;
    if (!engine_running()) return G_SOURCE_CONTINUE;
    gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(bar), engine_peak());
    char t[96]; snprintf(t, sizeof t, "Running, stream latency about %.0f ms, dropouts %d", engine_latency_ms(), engine_underruns());
    gtk_label_set_text(GTK_LABEL(status), t);
    return G_SOURCE_CONTINUE;
}

static void on_changed(GtkWidget *w, gpointer u) { (void)w; (void)u; save_settings(); }

static GtkWidget *spin(int min, int max, const char *tip) {
    GtkWidget *s = gtk_spin_button_new_with_range(min, max, 1);
    gtk_widget_set_tooltip_text(s, tip);
    g_signal_connect(s, "value-changed", G_CALLBACK(on_changed), NULL);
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
    gtk_window_set_default_size(GTK_WINDOW(w), 460, -1);
    GtkWidget *g = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(g), 8); gtk_grid_set_column_spacing(GTK_GRID(g), 8);
    gtk_container_set_border_width(GTK_CONTAINER(g), 14);
    cin = gtk_combo_box_text_new(); cout = gtk_combo_box_text_new();
    gtk_widget_set_hexpand(cin, TRUE); gtk_widget_set_hexpand(cout, TRUE);
    g_signal_connect(cin, "changed", G_CALLBACK(on_changed), NULL);
    g_signal_connect(cout, "changed", G_CALLBACK(on_changed), NULL);
    sp_out = spin(5, 200, "Length of the playback buffer. Smaller is faster but can crackle.");
    sp_in = spin(2, 100, "Size of the chunks the input is captured in. Smaller is faster but uses more CPU.");
    sp_prime = spin(0, 80, "Audio collected before the output starts. This is the main guard against crackling; 0 is the lowest latency.");
    btn = gtk_toggle_button_new_with_label("Loop input to output");
    bar = gtk_progress_bar_new();
    status = gtk_label_new("Stopped"); gtk_widget_set_halign(status, GTK_ALIGN_START);
    row(g, 0, "Input", cin, NULL);
    row(g, 1, "Output", cout, NULL);
    row(g, 2, "Output buffer", sp_out, "ms");
    row(g, 3, "Input chunk", sp_in, "ms");
    row(g, 4, "Startup buffer", sp_prime, "ms");
    gtk_grid_attach(GTK_GRID(g), btn, 0, 5, 3, 1);
    gtk_grid_attach(GTK_GRID(g), bar, 0, 6, 3, 1);
    gtk_grid_attach(GTK_GRID(g), status, 0, 7, 3, 1);
    gtk_container_add(GTK_CONTAINER(w), g);
    g_signal_connect(btn, "toggled", G_CALLBACK(on_toggle), NULL);
    loading = TRUE;
    load_settings();
    refresh();
    loading = FALSE;
    save_settings();
    g_timeout_add(50, tick, NULL);
    gtk_widget_show_all(w);
}

int main(int argc, char **argv) {
    GtkApplication *app = gtk_application_new("local.loopah", 0);
    g_signal_connect(app, "activate", G_CALLBACK(activate), NULL);
    int r = g_application_run(G_APPLICATION(app), argc, argv);
    engine_stop();
    return r;
}
