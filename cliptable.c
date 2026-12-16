#include "cliptable.h"
#include <glib/gstdio.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#include "analyze.h"
#include "recorder.h"

struct ClipTable {
    ClipTableConfig cfg;
    GtkWidget *root, *view;
    GtkListStore *store;
    GtkTreeViewColumn *play_col;
    char sel_path[512];
    char name_for[512];                 /* the clip the name field is showing (it may differ from sel_path while you switch) */
    gboolean refreshing, detail_loading;
    GtkWidget *d_info, *d_name, *d_status, *d_bpm, *d_beats, *d_alt, *d_giver;
    int ticks, live_ticks;
    unsigned gen_seen;                  /* the clip store's generation at the last refresh */
    gboolean rec_seen;
};

enum { C_LABEL, C_LEN, C_TEMPO, C_PATH, C_WHEN, C_NAME, C_SIZE, C_N };

static GPtrArray *tables;                 /* every table, so a change shows up in all of them */
static char analysing[512];               /* the clip being analysed right now */
static char preview_path[512];
static gboolean previewing;
static gboolean (*pv_start)(const char *);
static void (*pv_stop)(void);

void cliptable_set_dir(const char *dir) { clipstore_set_dir(dir); }
void cliptable_set_preview(gboolean (*start)(const char *), void (*stop)(void)) { pv_start = start; pv_stop = stop; }

static void format_len(double sec, char *out, size_t sz) {
    if (sec >= 0) snprintf(out, sz, "%d:%02d", (int)sec / 60, (int)sec % 60); else out[0] = 0;
}

static void tempo_text(const ClipMeta *m, char *out, size_t sz) {
    out[0] = 0;
    if (m->user_bpm > 0) snprintf(out, sz, "%.0f", m->user_bpm);
    else if (m->analysed && m->ok) snprintf(out, sz, m->conf >= 0.55 ? "%.0f" : "~%.0f", m->bpm);
}

static gboolean is_being_recorded(const char *path) {     /* the newest file is the one being written */
    GPtrArray *names = clips_list();
    gboolean r = FALSE;
    if (recorder_recording() && names->len) {
        char *p = g_build_filename(clipstore_dir(), g_ptr_array_index(names, 0), NULL);
        r = strcmp(p, path) == 0;
        g_free(p);
    }
    g_ptr_array_free(names, TRUE);
    return r;
}

/* ================= the table ================= */

void cliptable_refresh(ClipTable *t) {
    t->gen_seen = clipstore_generation();
    t->rec_seen = recorder_recording();
    GPtrArray *names = clips_list();
    char today[16];
    time_t now = time(NULL); struct tm tm; localtime_r(&now, &tm);
    strftime(today, sizeof today, "%Y-%m-%d", &tm);
    gboolean rec = recorder_recording();
    t->refreshing = TRUE;
    gtk_list_store_clear(t->store);
    GtkTreeIter sel_it; gboolean have_sel = FALSE;
    for (guint i = 0; i < names->len && (t->cfg.max_rows <= 0 || (int)i < t->cfg.max_rows); i++) {
        const char *n = g_ptr_array_index(names, i);
        char short_when[48], full_when[32], len[16], tempo[24], size[24] = "";
        if (strncmp(n, today, 10) == 0) snprintf(short_when, sizeof short_when, "%c%c:%c%c:%c%c", n[11], n[12], n[14], n[15], n[17], n[18]);
        else snprintf(short_when, sizeof short_when, "%c%c-%c%c %c%c:%c%c", n[5], n[6], n[8], n[9], n[11], n[12], n[14], n[15]);
        snprintf(full_when, sizeof full_when, "%.10s %c%c:%c%c:%c%c", n, n[11], n[12], n[14], n[15], n[17], n[18]);
        char *path = g_build_filename(clipstore_dir(), n, NULL);
        gboolean live = rec && i == 0;
        if (live) clipstore_forget(path, FALSE);               /* it is still being written: measure it afresh */
        gint64 bytes = 0;
        double seconds = clip_length(path, &bytes);
        format_len(live ? recorder_clip_seconds() : seconds, len, sizeof len);
        ClipMeta m = clipmeta_read(path);
        tempo_text(&m, tempo, sizeof tempo);
        if (bytes >= 1048576) snprintf(size, sizeof size, "%.1f MB", bytes / 1048576.0);
        else if (bytes >= 0) snprintf(size, sizeof size, "%ld KB", (long)(bytes / 1024));
        char *label = m.name[0] ? g_strdup_printf("%s · %s", m.name, short_when) : g_strdup(short_when);
        char *esc = g_markup_escape_text(label, -1);
        char *markup = live ? g_strdup_printf("<span foreground='#d91f1f'>●</span> %s", esc) : g_strdup(esc);
        char *esc_full = g_markup_escape_text(full_when, -1);
        char *when_markup = live ? g_strdup_printf("<span foreground='#d91f1f'>●</span> %s", esc_full) : g_strdup(esc_full);
        GtkTreeIter it;
        gtk_list_store_append(t->store, &it);
        gtk_list_store_set(t->store, &it, C_LABEL, markup, C_LEN, len, C_TEMPO, tempo, C_PATH, path,
                           C_WHEN, when_markup, C_NAME, m.name, C_SIZE, size, -1);
        if (!strcmp(path, t->sel_path)) { sel_it = it; have_sel = TRUE; }
        g_free(markup); g_free(esc); g_free(label); g_free(esc_full); g_free(when_markup); g_free(path);
    }
    if (have_sel) gtk_tree_selection_select_iter(gtk_tree_view_get_selection(GTK_TREE_VIEW(t->view)), &sel_it);
    t->refreshing = FALSE;
    g_ptr_array_free(names, TRUE);
}

static void refresh_all(void) {
    for (guint i = 0; tables && i < tables->len; i++) cliptable_refresh(g_ptr_array_index(tables, i));
}

const char *cliptable_selected(ClipTable *t) { return t->sel_path; }

/* ================= detail pane ================= */

static void detail_update(ClipTable *t) {
    t->detail_loading = TRUE;
    gboolean have = t->sel_path[0] != 0;
    gtk_widget_set_sensitive(t->d_name, have);
    gtk_widget_set_sensitive(t->d_bpm, have);
    gtk_widget_set_sensitive(t->d_beats, have);
    if (!have) {
        gtk_entry_set_text(GTK_ENTRY(t->d_name), "");
        t->name_for[0] = 0;
        gtk_label_set_text(GTK_LABEL(t->d_info), "Select a clip to see details.");
        gtk_label_set_text(GTK_LABEL(t->d_status), "");
        if (t->d_giver) gtk_widget_set_sensitive(t->d_giver, FALSE);
        gtk_widget_hide(t->d_alt);
        t->detail_loading = FALSE;
        return;
    }
    char *base = g_path_get_basename(t->sel_path);
    char len[16], info[160];
    format_len(clip_length(t->sel_path, NULL), len, sizeof len);
    snprintf(info, sizeof info, "%.10s %c%c:%c%c  %s", base, base[11], base[12], base[14], base[15], len);
    gtk_label_set_text(GTK_LABEL(t->d_info), info);
    g_free(base);

    ClipMeta m = clipmeta_read(t->sel_path);
    if (strcmp(t->name_for, t->sel_path) != 0 || !gtk_widget_has_focus(t->d_name))   /* never overwrite what is being typed for this clip */
        gtk_entry_set_text(GTK_ENTRY(t->d_name), m.name);
    g_strlcpy(t->name_for, t->sel_path, sizeof t->name_for);
    gboolean recording = is_being_recorded(t->sel_path);
    char st[160];
    if (recording) snprintf(st, sizeof st, "Still recording");
    else if (!m.analysed) snprintf(st, sizeof st, "Analysing the tempo...");
    else if (!m.ok) snprintf(st, sizeof st, "No clear tempo found; set it by hand.");
    else snprintf(st, sizeof st, "Tempo guess %.0f BPM, confidence %.0f%%", m.bpm, m.conf * 100);
    gtk_label_set_text(GTK_LABEL(t->d_status), st);
    double bpm = m.user_bpm > 0 ? m.user_bpm : (m.analysed && m.ok ? m.bpm : 100);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(t->d_bpm), floor(bpm + 0.5));
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(t->d_beats), m.user_beats > 0 ? m.user_beats : 4);
    if (m.analysed && m.ok && m.alt > 0 && fabs(m.alt - bpm) > 1) {
        char b[48]; snprintf(b, sizeof b, "Try %.0f", m.alt);
        gtk_button_set_label(GTK_BUTTON(t->d_alt), b);
        gtk_widget_show(t->d_alt);
    } else gtk_widget_hide(t->d_alt);
    if (t->d_giver) gtk_widget_set_sensitive(t->d_giver, !recording && m.analysed);
    t->detail_loading = FALSE;
}

static void detail_update_all(const char *path) {
    for (guint i = 0; tables && i < tables->len; i++) {
        ClipTable *t = g_ptr_array_index(tables, i);
        if (!path || strcmp(t->sel_path, path) == 0) detail_update(t);
    }
}

static gboolean analysis_done(gpointer p) {
    char *path = p;
    analysing[0] = 0;
    detail_update_all(path);
    refresh_all();
    g_free(path);
    return G_SOURCE_REMOVE;
}

/* Tempo analysis runs only for a clip you select, in the background at low priority. */
static gpointer analysis_thread(gpointer arg) {
    char *path = arg;
    setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), 10);
    Analysis a;
    analyze_clip(path, &a);
    clipmeta_set_analysis(path, &a);
    g_idle_add(analysis_done, path);
    return NULL;
}

static void maybe_analyse(const char *path) {
    if (!path[0] || analysing[0] || is_being_recorded(path) || clipmeta_read(path).analysed) return;
    g_strlcpy(analysing, path, sizeof analysing);
    g_thread_unref(g_thread_new("analysis", analysis_thread, g_strdup(path)));
}

static void on_name_commit(GtkWidget *w, gpointer u);

static void on_selection(GtkTreeSelection *sel, gpointer u) {
    ClipTable *t = u;
    if (t->refreshing) return;
    on_name_commit(NULL, t);                       /* a name typed for the previous clip is saved for that clip */
    GtkTreeModel *model; GtkTreeIter it;
    if (gtk_tree_selection_get_selected(sel, &model, &it)) {
        char *p = NULL;
        gtk_tree_model_get(model, &it, C_PATH, &p, -1);
        g_strlcpy(t->sel_path, p ? p : "", sizeof t->sel_path);
        g_free(p);
    } else t->sel_path[0] = 0;
    detail_update(t);
    maybe_analyse(t->sel_path);
}

static gboolean deferred_refresh(gpointer u) {
    (void)u;
    refresh_all();
    detail_update_all(NULL);
    return G_SOURCE_REMOVE;
}

/* Saves the name field for the clip it was showing (not necessarily the one selected now). */
static void on_name_commit(GtkWidget *w, gpointer u) {
    ClipTable *t = u;
    (void)w;
    if (t->detail_loading || !t->name_for[0]) return;
    const char *name = gtk_entry_get_text(GTK_ENTRY(t->d_name));
    if (strcmp(name, clipmeta_read(t->name_for).name) == 0) return;
    clipmeta_set_name(t->name_for, name);
    g_idle_add(deferred_refresh, NULL);
}
static gboolean on_name_focus_out(GtkWidget *w, GdkEvent *ev, gpointer u) { (void)ev; on_name_commit(w, u); return FALSE; }

static void on_tempo_edit(GtkWidget *w, gpointer u) {
    ClipTable *t = u;
    (void)w;
    if (t->detail_loading || !t->sel_path[0]) return;
    clipmeta_set_user_tempo(t->sel_path, gtk_spin_button_get_value(GTK_SPIN_BUTTON(t->d_bpm)), gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(t->d_beats)));
    refresh_all();
}

static void on_try_alt(GtkWidget *w, gpointer u) {
    ClipTable *t = u;
    (void)w;
    if (!t->sel_path[0]) return;
    ClipMeta m = clipmeta_read(t->sel_path);
    if (m.alt > 0) gtk_spin_button_set_value(GTK_SPIN_BUTTON(t->d_bpm), floor(m.alt + 0.5));
}

gboolean cliptable_selected_tempo(ClipTable *t, double *bpm, int *beats, double *onset) {
    if (!t->sel_path[0]) return FALSE;
    *bpm = gtk_spin_button_get_value(GTK_SPIN_BUTTON(t->d_bpm));
    *beats = gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(t->d_beats));
    *onset = clipmeta_read(t->sel_path).onset;
    return TRUE;
}

static void on_use_as_giver(GtkWidget *w, gpointer u) {
    ClipTable *t = u;
    (void)w;
    double bpm, onset; int beats;
    if (cliptable_selected_tempo(t, &bpm, &beats, &onset) && t->cfg.use_as_giver)
        t->cfg.use_as_giver(t->sel_path, bpm, beats, onset, t->cfg.user);
}

/* ================= quick preview: plays while the mouse button is held on the play cell ================= */

static void play_cell_data(GtkTreeViewColumn *col, GtkCellRenderer *cell, GtkTreeModel *m, GtkTreeIter *it, gpointer u) {
    (void)col; (void)u;
    char *p = NULL;
    gtk_tree_model_get(m, it, C_PATH, &p, -1);
    gboolean on = previewing && p && !strcmp(p, preview_path);
    g_object_set(cell, "text", on ? "■" : "▶", "foreground", on ? "#d91f1f" : NULL, "foreground-set", on, NULL);
    g_free(p);
}

static void preview_end(void) {
    if (!previewing) return;
    if (pv_stop) pv_stop();
    previewing = FALSE;
    for (guint i = 0; tables && i < tables->len; i++) gtk_widget_queue_draw(((ClipTable *)g_ptr_array_index(tables, i))->view);
}

static gboolean on_press(GtkWidget *w, GdkEventButton *ev, gpointer u) {
    ClipTable *t = u;
    if (ev->button != 1 || ev->type != GDK_BUTTON_PRESS) return FALSE;
    GtkTreePath *path = NULL; GtkTreeViewColumn *col = NULL;
    if (!gtk_tree_view_get_path_at_pos(GTK_TREE_VIEW(w), (int)ev->x, (int)ev->y, &path, &col, NULL, NULL)) return FALSE;
    if (col != t->play_col) { gtk_tree_path_free(path); return FALSE; }
    GtkTreeIter it; char *clip = NULL;
    if (gtk_tree_model_get_iter(GTK_TREE_MODEL(t->store), &it, path)) gtk_tree_model_get(GTK_TREE_MODEL(t->store), &it, C_PATH, &clip, -1);
    gtk_tree_path_free(path);
    if (clip) {
        g_strlcpy(preview_path, clip, sizeof preview_path);
        previewing = TRUE;
        if (!pv_start || !pv_start(clip)) previewing = FALSE;
        for (guint i = 0; i < tables->len; i++) gtk_widget_queue_draw(((ClipTable *)g_ptr_array_index(tables, i))->view);
        g_free(clip);
    }
    return TRUE;                                   /* a press on the play cell does not select the row */
}
static gboolean on_release(GtkWidget *w, GdkEventButton *ev, gpointer u) { (void)w; (void)u; if (ev->button == 1) preview_end(); return FALSE; }
static gboolean on_lost(GtkWidget *w, GdkEvent *ev, gpointer u) { (void)w; (void)ev; (void)u; preview_end(); return FALSE; }

/* ================= construction ================= */

static GtkTreeViewColumn *text_col(GtkWidget *view, const char *title, const char *attr, int col, gboolean right, gboolean expand) {
    GtkCellRenderer *r = gtk_cell_renderer_text_new();
    if (right) g_object_set(r, "xalign", 1.0, NULL);
    if (expand) g_object_set(r, "ellipsize", PANGO_ELLIPSIZE_END, NULL);
    GtkTreeViewColumn *c = gtk_tree_view_column_new_with_attributes(title, r, attr, col, NULL);
    if (expand) gtk_tree_view_column_set_expand(c, TRUE);
    gtk_tree_view_append_column(GTK_TREE_VIEW(view), c);
    return c;
}

ClipTable *cliptable_new(const ClipTableConfig *cfg) {
    ClipTable *t = g_new0(ClipTable, 1);
    t->cfg = *cfg;
    if (!tables) tables = g_ptr_array_new();
    g_ptr_array_add(tables, t);
    t->store = gtk_list_store_new(C_N, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING);
    t->view = gtk_tree_view_new_with_model(GTK_TREE_MODEL(t->store));
    gtk_tree_view_set_headers_visible(GTK_TREE_VIEW(t->view), !cfg->compact);

    GtkCellRenderer *pr = gtk_cell_renderer_text_new();          /* play cell: hold the mouse button on it to preview */
    g_object_set(pr, "xpad", 10, "xalign", 0.5, NULL);
    t->play_col = gtk_tree_view_column_new_with_attributes("", pr, NULL);
    gtk_tree_view_column_set_cell_data_func(t->play_col, pr, play_cell_data, NULL, NULL);
    gtk_tree_view_append_column(GTK_TREE_VIEW(t->view), t->play_col);
    if (cfg->compact) {
        text_col(t->view, "Recorded", "markup", C_LABEL, FALSE, TRUE);
        text_col(t->view, "Length", "text", C_LEN, TRUE, FALSE);
        text_col(t->view, "BPM", "text", C_TEMPO, TRUE, FALSE);
    } else {
        text_col(t->view, "Recorded", "markup", C_WHEN, FALSE, FALSE);
        text_col(t->view, "Name", "text", C_NAME, FALSE, FALSE);
        text_col(t->view, "Length", "text", C_LEN, FALSE, FALSE);
        text_col(t->view, "Size", "text", C_SIZE, FALSE, FALSE);
        text_col(t->view, "BPM", "text", C_TEMPO, FALSE, FALSE);
    }
    gtk_widget_set_tooltip_text(t->view, "Hold the play button of a row to hear that clip");
    GtkTreeSelection *sel = gtk_tree_view_get_selection(GTK_TREE_VIEW(t->view));
    gtk_tree_selection_set_mode(sel, GTK_SELECTION_SINGLE);
    g_signal_connect(sel, "changed", G_CALLBACK(on_selection), t);
    g_signal_connect(t->view, "button-press-event", G_CALLBACK(on_press), t);
    g_signal_connect(t->view, "button-release-event", G_CALLBACK(on_release), t);
    g_signal_connect(t->view, "grab-broken-event", G_CALLBACK(on_lost), t);
    g_signal_connect(t->view, "focus-out-event", G_CALLBACK(on_lost), t);

    GtkWidget *sw = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(sw), cfg->compact ? GTK_POLICY_NEVER : GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_min_content_height(GTK_SCROLLED_WINDOW(sw), 60);
    gtk_container_add(GTK_CONTAINER(sw), t->view);

    /* detail pane for the selected clip */
    GtkWidget *detail = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
    t->d_info = gtk_label_new("");
    gtk_widget_set_halign(t->d_info, GTK_ALIGN_START);
    t->d_name = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(t->d_name), "Name this clip");
    g_signal_connect(t->d_name, "activate", G_CALLBACK(on_name_commit), t);
    g_signal_connect(t->d_name, "focus-out-event", G_CALLBACK(on_name_focus_out), t);
    t->d_status = gtk_label_new("");
    gtk_widget_set_halign(t->d_status, GTK_ALIGN_START);
    gtk_label_set_line_wrap(GTK_LABEL(t->d_status), TRUE);
    gtk_label_set_xalign(GTK_LABEL(t->d_status), 0);
    GtkWidget *trow = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    t->d_bpm = gtk_spin_button_new_with_range(30, 240, 1);
    gtk_widget_set_tooltip_text(t->d_bpm, "Tempo of this clip. Change it if the guess is off.");
    t->d_beats = gtk_spin_button_new_with_range(1, 16, 1);
    gtk_widget_set_tooltip_text(t->d_beats, "Beats per bar");
    t->d_alt = gtk_button_new_with_label("Try");
    gtk_widget_set_no_show_all(t->d_alt, TRUE);          /* shown only when there is an alternative tempo */
    g_signal_connect(t->d_bpm, "value-changed", G_CALLBACK(on_tempo_edit), t);
    g_signal_connect(t->d_beats, "value-changed", G_CALLBACK(on_tempo_edit), t);
    g_signal_connect(t->d_alt, "clicked", G_CALLBACK(on_try_alt), t);
    gtk_box_pack_start(GTK_BOX(trow), t->d_bpm, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(trow), gtk_label_new("BPM"), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(trow), t->d_beats, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(trow), gtk_label_new("beats"), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(trow), t->d_alt, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(detail), t->d_info, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(detail), t->d_name, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(detail), t->d_status, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(detail), trow, FALSE, FALSE, 0);
    if (cfg->use_as_giver) {
        t->d_giver = gtk_button_new_with_label("Use as tempo giver");
        gtk_widget_set_tooltip_text(t->d_giver, "Track 1: its first bar loops and sets the tempo");
        g_signal_connect(t->d_giver, "clicked", G_CALLBACK(on_use_as_giver), t);
        gtk_box_pack_start(GTK_BOX(detail), t->d_giver, FALSE, FALSE, 0);
    }

    t->root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
    gtk_box_pack_start(GTK_BOX(t->root), sw, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(t->root), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL), FALSE, FALSE, 2);
    gtk_box_pack_start(GTK_BOX(t->root), detail, FALSE, FALSE, 0);
    gtk_widget_show_all(t->root);
    gtk_widget_hide(t->d_alt);
    detail_update(t);
    return t;
}

GtkWidget *cliptable_widget(ClipTable *t) { return t->root; }

/* Called every 33 ms. The table is rebuilt only when something changed: a clip appeared or was edited
 * (the clip store's generation), recording started or stopped, or, while recording, now and then so
 * that the length of the clip being recorded keeps counting. */
void cliptable_tick(ClipTable *t) {
    if (!gtk_widget_get_mapped(t->view)) return;
    t->ticks++;
    gboolean rec = recorder_recording();
    if (rec != t->rec_seen || (t->ticks % 15 == 0 && clipstore_generation() != t->gen_seen)) { cliptable_refresh(t); t->live_ticks = 0; return; }
    if (rec && ++t->live_ticks >= (t->cfg.refresh_ticks > 0 ? t->cfg.refresh_ticks : 30)) { t->live_ticks = 0; cliptable_refresh(t); }
}
