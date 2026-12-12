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
    gboolean refreshing, detail_loading;
    GtkWidget *d_info, *d_name, *d_status, *d_bpm, *d_beats, *d_alt, *d_giver;
    int ticks;
};

enum { C_LABEL, C_LEN, C_TEMPO, C_PATH, C_WHEN, C_NAME, C_SIZE, C_N };

static GPtrArray *tables;                 /* every table, so a change shows up in all of them */
static char clips_dir[512];
static char analysing[512];               /* the clip being analysed right now */
static char preview_path[512];
static gboolean previewing;
static gboolean (*pv_start)(const char *);
static void (*pv_stop)(void);

void cliptable_set_dir(const char *dir) { g_strlcpy(clips_dir, dir, sizeof clips_dir); }
void cliptable_set_preview(gboolean (*start)(const char *), void (*stop)(void)) { pv_start = start; pv_stop = stop; }

/* ================= clip files and their notes (<clip>.meta) ================= */

static GMutex meta_lock;

static char *meta_path(const char *clip) {
    size_t n = strlen(clip);
    return g_strdup_printf("%.*s.meta", (int)(n - 5), clip);       /* strip ".opus" */
}

ClipMeta clipmeta_read(const char *clip) {
    ClipMeta m = { 0 };
    GKeyFile *kf = g_key_file_new();
    char *p = meta_path(clip);
    g_mutex_lock(&meta_lock);
    if (g_key_file_load_from_file(kf, p, G_KEY_FILE_NONE, NULL)) {
        char *s;
        m.analysed = g_key_file_get_integer(kf, "analysis", "version", NULL) >= ANALYSIS_VERSION;
        m.ok = g_key_file_get_boolean(kf, "analysis", "ok", NULL);
        m.bpm = g_key_file_get_double(kf, "analysis", "bpm", NULL);
        m.conf = g_key_file_get_double(kf, "analysis", "confidence", NULL);
        m.alt = g_key_file_get_double(kf, "analysis", "alt_bpm", NULL);
        m.onset = g_key_file_get_double(kf, "analysis", "first_onset", NULL);
        m.user_bpm = g_key_file_get_double(kf, "clip", "bpm", NULL);
        m.user_beats = g_key_file_get_integer(kf, "clip", "beats_per_bar", NULL);
        if ((s = g_key_file_get_string(kf, "clip", "name", NULL))) { g_strlcpy(m.name, s, sizeof m.name); g_free(s); }
    }
    g_mutex_unlock(&meta_lock);
    g_free(p); g_key_file_unref(kf);
    return m;
}

/* Load, change, save: the file may hold the name, the analysis and the user's own tempo. */
static void meta_update(const char *clip, void (*edit)(GKeyFile *, gconstpointer), gconstpointer arg) {
    GKeyFile *kf = g_key_file_new();
    char *p = meta_path(clip);
    g_mutex_lock(&meta_lock);
    g_key_file_load_from_file(kf, p, G_KEY_FILE_NONE, NULL);
    edit(kf, arg);
    g_key_file_save_to_file(kf, p, NULL);
    g_mutex_unlock(&meta_lock);
    g_free(p); g_key_file_unref(kf);
}

static void edit_analysis(GKeyFile *kf, gconstpointer arg) {
    const Analysis *a = arg;
    g_key_file_set_integer(kf, "analysis", "version", ANALYSIS_VERSION);
    g_key_file_set_boolean(kf, "analysis", "ok", a->ok);
    g_key_file_set_double(kf, "analysis", "bpm", a->bpm);
    g_key_file_set_double(kf, "analysis", "confidence", a->confidence);
    g_key_file_set_double(kf, "analysis", "alt_bpm", a->alt_bpm);
    g_key_file_set_double(kf, "analysis", "bpm_grid", a->bpm_grid);
    g_key_file_set_double(kf, "analysis", "bpm_pattern", a->bpm_pattern);
    g_key_file_set_double(kf, "analysis", "first_onset", a->first_onset_s);
    g_key_file_set_double(kf, "analysis", "duration", a->duration_s);
    g_key_file_set_string(kf, "analysis", "note", a->note);
}
static void edit_name(GKeyFile *kf, gconstpointer arg) {
    const char *name = arg;
    if (name[0]) g_key_file_set_string(kf, "clip", "name", name);
    else g_key_file_remove_key(kf, "clip", "name", NULL);
}
typedef struct { double bpm; int beats; } UserTempo;
static void edit_user_tempo(GKeyFile *kf, gconstpointer arg) {
    const UserTempo *t = arg;
    g_key_file_set_double(kf, "clip", "bpm", t->bpm);
    g_key_file_set_integer(kf, "clip", "beats_per_bar", t->beats);
}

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

static GPtrArray *list_clips(void) {                     /* file names, newest first */
    GDir *d = g_dir_open(clips_dir, 0, NULL);
    GPtrArray *names = g_ptr_array_new_with_free_func(g_free);
    if (d) {
        const char *n;
        while ((n = g_dir_read_name(d))) if (g_str_has_suffix(n, ".opus") && strlen(n) >= 19) g_ptr_array_add(names, g_strdup(n));
        g_dir_close(d);
    }
    g_ptr_array_sort(names, cmp_desc);
    return names;
}

static void format_len(double sec, char *out, size_t sz) {
    if (sec >= 0) snprintf(out, sz, "%d:%02d", (int)sec / 60, (int)sec % 60); else out[0] = 0;
}

static void tempo_text(const ClipMeta *m, char *out, size_t sz) {
    out[0] = 0;
    if (m->user_bpm > 0) snprintf(out, sz, "%.0f", m->user_bpm);
    else if (m->analysed && m->ok) snprintf(out, sz, m->conf >= 0.55 ? "%.0f" : "~%.0f", m->bpm);
}

static gboolean is_being_recorded(const char *path) {     /* the newest file is the one being written */
    GPtrArray *names = list_clips();
    gboolean r = FALSE;
    if (recorder_recording() && names->len) {
        char *p = g_build_filename(clips_dir, g_ptr_array_index(names, 0), NULL);
        r = strcmp(p, path) == 0;
        g_free(p);
    }
    g_ptr_array_free(names, TRUE);
    return r;
}

/* ================= the table ================= */

void cliptable_refresh(ClipTable *t) {
    GPtrArray *names = list_clips();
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
        char *path = g_build_filename(clips_dir, n, NULL);
        gboolean live = rec && i == 0;
        format_len(live ? recorder_clip_seconds() : ogg_opus_seconds(path), len, sizeof len);
        ClipMeta m = clipmeta_read(path);
        tempo_text(&m, tempo, sizeof tempo);
        GStatBuf st;
        if (g_stat(path, &st) == 0) {
            if (st.st_size >= 1048576) snprintf(size, sizeof size, "%.1f MB", st.st_size / 1048576.0);
            else snprintf(size, sizeof size, "%ld KB", (long)(st.st_size / 1024));
        }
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
        gtk_label_set_text(GTK_LABEL(t->d_info), "Select a clip to see details.");
        gtk_label_set_text(GTK_LABEL(t->d_status), "");
        if (t->d_giver) gtk_widget_set_sensitive(t->d_giver, FALSE);
        gtk_widget_hide(t->d_alt);
        t->detail_loading = FALSE;
        return;
    }
    char *base = g_path_get_basename(t->sel_path);
    char len[16], info[160];
    format_len(ogg_opus_seconds(t->sel_path), len, sizeof len);
    snprintf(info, sizeof info, "%.10s %c%c:%c%c  %s", base, base[11], base[12], base[14], base[15], len);
    gtk_label_set_text(GTK_LABEL(t->d_info), info);
    g_free(base);

    ClipMeta m = clipmeta_read(t->sel_path);
    if (!gtk_widget_has_focus(t->d_name)) gtk_entry_set_text(GTK_ENTRY(t->d_name), m.name);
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
    meta_update(path, edit_analysis, &a);
    g_idle_add(analysis_done, path);
    return NULL;
}

static void maybe_analyse(const char *path) {
    if (!path[0] || analysing[0] || is_being_recorded(path) || clipmeta_read(path).analysed) return;
    g_strlcpy(analysing, path, sizeof analysing);
    g_thread_unref(g_thread_new("analysis", analysis_thread, g_strdup(path)));
}

static void on_selection(GtkTreeSelection *sel, gpointer u) {
    ClipTable *t = u;
    if (t->refreshing) return;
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

static void on_name_commit(GtkWidget *w, gpointer u) {
    ClipTable *t = u;
    (void)w;
    if (t->detail_loading || !t->sel_path[0]) return;
    const char *name = gtk_entry_get_text(GTK_ENTRY(t->d_name));
    if (strcmp(name, clipmeta_read(t->sel_path).name) == 0) return;
    meta_update(t->sel_path, edit_name, name);
    refresh_all();
    detail_update_all(t->sel_path);
}
static gboolean on_name_focus_out(GtkWidget *w, GdkEvent *ev, gpointer u) { (void)ev; on_name_commit(w, u); return FALSE; }

static void on_tempo_edit(GtkWidget *w, gpointer u) {
    ClipTable *t = u;
    (void)w;
    if (t->detail_loading || !t->sel_path[0]) return;
    UserTempo ut = { gtk_spin_button_get_value(GTK_SPIN_BUTTON(t->d_bpm)), gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(t->d_beats)) };
    meta_update(t->sel_path, edit_user_tempo, &ut);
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

void cliptable_tick(ClipTable *t) {
    if (++t->ticks % (t->cfg.refresh_ticks > 0 ? t->cfg.refresh_ticks : 30) == 0 && gtk_widget_get_mapped(t->view))
        cliptable_refresh(t);
}
