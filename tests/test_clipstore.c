/* The clip store: the folder is scanned only when it changes, and the notes and length of a clip are
 * read from disk once. Loopah's own writes drop what they change. */
#include "../clipstore.h"
#include "test.h"
#include <math.h>
#include <opusenc.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <glib/gstdio.h>

#define RATE 48000
static void make_clip(const char *path, double seconds) {
    OggOpusComments *c = ope_comments_create();
    int err = 0;
    OggOpusEnc *enc = ope_encoder_create_file(path, c, RATE, 2, 0, &err);
    int n = (int)(seconds * RATE);
    float *st = calloc((size_t)n * 2, sizeof *st);
    for (int i = 0; i < n; i++) st[2 * i] = st[2 * i + 1] = (float)(0.1 * sin(2 * M_PI * 220 * i / (double)RATE));
    ope_encoder_write_float(enc, st, n);
    ope_encoder_drain(enc);
    ope_encoder_destroy(enc); ope_comments_destroy(c); free(st);
}

int main(void) {
    char *dir = g_dir_make_tmp("loopah-store-XXXXXX", NULL);
    clipstore_set_dir(dir);
    char *a = g_build_filename(dir, "2026-12-12_10-00-01.opus", NULL);
    char *b = g_build_filename(dir, "2026-12-12_10-00-02.opus", NULL);
    char *c = g_build_filename(dir, "2026-12-12_10-00-03.opus", NULL);
    make_clip(a, 1.0); make_clip(b, 2.0); make_clip(c, 3.0);
    g_file_set_contents(g_build_filename(dir, "notes.txt", NULL), "x", 1, NULL);      /* not a clip */
    g_file_set_contents(g_build_filename(dir, "short.opus", NULL), "x", 1, NULL);     /* a name without a timestamp */

    int meta, len, scans;
    GPtrArray *names = clips_list();
    CHECK(names->len == 3);
    CHECK(strcmp(g_ptr_array_index(names, 0), "2026-12-12_10-00-03.opus") == 0);      /* newest first */
    CHECK(strcmp(g_ptr_array_index(names, 2), "2026-12-12_10-00-01.opus") == 0);
    g_ptr_array_free(names, TRUE);
    for (int i = 0; i < 50; i++) g_ptr_array_free(clips_list(), TRUE);
    clipstore_counters(&meta, &len, &scans); (void)meta; (void)len; (void)scans;
    CHECK(scans == 1);                                                                 /* the folder was scanned once */

    /* lengths: read once */
    CHECK_NEAR(clip_length(a, NULL), 1.0, 0.05);
    gint64 bytes = 0;
    CHECK_NEAR(clip_length(b, &bytes), 2.0, 0.05);
    CHECK(bytes > 1000);
    CHECK_NEAR(clip_length(c, NULL), 3.0, 0.05);
    for (int i = 0; i < 100; i++) clip_length(b, NULL);
    clipstore_counters(&meta, &len, &scans); (void)meta; (void)len; (void)scans;
    CHECK(len == 3);                                                                   /* 103 calls, 3 reads of the files */

    /* notes: a clip without a .meta, read once */
    ClipMeta m = clipmeta_read(a);
    CHECK(!m.analysed && m.name[0] == 0);
    for (int i = 0; i < 100; i++) clipmeta_read(a);
    clipstore_counters(&meta, &len, &scans); (void)meta; (void)len; (void)scans;
    CHECK(meta == 1);
    unsigned gen = clipstore_generation();

    /* our own writes drop the cache and are seen at once */
    clipmeta_set_name(a, "first riff");
    CHECK(clipstore_generation() != gen);                                              /* the screens are told */
    CHECK(strcmp(clipmeta_read(a).name, "first riff") == 0);
    clipmeta_set_user_tempo(a, 97.0, 3);
    m = clipmeta_read(a);
    CHECK(m.user_bpm == 97.0 && m.user_beats == 3 && strcmp(m.name, "first riff") == 0);
    Analysis an = { .ok = true, .bpm = 120.5, .confidence = 0.7, .first_onset_s = 0.25 };
    clipmeta_set_analysis(a, &an);
    m = clipmeta_read(a);
    CHECK(m.analysed && m.ok && fabs(m.bpm - 120.5) < 1e-9 && fabs(m.onset - 0.25) < 1e-9);
    for (int i = 0; i < 100; i++) clipmeta_read(a);
    clipstore_counters(&meta, &len, &scans); (void)meta; (void)len; (void)scans;
    CHECK(meta == 4);                                                                  /* 1 + one per change, none for the 100 reads */

    /* a new clip appears: the folder change is noticed within half a second */
    char *d = g_build_filename(dir, "2026-12-12_10-00-04.opus", NULL);
    make_clip(d, 0.5);
    usleep(700000);
    names = clips_list();
    CHECK(names->len == 4 && strcmp(g_ptr_array_index(names, 0), "2026-12-12_10-00-04.opus") == 0);
    g_ptr_array_free(names, TRUE);
    clipstore_counters(&meta, &len, &scans); (void)meta; (void)len; (void)scans;
    CHECK(scans == 2);

    /* a clip that was still being written is measured again once it is finished */
    CHECK_NEAR(clip_length(d, NULL), 0.5, 0.05);
    make_clip(d, 1.5);                                                                 /* the recorder rewrote it */
    CHECK_NEAR(clip_length(d, NULL), 0.5, 0.05);                                       /* cached: trusted */
    clipstore_forget(d, TRUE);
    CHECK_NEAR(clip_length(d, NULL), 1.5, 0.05);

    /* many clips: the screens ask again and again, the disk is not touched again */
    char *many = g_build_filename(dir, "many", NULL);
    g_mkdir(many, 0755);
    clipstore_set_dir(many);
    for (int i = 0; i < 300; i++) {
        char *f = g_strdup_printf("%s/2026-12-12_11-%02d-%02d.opus", many, i / 60, i % 60);
        g_file_set_contents(f, "x", 1, NULL); g_free(f);
    }
    int meta0, len0, scans0;
    clipstore_counters(&meta0, &len0, &scans0);
    for (int round = 0; round < 20; round++) {
        names = clips_list();
        for (guint i = 0; i < names->len; i++) {
            char *p = g_build_filename(many, g_ptr_array_index(names, i), NULL);
            clipmeta_read(p); clip_length(p, NULL);
            g_free(p);
        }
        CHECK(names->len == 300);
        g_ptr_array_free(names, TRUE);
    }
    clipstore_counters(&meta, &len, &scans); (void)meta; (void)len; (void)scans;
    CHECK(meta - meta0 == 300 && len - len0 == 300 && scans - scans0 == 1);           /* 6000 lookups, 300 reads each */

    GDir *gd = g_dir_open(many, 0, NULL); const char *n;
    while ((n = g_dir_read_name(gd))) { char *f = g_build_filename(many, n, NULL); g_remove(f); g_free(f); }
    g_dir_close(gd); g_rmdir(many);
    gd = g_dir_open(dir, 0, NULL);
    while ((n = g_dir_read_name(gd))) { char *f = g_build_filename(dir, n, NULL); g_remove(f); g_free(f); }
    g_dir_close(gd); g_rmdir(dir);
    g_free(a); g_free(b); g_free(c); g_free(d); g_free(many); g_free(dir);
    TEST_DONE("clip store");
}
