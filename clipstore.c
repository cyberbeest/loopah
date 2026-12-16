#include "clipstore.h"
#include <glib/gstdio.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

/* Nobody but Loopah touches the clips folder, so what has been read is trusted: a clip's notes and
 * length are read from disk once, and the list of clips is scanned again only when the folder itself
 * changes (a clip appears or goes). Loopah's own writes drop what they change from the cache. */

static char clips_dir[512];
static GMutex lock;                                   /* guards the caches and the .meta files of this process */
static int n_meta_reads, n_length_reads, n_dir_scans;
static unsigned generation = 1;                       /* grows whenever anything the screens show may have changed */

static gint cmp_desc(gconstpointer a, gconstpointer b) { return strcmp(*(char *const *)b, *(char *const *)a); }

typedef struct { gint64 mtime_ns, size; } Stamp;
static Stamp stamp_of(const char *path) {
    GStatBuf st;
    if (g_stat(path, &st) != 0) return (Stamp){ -1, -1 };
    return (Stamp){ (gint64)st.st_mtim.tv_sec * 1000000000LL + st.st_mtim.tv_nsec, st.st_size };
}

/* ---- the list of clips: scanned when the folder's modification time changes (looked at twice a second at most) ---- */

static GPtrArray *names_cache;
static gint64 dir_mtime_ns, last_dir_check_us;
static gboolean dir_racy;                              /* the folder changed so recently that an unchanged time proves nothing */

static void rescan_locked(void) {
    GDir *d = g_dir_open(clips_dir, 0, NULL);
    GPtrArray *names = g_ptr_array_new_with_free_func(g_free);
    if (d) {
        const char *n;
        while ((n = g_dir_read_name(d))) if (g_str_has_suffix(n, ".opus") && strlen(n) >= 19) g_ptr_array_add(names, g_strdup(n));
        g_dir_close(d);
    }
    g_ptr_array_sort(names, cmp_desc);
    if (names_cache) g_ptr_array_free(names_cache, TRUE);
    names_cache = names;
    n_dir_scans++;
    generation++;
    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);        /* file times are coarse: a change right after this scan could look the same */
    dir_racy = ((gint64)ts.tv_sec * 1000000000LL + ts.tv_nsec) - dir_mtime_ns < 2000000000LL;
}

static void check_dir_locked(void) {
    gint64 now = g_get_monotonic_time();
    if (names_cache && now - last_dir_check_us < 500000) return;
    last_dir_check_us = now;
    Stamp st = stamp_of(clips_dir);
    if (!names_cache || dir_racy || st.mtime_ns != dir_mtime_ns) { dir_mtime_ns = st.mtime_ns; rescan_locked(); }
}

static GHashTable *meta_cache, *len_cache;            /* clip path -> ClipMeta / LenEntry */
#define CACHE_LIMIT 20000

void clipstore_set_dir(const char *dir) {
    g_mutex_lock(&lock);
    g_strlcpy(clips_dir, dir, sizeof clips_dir);
    if (names_cache) { g_ptr_array_free(names_cache, TRUE); names_cache = NULL; }
    if (meta_cache) g_hash_table_remove_all(meta_cache);
    if (len_cache) g_hash_table_remove_all(len_cache);
    generation++;
    g_mutex_unlock(&lock);
}
const char *clipstore_dir(void) { return clips_dir; }

GPtrArray *clips_list(void) {
    g_mutex_lock(&lock);
    check_dir_locked();
    GPtrArray *copy = g_ptr_array_new_with_free_func(g_free);
    for (guint i = 0; names_cache && i < names_cache->len; i++) g_ptr_array_add(copy, g_strdup(g_ptr_array_index(names_cache, i)));
    g_mutex_unlock(&lock);
    return copy;
}

unsigned clipstore_generation(void) {
    g_mutex_lock(&lock);
    check_dir_locked();
    unsigned g = generation;
    g_mutex_unlock(&lock);
    return g;
}

void clipstore_forget(const char *clip, gboolean notify) {
    g_mutex_lock(&lock);
    if (meta_cache) g_hash_table_remove(meta_cache, clip);
    if (len_cache) g_hash_table_remove(len_cache, clip);
    if (notify) generation++;
    g_mutex_unlock(&lock);
}

/* ---- the notes next to a clip ---- */

static char *meta_path(const char *clip) {
    size_t n = strlen(clip);
    return g_strdup_printf("%.*s.meta", (int)(n - 5), clip);       /* strip ".opus" */
}

static ClipMeta parse_meta(const char *meta_file) {
    ClipMeta m = { 0 };
    GKeyFile *kf = g_key_file_new();
    if (g_key_file_load_from_file(kf, meta_file, G_KEY_FILE_NONE, NULL)) {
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
        if (g_key_file_has_group(kf, "session")) {
            m.has_session = TRUE;
            if ((s = g_key_file_get_string(kf, "session", "input_device", NULL))) { g_strlcpy(m.input_device, s, sizeof m.input_device); g_free(s); }
            if ((s = g_key_file_get_string(kf, "session", "live_name", NULL))) { g_strlcpy(m.live_name, s, sizeof m.live_name); g_free(s); }
            int runs = g_key_file_get_integer(kf, "session", "runs", NULL);
            double best = -1e18;                                  /* the run in which the tempo giver played longest */
            for (int j = 0; j < runs; j++) {
                char g[32]; snprintf(g, sizeof g, "session.run%d", j);
                if (!g_key_file_has_key(kf, g, "track1_loop_s", NULL)) continue;
                double a = g_key_file_get_double(kf, g, "start_s", NULL);
                double b = g_key_file_has_key(kf, g, "stop_s", NULL) ? g_key_file_get_double(kf, g, "stop_s", NULL) : 1e9;
                if (b - fmax(a, 0) > best) {
                    best = b - fmax(a, 0);
                    m.sync_valid = TRUE; m.sync_start_s = a;
                    m.sync_loop_s = g_key_file_get_double(kf, g, "track1_loop_s", NULL);
                }
            }
            for (int j = 0; j < runs && !m.giver_at_start; j++) {
                char g[32]; snprintf(g, sizeof g, "session.run%d", j);
                if (!g_key_file_has_key(kf, g, "phase_at_clip_start_s", NULL)) continue;
                if ((s = g_key_file_get_string(kf, g, "track1_path", NULL))) {
                    m.giver_at_start = TRUE;
                    g_strlcpy(m.giver_path, s, sizeof m.giver_path); g_free(s);
                    m.giver_phase_s = g_key_file_get_double(kf, g, "phase_at_clip_start_s", NULL);
                    m.giver_bpm = g_key_file_get_double(kf, g, "track1_bpm", NULL);
                }
            }
        }
    }
    g_key_file_unref(kf);
    return m;
}

ClipMeta clipmeta_read(const char *clip) {
    g_mutex_lock(&lock);
    if (!meta_cache) meta_cache = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    ClipMeta *e = g_hash_table_lookup(meta_cache, clip);
    if (!e) {
        if (g_hash_table_size(meta_cache) > CACHE_LIMIT) g_hash_table_remove_all(meta_cache);
        char *mp = meta_path(clip);
        e = g_new0(ClipMeta, 1);
        *e = parse_meta(mp);
        g_free(mp);
        g_hash_table_replace(meta_cache, g_strdup(clip), e);
        n_meta_reads++;
    }
    ClipMeta m = *e;
    g_mutex_unlock(&lock);
    return m;
}

/* Load, change, save: the file may hold the name, the analysis and the user's own tempo. */
static void meta_update(const char *clip, void (*edit)(GKeyFile *, gconstpointer), gconstpointer arg) {
    GKeyFile *kf = g_key_file_new();
    char *p = meta_path(clip);
    g_mutex_lock(&lock);
    g_key_file_load_from_file(kf, p, G_KEY_FILE_NONE, NULL);
    edit(kf, arg);
    g_key_file_save_to_file(kf, p, NULL);
    if (meta_cache) g_hash_table_remove(meta_cache, clip);          /* the next read sees the new file */
    generation++;
    g_mutex_unlock(&lock);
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
static void edit_session(GKeyFile *kf, gconstpointer arg) {
    GKeyFile *frag = (GKeyFile *)arg;
    gsize ng = 0;
    gchar **old = g_key_file_get_groups(kf, &ng);
    for (gsize i = 0; i < ng; i++) if (g_str_has_prefix(old[i], "session")) g_key_file_remove_group(kf, old[i], NULL);
    g_strfreev(old);
    gchar **groups = g_key_file_get_groups(frag, &ng);
    for (gsize i = 0; i < ng; i++) {
        gsize nk = 0;
        gchar **keys = g_key_file_get_keys(frag, groups[i], &nk, NULL);
        for (gsize k = 0; k < nk; k++) {
            gchar *v = g_key_file_get_value(frag, groups[i], keys[k], NULL);
            g_key_file_set_value(kf, groups[i], keys[k], v);
            g_free(v);
        }
        g_strfreev(keys);
    }
    g_strfreev(groups);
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

void clipmeta_set_name(const char *clip, const char *name) { meta_update(clip, edit_name, name); }
void clipmeta_set_user_tempo(const char *clip, double bpm, int beats) { UserTempo t = { bpm, beats }; meta_update(clip, edit_user_tempo, &t); }
void clipmeta_set_analysis(const char *clip, const Analysis *a) { meta_update(clip, edit_analysis, a); }
void clipmeta_set_session(const char *clip, GKeyFile *fragment) { meta_update(clip, edit_session, fragment); }

/* ---- the length of a clip: the last Ogg page says how many samples there are ---- */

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

typedef struct { double len; gint64 size; } LenEntry;

double clip_length(const char *clip, gint64 *size_bytes) {
    g_mutex_lock(&lock);
    if (!len_cache) len_cache = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    LenEntry *e = g_hash_table_lookup(len_cache, clip);
    if (!e) {
        if (g_hash_table_size(len_cache) > CACHE_LIMIT) g_hash_table_remove_all(len_cache);
        Stamp st = stamp_of(clip);
        e = g_new0(LenEntry, 1);
        e->size = st.size;
        e->len = st.size < 0 ? -1 : ogg_opus_seconds(clip);
        g_hash_table_replace(len_cache, g_strdup(clip), e);
        n_length_reads++;
    }
    double len = e->len;
    if (size_bytes) *size_bytes = e->size;
    g_mutex_unlock(&lock);
    return len;
}

void clipstore_counters(int *meta_reads, int *length_reads, int *dir_scans) {
    g_mutex_lock(&lock);
    if (meta_reads) *meta_reads = n_meta_reads;
    if (length_reads) *length_reads = n_length_reads;
    if (dir_scans) *dir_scans = n_dir_scans;
    g_mutex_unlock(&lock);
}
