#include <gtk/gtk.h>
#include "engine.h"

#define MAXDEV 32
static DevInfo srcs[MAXDEV], snks[MAXDEV];
static int nsrc, nsnk;
static GtkWidget *cin, *cout, *btn, *bar, *status;

static void fill(GtkWidget *combo, DevInfo *d, int n, const char *pref) {
    gtk_combo_box_text_remove_all(GTK_COMBO_BOX_TEXT(combo));
    int sel = 0;
    for (int i = 0; i < n; i++) {
        gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(combo), d[i].desc);
        if (strstr(d[i].name, pref)) sel = i; /* prefer USB devices */
    }
    gtk_combo_box_set_active(GTK_COMBO_BOX(combo), sel);
}

static void refresh(void) {
    nsrc = engine_list_sources(srcs, MAXDEV);
    nsnk = engine_list_sinks(snks, MAXDEV);
    fill(cin, srcs, nsrc, "usb");
    fill(cout, snks, nsnk, "usb");
}

static void on_toggle(GtkToggleButton *b, gpointer u) {
    (void)u;
    if (gtk_toggle_button_get_active(b)) {
        int i = gtk_combo_box_get_active(GTK_COMBO_BOX(cin));
        int o = gtk_combo_box_get_active(GTK_COMBO_BOX(cout));
        char err[256] = "";
        if (i < 0 || o < 0 || !engine_start(srcs[i].name, snks[o].name, 30, err, sizeof err)) {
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
    gtk_widget_set_sensitive(cin, !engine_running());
    gtk_widget_set_sensitive(cout, !engine_running());
}

static gboolean tick(gpointer u) {
    (void)u;
    if (!engine_running()) return G_SOURCE_CONTINUE;
    gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(bar), engine_peak());
    char t[64]; snprintf(t, sizeof t, "Running, latency about %.0f ms, dropouts %d", engine_latency_ms(), engine_underruns());
    gtk_label_set_text(GTK_LABEL(status), t);
    return G_SOURCE_CONTINUE;
}

static void activate(GtkApplication *app, gpointer u) {
    (void)u;
    GtkWidget *w = gtk_application_window_new(app);
    gtk_window_set_title(GTK_WINDOW(w), "Loopah");
    gtk_window_set_default_size(GTK_WINDOW(w), 420, -1);
    GtkWidget *g = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(g), 8); gtk_grid_set_column_spacing(GTK_GRID(g), 8);
    gtk_container_set_border_width(GTK_CONTAINER(g), 14);
    cin = gtk_combo_box_text_new(); cout = gtk_combo_box_text_new();
    gtk_widget_set_hexpand(cin, TRUE); gtk_widget_set_hexpand(cout, TRUE);
    btn = gtk_toggle_button_new_with_label("Loop input to output");
    bar = gtk_progress_bar_new();
    status = gtk_label_new("Stopped"); gtk_widget_set_halign(status, GTK_ALIGN_START);
    GtkWidget *l1 = gtk_label_new("Input"), *l2 = gtk_label_new("Output");
    gtk_widget_set_halign(l1, GTK_ALIGN_END); gtk_widget_set_halign(l2, GTK_ALIGN_END);
    gtk_grid_attach(GTK_GRID(g), l1, 0, 0, 1, 1);  gtk_grid_attach(GTK_GRID(g), cin, 1, 0, 1, 1);
    gtk_grid_attach(GTK_GRID(g), l2, 0, 1, 1, 1);  gtk_grid_attach(GTK_GRID(g), cout, 1, 1, 1, 1);
    gtk_grid_attach(GTK_GRID(g), btn, 0, 2, 2, 1);
    gtk_grid_attach(GTK_GRID(g), bar, 0, 3, 2, 1);
    gtk_grid_attach(GTK_GRID(g), status, 0, 4, 2, 1);
    gtk_container_add(GTK_CONTAINER(w), g);
    g_signal_connect(btn, "toggled", G_CALLBACK(on_toggle), NULL);
    refresh();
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
