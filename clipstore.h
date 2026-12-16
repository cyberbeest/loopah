#ifndef CLIPSTORE_H
#define CLIPSTORE_H
#include <glib.h>
#include "analyze.h"

/* The clips on disk: audio files in one folder, each with an optional <clip>.meta next to it.
 * There is no database. Nobody but Loopah touches the folder, so what has been read is trusted: the
 * notes and the length of a clip are read once, and the list of clips is scanned again only when the
 * folder itself changes. Loopah's own writes drop what they change from the cache. */

typedef struct {
    gboolean analysed, ok;
    double bpm, conf, alt, onset, user_bpm;
    int user_beats;
    char name[128];
    /* how it was recorded (new clips only) */
    char input_device[256];                 /* the sound input it was recorded through */
    char live_name[128];                    /* what track 0 (the live input) was called when this was recorded */
    gboolean sync_valid;                    /* the tempo giver was playing at some point during the clip */
    double sync_start_s, sync_loop_s;       /* when its loop began (seconds from the clip's start) and its length */
    gboolean has_session, giver_at_start;   /* the tempo giver was playing when the clip began */
    double giver_phase_s, giver_bpm;        /* how far into its loop it was at the clip's first sample */
    char giver_path[512];
} ClipMeta;

void clipstore_set_dir(const char *dir);              /* the folder with the clips */
const char *clipstore_dir(void);

GPtrArray *clips_list(void);                          /* clip file names in that folder, newest first; g_ptr_array_free(.., TRUE) */
unsigned clipstore_generation(void);                  /* changes whenever the list, a clip's notes or a clip may have changed */
void clipstore_forget(const char *clip_path, gboolean notify);   /* a clip changed on disk (it was recorded): read it again.
                                                                     notify: let the screens know (generation changes) */

ClipMeta clipmeta_read(const char *clip_path);        /* cached */
void clipmeta_set_name(const char *clip_path, const char *name);
void clipmeta_set_user_tempo(const char *clip_path, double bpm, int beats);
void clipmeta_set_analysis(const char *clip_path, const Analysis *a);
void clipmeta_set_session(const char *clip_path, GKeyFile *fragment);   /* replaces the [session...] groups; thread-safe */

/* Length of a clip in seconds (-1 if unknown); also its size in bytes. A clip that is still being
 * written has to be dropped with clipstore_forget() to be measured again. */
double clip_length(const char *clip_path, gint64 *size_bytes);

/* How much work has really been done (for the tests). */
void clipstore_counters(int *meta_reads, int *length_reads, int *dir_scans);
#endif
